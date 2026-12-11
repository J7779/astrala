// Router, middleware, Response, cookies and SSE formatting (no sockets).
#include <format>
#include <stdexcept>
#include <thread>
#include <string>
#include <vector>

#include "astrala/http/http.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::http;

namespace {

Request req(std::string_view method, std::string_view target, Headers h = {}, std::string body = {}) {
    auto r = Request::synthetic(method, target, std::move(h), std::move(body));
    if (!r) throw std::runtime_error("bad synthetic request");
    return std::move(*r);
}

Handler text(std::string s) {
    return [s](Request&) -> Result<Response> { return Response::text(s); };
}

}   // namespace

TEST(router_params_and_order) {
    Router r;
    REQUIRE(r.get("/items/{id}", [](Request& q) -> Result<Response> { return Response::text(std::format("id={}", q.path_param("id"))); }).has_value());
    REQUIRE(r.get("/items/search", text("search")).has_value());
    REQUIRE(r.get("/n/{n:int}", [](Request& q) -> Result<Response> { return Response::text(std::string(q.path_param("n"))); }).has_value());
    REQUIRE(r.get("/n/{s}", text("str")).has_value());
    REQUIRE(r.get("/v1/{rest:path}", [](Request& q) -> Result<Response> { return Response::text("rest=" + std::string(q.path_param("rest"))); }).has_value());
    REQUIRE(r.get("/v1/models", text("models")).has_value());
    REQUIRE(r.get("/", text("root")).has_value());

    auto body = [&](std::string_view target) {
        Request q = req("GET", target);
        return r.handle(q).body();
    };
    CHECK_EQ(body("/items/7"), std::string("id=7"));
    CHECK_EQ(body("/items/search"), std::string("search"));   // literal beats the earlier parameter route
    CHECK_EQ(body("/n/42"), std::string("42"));
    CHECK_EQ(body("/n/x"), std::string("str"));
    CHECK_EQ(body("/v1/models"), std::string("models"));
    CHECK_EQ(body("/v1/chat/completions"), std::string("rest=chat/completions"));
    CHECK_EQ(body("/v1/"), std::string("rest="));
    CHECK_EQ(body("/"), std::string("root"));
    CHECK_EQ(body("/items/a%20b"), std::string("id=a b"));

    r.set_match_order(MatchOrder::registration);   // Starlette's rule
    CHECK_EQ(body("/items/search"), std::string("id=search"));
    CHECK_EQ(body("/v1/models"), std::string("rest=models"));
}

TEST(router_405_head_options_redirect) {
    Router r;
    REQUIRE(r.get("/a", text("a")).has_value());
    REQUIRE(r.post("/a", text("posted")).has_value());
    REQUIRE(r.put("/b/{x}", text("b")).has_value());
    Request q = req("DELETE", "/a");
    Response resp = r.handle(q);
    CHECK_EQ(resp.status(), 405);
    CHECK_EQ(resp.headers().get_or("allow", ""), std::string_view("GET, HEAD, POST"));
    CHECK_EQ(resp.body(), std::string(R"({"detail":"Method Not Allowed"})"));
    Request h = req("HEAD", "/a");
    CHECK_EQ(r.handle(h).status(), 200);
    Request o = req("OPTIONS", "/b/1");
    CHECK_EQ(r.handle(o).status(), 405);
    r.set_auto_options(true);
    Request o2 = req("OPTIONS", "/b/1");
    Response ro = r.handle(o2);
    CHECK_EQ(ro.status(), 204);
    CHECK_EQ(ro.headers().get_or("allow", ""), std::string_view("PUT"));
    Request s = req("GET", "/a/?q=1");
    Response rs = r.handle(s);
    CHECK_EQ(rs.status(), 307);
    CHECK_EQ(rs.headers().get_or("location", ""), std::string_view("/a?q=1"));
    r.set_redirect_slashes(false);
    Request s2 = req("GET", "/a/");
    CHECK_EQ(r.handle(s2).status(), 404);
    Request nf = req("GET", "/zzz");
    Response rn = r.handle(nf);
    CHECK_EQ(rn.status(), 404);
    CHECK_EQ(rn.body(), std::string(R"({"detail":"Not Found"})"));
}

