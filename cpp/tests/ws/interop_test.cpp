// Interop with Python's `websockets` package (17.4), from wire transcripts it produced once (2026-12-10; see
// docs/status/cleanup2.md; the former live peer was interop_peer.py):
//  * fixtures/python_server_echo.bin.gz: what the websockets echo server sent to a client that sent exactly what our
//    client sends below (handshake key kKey, then binary messages of 0 B to 1 MiB, a text, a ping, a text, a close).
//    Our client reads it as a real exchange (over an in-memory pipe) and must see every echo, and what our client
//    writes must decode to those messages.
//  * fixtures/python_client.bin.gz: everything the websockets client sent in a session (handshake with Origin and
//    subprotocol "chat", binary messages, a text, a fragmented text, a fragmented binary with an empty fragment, a
//    ping, a close 1000 "bye"); fixtures/python_server_for_client.bin.gz: what the websockets server answered.
//    Our server accepts the recorded handshake and answers with exactly the frames the websockets server sent.
#include <zlib.h>

#include <cstdio>
#include <format>
#include <thread>

#include "astrala/ws/connection.hpp"
#include "astrala/ws/frame.hpp"
#include "astrala/ws/handshake.hpp"
#include "test.hpp"
#include "test_streams.hpp"

using namespace astrala;
using namespace astrala::ws;
using namespace std::chrono_literals;

namespace {

constexpr std::string_view kKey = "dGhlIHNhbXBsZSBub25jZQ==";   // the key of the python_server_echo session

std::string gunzip_fixture(const std::string& name) {
    const std::string path = std::string(ASTRALA_WS_FIXTURES) + "/" + name;
    gzFile f = ::gzopen(path.c_str(), "rb");
    if (f == nullptr) return {};
    std::string out;
    char buf[65536];
    for (int n; (n = ::gzread(f, buf, sizeof buf)) > 0;) out.append(buf, static_cast<std::size_t>(n));
    ::gzclose(f);
    return out;
}

std::string payload(std::size_t n) {
    std::string p(n, '\0');
    for (std::size_t i = 0; i < n; ++i) p[i] = static_cast<char>(i * 31 + 7);
    return p;
}

// Reads everything from `end` until it is closed, on its own thread.
struct Drain {
    std::string got;
    std::jthread t;
    explicit Drain(testing::PipeEnd& end)
        : t([this, &end] {
              std::array<std::byte, 65536> buf{};
              for (;;) {
                  auto n = end.read(buf);
                  if (!n || *n == 0) return;
                  got += testing::str(std::span(buf).first(*n));
              }
          }) {}
};

// Every event in `bytes` decoded for the local `role` (a server decodes masked client frames).
std::vector<Event> events(std::string_view bytes, Role role) {
    Decoder d(role, Limits{.max_message = 16u << 20});
    std::vector<Event> out;
    std::span<const std::byte> in = as_bytes(std::span(bytes.data(), bytes.size()));
    while (!in.empty()) {
        auto step = d.advance(in);
        if (!step) {
            std::fprintf(stderr, "  decode: %s\n", step.error().message.c_str());
            break;
        }
        in = in.subspan(step->consumed);
        if (step->event) out.push_back(*step->event);
        if (step->consumed == 0 && !step->event) break;
    }
    return out;
}

std::vector<Header> request_headers(std::string_view head, std::string& method) {
    std::vector<Header> headers;
    const auto line = head.substr(0, head.find("\r\n"));
    method = std::string(line.substr(0, line.find(' ')));
    head.remove_prefix(line.size() + 2);
    while (!head.empty() && !head.starts_with("\r\n")) {
        const auto l = head.substr(0, head.find("\r\n"));
        const auto colon = l.find(':');
        auto value = l.substr(colon + 1);
        while (!value.empty() && value.front() == ' ') value.remove_prefix(1);
        headers.push_back({std::string(l.substr(0, colon)), std::string(value)});
        head.remove_prefix(l.size() + 2);
    }
    return headers;
}

}   // namespace

