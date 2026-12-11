// The TLS listener against real clients: Python's ssl (pinned versions and cipher lists, as
// tests/integration/test_tls.py does), /usr/bin/curl, raw sockets (plain HTTP, silence, truncated ClientHello).
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "fixture.hpp"

using namespace astrala;
using namespace astrala::tls;
using namespace astrala::tls::testing;

namespace {
constexpr std::uint16_t kHttpPort = kPortBase + 40;   // 18390: the http::Server's own (unused) plain listener
std::uint16_t tls_port(int i) { return static_cast<std::uint16_t>(kPortBase + 1 + i); }   // 18351..

void check_versions(std::uint16_t port, bool ecdsa) {
    auto v13 = client({"hs", std::to_string(port), "1.3", "1.3"});
    CHECK(v13.output.starts_with("OK TLSv1.3 "));
    CHECK(contains(v13.output, " http/1.1"));   // ALPN: h2 offered, http/1.1 chosen
    auto v12 = client({"hs", std::to_string(port), "1.2", "1.2"});
    CHECK(v12.output.starts_with("OK TLSv1.2 ECDHE-"));
    CHECK(contains(v12.output, "GCM") || contains(v12.output, "CHACHA20"));
    CHECK(contains(v12.output, ecdsa ? "ECDHE-ECDSA-" : "ECDHE-RSA-"));
    auto chacha = client({"hs", std::to_string(port), "1.2", "1.2", "ECDHE+CHACHA20"});
    CHECK(chacha.output.starts_with("OK TLSv1.2 ") && contains(chacha.output, "CHACHA20"));
    auto aes128 = client({"hs", std::to_string(port), "1.2", "1.2", "ECDHE+AES128+AESGCM"});
    CHECK(aes128.output.starts_with("OK TLSv1.2 ") && contains(aes128.output, "AES128-GCM"));
    for (const char* old : {"1.0", "1.1"}) {
        auto r = client({"hs", std::to_string(port), old, old, "ALL:@SECLEVEL=0"});
        CHECK(r.output.starts_with("ERR ") && contains(r.output, "PROTOCOL_VERSION"));   // refused by the server's alert
    }
    // TLS 1.2 without forward secrecy or with CBC is not offered
    auto weak = client({"hs", std::to_string(port), "1.2", "1.2", "AES128-SHA:AES256-SHA:AES128-GCM-SHA256:ECDHE-RSA-AES128-SHA:ECDHE-ECDSA-AES128-SHA:ECDHE-RSA-AES128-SHA256:@SECLEVEL=0"});
    CHECK(weak.output.starts_with("ERR "));
    if (!weak.output.starts_with("ERR ")) std::fputs(weak.output.c_str(), stderr);
}
}   // namespace

TEST(listener_versions_and_ciphers_rsa) {
    TlsHttp t(identity("rsa.crt", "rsa.key"), tls_port(0), kHttpPort);
    check_versions(t.listener->port(), false);
    auto get = client({"get", std::to_string(t.listener->port()), "/healthz"});
    CHECK(get.output.starts_with("STATUS 200 2 ok"));
}

TEST(listener_versions_and_ciphers_ec_chain) {
    TlsHttp t(identity("ec_chain.crt", "ec_sec1.key"), tls_port(1), kHttpPort);
    check_versions(t.listener->port(), true);
    // the intermediate is sent: a client trusting only the root verifies the chain and the name
    auto v = client({"verify", std::to_string(t.listener->port()), (scratch() / "ca.crt").string()});
    CHECK(v.output.starts_with("OK TLSv1.3 CHAIN 2"));   // leaf + intermediate, each once
    if (!v.output.starts_with("OK")) std::fputs(v.output.c_str(), stderr);
}