TEST(router_rejects_bad_patterns) {
    Router r;
    CHECK(!r.get("noslash", text("x")).has_value());
    CHECK(!r.get("/a/{x", text("x")).has_value());
    CHECK(!r.get("/a/x{y}", text("x")).has_value());
    CHECK(!r.get("/a/{y}.png", text("x")).has_value());
    CHECK(!r.get("/a/{p:path}/b", text("x")).has_value());
    CHECK(!r.get("/a/{x}/{x}", text("x")).has_value());
    CHECK(!r.get("/a/{x:uuid}", text("x")).has_value());
    CHECK(!r.get("/a/{1x}", text("x")).has_value());
    CHECK(!r.add({"G T"}, "/a", text("x")).has_value());
    CHECK(!r.get("/a", Handler{}).has_value());
    CHECK(r.routes().empty());
}

TEST(router_enumeration_checkpoint_rollback) {
    Router r;
    REQUIRE(r.get("/a", text("a"), RouteOptions{.tag = "public"}).has_value());
    const auto cp = r.checkpoint();
    REQUIRE(r.post("/feature/x", text("x"), RouteOptions{.tag = "feature"}).has_value());
    REQUIRE(r.get("/feature/y", text("y"), RouteOptions{.tag = "feature"}).has_value());
    r.use([](Request& q, const Next& next) { return next(q); });
    auto routes = r.routes();
    REQUIRE(routes.size() == 3);
    CHECK_EQ(routes[0].pattern, std::string("/a"));
    CHECK_EQ(routes[0].tag, std::string("public"));
    CHECK(routes[0].methods == (std::vector<std::string>{"GET", "HEAD"}));
    CHECK(routes[1].methods == (std::vector<std::string>{"POST"}));
    r.rollback(cp);
    CHECK_EQ(r.routes().size(), 1u);
    REQUIRE(r.get("/t1", text("1"), RouteOptions{.tag = "t"}).has_value());
    REQUIRE(r.get("/t2", text("2"), RouteOptions{.tag = "t"}).has_value());
    CHECK_EQ(r.remove_tag("t"), 2u);
    CHECK_EQ(r.routes().size(), 1u);
}

TEST(middleware_order_short_circuit_and_wrapping) {
    Router r;
    std::vector<std::string> log;
    REQUIRE(r.get("/x", [&](Request&) -> Result<Response> { log.push_back("handler"); return Response::text("x"); }).has_value());
    REQUIRE(r.get("/stream", [](Request&) -> Result<Response> {
        return Response::stream([](StreamWriter& w) -> Status { return w.write("inner"); }, "text/plain");
    }).has_value());
    r.use([&](Request& q, const Next& next) -> Result<Response> {
        log.push_back("outer-in");
        auto resp = next(q);
        log.push_back("outer-out");
        if (resp) resp->header("X-Outer", "1");
        return resp;
    });
    r.use([&](Request& q, const Next& next) -> Result<Response> {
        log.push_back(std::format("inner-in route={}", q.route() ? q.route()->pattern : "none"));
        if (q.header("x-deny")) return Response::detail(403, "Denied.");
        return next(q);
    });
    r.use([](Request& q, const Next& next) -> Result<Response> {   // wraps a stream
        auto resp = next(q);
        if (resp && resp->kind() == Response::Kind::stream) {
            auto inner = std::move(resp->producer());
            resp->producer() = [inner](StreamWriter& w) -> Status {
                if (auto st = w.write("[before]"); !st) return st;
                return inner(w);
            };
        }
        return resp;
    });
    Request q = req("GET", "/x");
    Response resp = r.handle(q);
    CHECK_EQ(resp.headers().get_or("x-outer", ""), std::string_view("1"));
    CHECK(log == (std::vector<std::string>{"outer-in", "inner-in route=/x", "handler", "outer-out"}));
    log.clear();
    Headers h;
    h.add("X-Deny", "1");
    Request d = req("GET", "/x", h);
    Response rd = r.handle(d);
    CHECK_EQ(rd.status(), 403);
    CHECK_EQ(rd.headers().get_or("x-outer", ""), std::string_view("1"));
    CHECK(log == (std::vector<std::string>{"outer-in", "inner-in route=/x", "outer-out"}));
    // 404s pass through middleware too
    log.clear();
    Request nf = req("GET", "/none");
    CHECK_EQ(r.handle(nf).status(), 404);
    CHECK_EQ(log.size(), 3u);
    // stream wrapping
    struct Capture final : StreamWriter {
        std::string out;
        Status write(std::string_view d) override {
            out += d;
            return {};
        }
        bool client_connected() override { return true; }
        bool stop_requested() const noexcept override { return false; }
        bool wait(std::chrono::milliseconds) override { return true; }
    };
    Request sq = req("GET", "/stream");
    Response sr = r.handle(sq);
    Capture cap;
    REQUIRE(sr.producer()(cap).has_value());
    CHECK_EQ(cap.out, std::string("[before]inner"));
}