TEST(interop_our_client_against_python_server) {
    const std::string golden = gunzip_fixture("python_server_echo.bin.gz");
    REQUIRE(golden.size() > (1u << 20));
    const auto end = golden.find("\r\n\r\n");
    REQUIRE(end != std::string::npos);
    // The websockets server's 101 answer to our key passes our client's checks.
    auto head = parse_response_head(std::string_view(golden).substr(0, end + 4));
    REQUIRE(head.has_value());
    ClientHandshake hs;
    hs.key = std::string(kKey);
    hs.offered_subprotocols = {"chat"};
    auto proto = verify_response(*head, hs);
    REQUIRE(proto.has_value());
    CHECK_EQ(*proto, std::string("chat"));

    auto [mine, peer] = testing::make_pipe();
    REQUIRE(peer->write(as_bytes(std::span(golden.data() + end + 4, golden.size() - end - 4))).has_value());
    std::string sent;
    {
        Drain drain(*peer);
        {
            Connection c(*mine, Role::client, Options{.close_timeout = 2s});
            c.set_subprotocol(*proto);
            for (std::size_t n : {0u, 1u, 125u, 126u, 65535u, 65536u, 1u << 20}) {
                const std::string p = payload(n);
                REQUIRE(c.send_binary(as_bytes(std::span(p.data(), p.size()))).has_value());
                auto m = c.receive();
                REQUIRE(m.has_value());
                CHECK(m->kind == Message::Kind::binary);
                CHECK(m->data == p);
            }
            REQUIRE(c.send_text("h\xc3\xa9llo").has_value());
            auto t = c.receive();
            REQUIRE(t.has_value());
            CHECK(t->kind == Message::Kind::text && t->data == "h\xc3\xa9llo");
            REQUIRE(c.ping("x").has_value());   // the pong is consumed inside receive()
            REQUIRE(c.send_text("after ping").has_value());
            auto after = c.receive();
            REQUIRE(after.has_value());
            CHECK_EQ(after->data, std::string("after ping"));
            REQUIRE(c.close(kCloseNormal, "bye").has_value());   // answered by the server's recorded close
            CHECK_EQ(testing::code_of(c.receive()), std::string("closed"));
        }
        peer->close();
        drain.t.join();
        sent = drain.got;
    }
    // What our client wrote, decoded as a server would: the messages the websockets server echoed.
    const auto ev = events(sent, Role::server);
    REQUIRE(ev.size() == 11u);
    std::size_t i = 0;
    for (std::size_t n : {0u, 1u, 125u, 126u, 65535u, 65536u, 1u << 20}) {
        CHECK(ev[i].kind == Event::Kind::binary && ev[i].data == payload(n));
        ++i;
    }
    CHECK(ev[7].kind == Event::Kind::text && ev[7].data == "h\xc3\xa9llo");
    CHECK(ev[8].kind == Event::Kind::ping && ev[8].data == "x");
    CHECK(ev[9].kind == Event::Kind::text && ev[9].data == "after ping");
    CHECK(ev[10].kind == Event::Kind::close && ev[10].close_code == kCloseNormal && ev[10].data == "bye");
}

TEST(interop_python_client_against_our_server) {
    const std::string client = gunzip_fixture("python_client.bin.gz");
    const std::string answer = gunzip_fixture("python_server_for_client.bin.gz");
    REQUIRE(client.size() > (1u << 20) && answer.size() > (1u << 20));
    const auto end = client.find("\r\n\r\n");
    REQUIRE(end != std::string::npos);
    std::string method;
    const auto headers = request_headers(std::string_view(client).substr(0, end + 4), method);
    ServerPolicy policy;   // default: same origin only; the client sent Origin http://127.0.0.1:18202
    policy.subprotocols = {"chat"};
    auto acc = accept_upgrade(method, headers, policy);
    REQUIRE(acc.has_value());
    CHECK_EQ(acc->subprotocol, std::string("chat"));
    // The accept value the websockets server sent for the same key (its client checked it).
    const auto answer_end = answer.find("\r\n\r\n");
    REQUIRE(answer_end != std::string::npos);
    auto their_head = parse_response_head(std::string_view(answer).substr(0, answer_end + 4));
    REQUIRE(their_head.has_value());
    const Header* their_accept = find_header(their_head->headers, "Sec-WebSocket-Accept");
    REQUIRE(their_accept != nullptr);
    CHECK_EQ(acc->accept, their_accept->value);

    auto [mine, peer] = testing::make_pipe();
    REQUIRE(peer->write(as_bytes(std::span(client.data() + end + 4, client.size() - end - 4))).has_value());
    std::string out;
    std::string finish;
    {
        Drain drain(*peer);
        {
            Connection server(*mine, Role::server, Options{.close_timeout = 2s});
            while (true) {
                auto m = server.receive();
                if (!m) {
                    finish = m.error().code;
                    break;
                }
                if (m->kind == Message::Kind::close) {
                    finish = std::format("close {} {}", m->close_code, m->data);
                    break;
                }
                REQUIRE((m->kind == Message::Kind::text ? server.send_text(m->data) : server.send_binary(as_bytes(std::span(m->data.data(), m->data.size()))))
                            .has_value());
            }
        }
        peer->close();
        drain.t.join();
        out = drain.got;
    }
    CHECK_EQ(finish, std::string("close 1000 bye"));
    // Our frames are the websockets server's frames, byte for byte (echoes, the pong), up to the close answer: both
    // answer 1000; the websockets server repeats the reason ("bye"), ours sends none (RFC 6455 5.5.1 leaves it open).
    const std::string theirs = answer.substr(answer_end + 4);
    const auto ours_ev = events(out, Role::client), theirs_ev = events(theirs, Role::client);
    REQUIRE(ours_ev.size() == theirs_ev.size());
    REQUIRE(!ours_ev.empty() && ours_ev.back().kind == Event::Kind::close && theirs_ev.back().kind == Event::Kind::close);
    CHECK_EQ(ours_ev.back().close_code, theirs_ev.back().close_code);
    CHECK_EQ(theirs_ev.back().data, std::string("bye"));
    auto close_frame = [](std::string_view reason) {
        const std::string body = close_payload(kCloseNormal, reason).value_or("");
        auto f = encode_frame(Opcode::close, true, as_bytes(std::span(body.data(), body.size())), std::nullopt);
        return f ? testing::str(*f) : std::string();
    };
    const std::string their_close = close_frame("bye");
    const std::string our_close = close_frame("");
    REQUIRE(theirs.ends_with(their_close) && out.ends_with(our_close));
    CHECK(out.substr(0, out.size() - our_close.size()) == theirs.substr(0, theirs.size() - their_close.size()));
}