TEST(listener_curl_tls12_verifies_chain) {
    // /usr/bin/curl uses Secure Transport here: TLS 1.2 at most.
    TlsHttp t(identity("ec_chain.crt", "ec.key"), tls_port(2), kHttpPort);
    if (!have_curl("listener_curl_tls12_verifies_chain")) return;
    const auto port = std::to_string(t.listener->port());
    auto r = run({"/usr/bin/curl", "-sS", "--max-time", "20", "--cacert", (scratch() / "ca.crt").string(), "--resolve",
                  "localhost:" + port + ":127.0.0.1", "https://localhost:" + port + "/healthz", "-w", " %{http_code}"});
    CHECK_EQ(r.output, std::string("ok 200"));
    auto big = run({"/usr/bin/curl", "-sS", "-k", "--max-time", "20", "https://127.0.0.1:" + port + "/big", "-o", "/dev/null",
                    "-w", "%{http_code} %{size_download}"});
    CHECK_EQ(big.output, std::string("200 1048576"));
    auto tls10 = run({"/usr/bin/curl", "-sS", "-k", "--max-time", "10", "--tlsv1.0", "--tls-max", "1.1",
                      "https://127.0.0.1:" + port + "/healthz"});
    CHECK(tls10.exit_code != 0);
}

TEST(listener_plain_http_gets_nothing) {
    TlsHttp t(identity("rsa.crt", "rsa.key"), tls_port(3), kHttpPort);
    auto r = client({"plain", std::to_string(t.listener->port())});
    CHECK(r.output.starts_with("GOT "));
    CHECK(contains(r.output, "NOHTTP"));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_EQ(t.listener->open_connections(), std::size_t{0});
}

TEST(listener_silent_and_truncated_clients_time_out) {
    TlsHttp t(identity("rsa.crt", "rsa.key"), tls_port(4), kHttpPort, {.handshake_timeout = std::chrono::milliseconds(1000)});
    const auto port = std::to_string(t.listener->port());
    std::jthread silent([&] {
        auto r = client({"silent", port});
        CHECK(r.output.starts_with("CLOSED 1.") || r.output.starts_with("CLOSED 0.9"));
        if (!r.output.starts_with("CLOSED")) std::fputs(r.output.c_str(), stderr);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_EQ(t.listener->open_connections(), std::size_t{1});
    auto trunc = client({"trunc", port});
    CHECK(trunc.output.starts_with("CLOSED"));
    silent.join();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK_EQ(t.listener->open_connections(), std::size_t{0});
    // the listener still serves afterwards
    CHECK(client({"get", port, "/healthz"}).output.starts_with("STATUS 200"));
}

TEST(listener_many_concurrent_connections) {
    TlsHttp t(identity("ec_chain.crt", "ec.key"), tls_port(5), kHttpPort);
    auto r = client({"many", std::to_string(t.listener->port()), "120"}, std::chrono::seconds(120));
    CHECK(contains(r.output, "OKCOUNT 120"));
    if (!contains(r.output, "OKCOUNT 120")) std::fputs(r.output.c_str(), stderr);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK_EQ(t.listener->open_connections(), std::size_t{0});
}

TEST(listener_connection_cap) {
    TlsHttp t(identity("rsa.crt", "rsa.key"), tls_port(6), kHttpPort,
              {.max_connections = 2, .handshake_timeout = std::chrono::milliseconds(3000)});
    const auto port = std::to_string(t.listener->port());
    std::jthread a([&] { (void)client({"silent", port}); });
    std::jthread b([&] { (void)client({"silent", port}); });
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK_EQ(t.listener->open_connections(), std::size_t{2});
    auto third = client({"silent", port});
    CHECK(third.output.starts_with("CLOSED 0."));   // cancelled at once, not after the handshake timeout
    a.join();
    b.join();
}

TEST(listener_stream_semantics) {
    // A raw AcceptHandler: read timeout, read after data, write, close from another thread.
    auto id = identity("rsa.crt", "rsa.key");
    std::mutex m;
    std::condition_variable cv;
    std::unique_ptr<ByteStream> got;
    Peer got_peer;
    auto l = Listener::start(id, {.host = "127.0.0.1", .port = tls_port(7)}, [&](std::unique_ptr<ByteStream> s, Peer p) {
        std::lock_guard lock(m);
        got = std::move(s);
        got_peer = std::move(p);
        cv.notify_all();
    });
    REQUIRE(l.has_value());
    std::string out;
    std::jthread c([&] { out = client({"hold", std::to_string((*l)->port()), "1.0"}).output; });
    {
        std::unique_lock lock(m);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(20), [&] { return got != nullptr; }));
    }
    CHECK_EQ(got_peer.address, std::string("127.0.0.1"));
    CHECK(got_peer.port != 0);
    std::array<std::byte, 16> buf{};
    got->set_timeouts(std::chrono::milliseconds(200), std::chrono::milliseconds(2000));
    auto t0 = std::chrono::steady_clock::now();
    auto r = got->read(buf);
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("timeout"));
    CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(180));
    got->set_timeouts(std::chrono::milliseconds(0), std::chrono::milliseconds(0));
    std::size_t n = 0;
    std::string text;
    while (text.size() < 4) {
        auto rr = got->read(buf);
        REQUIRE(rr.has_value() && *rr > 0);
        n = *rr;
        for (std::size_t i = 0; i < n; ++i) text += static_cast<char>(buf[i]);
    }
    CHECK_EQ(text, std::string("ping"));
    const std::string pong = "pong";
    CHECK(got->write(std::as_bytes(std::span(pong.data(), pong.size()))).has_value());
    c.join();
    CHECK(contains(out, "GOT pong"));
    // peer closed: read returns 0 (orderly) or io
    auto end = got->read(buf);
    CHECK((end.has_value() && *end == 0) || (!end.has_value() && end.error().code == "io"));
    got->close();
    got->close();   // idempotent
    CHECK(!got->write(std::as_bytes(std::span(pong.data(), pong.size()))).has_value());
    got.reset();
    (*l)->stop();
    CHECK_EQ((*l)->open_connections(), std::size_t{0});
}