TEST(errors_and_exceptions_become_clean_responses) {
    Router r;
    REQUIRE(r.get("/throw", [](Request&) -> Result<Response> { throw std::runtime_error("secret"); }).has_value());
    REQUIRE(r.get("/err0", [](Request&) -> Result<Response> { return fail("db", "secret path /x", 0); }).has_value());
    REQUIRE(r.get("/err422", [](Request&) -> Result<Response> { return fail("invalid", "Field required", 422); }).has_value());
    REQUIRE(r.get("/err-odd", [](Request&) -> Result<Response> { return fail("x", "odd", 302); }).has_value());
    r.use([](Request& q, const Next& next) -> Result<Response> {
        if (q.header("x-mw-throw")) throw std::logic_error("mw secret");
        return next(q);
    });
    auto check = [&](std::string_view target, int status, std::string_view body, Headers h = {}) {
        Request q = req("GET", target, std::move(h));
        Response resp = r.handle(q);
        CHECK_EQ(resp.status(), status);
        CHECK_EQ(resp.body(), std::string(body));
    };
    check("/throw", 500, R"({"detail":"Internal Server Error"})");
    check("/err0", 500, R"({"detail":"Internal Server Error"})");
    check("/err-odd", 500, R"({"detail":"Internal Server Error"})");
    check("/err422", 422, R"({"detail":"Field required"})");
    Headers h;
    h.add("X-Mw-Throw", "1");
    check("/err422", 500, R"({"detail":"Internal Server Error"})", h);
    // custom error renderer (FastAPI-style {"error":..,"detail":..} as server.py _deny writes)
    r.set_error_renderer([](const Request&, int status, std::string_view msg) {
        return Response::json_text(std::format(R"({{"error":{},"detail":{}}})", json_quote(msg), json_quote(msg)), status);
    });
    check("/nope", 404, R"({"error":"Not Found","detail":"Not Found"})");
}

TEST(request_accessors_and_body_limit) {
    Headers h;
    h.add("Cookie", "a=1; b=\"two\"; a=3; bad name=x; =y; c");
    h.add("cookie", "d=4");
    Request q = req("POST", "/p?x=1&x=2&y=", h, "hello body");
    CHECK_EQ(q.query_param("x").value_or(""), std::string_view("2"));
    CHECK_EQ(q.query_params("x").size(), 2u);
    CHECK_EQ(q.query_param("y").value_or("-"), std::string_view(""));
    CHECK_EQ(q.cookie("a").value_or(""), std::string_view("3"));
    CHECK_EQ(q.cookie("b").value_or(""), std::string_view("two"));
    CHECK_EQ(q.cookie("d").value_or(""), std::string_view("4"));
    CHECK(!q.cookie("c").has_value());
    CHECK_EQ(q.headers().get_all("cookie").size(), 2u);   // the raw Cookie headers stay available
    CHECK_EQ(q.listener_tag(), std::string_view("main"));
    CHECK(!q.is_tls());
    q.set_body_limit(5);
    auto b = q.body();
    REQUIRE(!b.has_value());
    CHECK_EQ(b.error().status, 413);
    Request q2 = req("POST", "/p", {}, "hello body");
    q2.context() = std::string("principal");
    REQUIRE(q2.context_as<std::string>() != nullptr);
    CHECK_EQ(*q2.context_as<std::string>(), std::string("principal"));
    CHECK(q2.context_as<int>() == nullptr);
    auto b2 = q2.body();
    REQUIRE(b2.has_value());
    CHECK_EQ(*b2, std::string_view("hello body"));
    CHECK(q2.body_finished());
}

