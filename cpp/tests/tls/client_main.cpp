// astrala-tls-test-client: the TLS client of the tls tests (a C++ replacement of the Python ssl client script the tests
// used to write and run). Network.framework + Security only; same commands and the same one-line outputs:
//   hs <port> <min> <max> [ciphers]   OK <version> <cipher> <alpn>      (versions "1.0".."1.3"; OpenSSL cipher names)
//   verify <port> <ca.pem>            OK <version> CHAIN <n>            (trusts only <ca.pem>, name "localhost")
//   plain <port>                      GOT <n> HTTP|NOHTTP               (plain HTTP to the TLS port)
//   silent|trunc <port>               CLOSED|OPEN <seconds>             (no bytes / a truncated ClientHello)
//   get <port> <path> [n]             STATUS <code> <len> <first 40>    (n requests on one connection)
//   post <port> <path> <bytes>        STATUS <code> <body>
//   sse <port> <path> <events>        EVENTS <n> True|False             (then drops the connection mid-stream)
//   hold <port> <seconds>             GOT <4 bytes>
//   many <port> <n>                   OKCOUNT <k>                       (n parallel GET /healthz)
// Errors print "ERR <kind> <detail>"; a TLS alert names it as OpenSSL does (e.g. PROTOCOL_VERSION).
#include <Network/Network.h>
#include <Security/Security.h>
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "astrala/base/encoding.hpp"