TEST(listener_stop_wakes_blocked_reader) {
    auto id = identity("rsa.crt", "rsa.key");
    std::mutex m;
    std::condition_variable cv;
    std::unique_ptr<ByteStream> got;
    auto l = Listener::start(id, {.host = "127.0.0.1", .port = tls_port(8)}, [&](std::unique_ptr<ByteStream> s, Peer) {
        std::lock_guard lock(m);
        got = std::move(s);
        cv.notify_all();
    });
    REQUIRE(l.has_value());
    std::jthread c([&] { (void)client({"hold", std::to_string((*l)->port()), "5"}); });
    {
        std::unique_lock lock(m);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(20), [&] { return got != nullptr; }));
    }
    Result<std::size_t> r = std::size_t{99};
    std::jthread reader([&] {
        std::array<std::byte, 8> buf{};
        r = got->read(buf);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto t0 = std::chrono::steady_clock::now();
    (*l)->stop();
    reader.join();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2000));
    CHECK(!r.has_value());
    CHECK_EQ((*l)->open_connections(), std::size_t{0});
    got.reset();
}

TEST(listener_start_errors_and_restart) {
    auto id = identity("rsa.crt", "rsa.key");
    auto noop = [](std::unique_ptr<ByteStream>, Peer) {};
    CHECK(!Listener::start(id, {.host = "localhost", .port = tls_port(9)}, noop).has_value());
    CHECK(!Listener::start(nullptr, {.host = "127.0.0.1", .port = tls_port(9)}, noop).has_value());
    CHECK(!Listener::start(id, {.host = "127.0.0.1", .port = tls_port(9)}, nullptr).has_value());
    auto a = Listener::start(id, {.host = "127.0.0.1", .port = tls_port(9)}, noop);
    REQUIRE(a.has_value());
    CHECK_EQ((*a)->port(), tls_port(9));
    auto b = Listener::start(id, {.host = "127.0.0.1", .port = tls_port(9)}, noop);
    CHECK(!b.has_value());
    if (!b) CHECK_EQ(b.error().code, std::string("io"));
    a->reset();
    auto again = Listener::start(id, {.host = "127.0.0.1", .port = tls_port(9)}, noop);
    CHECK(again.has_value());
    auto v6 = Listener::start(id, {.host = "::1", .port = tls_port(10)}, noop);
    CHECK(v6.has_value());
    CHECK(tls::available());
}