TEST(response_header_validation) {
    Response r = Response::text("x");
    CHECK(r.valid());
    r.header("X-Ok", "value with spaces\tand tab");
    CHECK(r.valid());
    for (std::string_view bad : {std::string_view("a\r\nb"), std::string_view("a\nb"), std::string_view("a\rb"), std::string_view("a\0b", 3), std::string_view("a\x01")}) {
        Response x = Response::text("x");
        x.header("X-Bad", bad);
        CHECK(!x.valid());
        CHECK(!x.try_header("X-Bad", bad).has_value());
    }
    for (std::string_view name : {"Bad Name", "Bad:Name", "", "Ä"}) {
        Response x;
        x.header(name, "v");
        CHECK(!x.valid());
    }
    for (std::string_view owned : {"Content-Length", "transfer-encoding", "Connection", "Date", "Upgrade"}) {
        Response x;
        x.header(owned, "1");
        CHECK(!x.valid());
    }
    Response loc = Response::redirect("/a\r\nSet-Cookie: x=1");
    CHECK(!loc.valid());
    Response multi;
    multi.add_header("Vary", "a");
    multi.add_header("Vary", "b");
    CHECK_EQ(multi.headers().get_all("vary").size(), 2u);
}

TEST(set_cookie_matches_starlette) {
    SetCookie s;
    s.name = "__Host-astrala_session";
    s.value = "abc";
    s.max_age = 600;
    s.secure = true;
    s.http_only = true;
    CHECK_EQ(format_set_cookie(s).value_or("?"), std::string("__Host-astrala_session=abc; HttpOnly; Max-Age=600; Path=/; SameSite=lax; Secure"));
    SetCookie d = deletion_cookie("x", "/", "", false, true, "lax");
    d.expires = 1797614161;
    CHECK_EQ(format_set_cookie(d).value_or("?"), std::string("x=\"\"; expires=Fri, 18 Dec 2026 17:16:01 GMT; HttpOnly; Max-Age=0; Path=/; SameSite=lax"));
    SetCookie t;
    t.name = "astrala_token";
    t.value = "tok";
    t.http_only = true;
    t.same_site = "strict";
    t.max_age = 86400 * 365;
    CHECK_EQ(format_set_cookie(t).value_or("?"), std::string("astrala_token=tok; HttpOnly; Max-Age=31536000; Path=/; SameSite=strict"));
    SetCookie dom;
    dom.name = "a";
    dom.value = "b";
    dom.domain = "example.com";
    dom.same_site = "";
    dom.path = "";
    CHECK_EQ(format_set_cookie(dom).value_or("?"), std::string("a=b; Domain=example.com"));
    // refusals
    auto refused = [](SetCookie c) { return !format_set_cookie(c).has_value(); };
    SetCookie h1 = s;
    h1.secure = false;
    CHECK(refused(h1));
    SetCookie h2 = s;
    h2.path = "/app";
    CHECK(refused(h2));
    SetCookie h3 = s;
    h3.domain = "x.com";
    CHECK(refused(h3));
    SetCookie sec;
    sec.name = "__Secure-x";
    sec.value = "v";
    CHECK(refused(sec));
    SetCookie none;
    none.name = "n";
    none.value = "v";
    none.same_site = "none";
    CHECK(refused(none));
    for (std::string_view bad : {"a;b", "a b", "a\"b", "a,b", "a\\b", "a\r\n"}) {
        SetCookie c;
        c.name = "n";
        c.value = std::string(bad);
        CHECK(refused(c));
    }
    SetCookie badname;
    badname.name = "a=b";
    CHECK(refused(badname));
    SetCookie badpath;
    badpath.name = "a";
    badpath.path = "/;Domain=evil";
    CHECK(refused(badpath));
    Response r;
    r.set_cookie(badname);
    CHECK(!r.valid());
}