namespace {

std::uint16_t g_port = 0;

struct Failure {
    std::string what;
};

// ---------------------------------------------------------------------------------------------- cipher names
struct Suite {
    std::uint16_t id;
    const char* name;   // OpenSSL name
};
constexpr Suite kSuites[] = {
    {0x1301, "TLS_AES_128_GCM_SHA256"},          {0x1302, "TLS_AES_256_GCM_SHA384"},
    {0x1303, "TLS_CHACHA20_POLY1305_SHA256"},    {0xC02B, "ECDHE-ECDSA-AES128-GCM-SHA256"},
    {0xC02C, "ECDHE-ECDSA-AES256-GCM-SHA384"},   {0xC02F, "ECDHE-RSA-AES128-GCM-SHA256"},
    {0xC030, "ECDHE-RSA-AES256-GCM-SHA384"},     {0xCCA8, "ECDHE-RSA-CHACHA20-POLY1305"},
    {0xCCA9, "ECDHE-ECDSA-CHACHA20-POLY1305"},   {0x002F, "AES128-SHA"},
    {0x0035, "AES256-SHA"},                      {0x009C, "AES128-GCM-SHA256"},
    {0x009D, "AES256-GCM-SHA384"},               {0xC013, "ECDHE-RSA-AES128-SHA"},
    {0xC014, "ECDHE-RSA-AES256-SHA"},            {0xC009, "ECDHE-ECDSA-AES128-SHA"},
    {0xC00A, "ECDHE-ECDSA-AES256-SHA"},          {0xC027, "ECDHE-RSA-AES128-SHA256"},
    {0xC023, "ECDHE-ECDSA-AES128-SHA256"},       {0x003C, "AES128-SHA256"},
};

std::string suite_name(std::uint16_t id) {
    for (const auto& s : kSuites)
        if (s.id == id) return s.name;
    return std::format("0x{:04X}", id);
}

// An OpenSSL cipher string as the tests use it: explicit names joined by ':', or ECDHE+CHACHA20 / ECDHE+AES128+AESGCM;
// "ALL" and "@SECLEVEL=n" mean the default list.
std::vector<std::uint16_t> suites_for(const std::string& spec) {
    std::vector<std::uint16_t> out;
    std::stringstream ss(spec);
    std::string item;
    while (std::getline(ss, item, ':')) {
        if (item.empty() || item == "ALL" || item.starts_with("@")) continue;
        if (item == "ECDHE+CHACHA20") {
            out.insert(out.end(), {0xCCA8, 0xCCA9});
        } else if (item == "ECDHE+AES128+AESGCM") {
            out.insert(out.end(), {0xC02B, 0xC02F});
        } else {
            for (const auto& s : kSuites)
                if (item == s.name) out.push_back(s.id);
        }
    }
    return out;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
tls_protocol_version_t version_of(const std::string& v) {
    if (v == "1.0") return tls_protocol_version_TLSv10;
    if (v == "1.1") return tls_protocol_version_TLSv11;
    if (v == "1.2") return tls_protocol_version_TLSv12;
    return tls_protocol_version_TLSv13;
}
std::string version_name(tls_protocol_version_t v) {
    switch (v) {
    case tls_protocol_version_TLSv10: return "TLSv1";
    case tls_protocol_version_TLSv11: return "TLSv1.1";
    case tls_protocol_version_TLSv12: return "TLSv1.2";
    case tls_protocol_version_TLSv13: return "TLSv1.3";
    default: return std::format("0x{:04X}", static_cast<unsigned>(v));
    }
}
#pragma clang diagnostic pop

std::string tls_error_name(int code) {
    switch (code) {
    case errSSLPeerProtocolVersion: return "PROTOCOL_VERSION";
    case errSSLProtocol: return "PROTOCOL_ERROR";
    case errSSLPeerHandshakeFail: return "HANDSHAKE_FAILURE";
    case errSSLPeerInsufficientSecurity: return "INSUFFICIENT_SECURITY";
    case errSSLNegotiation: return "NO_SHARED_CIPHER";
    case errSSLBadCipherSuite: return "BAD_CIPHER_SUITE";
    case errSSLPeerUnexpectedMsg: return "UNEXPECTED_MESSAGE";
    case errSSLXCertChainInvalid: return "CERTIFICATE_VERIFY_FAILED";
    case errSSLBadCert: return "BAD_CERTIFICATE";
    default: return "TLS_ERROR";
    }
}

std::string describe(nw_error_t e) {
    if (e == nullptr) return "no error";
    const int code = nw_error_get_error_code(e);
    switch (nw_error_get_error_domain(e)) {
    case nw_error_domain_tls: return std::format("SSLError {} ({})", tls_error_name(code), code);
    case nw_error_domain_posix: return std::format("OSError errno {}", code);
    default: return std::format("Error {}", code);
    }
}

// ---------------------------------------------------------------------------------------------- PEM anchors
std::vector<SecCertificateRef> load_pem(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    std::vector<SecCertificateRef> out;
    constexpr std::string_view kBegin = "-----BEGIN CERTIFICATE-----";
    constexpr std::string_view kEnd = "-----END CERTIFICATE-----";
    std::size_t pos = 0;
    while ((pos = text.find(kBegin, pos)) != std::string::npos) {
        const auto end = text.find(kEnd, pos);
        if (end == std::string::npos) break;
        std::string b64;
        for (char c : text.substr(pos + kBegin.size(), end - pos - kBegin.size()))
            if (c != '\n' && c != '\r' && c != ' ') b64.push_back(c);
        if (auto der = astrala::encoding::base64_decode(b64)) {
            CFDataRef d = CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(der->data()), static_cast<CFIndex>(der->size()));
            if (SecCertificateRef c = SecCertificateCreateWithData(nullptr, d)) out.push_back(c);
            CFRelease(d);
        }
        pos = end + kEnd.size();
    }
    return out;
}

// ---------------------------------------------------------------------------------------------- TLS connection
struct TlsOptions {
    std::string min = "1.2", max = "1.3", ciphers, cafile, host = "127.0.0.1";
};

class Tls {
public:
    explicit Tls(const TlsOptions& o, int timeout_s = 20) : q_(dispatch_queue_create("tls.client", DISPATCH_QUEUE_SERIAL)) {
        const std::string port = std::to_string(g_port);
        nw_endpoint_t ep = nw_endpoint_create_host("127.0.0.1", port.c_str());
        const TlsOptions opts = o;
        __block std::vector<SecCertificateRef> anchors = opts.cafile.empty() ? std::vector<SecCertificateRef>{} : load_pem(opts.cafile);
        bool* verified_p = &verified_;
        nw_parameters_t params = nw_parameters_create_secure_tcp(
            ^(nw_protocol_options_t tls) {
                sec_protocol_options_t so = nw_tls_copy_sec_protocol_options(tls);
                sec_protocol_options_set_min_tls_protocol_version(so, version_of(opts.min));
                sec_protocol_options_set_max_tls_protocol_version(so, version_of(opts.max));
                for (std::uint16_t s : suites_for(opts.ciphers))
                    sec_protocol_options_append_tls_ciphersuite(so, static_cast<tls_ciphersuite_t>(s));
                sec_protocol_options_add_tls_application_protocol(so, "h2");
                sec_protocol_options_add_tls_application_protocol(so, "http/1.1");
                if (opts.host != "127.0.0.1") sec_protocol_options_set_tls_server_name(so, opts.host.c_str());
                const std::string host = opts.host;
                sec_protocol_options_set_verify_block(
                    so,
                    ^(sec_protocol_metadata_t, sec_trust_t trust_ref, sec_protocol_verify_complete_t complete) {
                        if (anchors.empty()) {   // CERT_NONE
                            complete(true);
                            return;
                        }
                        SecTrustRef trust = sec_trust_copy_ref(trust_ref);
                        CFArrayRef arr = CFArrayCreate(nullptr, const_cast<const void**>(reinterpret_cast<void**>(anchors.data())),
                                                       static_cast<CFIndex>(anchors.size()), &kCFTypeArrayCallBacks);
                        SecTrustSetAnchorCertificates(trust, arr);
                        SecTrustSetAnchorCertificatesOnly(trust, true);
                        CFStringRef name = CFStringCreateWithCString(nullptr, host.c_str(), kCFStringEncodingUTF8);
                        SecPolicyRef pol = SecPolicyCreateSSL(true, name);
                        SecTrustSetPolicies(trust, pol);
                        const bool ok = SecTrustEvaluateWithError(trust, nullptr);
                        *verified_p = ok;
                        CFRelease(pol);
                        CFRelease(name);
                        CFRelease(arr);
                        CFRelease(trust);
                        complete(ok);
                    },
                    q_);
                nw_release(so);
            },
            NW_PARAMETERS_DEFAULT_CONFIGURATION);
        c_ = nw_connection_create(ep, params);
        nw_release(ep);
        nw_release(params);
        nw_connection_set_queue(c_, q_);
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block nw_connection_state_t final_state = nw_connection_state_invalid;
        __block nw_error_t final_error = nullptr;
        __block bool signalled = false;
        nw_connection_set_state_changed_handler(c_, ^(nw_connection_state_t s, nw_error_t e) {
            if (signalled) return;
            if (s == nw_connection_state_ready || s == nw_connection_state_failed || s == nw_connection_state_waiting) {
                final_state = s;
                if (e != nullptr) final_error = static_cast<nw_error_t>(nw_retain(e));
                signalled = true;
                dispatch_semaphore_signal(sem);
            }
        });
        nw_connection_start(c_);
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, static_cast<std::int64_t>(timeout_s) * static_cast<std::int64_t>(NSEC_PER_SEC))) != 0)
            throw Failure{"TimeoutError handshake"};
        dispatch_release(sem);
        if (final_state != nw_connection_state_ready) {
            const std::string what = describe(final_error);
            if (final_error != nullptr) nw_release(final_error);
            throw Failure{what};
        }
    }
    ~Tls() {
        nw_connection_cancel(c_);
        nw_release(c_);
        dispatch_release(q_);
    }
    Tls(const Tls&) = delete;
    Tls& operator=(const Tls&) = delete;

    [[nodiscard]] sec_protocol_metadata_t metadata() const {
        nw_protocol_definition_t def = nw_protocol_copy_tls_definition();
        nw_protocol_metadata_t m = nw_connection_copy_protocol_metadata(c_, def);
        nw_release(def);
        return m == nullptr ? nullptr : nw_tls_copy_sec_protocol_metadata(m);
    }
    [[nodiscard]] bool verified() const { return verified_; }

    void send(const std::string& data) {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block bool failed = false;
        dispatch_data_t dd = dispatch_data_create(data.data(), data.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        nw_connection_send(c_, dd, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT, false, ^(nw_error_t e) {
            failed = e != nullptr;
            dispatch_semaphore_signal(sem);
        });
        dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
        dispatch_release(sem);
        dispatch_release(dd);
        if (failed) throw Failure{"ConnectionError send"};
    }
    // Up to 64 KiB; empty at the end of the stream.
    std::string recv(int timeout_s = 30) {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block std::string got;
        __block bool err = false;
        nw_connection_receive(c_, 1, 65536, ^(dispatch_data_t content, nw_content_context_t, bool, nw_error_t e) {
            if (content != nullptr) {
                dispatch_data_apply(content, ^bool(dispatch_data_t, size_t, const void* buf, size_t size) {
                    got.append(static_cast<const char*>(buf), size);
                    return true;
                });
            }
            if (e != nullptr && got.empty()) err = true;
            dispatch_semaphore_signal(sem);
        });
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, static_cast<std::int64_t>(timeout_s) * static_cast<std::int64_t>(NSEC_PER_SEC))) != 0)
            throw Failure{"TimeoutError recv"};
        dispatch_release(sem);
        if (err) return {};
        return got;
    }

