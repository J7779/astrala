// Connection tests over an in-memory pipe and over a socketpair: echo in both roles, automatic pong, close handshake
// (including a peer that never answers), keep-alive, stop token, protocol violations, concurrent send/receive.
#include "http/tsock.hpp"   // socketpair: AF_UNIX on POSIX, a loopback TCP pair on Windows

#include <atomic>
#include <thread>

#include "astrala/ws/connection.hpp"
#include "astrala/ws/socket.hpp"
#include "test.hpp"
#include "test_streams.hpp"

using namespace astrala;
using namespace astrala::ws;
using namespace astrala::ws::testing;
using namespace std::chrono_literals;

namespace {

Options fast() {
    Options o;
    o.poll_interval = 20ms;
    o.close_timeout = 300ms;
    o.write_timeout = 5000ms;
    return o;
}

// Echoes every message until the connection ends; returns the final close message (or error code).
std::string echo_until_close(Connection& c) {
    while (true) {
        auto m = c.receive();
        if (!m) return m.error().code;
        if (m->kind == Message::Kind::close) return std::format("close {}", m->close_code);
        Status s = m->kind == Message::Kind::text ? c.send_text(m->data) : c.send_binary(as_bytes(m->data));
        if (!s) return s.error().code;
    }
}

// Reads one whole frame written by a Connection from the raw end of a pipe.
std::optional<Event> read_event(ByteStream& raw, Role me) {
    Decoder d(me);
    std::array<std::byte, 1> b{};
    while (true) {
        auto n = raw.read(b);
        if (!n || *n == 0) return std::nullopt;
        auto step = d.advance(std::span(b).first(*n));
        if (!step) return std::nullopt;
        if (step->event) return step->event;
    }
}

void echo_roundtrips(Connection& client) {
    for (std::size_t n : {0u, 1u, 125u, 126u, 65535u, 65536u, 1u << 20}) {
        std::string payload(n, '\0');
        for (std::size_t i = 0; i < n; ++i) payload[i] = static_cast<char>(i * 31 + 7);
        REQUIRE(client.send_binary(as_bytes(payload)).has_value());
        auto m = client.receive();
        REQUIRE(m.has_value());
        CHECK(m->kind == Message::Kind::binary);
        CHECK(m->data == payload);
    }
    const std::string text = "h\xc3\xa9llo \xf0\x9d\x84\x9e";
    REQUIRE(client.send_text(text).has_value());
    auto t = client.receive();
    REQUIRE(t.has_value());
    CHECK(t->kind == Message::Kind::text);
    CHECK(t->data == text);
    CHECK(!client.send_text("\xff").has_value());
}

}   // namespace

TEST(connection_echo_over_memory_pipe) {
    auto [a, b] = make_pipe();
    Connection client(*a, Role::client, fast());
    Connection server(*b, Role::server, fast());
    std::string server_end;
    {
        std::jthread t([&] { server_end = echo_until_close(server); });
        echo_roundtrips(client);
        REQUIRE(client.close(kCloseNormal, "bye").has_value());
    }
    CHECK_EQ(server_end, std::string("close 1000"));
    CHECK_EQ(client.sent_close_code(), kCloseNormal);
    CHECK_EQ(server.sent_close_code(), kCloseNormal);   // echoed
    CHECK(!client.send_text("late").has_value());
    CHECK_EQ(code_of(client.receive()), std::string("closed"));
}

TEST(connection_echo_over_socketpair) {
    std::array<int, 2> fds{};
    REQUIRE(tsock::socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) == 0);
    Connection client(std::make_unique<SocketStream>(static_cast<SocketHandle>(static_cast<unsigned>(fds[0]))), Role::client, fast());
    Connection server(std::make_unique<SocketStream>(static_cast<SocketHandle>(static_cast<unsigned>(fds[1]))), Role::server, fast());
    std::string server_end;
    {
        std::jthread t([&] { server_end = echo_until_close(server); });
        echo_roundtrips(client);
        REQUIRE(client.close(4000, "app").has_value());
    }
    CHECK_EQ(server_end, std::string("close 4000"));
}

