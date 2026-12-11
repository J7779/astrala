// astrala-test-tls-server: loopback HTTPS test server for netclient (C++ port of the former tls_server.py). Answers
// every request with the SNI name and Host header it saw: "sni=<name>;host=<Host>".
//
//   astrala-test-tls-server PORT CERT KEY      (binds 127.0.0.1 only; runs until killed)
//
// TLS is the project's own library (astrala::tls::Listener, Network.framework, in-memory identity) on an internal
// loopback port. The project's listener does not report the client's SNI, so PORT is a plain TCP front that reads
// the ClientHello, takes the server_name extension from it, and then relays the connection byte for byte to the
// TLS listener.
#include "http/tsock.hpp"   // POSIX sockets / Winsock

#include <csignal>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>

#include "astrala/tls/tls.hpp"

namespace {

std::mutex g_mu;
std::string g_sni;   // the last SNI seen, as the Python server's seen["sni"]

void set_sni(std::string name) {
    std::lock_guard lock(g_mu);
    g_sni = std::move(name);
}
std::string sni() {
    std::lock_guard lock(g_mu);
    return g_sni;
}

int listen_on(std::uint16_t port, std::uint16_t* bound) {
    const int fd = tsock::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
#if ASTRALA_WINDOWS
    tsock::setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof one);
#else
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (tsock::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || tsock::listen(fd, 64) != 0) {
        tsock::close(fd);
        return -1;
    }
    tsock::socklen_type len = sizeof a;
    tsock::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
    if (bound) *bound = ntohs(a.sin_port);
    return fd;
}

int connect_to(std::uint16_t port) {
    const int fd = tsock::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || tsock::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        if (fd >= 0) tsock::close(fd);
        return -1;
    }
    return fd;
}

bool send_all(int fd, const char* p, std::size_t n) {
    while (n > 0) {
        const auto w = tsock::send(fd, p, n, 0);
        if (w <= 0) return false;
        p += w;
        n -= static_cast<std::size_t>(w);
    }
    return true;
}

std::size_t be(const std::string& s, std::size_t at, int bytes) {
    std::size_t v = 0;
    for (int i = 0; i < bytes; ++i) v = (v << 8) | static_cast<unsigned char>(s[at + static_cast<std::size_t>(i)]);
    return v;
}

// The handshake bytes of the ClientHello (records joined) once `raw` holds all of it; nullopt while more is
// needed; "" when it is not a TLS ClientHello.
std::optional<std::string> client_hello(const std::string& raw) {
    std::string hs;
    std::size_t at = 0;
    while (at + 5 <= raw.size()) {
        if (raw[at] != 0x16) return std::string();
        const std::size_t len = be(raw, at + 3, 2);
        if (at + 5 + len > raw.size()) return std::nullopt;
        hs += raw.substr(at + 5, len);
        at += 5 + len;
        if (hs.size() >= 4) {
            if (hs[0] != 0x01) return std::string();
            if (hs.size() >= 4 + be(hs, 1, 3)) return hs;
        }
    }
    return std::nullopt;
}

// The host_name of the server_name extension ("" when there is none).
std::string server_name(const std::string& hs) {
    try {
        std::size_t p = 4 + 2 + 32;                      // header, client_version, random
        p += 1 + be(hs, p, 1);                           // session_id
        p += 2 + be(hs, p, 2);                           // cipher_suites
        p += 1 + be(hs, p, 1);                           // compression_methods
        if (p + 2 > hs.size()) return {};
        const std::size_t end = std::min(hs.size(), p + 2 + be(hs, p, 2));
        p += 2;
        while (p + 4 <= end) {
            const std::size_t type = be(hs, p, 2), len = be(hs, p + 2, 2);
            p += 4;
            if (type == 0 && p + 5 <= end) {
                std::size_t q = p + 2;                   // server_name_list length
                while (q + 3 <= p + len) {
                    const std::size_t name_type = be(hs, q, 1), name_len = be(hs, q + 1, 2);
                    if (name_type == 0 && q + 3 + name_len <= hs.size()) return hs.substr(q + 3, name_len);
                    q += 3 + name_len;
                }
            }
            p += len;
        }
    } catch (...) {
    }
    return {};
}

