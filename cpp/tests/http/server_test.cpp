// Live socket tests of the HTTP server (127.0.0.1, ports 18100-18149).
#if !ASTRALA_WINDOWS
#include <sys/resource.h>
#endif
#include <zlib.h>

#include <atomic>
#include <format>
#include <stdexcept>
#include <thread>
#include <vector>

#include "astrala/http/http.hpp"
#include "client.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::http;
using namespace testclient;

namespace {

struct Flags {
    std::atomic<bool> stream_stopped{false};
    std::atomic<bool> stream_saw_stop{false};
    std::atomic<int> forever_writes{0};
    std::atomic<long long> stopped_at_ms{0};
};

Flags& flags() {
    static Flags f;
    return f;
}

long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::shared_ptr<Router> make_router() {
    auto r = std::make_shared<Router>();
    auto ok = [](Status s) { REQUIRE(s.has_value()); };
    ok(r->get("/hello", [](Request&) -> Result<Response> { return Response::text("hello"); }));
    ok(r->get("/json", [](Request&) -> Result<Response> { return Response::json_text(R"({"ok":true})"); }));
    ok(r->get("/big", [](Request&) -> Result<Response> { return Response::text(std::string(4096, 'z')); }));
    ok(r->post("/echo", [](Request& q) -> Result<Response> {
        auto b = q.body();
        if (!b) return std::unexpected(b.error());
        return Response::text(std::string(*b));
    }));
    ok(r->post("/small", [](Request& q) -> Result<Response> {
        auto b = q.body();
        if (!b) return std::unexpected(b.error());
        return Response::text(std::to_string(b->size()));
    }, RouteOptions{.tag = "small", .body_limit = 100}));
    ok(r->post("/count", [](Request& q) -> Result<Response> {
        std::string buf(1 << 16, '\0');
        std::uint64_t total = 0;
        std::uint32_t sum = 0;
        for (;;) {
            auto n = q.read_body(std::span<char>(buf));
            if (!n) return std::unexpected(n.error());
            if (*n == 0) break;
            total += *n;
            for (std::size_t i = 0; i < *n; ++i) sum += static_cast<unsigned char>(buf[i]);
        }
        return Response::text(std::format("{} {}", total, sum));
    }, RouteOptions{.body_limit = 4ull << 30}));
    ok(r->post("/ignore", [](Request&) -> Result<Response> { return Response::text("ignored"); }));
    ok(r->get("/items/{id}", [](Request& q) -> Result<Response> { return Response::text(std::string(q.path_param("id"))); }));
    ok(r->get("/q", [](Request& q) -> Result<Response> {
        return Response::text(std::format("a={} b={}", q.query_param("a").value_or("-"), q.query_param("b").value_or("-")));
    }));
    ok(r->get("/path", [](Request& q) -> Result<Response> { return Response::text(std::string(q.path())); }));
    ok(r->get("/files/{rest:path}", [](Request& q) -> Result<Response> { return Response::text(std::string(q.path_param("rest"))); }));
    ok(r->get("/stream", [](Request&) -> Result<Response> {
        return Response::stream([](StreamWriter& w) -> Status {
            for (auto piece : {"a", "b", "c"}) {
                if (auto st = w.write(piece); !st) return st;
            }
            return {};
        }, "text/plain; charset=utf-8");
    }));
    ok(r->get("/sse", [](Request&) -> Result<Response> {
        return Response::sse([](StreamWriter& w) -> Status {
            Sse s(w);
            if (auto st = s.data(R"({"type":"start"})"); !st) return st;
            if (auto st = s.comment("ping"); !st) return st;
            if (auto st = s.event("e", "x"); !st) return st;
            return w.write("data: [DONE]\n\n");
        });
    }));
    ok(r->get("/forever", [](Request&) -> Result<Response> {
        flags().stream_stopped = false;
        return Response::sse([](StreamWriter& w) -> Status {
            for (;;) {
                if (auto st = w.write(sse_comment("keep-alive")); !st) break;
                ++flags().forever_writes;
                if (!w.wait(std::chrono::milliseconds(20))) break;
            }
            flags().stopped_at_ms = now_ms();
            flags().stream_stopped = true;
            return {};
        });
    }));
    ok(r->get("/stubborn", [](Request&) -> Result<Response> {
        flags().stream_stopped = false;
        return Response::sse([](StreamWriter& w) -> Status {
            for (;;) {   // ignores stop_requested(); only a failed write ends it
                if (auto st = w.write(sse_comment("x")); !st) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            flags().stream_stopped = true;
            return fail("closed", "gone");
        });
    }));
    ok(r->get("/slow-stream", [](Request&) -> Result<Response> {
        flags().stream_saw_stop = false;
        return Response::stream([](StreamWriter& w) -> Status {
            for (int i = 0; i < 200; ++i) {
                if (w.stop_requested()) {
                    flags().stream_saw_stop = true;
                    return w.write("bye");
                }
                if (auto st = w.write("tick "); !st) return st;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            return {};
        }, "text/plain");
    }));
    ok(r->get("/bad-header", [](Request&) -> Result<Response> {
        Response x = Response::text("x");
        x.header("X-Injected", "a\r\nSet-Cookie: evil=1");
        return x;
    }));
    ok(r->get("/throw", [](Request&) -> Result<Response> { throw std::runtime_error("secret detail"); }));
    ok(r->get("/error", [](Request&) -> Result<Response> { return fail("db", "secret /path/db", 0); }));
    ok(r->get("/teapot", [](Request&) -> Result<Response> { return fail("x", "short and stout", 418); }));
    ok(r->get("/upgrade", [](Request&) -> Result<Response> {
        Response u = Response::upgrade("echo", [](ByteStream& s) {
            std::array<std::byte, 256> buf{};
            for (;;) {
                auto n = s.read(buf);
                if (!n || *n == 0) return;
                if (!s.write(std::span<const std::byte>(buf.data(), *n))) return;
            }
        });
        u.header("X-Echo", "1");
        return u;
    }));
    return r;
}

bool contains(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }

std::size_t count_of(std::string_view hay, std::string_view needle) {
    std::size_t n = 0;
    for (auto p = hay.find(needle); p != std::string_view::npos; p = hay.find(needle, p + 1)) ++n;
    return n;
}

}   // namespace

TEST(server_basic_get) {
    Live s(make_router());
    REQUIRE(s.port != 0);
    auto r = request(s.port, get("/hello"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
    CHECK_EQ(r->body, std::string("hello"));
    CHECK(r->headers.get("date").has_value());
    CHECK_EQ(r->headers.get_or("content-length", ""), std::string_view("5"));
    CHECK_EQ(r->headers.get_or("content-type", ""), std::string_view("text/plain; charset=utf-8"));
    CHECK(!r->headers.get("server").has_value());
}

TEST(server_keep_alive_and_pipelining) {
    Live s(make_router());
    Fd fd = connect_to(s.port);
    std::string buf;
    for (int i = 0; i < 3; ++i) {
        REQUIRE(send_all(fd, get("/hello")));
        auto r = read_response(fd, buf);
        REQUIRE(r.has_value());
        CHECK_EQ(r->body, std::string("hello"));
        CHECK(!r->headers.get("connection").has_value());
    }
    // pipelined: three requests in one write, answered in order
    REQUIRE(send_all(fd, get("/items/1") + get("/items/2") + "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n\r\nabc"));
    for (std::string_view want : {"1", "2", "abc"}) {
        auto r = read_response(fd, buf);
        REQUIRE(r.has_value());
        CHECK_EQ(r->body, std::string(want));
    }
}

TEST(server_http10) {
    Live s(make_router());
    const auto out = raw(s.port, "GET /hello HTTP/1.0\r\n\r\n");
    CHECK_EQ(status_of(out), 200);
    CHECK(contains(out, "Connection: close"));
    Fd fd = connect_to(s.port);
    send_all(fd, "GET /hello HTTP/1.0\r\nConnection: keep-alive\r\n\r\n");
    std::string buf;
    auto r = read_response(fd, buf);
    REQUIRE(r.has_value());
    CHECK_EQ(r->headers.get_or("connection", ""), std::string_view("keep-alive"));
    // a stream to an HTTP/1.0 client: no chunked encoding, the close ends the body
    const auto st = raw(s.port, "GET /stream HTTP/1.0\r\n\r\n");
    CHECK(!contains(st, "chunked"));
    CHECK(st.ends_with("\r\n\r\nabc"));
}

TEST(server_404_405_head) {
    Live s(make_router());
    auto r = request(s.port, get("/nope"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 404);
    CHECK_EQ(r->body, std::string(R"({"detail":"Not Found"})"));
    CHECK_EQ(r->headers.get_or("content-type", ""), std::string_view("application/json"));
    r = request(s.port, "POST /hello HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\n\r\n");
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 405);
    CHECK_EQ(r->headers.get_or("allow", ""), std::string_view("GET, HEAD"));
    CHECK_EQ(r->body, std::string(R"({"detail":"Method Not Allowed"})"));
    // HEAD: same headers, no body; the connection stays usable
    Fd fd = connect_to(s.port);
    send_all(fd, "HEAD /hello HTTP/1.1\r\nHost: x\r\n\r\n");
    std::string buf;
    auto h = read_response(fd, buf, true);
    REQUIRE(h.has_value());
    CHECK_EQ(h->headers.get_or("content-length", ""), std::string_view("5"));
    send_all(fd, get("/json"));
    auto j = read_response(fd, buf);
    REQUIRE(j.has_value());
    CHECK_EQ(j->body, std::string(R"({"ok":true})"));
    // redirect_slashes
    r = request(s.port, get("/hello/?x=1"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 307);
    CHECK_EQ(r->headers.get_or("location", ""), std::string_view("/hello?x=1"));
}

TEST(server_smuggling_and_malformed) {
    Live s(make_router());
    struct Case {
        std::string_view req;
        int status;
    };
    const std::vector<Case> cases = {
        {"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\nContent-Length: 3\r\n\r\nabc", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 3, 3\r\n\r\nabc", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: +3\r\n\r\nabc", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 99999999999999999999\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip, chunked\r\n\r\n", 501},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding : chunked\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: xchunked\r\n\r\n", 501},
        {"POST /echo HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n", 400},
        {"GET /hello HTTP/1.1\r\nHost: x\r\nX: a\r\n b\r\n\r\n", 400},
        {"GET /hello HTTP/1.1\nHost: x\n\n", 400},
        {"GET /hello HTTP/1.1\r\nHost: x\nX: y\r\n\r\n", 400},
        {"GET /hello HTTP/1.1\r\n\r\n", 400},
        {"GET /hello HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n", 400},
        {"GET /hello HTTP/2.0\r\nHost: x\r\n\r\n", 505},
        {"GET /hello HTTP/1.1 \r\nHost: x\r\n\r\n", 400},
        {"GET  /hello HTTP/1.1\r\nHost: x\r\n\r\n", 400},
        {"GET http://x/hello HTTP/1.1\r\nHost: x\r\n\r\n", 400},
        {"GET /hello HTTP/1.1\r\nHost: x\r\nX\x01: y\r\n\r\n", 400},
        {"GET /hello HTTP/1.1\r\nHost: x\r\nX: a\x00b\r\n\r\n", 400},
        {"GET /hello HTTP/1.1\r\nHost: x\r\nExpect: 200-ok\r\n\r\n", 417},
        {"GET /../etc/passwd HTTP/1.1\r\nHost: x\r\n\r\n", 400},
        {"GET /a/%2e%2e/%2e%2e/x HTTP/1.1\r\nHost: x\r\n\r\n", 400},
        {"GET /a%00b HTTP/1.1\r\nHost: x\r\n\r\n", 400},
        {"GET /a%2fb HTTP/1.1\r\nHost: x\r\n\r\n", 404},   // since 2026-12-09: flagged, never routed (was 400)
        {"GET /a%5cb HTTP/1.1\r\nHost: x\r\n\r\n", 404},
        {"GET /a%zz HTTP/1.1\r\nHost: x\r\n\r\n", 400},
        {"GET /hello HTTP/1.1\r\nHost: x y\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n1FFFFFFFFFFFFFFFF\r\n", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n3 \r\nabc\r\n0\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n3\nabc\r\n0\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabcX\r\n0\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n-3\r\nabc\r\n0\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n3;a b\r\nabc\r\n0\r\n\r\n", 400},
    };
    for (const auto& c : cases) {
        const std::string bytes(c.req);
        const auto out = raw(s.port, bytes);
        CHECK_EQ(status_of(out), c.status);
        if (status_of(out) != c.status) std::fputs(std::format("    request: {:?}\n", c.req).c_str(), stderr);
    }
    // After a framing error the connection closes: a smuggled second request is never answered.
    const auto out = raw(s.port, "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 6\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\nGET /hello HTTP/1.1\r\nHost: x\r\n\r\n");
    CHECK_EQ(count_of(out, "HTTP/1.1 "), 1u);
    CHECK(!contains(out, "hello"));
    // Valid chunked with extensions and trailers.
    auto r = request(s.port, "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                             "3;name=val;q=\"a b\"\r\nabc\r\n0002\r\nde\r\n0\r\nX-Trailer: t\r\n\r\n");
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
    CHECK_EQ(r->body, std::string("abcde"));
    // Leading empty lines before a request line are tolerated.
    r = request(s.port, "\r\n" + get("/hello"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
}

TEST(server_oversized) {
    Live s(make_router());
    CHECK_EQ(status_of(raw(s.port, get("/" + std::string(9000, 'a')))), 414);
    CHECK_EQ(status_of(raw(s.port, get("/hello", "X: " + std::string(9000, 'a') + "\r\n"))), 431);
    std::string many;
    for (int i = 0; i < 101; ++i) many += std::format("X-{}: v\r\n", i);
    CHECK_EQ(status_of(raw(s.port, get("/hello", many))), 431);
    std::string big;
    for (int i = 0; i < 10; ++i) big += std::format("X-{}: {}\r\n", i, std::string(7000, 'b'));
    CHECK_EQ(status_of(raw(s.port, get("/hello", big))), 431);
    // 100 headers is fine (Host + 98 + Connection)
    std::string ok;
    for (int i = 0; i < 98; ++i) ok += std::format("X-{}: v\r\n", i);
    CHECK_EQ(status_of(raw(s.port, get("/hello", ok + "Connection: close\r\n"))), 200);
    // query parameter count
    std::string q = "/q?";
    for (int i = 0; i < 300; ++i) q += "a=1&";
    CHECK_EQ(status_of(raw(s.port, get(q))), 400);
    // body limit per route: Content-Length over the limit is refused before reading, chunked once it passes it
    auto out = raw(s.port, "POST /small HTTP/1.1\r\nHost: x\r\nContent-Length: 200\r\n\r\n" + std::string(200, 'x'));
    CHECK_EQ(status_of(out), 413);
    CHECK(contains(out, "Connection: close"));
    std::string chunked = "POST /small HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";
    for (int i = 0; i < 5; ++i) chunked += "32\r\n" + std::string(50, 'y') + "\r\n";
    chunked += "0\r\n\r\n";
    CHECK_EQ(status_of(raw(s.port, chunked)), 413);
    CHECK_EQ(status_of(raw(s.port, "POST /small HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\nFFFFFFFF\r\n")), 413);
    auto r = request(s.port, "POST /small HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\n" + std::string(100, 'x'));
    REQUIRE(r.has_value());
    CHECK_EQ(r->body, std::string("100"));
}

TEST(server_unread_body_is_drained_or_closes) {
    Live s(make_router());
    Fd fd = connect_to(s.port);
    std::string buf;
    send_all(fd, "POST /ignore HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\n0123456789" + get("/hello"));
    auto a = read_response(fd, buf);
    auto b = read_response(fd, buf);
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    CHECK_EQ(a->body, std::string("ignored"));
    CHECK_EQ(b->body, std::string("hello"));
    // a large unread body ends the connection
    const auto out = raw(s.port, "POST /ignore HTTP/1.1\r\nHost: x\r\nContent-Length: 1000000\r\n\r\n" + std::string(1000, 'x'));
    CHECK_EQ(status_of(out), 200);
    CHECK(contains(out, "Connection: close"));
}

TEST(server_expect_continue) {
    Live s(make_router());
    Fd fd = connect_to(s.port);
    send_all(fd, "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n");
    const auto interim = read_some(fd, std::chrono::milliseconds(500));
    CHECK_EQ(interim, std::string("HTTP/1.1 100 Continue\r\n\r\n"));
    send_all(fd, "hello");
    std::string buf;
    auto r = read_response(fd, buf);
    REQUIRE(r.has_value());
    CHECK_EQ(r->body, std::string("hello"));
    // over the limit: 413 without 100 Continue
    const auto out = raw(s.port, "POST /small HTTP/1.1\r\nHost: x\r\nContent-Length: 500\r\nExpect: 100-continue\r\n\r\n");
    CHECK_EQ(status_of(out), 413);
    CHECK(!contains(out, "100 Continue"));
    // handler that never reads: no 100, response, connection closed
    const auto ign = raw(s.port, "POST /ignore HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n");
    CHECK_EQ(status_of(ign), 200);
    CHECK(contains(ign, "Connection: close"));
}

TEST(server_streaming_upload_not_buffered) {
    Live s(make_router());
    Fd fd = connect_to(s.port);
    constexpr std::size_t total = 64u << 20;
    send_all(fd, std::format("POST /count HTTP/1.1\r\nHost: x\r\nContent-Length: {}\r\n\r\n", total));
    const std::string block(1 << 20, 'A');
    for (std::size_t sent = 0; sent < total; sent += block.size()) REQUIRE(send_all(fd, block));
    std::string buf;
    auto r = read_response(fd, buf, false, std::chrono::seconds(30));
    REQUIRE(r.has_value());
    CHECK_EQ(r->body, std::format("{} {}", total, static_cast<std::uint32_t>(total * 'A')));
    // chunked upload of 8 MiB in uneven chunks
    Fd fd2 = connect_to(s.port);
    send_all(fd2, "POST /count HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n");
    std::size_t n = 0;
    for (std::size_t sz = 1; n < (8u << 20); sz = sz * 3 % 100003 + 1) {
        send_all(fd2, std::format("{:x}\r\n", sz) + std::string(sz, 'B') + "\r\n");
        n += sz;
    }
    send_all(fd2, "0\r\n\r\n");
    std::string buf2;
    auto r2 = read_response(fd2, buf2, false, std::chrono::seconds(30));
    REQUIRE(r2.has_value());
    CHECK_EQ(r2->body, std::format("{} {}", n, static_cast<std::uint32_t>(n * 'B')));
}

TEST(server_stream_and_sse_bytes) {
    Live s(make_router());
    auto r = request(s.port, get("/stream"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->headers.get_or("transfer-encoding", ""), std::string_view("chunked"));
    CHECK_EQ(r->body, std::string("abc"));
    r = request(s.port, get("/sse"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->headers.get_or("content-type", ""), std::string_view("text/event-stream; charset=utf-8"));
    CHECK_EQ(r->headers.get_or("cache-control", ""), std::string_view("no-cache"));
    CHECK_EQ(r->headers.get_or("x-accel-buffering", ""), std::string_view("no"));
    CHECK_EQ(r->body, std::string("data: {\"type\":\"start\"}\n\n: ping\n\nevent: e\ndata: x\n\ndata: [DONE]\n\n"));
    // HEAD on a stream: headers only
    auto h = request(s.port, "HEAD /sse HTTP/1.1\r\nHost: x\r\n\r\n", true);
    REQUIRE(h.has_value());
    CHECK_EQ(h->status, 200);
}

TEST(server_client_disconnect_stops_stream) {
    Live s(make_router());
    flags().stream_stopped = false;
    Fd fd = connect_to(s.port);
    send_all(fd, get("/forever"));
    const auto first = read_some(fd, std::chrono::milliseconds(300));
    CHECK(contains(first, ": keep-alive\n\n"));
    const auto closed_at = now_ms();
    fd.reset();
    for (int i = 0; i < 100 && !flags().stream_stopped; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(flags().stream_stopped.load());
    const auto took = flags().stopped_at_ms.load() - closed_at;
    CHECK(took < 1000);
    std::fputs(std::format("    stream noticed the disconnect after {} ms\n", took).c_str(), stderr);
}

TEST(server_refuses_injected_header_and_hides_errors) {
    Live s(make_router());
    const auto out = raw(s.port, get("/bad-header", "Connection: close\r\n"));
    CHECK_EQ(status_of(out), 500);
    CHECK(!contains(out, "evil"));
    CHECK(!contains(out, "X-Injected"));
    for (std::string_view p : {"/throw", "/error"}) {
        auto r = request(s.port, get(p));
        REQUIRE(r.has_value());
        CHECK_EQ(r->status, 500);
        CHECK_EQ(r->body, std::string(R"({"detail":"Internal Server Error"})"));
    }
    auto t = request(s.port, get("/teapot"));
    REQUIRE(t.has_value());
    CHECK_EQ(t->status, 418);
    CHECK_EQ(t->body, std::string(R"({"detail":"short and stout"})"));
}

TEST(server_paths_and_query) {
    Live s(make_router());
    auto body = [&](std::string_view target) {
        auto r = request(s.port, get(target));
        return r ? r->body : std::string("<none>");
    };
    CHECK_EQ(body("/q?a=1&a=2&b=%ZZ+c"), std::string("a=2 b=%ZZ c"));
    CHECK_EQ(body("/q?b=%E2%82%AC"), std::string("a=- b=\xE2\x82\xAC"));
    CHECK_EQ(body("//path"), std::string("/path"));
    CHECK_EQ(body("/x/../path"), std::string("/path"));
    CHECK_EQ(body("/./path"), std::string("/path"));
    CHECK_EQ(body("/%70ath"), std::string("/path"));
    CHECK_EQ(body("/files/a/b/../c.txt"), std::string("a/c.txt"));
    CHECK_EQ(body("/files/a%20b"), std::string("a b"));
    CHECK_EQ(body("/items/%2e%2e"), std::string(R"({"detail":"Not Found"})"));
}

TEST(server_slow_client_timeouts) {
    ServerOptions o;
    o.timeouts.header = std::chrono::milliseconds(400);
    o.timeouts.idle = std::chrono::milliseconds(200);
    Live s(make_router(), o);
    // a head that never completes
    {
        Fd fd = connect_to(s.port);
        send_all(fd, "GET /hello HTTP/1.1\r\n");
        const auto t0 = now_ms();
        const auto out = read_to_close(fd, std::chrono::seconds(3));
        CHECK_EQ(status_of(out), 408);
        CHECK(now_ms() - t0 < 1500);
    }
    // slow-loris: a byte every 50 ms keeps arriving, the total header time still ends it
    {
        Fd fd = connect_to(s.port);
        const std::string req = get("/hello", std::string(200, 'X') + ": y\r\n");
        const auto t0 = now_ms();
        bool closed = false;
        for (char c : req) {
            if (!send_all(fd, std::string_view(&c, 1))) {
                closed = true;
                break;
            }
            bool eof = false;
            const auto got = read_some(fd, std::chrono::milliseconds(50), &eof);
            if (eof || !got.empty()) {
                closed = true;
                CHECK(got.empty() || status_of(got) == 408);
                break;
            }
        }
        CHECK(closed);
        CHECK(now_ms() - t0 < 2000);
    }
    // idle keep-alive timeout
    {
        Fd fd = connect_to(s.port);
        send_all(fd, get("/hello"));
        std::string buf;
        auto r = read_response(fd, buf);
        REQUIRE(r.has_value());
        const auto t0 = now_ms();
        bool eof = false;
        (void)read_some(fd, std::chrono::seconds(2), &eof);
        CHECK(eof);
        CHECK(now_ms() - t0 < 1000);
    }
    // a connection that never sends anything is closed after the header timeout
    {
        Fd fd = connect_to(s.port);
        bool eof = false;
        (void)read_some(fd, std::chrono::seconds(2), &eof);
        CHECK(eof);
    }
}

TEST(server_connection_cap_500_idle) {
#if !ASTRALA_WINDOWS   // Windows: no per-process socket limit to raise
    rlimit rl{};
    getrlimit(RLIMIT_NOFILE, &rl);
    if (rl.rlim_cur < 2048) {
        rl.rlim_cur = std::min<rlim_t>(rl.rlim_max, 4096);
        setrlimit(RLIMIT_NOFILE, &rl);
    }
#endif
    ServerOptions o;
    o.max_connections = 400;
    o.backlog = 1024;
    Live s(make_router(), o);
    std::vector<Fd> conns;
    for (int i = 0; i < 500; ++i) {
        conns.push_back(connect_to(s.port));
        REQUIRE(conns.back().valid());
        if (i % 50 == 49) std::this_thread::sleep_for(std::chrono::milliseconds(30));   // let the accept loop keep up
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_EQ(s.server->active_connections(), 400u);
    int busy = 0;
    for (auto& c : conns) {
        const auto got = read_some(c, std::chrono::milliseconds(2));
        if (status_of(got) == 503) ++busy;
    }
    CHECK_EQ(busy, 100);
    // the held connections still work
    send_all(conns[0], get("/hello"));
    std::string buf;
    auto r = read_response(conns[0], buf);
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
    conns.clear();
    for (int i = 0; i < 100 && s.server->active_connections() > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(s.server->active_connections(), 0u);
    auto after = request(s.port, get("/hello"));
    REQUIRE(after.has_value());
    CHECK_EQ(after->status, 200);
}

TEST(server_upgrade_echo) {
    Live s(make_router());
    Fd fd = connect_to(s.port);
    send_all(fd, "GET /upgrade HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: echo\r\n\r\nearly");
    std::string got;
    for (int i = 0; i < 40 && got.find("early") == std::string::npos; ++i) got += read_some(fd, std::chrono::milliseconds(50));
    CHECK(got.starts_with("HTTP/1.1 101 Switching Protocols\r\n"));
    CHECK(contains(got, "Upgrade: echo\r\n"));
    CHECK(contains(got, "Connection: Upgrade\r\n"));
    CHECK(contains(got, "X-Echo: 1\r\n"));
    CHECK(got.ends_with("\r\n\r\nearly"));   // bytes sent with the head reach the handler first
    send_all(fd, "ping");
    CHECK_EQ(read_some(fd, std::chrono::milliseconds(300)), std::string("ping"));
    // HTTP/1.0 cannot upgrade
    CHECK_EQ(status_of(raw(s.port, "GET /upgrade HTTP/1.0\r\n\r\n")), 400);
}

TEST(server_graceful_shutdown_with_active_stream) {
    Live s(make_router());
    Fd idle = connect_to(s.port);
    send_all(idle, get("/hello"));
    std::string ibuf;
    REQUIRE(read_response(idle, ibuf).has_value());
    Fd fd = connect_to(s.port);
    send_all(fd, get("/slow-stream"));
    const auto first = read_some(fd, std::chrono::milliseconds(200));
    CHECK(contains(first, "tick"));
    const auto t0 = now_ms();
    std::jthread stopper([&] { s.server->stop(std::chrono::seconds(3)); });
    std::string rest = read_to_close(fd, std::chrono::seconds(5));
    stopper.join();
    const auto took = now_ms() - t0;
    CHECK(flags().stream_saw_stop.load());
    CHECK(rest.ends_with("3\r\nbye\r\n0\r\n\r\n"));   // finished cleanly with the final chunk
    CHECK(took < 1500);
    bool eof = false;
    (void)read_some(idle, std::chrono::milliseconds(200), &eof);
    CHECK(eof);   // the idle keep-alive connection was closed
    CHECK(!connect_to(s.port).valid());   // no longer listening
}

TEST(server_shutdown_deadline_cuts_stubborn_stream) {
    Live s(make_router());
    Fd fd = connect_to(s.port);
    send_all(fd, get("/stubborn"));
    (void)read_some(fd, std::chrono::milliseconds(100));
    const auto t0 = now_ms();
    std::jthread reader([&] { (void)read_to_close(fd, std::chrono::seconds(5)); });
    s.server->stop(std::chrono::milliseconds(300));
    const auto took = now_ms() - t0;
    CHECK(took >= 250);
    CHECK(took < 2000);
    CHECK(flags().stream_stopped.load());
}

TEST(server_gzip) {
    ServerOptions o;
    o.gzip = true;
    Live s(make_router(), o);
    auto r = request(s.port, get("/big", "Accept-Encoding: gzip, deflate\r\n"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->headers.get_or("content-encoding", ""), std::string_view("gzip"));
    CHECK(r->body.size() < 200);
    z_stream z{};
    REQUIRE(inflateInit2(&z, 31) == Z_OK);
    std::string out(8192, '\0');
    z.next_in = reinterpret_cast<Bytef*>(r->body.data());
    z.avail_in = static_cast<uInt>(r->body.size());
    z.next_out = reinterpret_cast<Bytef*>(out.data());
    z.avail_out = static_cast<uInt>(out.size());
    CHECK_EQ(inflate(&z, Z_FINISH), Z_STREAM_END);
    out.resize(z.total_out);
    inflateEnd(&z);
    CHECK_EQ(out, std::string(4096, 'z'));
    // small bodies, clients without gzip and event streams stay plain
    auto small = request(s.port, get("/hello", "Accept-Encoding: gzip\r\n"));
    REQUIRE(small.has_value());
    CHECK(!small->headers.get("content-encoding").has_value());
    auto plain = request(s.port, get("/big"));
    REQUIRE(plain.has_value());
    CHECK_EQ(plain->body.size(), 4096u);
    auto sse = request(s.port, get("/sse", "Accept-Encoding: gzip\r\n"));
    REQUIRE(sse.has_value());
    CHECK(!sse->headers.get("content-encoding").has_value());
}

TEST(server_concurrent_keepalive_clients) {
    Live s(make_router());
    std::atomic<int> ok{0};
    {
        std::vector<std::jthread> clients;
        for (int t = 0; t < 8; ++t) {
            clients.emplace_back([&, t] {
                Fd fd = connect_to(s.port);
                std::string buf;
                for (int i = 0; i < 100; ++i) {
                    if (!send_all(fd, get(std::format("/items/{}", t * 1000 + i)))) return;
                    auto r = read_response(fd, buf);
                    if (r && r->body == std::to_string(t * 1000 + i)) ++ok;
                }
            });
        }
    }
    CHECK_EQ(ok.load(), 800);
}

TEST(server_mutation_loop_over_raw_requests) {
    ServerOptions o;
    o.timeouts.header = std::chrono::milliseconds(200);
    o.timeouts.read = std::chrono::milliseconds(200);
    Live s(make_router(), o);
    const std::vector<std::string> seeds = {
        get("/hello"),
        "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello",
        "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5;e=1\r\nhello\r\n0\r\nT: v\r\n\r\n",
        "GET /q?a=%41&b=c+d HTTP/1.0\r\nConnection: keep-alive\r\n\r\n",
    };
    std::uint64_t state = 0x9E3779B97F4A7C15ull;
    auto rnd = [&] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    int answered = 0, closed = 0;
    constexpr int kIterations = 1500;
    for (int i = 0; i < kIterations; ++i) {
        std::string m = seeds[rnd() % seeds.size()];
        const int edits = 1 + static_cast<int>(rnd() % 4);
        for (int e = 0; e < edits && !m.empty(); ++e) {
            const auto pos = static_cast<std::size_t>(rnd() % m.size());
            switch (rnd() % 4) {
                case 0: m[pos] = static_cast<char>(rnd() & 0xff); break;
                case 1: m.insert(pos, 1, static_cast<char>(rnd() & 0xff)); break;
                case 2: m.erase(pos, 1); break;
                default: m.insert(pos, std::string(1 + rnd() % 3, "\r\n :%\0"[rnd() % 6])); break;
            }
        }
        Fd fd = connect_to(s.port);
        REQUIRE(fd.valid());
        send_all(fd, m);
        tsock::shutdown(fd.get(), tsock::shut_wr);
        const auto t_start = now_ms();
        const auto out = read_to_close(fd, std::chrono::seconds(2));
        if (now_ms() - t_start > 1000) std::fputs(std::format("    slow mutated request: {:?}\n", m).c_str(), stderr);
        if (out.empty()) {
            ++closed;
        } else {
            CHECK(out.starts_with("HTTP/1.1 "));
            ++answered;
        }
    }
    std::fputs(std::format("    mutation loop: {} iterations, {} answered, {} closed silently\n", kIterations, answered, closed).c_str(), stderr);
    auto r = request(s.port, get("/hello"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
}

// ---------------------------------------------------------------- listeners, streams, upgrades, queues

namespace {

// A stand-in for TLS: XORs every byte with 0x5A over a socket, honouring set_timeouts like a real stream must.
class XorStream final : public ByteStream {
public:
    explicit XorStream(int fd, bool owns = false) : fd_(fd), owned_(owns ? fd : -1) {}
    Result<std::size_t> read(std::span<std::byte> into) override {
        tsock::PollFd p{fd_, POLLIN, 0};
        const int t = read_ms_.load() > 0 ? static_cast<int>(read_ms_.load()) : -1;
        const int rc = tsock::poll(&p, 1, t);
        if (rc == 0) return fail("timeout", "read timeout");
        const auto n = tsock::recv(fd_, into.data(), into.size(), 0);
        if (n < 0 && errno == EAGAIN) return fail("timeout", "read timeout");
        if (n < 0) return fail("io", "read");
        for (std::size_t i = 0; i < static_cast<std::size_t>(n); ++i) into[i] ^= std::byte{0x5A};
        return static_cast<std::size_t>(n);
    }
    Status write(std::span<const std::byte> data) override {
        std::string buf(data.size(), '\0');
        for (std::size_t i = 0; i < data.size(); ++i) buf[i] = static_cast<char>(std::to_integer<unsigned char>(data[i]) ^ 0x5A);
        std::string_view rest = buf;
        while (!rest.empty()) {
            const auto n = tsock::send(fd_, rest.data(), rest.size(), testclient::kSendFlags);
            if (n > 0) {
                rest.remove_prefix(static_cast<std::size_t>(n));
                continue;
            }
            if (n < 0 && errno == EAGAIN) {
                tsock::PollFd p{fd_, POLLOUT, 0};
                if (tsock::poll(&p, 1, 2000) <= 0) return fail("timeout", "write timeout");
                continue;
            }
            return fail("io", "write");
        }
        return {};
    }
    void close() noexcept override { tsock::shutdown(fd_, tsock::shut_rdwr); }
    void set_timeouts(std::chrono::milliseconds r, std::chrono::milliseconds) noexcept override { read_ms_ = r.count(); }

private:
    int fd_;
    Fd owned_;
    std::atomic<long long> read_ms_{0};
};

std::string xor_bytes(std::string s) {
    for (auto& c : s) c = static_cast<char>(static_cast<unsigned char>(c) ^ 0x5A);
    return s;
}

std::shared_ptr<Router> tag_router() {
    auto r = make_router();
    REQUIRE(r->get("/whoami", [](Request& q) -> Result<Response> {
        return Response::text(std::format("{} tls={} peer={} xff={}", q.listener_tag(), q.is_tls(), q.remote_address(),
                                          q.header("x-forwarded-for").value_or("-")));
    }).has_value());
    return r;
}

}   // namespace

TEST(server_multiple_listeners_with_tags) {
    ServerOptions o;
    const auto p1 = next_port();
    const auto p2 = next_port();
    o.listeners.push_back(ListenerOptions{"127.0.0.1", p1, "main", false, {}});
    o.listeners.push_back(ListenerOptions{"127.0.0.1", p2, "lan", false, {}});
    auto router = tag_router();
    Server s(router, o);
    REQUIRE(s.start().has_value());
    CHECK_EQ(s.port(0), p1);
    CHECK_EQ(s.port(1), p2);
    auto a = request(p1, get("/whoami", "X-Forwarded-For: 10.9.9.9\r\nForwarded: for=1.2.3.4;proto=https\r\n"));
    auto b = request(p2, get("/whoami"));
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    CHECK_EQ(a->body, std::string("main tls=false peer=127.0.0.1 xff=10.9.9.9"));   // peer is the socket, never XFF
    CHECK_EQ(b->body, std::string("lan tls=false peer=127.0.0.1 xff=-"));
    s.stop(std::chrono::seconds(1));
    // IPv6 loopback listener
    ServerOptions o6;
    o6.listeners.push_back(ListenerOptions{"::1", next_port(), "v6", false, {}});
    Server s6(router, o6);
    REQUIRE(s6.start().has_value());
    Fd fd(tsock::socket(AF_INET6, SOCK_STREAM, 0));
    sockaddr_in6 a6{};
    a6.sin6_family = AF_INET6;
    a6.sin6_port = htons(s6.port());
    a6.sin6_addr = in6addr_loopback;
    REQUIRE(tsock::connect(fd.get(), reinterpret_cast<const sockaddr*>(&a6), sizeof a6) == 0);
    send_all(fd, get("/whoami"));
    std::string buf;
    auto r6 = read_response(fd, buf);
    REQUIRE(r6.has_value());
    CHECK_EQ(r6->body, std::string("v6 tls=false peer=::1 xff=-"));
    // invalid / name addresses are refused (no lookups)
    ServerOptions bad;
    bad.host = "localhost";
    Server sb(router, bad);
    CHECK(!sb.start().has_value());
}

TEST(server_listener_stream_factory) {
    ServerOptions o;
    o.listeners.push_back(ListenerOptions{"127.0.0.1", next_port(), "tls", true,
                                          [](int fd) -> Result<std::unique_ptr<ByteStream>> {
                                              return std::make_unique<XorStream>(fd);
                                          }});
    o.timeouts.idle = std::chrono::milliseconds(300);
    Server s(tag_router(), o);
    REQUIRE(s.start().has_value());
    Fd fd = connect_to(s.port());
    send_all(fd, xor_bytes(get("/whoami") + get("/sse")));
    std::string got;
    for (int i = 0; i < 40 && got.find("[DONE]") == std::string::npos; ++i) got += xor_bytes(read_some(fd, std::chrono::milliseconds(50)));
    CHECK(got.starts_with("HTTP/1.1 200 OK\r\n"));
    CHECK(contains(got, "tls tls=true peer=127.0.0.1"));
    CHECK(contains(got, "data: [DONE]\n\n"));
    bool eof = false;
    (void)read_some(fd, std::chrono::seconds(2), &eof);   // idle timeout through the stream
    CHECK(eof);
    // a stopping server ends idle stream connections promptly
    Fd fd2 = connect_to(s.port());
    send_all(fd2, xor_bytes(get("/hello")));
    (void)read_some(fd2, std::chrono::milliseconds(100));
    const auto t0 = now_ms();
    s.stop(std::chrono::seconds(3));
    CHECK(now_ms() - t0 < 1500);
}

TEST(server_serve_stream) {
    Live s(tag_router());
    std::array<int, 2> sv{};
    REQUIRE(tsock::socketpair(AF_UNIX, SOCK_STREAM, 0, sv.data()) == 0);
    Fd client(sv[1]);
    REQUIRE(s.server->serve_stream(std::make_unique<XorStream>(sv[0], true), "203.0.113.7", 4433, "tls", true).has_value());
    send_all(client, xor_bytes(get("/whoami", "Connection: close\r\n")));
    const auto out = xor_bytes(read_to_close(client, std::chrono::seconds(3)));
    CHECK_EQ(status_of(out), 200);
    CHECK(out.ends_with("tls tls=true peer=203.0.113.7 xff=-"));
    // a large file-less upload through the stream
    std::array<int, 2> sv2{};
    REQUIRE(tsock::socketpair(AF_UNIX, SOCK_STREAM, 0, sv2.data()) == 0);
    Fd c2(sv2[1]);
    REQUIRE(s.server->serve_stream(std::make_unique<XorStream>(sv2[0], true), "203.0.113.8", 1, "tls", true).has_value());
    const std::string payload(300000, 'p');
    std::jthread writer([&] { send_all(c2, xor_bytes("POST /count HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Length: 300000\r\n\r\n" + payload)); });
    const auto out2 = xor_bytes(read_to_close(c2, std::chrono::seconds(5)));
    CHECK(out2.ends_with(std::format("300000 {}", static_cast<std::uint32_t>(300000u * 'p'))));
}

TEST(server_unclaimed_upgrade_is_403) {
    Live s(make_router());
    const auto out = raw(s.port, "GET /hello HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
                                 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
    CHECK_EQ(status_of(out), 403);
    CHECK_EQ(status_of(raw(s.port, "GET /nowhere HTTP/1.1\r\nHost: x\r\nConnection: keep-alive, Upgrade\r\nUpgrade: websocket\r\n\r\n")), 403);
    CHECK_EQ(status_of(raw(s.port, "GET /hello HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: close\r\n\r\n")), 200);
}

TEST(server_stream_queue_end_to_end) {
    auto r = make_router();
    std::shared_ptr<StreamQueue> live_queue;
    std::mutex mu;
    std::atomic<bool> producer_saw_closed{false};
    std::jthread producer_thread;
    REQUIRE(r->get("/events", [&](Request&) -> Result<Response> {
        auto q = StreamQueue::create(4, 4096);
        {
            std::lock_guard g(mu);
            live_queue = q;
        }
        producer_thread = std::jthread([q, &producer_saw_closed] {
            for (int i = 0;; ++i) {
                auto st = q->push(sse_data(std::format(R"({{"n":{}}})", i)), std::chrono::seconds(5));
                if (!st) {
                    producer_saw_closed = st.error().code == "closed";
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
        return Response::sse(StreamQueue::producer(q, std::chrono::milliseconds(50)));
    }).has_value());
    Live s(r);
    Fd fd = connect_to(s.port);
    send_all(fd, get("/events"));
    const auto first = read_some(fd, std::chrono::milliseconds(300));
    CHECK(contains(first, "data: {\"n\":0}\n\n"));
    CHECK(contains(first, "data: {\"n\":1}\n\n"));
    fd.reset();   // the client goes away: the producer's push fails with "closed"
    for (int i = 0; i < 100 && !producer_saw_closed; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(producer_saw_closed.load());
    if (producer_thread.joinable()) producer_thread.join();
}