private:
    dispatch_queue_t q_;
    nw_connection_t c_ = nullptr;
    bool verified_ = false;
};

// ---------------------------------------------------------------------------------------------- HTTP/1.1
struct HttpReply {
    int status = 0;
    std::string body;
};

HttpReply read_reply(Tls& t, std::string& buf) {
    std::size_t end;
    while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
        auto more = t.recv();
        if (more.empty()) throw Failure{"RemoteDisconnected no response"};
        buf += more;
    }
    const std::string head = buf.substr(0, end);
    buf.erase(0, end + 4);
    HttpReply r;
    r.status = std::atoi(head.c_str() + 9);
    std::map<std::string, std::string> h;
    std::stringstream ss(head);
    std::string line;
    std::getline(ss, line);
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string k = line.substr(0, colon);
        std::ranges::transform(k, k.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::string v = line.substr(colon + 1);
        v.erase(0, v.find_first_not_of(' '));
        h[k] = v;
    }
    auto need = [&](std::size_t n) {
        while (buf.size() < n) {
            auto more = t.recv();
            if (more.empty()) throw Failure{"IncompleteRead"};
            buf += more;
        }
    };
    if (h.contains("content-length")) {
        const auto n = static_cast<std::size_t>(std::strtoull(h["content-length"].c_str(), nullptr, 10));
        need(n);
        r.body = buf.substr(0, n);
        buf.erase(0, n);
    } else if (h["transfer-encoding"].find("chunked") != std::string::npos) {
        for (;;) {
            std::size_t eol;
            while ((eol = buf.find("\r\n")) == std::string::npos) {
                auto more = t.recv();
                if (more.empty()) throw Failure{"IncompleteRead"};
                buf += more;
            }
            const auto n = static_cast<std::size_t>(std::strtoull(buf.substr(0, eol).c_str(), nullptr, 16));
            buf.erase(0, eol + 2);
            need(n + 2);
            r.body += buf.substr(0, n);
            buf.erase(0, n + 2);
            if (n == 0) break;
        }
    }
    return r;
}

