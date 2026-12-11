// Full HTTP exchanges through http::Server::serve_stream over the TLS ByteStream.
#include <chrono>
#include <fstream>
#include <thread>

#include "fixture.hpp"

using namespace astrala;
using namespace astrala::tls;
using namespace astrala::tls::testing;

namespace {
constexpr std::uint16_t kHttpPort = kPortBase + 41;   // 18391
std::uint16_t tls_port(int i) { return static_cast<std::uint16_t>(kPortBase + 20 + i); }   // 18370..
}   // namespace

TEST(http_get_keepalive_and_big_body) {
    TlsHttp t(identity("rsa.crt", "rsa_trad.key"), tls_port(0), kHttpPort);
    const auto port = std::to_string(t.listener->port());
    CHECK(client({"get", port, "/healthz", "5"}).output.starts_with("STATUS 200 2 ok"));   // 5 requests, one connection
    auto big = client({"get", port, "/big"});
    CHECK(big.output.starts_with("STATUS 200 1048576 axxxx"));
    CHECK(client({"get", port, "/nope"}).output.starts_with("STATUS 404"));
}

TEST(http_post_one_mebibyte) {
    TlsHttp t(identity("ec_chain.crt", "ec.key"), tls_port(1), kHttpPort);
    const auto port = std::to_string(t.listener->port());
    auto r = client({"post", port, "/size", "1048576"});
    CHECK(r.output.starts_with("STATUS 200 1048576 1048576 tls"));
    if (!r.output.starts_with("STATUS 200")) std::fputs(r.output.c_str(), stderr);
    // curl (TLS 1.2), chunked upload
    if (!have_curl("http_post_one_mebibyte")) return;
    auto body = scratch() / "post.bin";
    {
        std::string data(300000, '\0');
        for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<char>(i % 251);
        std::ofstream(body, std::ios::binary).write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    auto c = run({"/usr/bin/curl", "-sS", "-k", "--max-time", "30", "-H", "Transfer-Encoding: chunked", "--data-binary",
                  "@" + body.string(), "https://127.0.0.1:" + port + "/size"});
    CHECK_EQ(c.output, std::string("300000 300000 tls"));
}

TEST(http_sse_stream_and_client_disconnect) {
    TlsHttp t(identity("rsa.crt", "rsa.key"), tls_port(2), kHttpPort);
    const auto port = std::to_string(t.listener->port());
    auto r = client({"sse", port, "/sse", "50"});
    CHECK(r.output.starts_with("EVENTS "));
    CHECK(contains(r.output, "True"));
    // the client left mid-stream: the producer notices and finishes
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (t.counters->sse_finished.load() < 1 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(t.counters->sse_started.load(), 1);
    CHECK_EQ(t.counters->sse_finished.load(), 1);
    const auto deadline2 = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (t.listener->open_connections() > 0 && std::chrono::steady_clock::now() < deadline2)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(t.listener->open_connections(), std::size_t{0});
}

TEST(http_stop_with_live_sse_stream) {
    auto t = std::make_unique<TlsHttp>(identity("rsa.crt", "rsa.key"), tls_port(3), kHttpPort);
    const auto port = std::to_string(t->listener->port());
    std::jthread c([&] { (void)client({"sse", port, "/sse", "1000000"}, std::chrono::seconds(30)); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (t->counters->sse_started.load() < 1 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(t->counters->sse_started.load() == 1);
    const auto t0 = std::chrono::steady_clock::now();
    t->listener->stop();   // closes the live stream
    t->server->stop();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));
    CHECK_EQ(t->counters->sse_finished.load(), 1);
    CHECK_EQ(t->listener->open_connections(), std::size_t{0});
    c.join();
    t.reset();
}