TEST(cookie_header_parsing) {
    auto c = parse_cookie_header("  a=1;b=2 ; c=\"q v\";;d=;e");
    REQUIRE(c.size() == 4);
    CHECK_EQ(c[2].second, std::string("q v"));
    CHECK_EQ(c[3].second, std::string(""));
    std::string many;
    for (int i = 0; i < 500; ++i) many += std::format("k{}=v; ", i);
    CHECK_EQ(parse_cookie_header(many).size(), kMaxCookies);
    CHECK(parse_cookie_header("a=\x01").empty());
}

TEST(sse_bytes_match_python) {
    CHECK_EQ(sse_data(R"({"type":"start","request_id":"r"})"), std::string("data: {\"type\":\"start\",\"request_id\":\"r\"}\n\n"));
    CHECK_EQ(sse_data("[DONE]"), std::string("data: [DONE]\n\n"));
    CHECK_EQ(sse_event("message_start", "{}"), std::string("event: message_start\ndata: {}\n\n"));
    CHECK_EQ(sse_comment("ping"), std::string(": ping\n\n"));
    CHECK_EQ(sse_comment("keep-alive"), std::string(": keep-alive\n\n"));
    CHECK_EQ(sse_data("a\nb\r\nc\rd"), std::string("data: a\ndata: b\ndata: c\ndata: d\n\n"));
    CHECK_EQ(sse_event("x\ny", "1"), std::string("event: xy\ndata: 1\n\n"));
    CHECK_EQ(sse_message("7", "", "z"), std::string("id: 7\ndata: z\n\n"));
    Response r = Response::sse([](StreamWriter&) -> Status { return {}; });
    CHECK_EQ(r.headers().get_or("content-type", ""), std::string_view("text/event-stream; charset=utf-8"));
    CHECK(!r.compression_allowed());
}

TEST(stream_queue_backpressure) {
    auto q = StreamQueue::create(2, 1024);
    REQUIRE(q->push("a", std::chrono::milliseconds(10)).has_value());
    REQUIRE(q->push("b", std::chrono::milliseconds(10)).has_value());
    auto full = q->push("c", std::chrono::milliseconds(50));
    REQUIRE(!full.has_value());
    CHECK_EQ(full.error().code, std::string("timeout"));
    CHECK(!q->push(std::string(2000, 'x'), std::chrono::milliseconds(1)).has_value());
    struct Capture final : StreamWriter {
        std::string out;
        int fail_after = 1000;
        Status write(std::string_view d) override {
            if (--fail_after < 0) return fail("closed", "gone");
            out += d;
            return {};
        }
        bool client_connected() override { return true; }
        bool stop_requested() const noexcept override { return false; }
        bool wait(std::chrono::milliseconds) override { return true; }
    };
    Capture cap;
    std::jthread producer([q] {
        for (char c : std::string("cdef")) (void)q->push(std::string(1, c), std::chrono::seconds(2));
        q->close();
    });
    auto st = StreamQueue::producer(q, std::chrono::milliseconds(0), "")(cap);
    producer.join();
    CHECK(st.has_value());
    CHECK_EQ(cap.out, std::string("abcdef"));
    // the sender fails: the producer's next push fails with "closed"
    auto q2 = StreamQueue::create(4, 1024);
    REQUIRE(q2->push("1").has_value());
    Capture broken;
    broken.fail_after = 0;
    CHECK(!StreamQueue::producer(q2, std::chrono::milliseconds(0), "")(broken).has_value());
    CHECK(q2->consumer_gone());
    auto after = q2->push("2");
    REQUIRE(!after.has_value());
    CHECK_EQ(after.error().code, std::string("closed"));
}