std::string request(const std::string& method, const std::string& path, const std::string& body = {},
                    const std::string& type = {}) {
    std::string r = std::format("{} {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nAccept-Encoding: identity\r\n", method, path, g_port);
    if (!type.empty()) r += "Content-Type: " + type + "\r\n";
    if (method == "POST") r += std::format("Content-Length: {}\r\n", body.size());
    return r + "\r\n" + body;
}

// ---------------------------------------------------------------------------------------------- plain sockets
int tcp(int timeout_s) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    timeval tv{timeout_s, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(g_port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        ::close(fd);
        throw Failure{"ConnectionRefusedError"};
    }
    return fd;
}

int run(const std::vector<std::string>& a) {
    const std::string& cmd = a[1];
    g_port = static_cast<std::uint16_t>(std::atoi(a[2].c_str()));
    auto arg = [&](std::size_t i) { return i < a.size() ? a[i] : std::string(); };
    if (cmd == "hs") {
        Tls t({.min = arg(3), .max = arg(4), .ciphers = arg(5)});
        sec_protocol_metadata_t m = t.metadata();
        const char* alpn = m != nullptr ? sec_protocol_metadata_copy_negotiated_protocol(m) : nullptr;   // malloc()ed; the process ends right after
        std::printf("OK %s %s %s\n", version_name(sec_protocol_metadata_get_negotiated_tls_protocol_version(m)).c_str(),
                    suite_name(static_cast<std::uint16_t>(sec_protocol_metadata_get_negotiated_tls_ciphersuite(m))).c_str(),
                    alpn != nullptr ? alpn : "None");
    } else if (cmd == "verify") {
        Tls t({.cafile = arg(3), .host = "localhost"});
        sec_protocol_metadata_t m = t.metadata();
        __block int n = 0;
        sec_protocol_metadata_access_peer_certificate_chain(m, ^(sec_certificate_t) { ++n; });
        if (!t.verified()) throw Failure{"SSLCertVerificationError"};
        std::printf("OK %s CHAIN %d\n", version_name(sec_protocol_metadata_get_negotiated_tls_protocol_version(m)).c_str(), n);
    } else if (cmd == "plain") {
        const int fd = tcp(5);
        const std::string req = "GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)::send(fd, req.data(), req.size(), 0);
        std::string got;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
            if (n <= 0) break;
            got.append(buf, static_cast<std::size_t>(n));
        }
        ::close(fd);
        std::printf("GOT %zu %s\n", got.size(), got.find("HTTP/") != std::string::npos ? "HTTP" : "NOHTTP");
    } else if (cmd == "silent" || cmd == "trunc") {
        const int fd = tcp(30);
        if (cmd == "trunc") {
            std::string hello = "\x16\x03\x01\x02\x00\x01\x00\x01\xfc\x03\x03";
            hello += std::string(20, '\x11');
            (void)::send(fd, hello.data(), hello.size(), 0);
        }
        const auto t0 = std::chrono::steady_clock::now();
        char c;
        const ssize_t n = ::recv(fd, &c, 1, 0);
        const bool closed = n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
        ::close(fd);
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("%s %.1f\n", closed ? "CLOSED" : "OPEN", s);
    } else if (cmd == "get") {
        Tls t({});
        const int times = a.size() > 4 ? std::atoi(a[4].c_str()) : 1;
        std::string buf;
        HttpReply r;
        for (int i = 0; i < times; ++i) {   // keep-alive reuse
            t.send(request("GET", arg(3)));
            r = read_reply(t, buf);
        }
        std::printf("STATUS %d %zu %s\n", r.status, r.body.size(), r.body.substr(0, 40).c_str());
    } else if (cmd == "post") {
        const auto n = static_cast<std::size_t>(std::atoll(arg(4).c_str()));
        std::string body(n, '\0');
        for (std::size_t i = 0; i < n; ++i) body[i] = static_cast<char>(i % 251);
        Tls t({}, 30);
        t.send(request("POST", arg(3), body, "application/octet-stream"));
        std::string buf;
        const auto r = read_reply(t, buf);
        std::printf("STATUS %d %s\n", r.status, r.body.c_str());
    } else if (cmd == "sse") {
        const long want = std::atol(arg(4).c_str());
        std::string got;
        {
            Tls t({});
            t.send(std::format("GET {} HTTP/1.1\r\nHost: x\r\n\r\n", arg(3)));
            long count = 0;
            while (count < want) {
                auto b = t.recv();
                if (b.empty()) break;
                got += b;
                count = 0;
                for (std::size_t p = 0; (p = got.find("data: ", p)) != std::string::npos; p += 6) ++count;
                if (got.size() > (64u << 20)) got.erase(0, got.size() - 4096);   // memory bound for the long stream
            }
            std::printf("EVENTS %ld %s\n", count, got.find("HTTP/1.1 200") != std::string::npos ? "True" : "False");
            std::fflush(stdout);
        }   // leaving the block drops the connection mid-stream
    } else if (cmd == "hold") {
        Tls t({});
        std::this_thread::sleep_for(std::chrono::duration<double>(std::atof(arg(3).c_str())));
        t.send("ping");
        std::string got;
        while (got.size() < 4) {
            auto b = t.recv();
            if (b.empty()) break;
            got += b;
        }
        std::printf("GOT %s\n", got.substr(0, 4).c_str());
    } else if (cmd == "many") {
        const int n = std::atoi(arg(3).c_str());
        std::atomic<int> ok{0};
        std::vector<std::thread> ts;
        for (int i = 0; i < n; ++i) {
            ts.emplace_back([&] {
                try {
                    Tls t({}, 30);
                    t.send(request("GET", "/healthz"));
                    std::string buf;
                    const auto r = read_reply(t, buf);
                    if (r.status == 200 && r.body == "ok") ++ok;
                } catch (const Failure& f) {
                    std::printf("ERR %s\n", f.what.c_str());
                }
            });
        }
        for (auto& t : ts) t.join();
        std::printf("OKCOUNT %d\n", ok.load());
    } else {
        std::printf("ERR ValueError unknown command %s\n", cmd.c_str());
    }
    return 0;
}

}   // namespace

int main(int argc, char** argv) {
    std::vector<std::string> a(argv, argv + argc);
    if (a.size() < 3) {
        std::fputs("usage: astrala-tls-test-client <command> <port> [args...]\n", stderr);
        return 2;
    }
    try {
        return run(a);
    } catch (const Failure& f) {
        std::printf("ERR %s\n", f.what.c_str());
    }
    return 0;
}