TEST(automatic_pong_and_ping_payload) {
    auto [raw, b] = make_pipe();
    Connection server(*b, Role::server, fast());
    std::jthread t([&] { (void)server.receive(); });
    REQUIRE(raw->write(raw_frame(0x89, "are you there", true)).has_value());
    auto ev = read_event(*raw, Role::client);
    REQUIRE(ev.has_value());
    CHECK(ev->kind == Event::Kind::pong);
    CHECK_EQ(ev->data, std::string("are you there"));
    REQUIRE(raw->write(raw_frame(0x82, "x", true)).has_value());   // lets receive() return
}

TEST(peer_closes_first_gets_echo) {
    auto [raw, b] = make_pipe();
    Connection server(*b, Role::server, fast());
    REQUIRE(raw->write(raw_frame(0x88, "\x0f\xa0" "app done", true)).has_value());   // 4000
    auto m = server.receive();
    REQUIRE(m.has_value());
    CHECK(m->kind == Message::Kind::close);
    CHECK_EQ(m->close_code, std::uint16_t{4000});
    CHECK_EQ(m->data, std::string("app done"));
    auto ev = read_event(*raw, Role::client);
    REQUIRE(ev.has_value());
    CHECK(ev->kind == Event::Kind::close);
    CHECK_EQ(ev->close_code, std::uint16_t{4000});
}

TEST(empty_close_is_echoed_empty) {
    auto [raw, b] = make_pipe();
    Connection server(*b, Role::server, fast());
    REQUIRE(raw->write(raw_frame(0x88, "", true)).has_value());
    auto m = server.receive();
    REQUIRE(m.has_value());
    CHECK_EQ(m->close_code, kCloseNoStatus);
    auto ev = read_event(*raw, Role::client);
    REQUIRE(ev.has_value());
    CHECK_EQ(ev->close_code, kCloseNoStatus);
}

TEST(peer_that_never_answers_close) {
    auto [raw, b] = make_pipe();
    Connection server(*b, Role::server, fast());
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(server.close(kCloseGoingAway, "").has_value());
    const auto took = std::chrono::steady_clock::now() - t0;
    CHECK(took >= 290ms);
    CHECK(took < 3000ms);
    auto ev = read_event(*raw, Role::client);
    REQUIRE(ev.has_value());
    CHECK_EQ(ev->close_code, kCloseGoingAway);
    CHECK_EQ(code_of(server.receive()), std::string("closed"));
    CHECK(server.close().has_value());   // idempotent
}

TEST(stream_end_without_close_is_abnormal) {
    auto [raw, b] = make_pipe();
    Connection server(*b, Role::server, fast());
    raw->close();
    auto m = server.receive();
    REQUIRE(m.has_value());
    CHECK(m->kind == Message::Kind::close);
    CHECK_EQ(m->close_code, kCloseAbnormal);
}

TEST(protocol_violation_sends_1002) {
    auto [raw, b] = make_pipe();
    Connection server(*b, Role::server, fast());
    REQUIRE(raw->write(raw_frame(0x81, "unmasked", false)).has_value());
    auto m = server.receive();
    REQUIRE(!m.has_value());
    CHECK_EQ(m.error().code, std::string("protocol"));
    auto ev = read_event(*raw, Role::client);
    REQUIRE(ev.has_value());
    CHECK_EQ(ev->close_code, kCloseProtocolError);
}

TEST(invalid_utf8_sends_1007_and_too_big_sends_1009) {
    {
        auto [raw, b] = make_pipe();
        Connection server(*b, Role::server, fast());
        REQUIRE(raw->write(raw_frame(0x81, "\xc0\xaf", true)).has_value());
        CHECK_EQ(code_of(server.receive()), std::string("invalid_utf8"));
        CHECK_EQ(close_code_of(read_event(*raw, Role::client)), kCloseInvalidPayload);
    }
    {
        auto [raw, b] = make_pipe();
        Options o = fast();
        o.limits.max_message = 10;
        Connection server(*b, Role::server, o);
        REQUIRE(raw->write(raw_frame(0x82, std::string(11, 'x'), true)).has_value());
        CHECK_EQ(code_of(server.receive()), std::string("limit"));
        CHECK_EQ(close_code_of(read_event(*raw, Role::client)), kCloseTooBig);
    }
}

