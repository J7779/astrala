// astrala-tls-test-client for OpenSSL builds (Linux): the same commands and one-line outputs as client_main.cpp
// (the Network.framework client of the macOS build):
//   hs <port> <min> <max> [ciphers]   OK <version> <cipher> <alpn>      (versions "1.0".."1.3"; OpenSSL cipher names)
//   verify <port> <ca.pem>            OK <version> CHAIN <n>            (trusts only <ca.pem>, name "localhost")
//   plain <port>                      GOT <n> HTTP|NOHTTP               (plain HTTP to the TLS port)
//   silent|trunc <port>               CLOSED|OPEN <seconds>             (no bytes / a truncated ClientHello)
//   get <port> <path> [n]             STATUS <code> <len> <first 40>    (n requests on one connection)
//   post <port> <path> <bytes>        STATUS <code> <body>
//   sse <port> <path> <events>        EVENTS <n> True|False             (then drops the connection mid-stream)
//   hold <port> <seconds>             GOT <4 bytes>
//   many <port> <n>                   OKCOUNT <k>                       (n parallel GET /healthz)
// Errors print "ERR <kind> <detail>"; a TLS alert from the server is named as OpenSSL does (e.g. PROTOCOL_VERSION).
// The cipher argument is an OpenSSL cipher string (it was written for Python's ssl, which uses OpenSSL's syntax).
#include "http/tsock.hpp"   // POSIX sockets / Winsock (before the OpenSSL headers: winsock2.h first)
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

std::uint16_t g_port = 0;

struct Failure {
    std::string what;
};

int version_of(const std::string& v) {
    if (v == "1.0") return TLS1_VERSION;
    if (v == "1.1") return TLS1_1_VERSION;
    if (v == "1.2") return TLS1_2_VERSION;
    return TLS1_3_VERSION;
}

std::string alert_name(int desc) {
    switch (desc) {
    case 10: return "UNEXPECTED_MESSAGE";
    case 40: return "HANDSHAKE_FAILURE";
    case 42: return "BAD_CERTIFICATE";
    case 47: return "ILLEGAL_PARAMETER";
    case 48: return "UNKNOWN_CA";
    case 70: return "PROTOCOL_VERSION";
    case 71: return "INSUFFICIENT_SECURITY";
    case 80: return "INTERNAL_ERROR";
    case 120: return "NO_APPLICATION_PROTOCOL";
    default: return std::format("ALERT_{}", desc);
    }
}

// The alert the peer sent during the handshake (0: none); recorded by the info callback.
int g_alert_index = -1;

void info_cb(const SSL* ssl, int where, int ret) {
    if ((where & SSL_CB_READ_ALERT) != 0 && g_alert_index >= 0) {
        auto* slot = static_cast<int*>(SSL_get_ex_data(ssl, g_alert_index));
        if (slot != nullptr && *slot == 0) *slot = ret & 0xff;
    }
}