void relay(int from, int to) {
    char buf[16384];
    for (;;) {
        const auto n = tsock::recv(from, buf, sizeof buf, 0);
        if (n <= 0 || !send_all(to, buf, static_cast<std::size_t>(n))) break;
    }
    tsock::shutdown(to, tsock::shut_wr);
}

void front(int client, std::uint16_t tls_port) {
    std::string raw;
    std::optional<std::string> hs;
    char buf[16384];
    while (!(hs = client_hello(raw)) && raw.size() < (64u << 10)) {
        const auto n = tsock::recv(client, buf, sizeof buf, 0);
        if (n <= 0) {
            tsock::close(client);
            return;
        }
        raw.append(buf, static_cast<std::size_t>(n));
    }
    set_sni(hs ? server_name(*hs) : std::string());
    const int up = connect_to(tls_port);
    if (up < 0 || !send_all(up, raw.data(), raw.size())) {
        if (up >= 0) tsock::close(up);
        tsock::close(client);
        return;
    }
    std::thread back([up, client] { relay(up, client); });
    relay(client, up);
    back.join();
    tsock::close(up);
    tsock::close(client);
}

// One HTTP/1.0-style exchange per connection (BaseHTTPRequestHandler's default): read the head, answer, close.
void serve(std::unique_ptr<astrala::ByteStream> s) {
    s->set_timeouts(std::chrono::seconds(10), std::chrono::seconds(10));
    std::string head;
    std::byte buf[4096];
    while (head.find("\r\n\r\n") == std::string::npos && head.size() < (64u << 10)) {
        auto n = s->read(buf);
        if (!n || *n == 0) break;
        head.append(reinterpret_cast<const char*>(buf), *n);
    }
    std::string host = "None";
    for (std::size_t p = head.find("\r\n"); p != std::string::npos && p + 2 < head.size();) {
        const std::size_t next = head.find("\r\n", p + 2);
        const std::string line = head.substr(p + 2, next == std::string::npos ? std::string::npos : next - p - 2);
        p = next;
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string name = line.substr(0, colon);
        for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (name != "host") continue;
        host = line.substr(colon + 1);
        while (!host.empty() && host.front() == ' ') host.erase(0, 1);
        while (!host.empty() && (host.back() == ' ' || host.back() == '\t')) host.pop_back();
        break;
    }
    const std::string body = "sni=" + sni() + ";host=" + host;
    const std::string out = "HTTP/1.0 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    (void)s->write(std::as_bytes(std::span(out.data(), out.size())));
    s->close();
}

}   // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::fprintf(stderr, "usage: %s PORT CERT KEY\n", argv[0]);
        return 2;
    }
#if !ASTRALA_WINDOWS
    ::signal(SIGPIPE, SIG_IGN);
#endif
    auto id = astrala::tls::Identity::from_files(argv[2], argv[3]);
    if (!id) {
        std::fprintf(stderr, "identity: %s\n", id.error().message.c_str());
        return 1;
    }
    astrala::tls::ListenerOptions lo;
    lo.host = "127.0.0.1";
    lo.port = 0;
    auto listener = astrala::tls::Listener::start(*id, lo, [](std::unique_ptr<astrala::ByteStream> s, astrala::tls::Peer) {
        std::thread([st = std::move(s)]() mutable { serve(std::move(st)); }).detach();
    });
    if (!listener) {
        std::fprintf(stderr, "listener: %s\n", listener.error().message.c_str());
        return 1;
    }
    const std::uint16_t tls_port = (*listener)->port();
    const int fd = listen_on(static_cast<std::uint16_t>(std::atoi(argv[1])), nullptr);
    if (fd < 0) {
        std::fprintf(stderr, "cannot listen on %s\n", argv[1]);
        return 1;
    }
    for (;;) {
        const int c = tsock::accept(fd, nullptr, nullptr);
        if (c < 0) continue;
        int one = 1;
#if ASTRALA_MACOS
        ::setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        tsock::setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        std::thread([c, tls_port] { front(c, tls_port); }).detach();
    }
}
