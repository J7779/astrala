// Port of tests/unit/test_tlsredirect.py plus limits (connection cap, slow client, stop).
#include "http/tsock.hpp"   // POSIX sockets / Winsock

#include <array>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "astrala/tls/redirect.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::tls;

namespace {

constexpr std::uint16_t kRedirectPort = testing::kPortBase + 0;   // 18350

int connect_to(std::uint16_t port) {
    const int fd = tsock::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
#if ASTRALA_MACOS
    a.sin_len = sizeof a;
#endif
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (tsock::connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {
        tsock::close(fd);
        return -1;
    }
#if ASTRALA_WINDOWS
    const DWORD tv = 8000;   // Winsock: milliseconds
#else
    timeval tv{8, 0};
#endif
    tsock::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#if ASTRALA_MACOS
    const int one = 1;
    tsock::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    return fd;
}

std::string read_all(int fd) {
    std::string out;
    std::array<char, 4096> b{};
    while (true) {
        const auto n = tsock::recv(fd, b.data(), b.size(), 0);
        if (n <= 0) break;
        out.append(b.data(), static_cast<std::size_t>(n));
    }
    return out;
}

std::string ask(std::uint16_t port, std::string_view raw) {
    const int fd = connect_to(port);
    if (fd < 0) return "CONNECT FAILED";
    (void)tsock::send(fd, raw.data(), raw.size(), testing::kSendFlags);
    auto out = read_all(fd);
    tsock::close(fd);
    return out;
}

std::unique_ptr<RedirectListener> make(std::string public_url, std::uint16_t https_port = 8443) {
    auto r = RedirectListener::start({.host = "127.0.0.1", .port = kRedirectPort, .public_url = std::move(public_url), .https_port = https_port});
    REQUIRE(r.has_value());
    return std::move(*r);
}

bool contains(std::string_view h, std::string_view n) { return h.find(n) != std::string_view::npos; }

}   // namespace

TEST(redirect_to_public_url_keeps_path) {
    auto r = make("https://astrala.example.com");
    CHECK_EQ(r->port(), kRedirectPort);
    auto out = ask(r->port(), "GET /login?next=%2F HTTP/1.1\r\nHost: evil.example\r\nCookie: s=1\r\n\r\n");
    CHECK(out.starts_with("HTTP/1.1 308 "));
    CHECK(contains(out, "\r\nLocation: https://astrala.example.com/login?next=%2F\r\n"));
    CHECK(!contains(out, "Set-Cookie") && !contains(out, "evil.example"));
    auto post = ask(r->port(), "POST /auth/login HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\n\r\n");
    CHECK(post.starts_with("HTTP/1.1 308 ") && contains(post, "Location: https://astrala.example.com/auth/login"));
    // exact header set, empty body
    CHECK_EQ(out, std::string("HTTP/1.1 308 Permanent Redirect\r\nContent-Length: 0\r\nConnection: close\r\nCache-Control: no-store\r\n"
                              "X-Content-Type-Options: nosniff\r\nLocation: https://astrala.example.com/login?next=%2F\r\n\r\n"));
}

TEST(redirect_post_with_unread_body_still_gets_308) {
    auto r = make("https://astrala.example.com");
    std::string req = "POST /auth/login HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\nContent-Length: 40000\r\n\r\n";
    req += std::string(40000, 'a');
    auto out = ask(r->port(), req);
    CHECK(out.starts_with("HTTP/1.1 308 "));
}

TEST(redirect_host_header_only_when_plain) {
    auto r = make("", 8443);
    CHECK(contains(ask(r->port(), "GET /x HTTP/1.1\r\nHost: astrala.lan:8080\r\n\r\n"), "Location: https://astrala.lan:8443/x"));
    CHECK(contains(ask(r->port(), "GET / HTTP/1.1\r\nHost: [::1]:8080\r\n\r\n"), "Location: https://[::1]:8443/"));
    for (std::string bad : {"evil.com/@astrala.lan", "a b", "x\\y", "", "ex ample.com", "evil.com#", "user@evil.com"}) {
        auto out = ask(r->port(), "GET / HTTP/1.1\r\nHost: " + bad + "\r\n\r\n");
        CHECK(out.starts_with("HTTP/1.1 400 "));
        CHECK(!contains(out, "Location"));
    }
    // no Host header at all
    CHECK(ask(r->port(), "GET / HTTP/1.1\r\n\r\n").starts_with("HTTP/1.1 400 "));
}

TEST(redirect_odd_targets_go_to_root) {
    for (const std::string& t : std::vector<std::string>{"//evil.example/x", "/\\evil.example", "http://evil.example/", "/a\tb", "*", "/" + std::string(5000, 'a'), "",
                          "/a\n", "/a\r", "/\x7f", "/\xc3\xa9"})
        CHECK_EQ(location_for(t, "https://h"), std::string("https://h/"));
    CHECK_EQ(location_for("/ok/path?x=1&y=%20", "https://h"), std::string("https://h/ok/path?x=1&y=%20"));
    CHECK_EQ(location_for("/" + std::string(2047, 'a'), "https://h").size(), std::string("https://h/").size() + 2047);
}

TEST(redirect_header_injection_impossible) {
    auto r = make("https://astrala.example.com");
    auto out = ask(r->port(), "GET /a%0d%0aSet-Cookie:x=1 HTTP/1.1\r\nHost: h\r\n\r\n");
    CHECK(!contains(out, "\r\nSet-Cookie"));
    CHECK(contains(out, "Location: https://astrala.example.com/a%0d%0aSet-Cookie:x=1\r\n"));
    // Python's `$` would accept a trailing LF here; the port refuses it.
    auto lf = redirect_response("GET /a\n HTTP/1.1\r\nHost: h\r\n\r\n", "", 8443);
    CHECK(contains(lf, "Location: https://h:8443/\r\n"));
    auto lf_host = redirect_response("GET / HTTP/1.1\r\nHost: a\n:80\r\n\r\n", "", 8443);
    CHECK(lf_host.starts_with("HTTP/1.1 400 "));
}

TEST(redirect_garbage_and_slow_clients_get_400) {
    auto r = make("https://astrala.example.com");
    CHECK(ask(r->port(), std::string("\x16\x03\x01\x02\x00\x01\x00\x01\xfc\x03\x03\r\n\r\n", 15)).starts_with("HTTP/1.1 400 "));
    CHECK(ask(r->port(), "GET / HTTP/1.1\r\nHost: h\r\nX: " + std::string(20000, 'a') + "\r\n\r\n").starts_with("HTTP/1.1 400 "));
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(ask(r->port(), "GET / HTTP/1.1\r\nHost: h\r\n").starts_with("HTTP/1.1 400 "));   // never finishes its headers
    const auto took = std::chrono::steady_clock::now() - t0;
    CHECK(took >= std::chrono::milliseconds(4500) && took < std::chrono::milliseconds(7000));
    // malformed request lines
    for (std::string bad : {"GET /\r\n\r\n", "GET  / HTTP/1.1\r\n\r\n", "GET / HTTP/2\r\nHost: h\r\n\r\n", "GET / HTTP/1.1 x\r\nHost: h\r\n\r\n"})
        CHECK(redirect_response(bad, "https://a.example", 443).starts_with("HTTP/1.1 400 "));
}

TEST(redirect_head_size_boundary) {
    auto r = make("https://astrala.example.com");
    // separator starting at offset 8192 is accepted (asyncio readuntil limit), one byte more is refused
    std::string head = "GET / HTTP/1.1\r\nHost: h\r\nX: ";
    std::string at_limit = head + std::string(kRedirectMaxHeadBytes - head.size(), 'a') + "\r\n\r\n";
    CHECK(ask(r->port(), at_limit).starts_with("HTTP/1.1 308 "));
    std::string over = head + std::string(kRedirectMaxHeadBytes - head.size() + 1, 'a') + "\r\n\r\n";
    CHECK(ask(r->port(), over).starts_with("HTTP/1.1 400 "));
}

TEST(redirect_https_port_443_left_out) {
    CHECK_EQ(https_base("", "astrala.lan", 443).value_or("NONE"), std::string("https://astrala.lan"));
    CHECK_EQ(https_base("http://plain.example", "astrala.lan", 8443).value_or("NONE"), std::string("https://astrala.lan:8443"));
    CHECK_EQ(https_base("HTTPS://Pub.Example:8443/base?q", "x", 443).value_or("NONE"), std::string("https://Pub.Example:8443"));
    CHECK_EQ(https_base("https://[::1]:9443", "x", 443).value_or("NONE"), std::string("https://[::1]:9443"));
    CHECK_EQ(https_base("https://[::1", "x", 443).value_or("NONE"), std::string("https://x"));   // invalid public_url ignored
    CHECK_EQ(https_base("https://", "x", 443).value_or("NONE"), std::string("https://x"));
    CHECK_EQ(https_base("  https://a.example\t", "x", 443).value_or("NONE"), std::string("https://a.example"));
    CHECK(!https_base("", "a." + std::string(260, 'b'), 443).has_value());
    CHECK(!https_base("", std::string(64, 'a') + ".example", 443).has_value());
    CHECK(https_base("", std::string(63, 'a') + ".example", 443).has_value());
    CHECK(!https_base("", "-a.example", 443).has_value());
    CHECK(!https_base("", "[::1", 443).has_value());
    CHECK(!https_base("", "[zz]", 443).has_value());
    // https_base uses its argument as given (tlsredirect.https_base); the request handler strips the Host value
    CHECK(!https_base("", " \xa0host.lan:1\x85", 8443).has_value());
    CHECK(redirect_response("GET / HTTP/1.1\r\nHost: \xa0host.lan:1\x85\r\n\r\n", "", 8443).find("Location: https://host.lan:8443/") !=
          std::string::npos);   // Python str.strip() in the handler
}

TEST(redirect_connection_cap_503) {
    auto r = make("https://astrala.example.com");
    std::vector<int> idle;
    for (std::size_t i = 0; i < kRedirectMaxConnections; ++i) {
        const int fd = connect_to(r->port());
        REQUIRE(fd >= 0);
        idle.push_back(fd);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));   // all 200 accepted and waiting for a head
    auto out = ask(r->port(), "GET / HTTP/1.1\r\nHost: h\r\n\r\n");
    CHECK(out.starts_with("HTTP/1.1 503 "));
    for (int fd : idle) tsock::close(fd);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    CHECK(ask(r->port(), "GET / HTTP/1.1\r\nHost: h\r\n\r\n").starts_with("HTTP/1.1 308 "));
}

TEST(redirect_stop_is_prompt_and_frees_port) {
    auto r = make("https://astrala.example.com");
    const int fd = connect_to(r->port());   // a slow client in the middle of its head
    REQUIRE(fd >= 0);
    (void)tsock::send(fd, "GET / HT", 8, testing::kSendFlags);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto t0 = std::chrono::steady_clock::now();
    r->stop();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(1000));
    tsock::close(fd);
    r.reset();
    auto again = RedirectListener::start({.host = "127.0.0.1", .port = kRedirectPort, .public_url = "", .https_port = 443});
    CHECK(again.has_value());
    CHECK(!RedirectListener::start({.host = "localhost", .port = 0}).has_value());   // names are refused
}