void set_timeout(int fd, int timeout_s, bool send_too = true) {
#if ASTRALA_WINDOWS
    const DWORD tv = static_cast<DWORD>(timeout_s) * 1000;   // Winsock: milliseconds
#else
    timeval tv{timeout_s, 0};
#endif
    tsock::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (send_too) tsock::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

int tcp(int timeout_s) {
    const int fd = tsock::socket(AF_INET, SOCK_STREAM, 0);
    set_timeout(fd, timeout_s, false);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(g_port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (tsock::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        const int e = errno;
        tsock::close(fd);
        throw Failure{std::format("ConnectionRefusedError errno {}", e)};
    }
    return fd;
}


// ---------------------------------------------------------------------------------------------- TLS connection
struct TlsOptions {
    std::string min = "1.2", max = "1.3", ciphers, cafile, host = "127.0.0.1";
};

class Tls {
public:
    explicit Tls(const TlsOptions& o, int timeout_s = 20) {
        ctx_ = SSL_CTX_new(TLS_client_method());
        if (ctx_ == nullptr) throw Failure{"SSLError context"};
        SSL_CTX_set_min_proto_version(ctx_, version_of(o.min));
        SSL_CTX_set_max_proto_version(ctx_, version_of(o.max));
        if (!o.ciphers.empty() && SSL_CTX_set_cipher_list(ctx_, o.ciphers.c_str()) != 1)
            throw Failure{"SSLError NO_CIPHER_MATCH"};
        static constexpr unsigned char kAlpn[] = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
        SSL_CTX_set_alpn_protos(ctx_, kAlpn, sizeof kAlpn);
        SSL_CTX_set_info_callback(ctx_, info_cb);
        if (!o.cafile.empty()) {
            if (SSL_CTX_load_verify_file(ctx_, o.cafile.c_str()) != 1) throw Failure{"SSLError cannot load the CA file"};
            SSL_CTX_set_verify(ctx_, SSL_VERIFY_PEER, nullptr);
        } else {
            SSL_CTX_set_verify(ctx_, SSL_VERIFY_NONE, nullptr);   // CERT_NONE
        }
        fd_ = tcp(timeout_s);
        set_timeout(fd_, timeout_s);
        ssl_ = SSL_new(ctx_);
        SSL_set_ex_data(ssl_, g_alert_index, &alert_);
        SSL_set_fd(ssl_, fd_);
        if (o.host != "127.0.0.1") {
            SSL_set_tlsext_host_name(ssl_, o.host.c_str());
#if OPENSSL_VERSION_MAJOR >= 4   // still the documented host check; deprecated in favour of a newer name only
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
            if (!o.cafile.empty()) SSL_set1_host(ssl_, o.host.c_str());
#if OPENSSL_VERSION_MAJOR >= 4
#pragma clang diagnostic pop
#endif
        }
        const int r = SSL_connect(ssl_);
        if (r != 1) {
            const int e = SSL_get_error(ssl_, r);
            const int err = errno;
            if (alert_ != 0) throw Failure{std::format("SSLError {} ({})", alert_name(alert_), alert_)};
            if (!o.cafile.empty() && SSL_get_verify_result(ssl_) != X509_V_OK)
                throw Failure{"SSLCertVerificationError CERTIFICATE_VERIFY_FAILED"};
            if (e == SSL_ERROR_SYSCALL && (err == EAGAIN || err == EWOULDBLOCK)) throw Failure{"TimeoutError handshake"};
            const unsigned long q = ERR_get_error();
            if (q != 0) {
                const char* reason = ERR_reason_error_string(q);
                throw Failure{std::format("SSLError {}", reason != nullptr ? reason : "TLS_ERROR")};
            }
            throw Failure{std::format("OSError errno {}", err)};
        }
        verified_ = !o.cafile.empty() && SSL_get_verify_result(ssl_) == X509_V_OK;
    }
    ~Tls() {
        if (ssl_ != nullptr) {
            (void)SSL_shutdown(ssl_);
            SSL_free(ssl_);
        }
        if (fd_ >= 0) tsock::close(fd_);
        if (ctx_ != nullptr) SSL_CTX_free(ctx_);
    }
    Tls(const Tls&) = delete;
    Tls& operator=(const Tls&) = delete;

    [[nodiscard]] SSL* ssl() const { return ssl_; }
    [[nodiscard]] bool verified() const { return verified_; }

    void send(const std::string& data) {
        std::size_t done = 0;
        while (done < data.size()) {
            std::size_t n = 0;
            if (SSL_write_ex(ssl_, data.data() + done, data.size() - done, &n) != 1) throw Failure{"ConnectionError send"};
            done += n;
        }
    }
    // Up to 64 KiB; empty at the end of the stream.
    std::string recv(int timeout_s = 30) {
        set_timeout(fd_, timeout_s);
        std::string got(65536, '\0');
        std::size_t n = 0;
        const int r = SSL_read_ex(ssl_, got.data(), got.size(), &n);
        if (r != 1) {
            const int e = SSL_get_error(ssl_, r);
            if (e == SSL_ERROR_SYSCALL && (errno == EAGAIN || errno == EWOULDBLOCK)) throw Failure{"TimeoutError recv"};
            ERR_clear_error();
            return {};
        }
        got.resize(n);
        return got;
    }

private:
    SSL_CTX* ctx_ = nullptr;
    SSL* ssl_ = nullptr;
    int fd_ = -1;
    int alert_ = 0;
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

int run(const std::vector<std::string>& a) {
    const std::string& cmd = a[1];
    g_port = static_cast<std::uint16_t>(std::atoi(a[2].c_str()));
    auto arg = [&](std::size_t i) { return i < a.size() ? a[i] : std::string(); };
    if (cmd == "hs") {
        Tls t({.min = arg(3), .max = arg(4), .ciphers = arg(5)});
        const unsigned char* alpn = nullptr;
        unsigned int alpn_len = 0;
        SSL_get0_alpn_selected(t.ssl(), &alpn, &alpn_len);
        const std::string alpn_text = alpn_len > 0 ? std::string(reinterpret_cast<const char*>(alpn), alpn_len) : "None";
        std::printf("OK %s %s %s\n", SSL_get_version(t.ssl()), SSL_CIPHER_get_name(SSL_get_current_cipher(t.ssl())),
                    alpn_text.c_str());
    } else if (cmd == "verify") {
        Tls t({.cafile = arg(3), .host = "localhost"});
        if (!t.verified()) throw Failure{"SSLCertVerificationError"};
        STACK_OF(X509)* chain = SSL_get_peer_cert_chain(t.ssl());   // as sent by the server (client side: leaf included)
        const int n = chain != nullptr ? sk_X509_num(chain) : 0;
        std::printf("OK %s CHAIN %d\n", SSL_get_version(t.ssl()), n);
    } else if (cmd == "plain") {
        const int fd = tcp(5);
        const std::string req = "GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n";
        (void)tsock::send(fd, req.data(), req.size(), tsock::kNoSignal);
        std::string got;
        char buf[4096];
        for (;;) {
            const auto n = tsock::recv(fd, buf, sizeof buf, 0);
            if (n <= 0) break;
            got.append(buf, static_cast<std::size_t>(n));
        }
        tsock::close(fd);
        std::printf("GOT %zu %s\n", got.size(), got.find("HTTP/") != std::string::npos ? "HTTP" : "NOHTTP");
    } else if (cmd == "silent" || cmd == "trunc") {
        const int fd = tcp(30);
        if (cmd == "trunc") {
            std::string hello = "\x16\x03\x01\x02\x00\x01\x00\x01\xfc\x03\x03";
            hello += std::string(20, '\x11');
            (void)tsock::send(fd, hello.data(), hello.size(), tsock::kNoSignal);
        }
        const auto t0 = std::chrono::steady_clock::now();
        char c;
        const auto n = tsock::recv(fd, &c, 1, 0);
        const bool closed = n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
        tsock::close(fd);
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
#if !ASTRALA_WINDOWS
    std::signal(SIGPIPE, SIG_IGN);
#endif   // a server that closes first is an error value here, not a signal
    std::vector<std::string> a(argv, argv + argc);
    if (a.size() < 3) {
        std::fputs("usage: astrala-tls-test-client <command> <port> [args...]\n", stderr);
        return 2;
    }
    g_alert_index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    try {
        return run(a);
    } catch (const Failure& f) {
        std::printf("ERR %s\n", f.what.c_str());
    }
    return 0;
}