TEST(keepalive_ping_then_timeout) {
    auto [raw, b] = make_pipe();
    Options o = fast();
    o.idle_timeout = 150ms;
    Connection server(*b, Role::server, o);
    std::string result;
    std::jthread t([&] { result = server.receive().error().code; });
    auto ev = read_event(*raw, Role::client);   // the keep-alive ping
    REQUIRE(ev.has_value());
    CHECK(ev->kind == Event::Kind::ping);
    t.join();
    CHECK_EQ(result, std::string("timeout"));
}

TEST(keepalive_answered_keeps_connection) {
    auto [raw, b] = make_pipe();
    Options o = fast();
    o.idle_timeout = 100ms;
    Connection server(*b, Role::server, o);
    Result<Message> got = fail("none", "");
    std::jthread t([&] { got = server.receive(); });
    for (int i = 0; i < 4; ++i) {
        auto ev = read_event(*raw, Role::client);
        REQUIRE(ev.has_value() && ev->kind == Event::Kind::ping);
        REQUIRE(raw->write(raw_frame(0x8A, "", true)).has_value());
    }
    REQUIRE(raw->write(raw_frame(0x81, "still here", true)).has_value());
    t.join();
    REQUIRE(got.has_value());
    CHECK_EQ(got->data, std::string("still here"));
}

TEST(stop_token_cancels_receive_with_1001) {
    auto [raw, b] = make_pipe();
    Connection server(*b, Role::server, fast());
    std::string code;
    {
        std::jthread t([&](std::stop_token st) { code = server.receive(st).error().code; });
        std::this_thread::sleep_for(50ms);
    }   // jthread requests stop, then joins
    CHECK_EQ(code, std::string("cancelled"));
    CHECK_EQ(close_code_of(read_event(*raw, Role::client)), kCloseGoingAway);
}

TEST(initial_bytes_are_decoded_first) {
    auto [raw, b] = make_pipe();
    auto first = raw_frame(0x81, "early", true);
    Connection server(*b, Role::server, fast(), str(first));
    auto m = server.receive();
    REQUIRE(m.has_value());
    CHECK_EQ(m->data, std::string("early"));
}

TEST(concurrent_send_and_receive) {
    auto [a, b] = make_pipe();
    Connection client(*a, Role::client, fast());
    Connection server(*b, Role::server, fast());
    constexpr int kMessages = 2000;
    std::string server_end;
    std::atomic<int> received{0};
    {
        std::jthread echo([&] { server_end = echo_until_close(server); });
        std::jthread reader([&] {
            while (true) {
                auto m = client.receive();
                if (!m || m->kind == Message::Kind::close) break;
                if (m->data.starts_with("msg ")) ++received;
            }
        });
        std::jthread pinger([&] {
            for (int i = 0; i < 200; ++i) {
                if (!client.ping("p")) break;
            }
        });
        for (int i = 0; i < kMessages; ++i) REQUIRE(client.send_text(std::format("msg {}", i)).has_value());
        pinger.join();
        while (received.load() < kMessages) std::this_thread::sleep_for(5ms);
        REQUIRE(client.close().has_value());   // the reader thread completes the handshake
    }
    CHECK_EQ(received.load(), kMessages);
    CHECK_EQ(server_end, std::string("close 1000"));
}

TEST(second_receiver_is_refused) {
    auto [raw, b] = make_pipe();
    Connection server(*b, Role::server, fast());
    std::atomic<bool> started{false};
    std::jthread t([&] {
        started = true;
        (void)server.receive();
    });
    while (!started) std::this_thread::yield();
    std::this_thread::sleep_for(50ms);
    CHECK_EQ(code_of(server.receive()), std::string("busy"));
    REQUIRE(raw->write(raw_frame(0x82, "x", true)).has_value());
}
