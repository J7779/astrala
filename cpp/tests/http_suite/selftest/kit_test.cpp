// The kit's own tests (NP-08): the server lifecycle on scratch data, the HTTP client against the real binary and
// against the fakes, the runner pieces. Every check that guards "nothing touches the owner's data / nothing is left
// behind" has a test that fails when the guard is removed (see cpp/docs/status/testkit.md, mutation checks).
#include <signal.h>
#include "http/testenv.hpp"

#include "kit/kit.hpp"

using namespace astrala::kit;

TEST(scratch_is_two_levels_under_test_data_and_never_data) {
    const auto d = make_data("kit-scratch", {.lfm = false});
    CHECK(d.filename() == "data");
    CHECK(d.parent_path().parent_path() == scratch_owner_dir());
    CHECK(d.parent_path().parent_path().parent_path() == repo_root() / ".test-data");
    CHECK(d != repo_root() / "data");
    const Json cfg = J(read_file(d / "config.json"));
    CHECK(cfg["llama_app_imported"] == Json(true));
    CHECK_EQ(cfg["settings"]["idle_unload_seconds"].int_or(0), 5);
    CHECK(cfg["providers"]["ollama"]["enabled"] == Json(false));
    CHECK(read_file(d / "models.ini").starts_with("[*]\nfit-target = 1024\n"));
    bool threw = false;
    try {
        (void)run_dir("../escape");
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
}

TEST(harness_env_drops_astrala_variables) {
    ::setenv("ASTRALA_DATA", "/should/not/leak", 1);
    ::setenv("ORRERY_DATA", "/nor/this", 1);
    ::setenv("ASTRALA_UPDATE_URL", "http://leak.invalid/", 1);   // a variable the test does not set again
    const auto env = harness_env({{"ASTRALA_DATA", "/scratch"}});
    int seen = 0;
    for (const auto& [k, v] : env) {
        if (k == "ASTRALA_DATA") {
            ++seen;
            CHECK_EQ(v, std::string("/scratch"));
        }
        CHECK(k != "ORRERY_DATA");
        CHECK(k != "ASTRALA_UPDATE_URL");
    }
    CHECK_EQ(seen, 1);
    ::unsetenv("ASTRALA_DATA");
    ::unsetenv("ORRERY_DATA");
    ::unsetenv("ASTRALA_UPDATE_URL");
}

TEST(free_port_is_free_and_not_repeated) {
    const auto a = free_port(), b = free_port();
    CHECK(a != b);
    CHECK(!port_open(a));
    CHECK(a != 8080 && b != 8080);
}

TEST(server_starts_answers_and_leaves_nothing_behind) {
    if (server_bin().empty()) skip("no server binary in this build");
    const auto data = make_data("kit-lifecycle", {.lfm = false});
    Server srv(data);
    srv.start();
    CHECK(srv.running());
    CHECK(port_open(srv.port()));
    Http c(srv.base());
    auto r = c.get("/healthz");
    CHECK_EQ(r.status_code, 200);
    CHECK(path_exists(srv.log()));
    const int rc = srv.stop();
#if ASTRALA_WINDOWS   // no SIGTERM to handle: stopping ends the program
    CHECK_EQ(rc, -SIGTERM);
#else
    CHECK_EQ(rc, 0);
#endif
    CHECK(!srv.running());
    CHECK(!port_open(srv.port()));
    CHECK(srv.leftovers().empty());
}

TEST(server_kill9_is_a_crash_and_is_checked_too) {
    if (server_bin().empty()) skip("no server binary in this build");
    Server srv(make_data("kit-kill9", {.lfm = false}));
    srv.start();
    srv.kill9();
    CHECK(!srv.running());
    CHECK(!port_open(srv.port()));
}

TEST(server_that_exits_reports_its_log) {
    if (server_bin().empty()) skip("no server binary in this build");
    Server srv(make_data("kit-badargs", {.lfm = false}), {.args = {"--no-such-flag"}});
    std::string msg;
    try {
        srv.start(10);
    } catch (const std::runtime_error& e) {
        msg = e.what();
    }
    CHECK(msg.starts_with("server exited"));
}

TEST(server_mode_signs_in_every_role) {
    if (server_bin().empty()) skip("no server binary in this build");
    auto fakes = start_fakes();
    ServerMode sm("kit-servermode", fakes.ports);
    sm.start();
    for (auto* api : {sm.admin.get(), sm.builder.get(), sm.builder_b.get(), sm.user_a.get(), sm.user_b.get()}) {
        REQUIRE(api != nullptr);
        CHECK(!api->id.empty());
        CHECK(api->http().headers().contains("x-csrf-token"));
        CHECK_EQ(api->http().get("/api/me").status_code, 200);
    }
    CHECK(sm.anon->r("GET", "/api/me").status_code == 401 || sm.anon->r("GET", "/api/me").status_code == 403);
    // the forged-form client keeps the cookie but has no CSRF header: a write is refused
    auto forged = sm.without_csrf(*sm.user_a);
    CHECK(!forged->http().headers().contains("x-csrf-token"));
    CHECK_EQ(forged->r("GET", "/api/me").status_code, 200);
    CHECK_EQ(forged->r("POST", "/api/rules", J(R"({"effect": "allow", "tool": "run_command", "pattern": "x*"})")).status_code, 403);
    // a chat through the fake backend streams and is collected like tests/client.py does
    auto r = sm.user_a->chat(J(R"([{"role": "user", "content": "hi"}])"), obj({{"model", std::string(FAKE)}}));
    CHECK(r.errors.empty());
    CHECK(r.text.starts_with("Hello from fake-native on ollama.") || r.text.starts_with("Tool said: "));
    CHECK(!r.events.empty() && r.events.back()["type"] == Json("done"));
    sm.stop();
    fakes.shutdown();
}

TEST(http_client_cookies_redirects_multipart_and_streams) {
    std::vector<std::string> seen_cookie, seen_ctype;
    std::string seen_body;
    FakeHttpServer f("echo", [&](astrala::http::Request& q) -> astrala::http::Response {
        const std::string p = path_of(q);
        seen_cookie.emplace_back(q.header("cookie").value_or(""));
        seen_ctype.emplace_back(q.header("content-type").value_or(""));
        if (p == "/set") {
            auto r = raw_reply("ok", "text/plain");
            r.add_header("Set-Cookie", "sid=abc; Path=/; HttpOnly");
            r.add_header("Set-Cookie", "sec=1; Path=/; Secure");
            return r;
        }
        if (p == "/del") {
            auto r = raw_reply("ok", "text/plain");
            r.add_header("Set-Cookie", "sid=; Path=/; Max-Age=0");
            return r;
        }
        if (p == "/go") return astrala::http::Response::redirect("/landed", 303);
        if (p == "/landed") return raw_reply(std::string(q.method()), "text/plain");
        if (p == "/upload") {
            seen_body = body_of(q);
            return json_reply(obj({{"n", seen_body.size()}}));
        }
        if (p == "/sse")
            return astrala::http::Response::stream([](astrala::http::StreamWriter& w) -> astrala::Status {
                for (int i = 0; i < 3; ++i)
                    if (!w.write(std::format("data: {{\"i\": {}}}\n\n", i))) return {};
                return w.write("data: [DONE]\n\n");
            }, "text/event-stream");
        return json_reply(obj({{"error", "not found"}}), 404);
    });
    Http c(f.base());
    CHECK_EQ(c.get("/set").status_code, 200);
    CHECK_EQ(c.cookies().get("sid").value_or(""), std::string("abc"));
    (void)c.get("/x");
    CHECK_EQ(seen_cookie.back(), std::string("sid=abc"));   // the Secure cookie is not sent over http
    (void)c.get("/del");
    CHECK(!c.cookies().get("sid"));
    // redirects: not followed by default (httpx), followed on request with 303 -> GET
    auto r = c.post("/go", {.json = obj({{"a", 1}})});
    CHECK_EQ(r.status_code, 303);
    CHECK_EQ(r.location(), std::string("/landed"));
    r = c.post("/go", {.json = obj({{"a", 1}}), .follow_redirects = true});
    CHECK_EQ(r.status_code, 200);
    CHECK_EQ(r.text, std::string("GET"));
    CHECK_EQ(r.history.size(), std::size_t{1});
    // multipart
    r = c.post("/upload", {.data = {{"kind", "doc"}}, .files = {{"file", "a.txt", "hello", "text/plain"}}});
    CHECK(seen_ctype.back().starts_with("multipart/form-data; boundary="));
    CHECK(seen_body.find("name=\"kind\"\r\n\r\ndoc\r\n") != std::string::npos);
    CHECK(seen_body.find("filename=\"a.txt\"\r\nContent-Type: text/plain\r\n\r\nhello\r\n") != std::string::npos);
    // a JSON body is sent as application/json, a raw body without a content type
    (void)c.post("/upload", {.json = obj({{"x", "y"}})});
    CHECK_EQ(seen_ctype.back(), std::string("application/json"));
    CHECK_EQ(seen_body, std::string(R"({"x": "y"})"));
    (void)c.post("/upload", {.content = "raw"});
    CHECK_EQ(seen_ctype.back(), std::string(""));
    // streams: line by line, and early stop
    std::vector<std::string> lines;
    (void)c.stream_lines("GET", "/sse", {}, [&](std::string_view l) {
        lines.emplace_back(l);
        return true;
    });
    CHECK_EQ(lines.size(), std::size_t{8});
    auto whole = c.get("/sse");
    auto evs = sse_events(whole.text);
    REQUIRE(evs.size() == 3);
    CHECK_EQ(evs[2]["i"].int_or(-1), 2);
    int got = 0;
    (void)c.stream_lines("GET", "/sse", {}, [&](std::string_view) { return ++got < 2; });
    CHECK_EQ(got, 2);
    // raw requests for malformed input
    auto raw = raw_request(f.port(), "GET /x HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
    auto parsed = parse_raw_response(raw);
    CHECK_EQ(parsed.status_code, 404);
    CHECK_EQ(parsed.json()["error"], Json("not found"));
    f.shutdown();
}

TEST(transport_errors_throw) {
    Http c("http://127.0.0.1:" + std::to_string(free_port()));
    bool threw = false;
    try {
        (void)c.get("/");
    } catch (const TransportError&) {
        threw = true;
    }
    CHECK(threw);
}

TEST(json_helpers) {
    CHECK(J("[1, 2.0]") == arr({1, 2}));
    CHECK_EQ(dumps(obj({{"a", true}})), std::string(R"({"a": true})"));
    CHECK_EQ(py_str(J(R"([{"type": "text", "it's": null}])")), std::string(R"([{'type': 'text', "it's": None}])"));
    CHECK_EQ(py_prefix("h\xC3\xA9llo", 2), std::string("h\xC3\xA9"));
    CHECK(has_keys(J(R"({"a":1,"b":2})"), {"a", "b"}));
    CHECK_EQ(ids(J(R"([{"id":"x"},{"id":3}])")), (std::vector<std::string>{"x", "3"}));
    CHECK_EQ(new_id("cc").size(), std::size_t{13});
    CHECK_EQ(uuid_hex()[12], '4');
}

PARAM_TEST(param_ids_follow_pytest, int, {{"1", 1}, {"two", 2}}) { CHECK(param == 1 || param == 2); }

TEST(module_fixture_is_built_once) {
    static int built = 0;
    auto& a = fixture<int>("kit-once", [] {
        ++built;
        return std::make_shared<int>(41);
    });
    auto& b = fixture<int>("kit-once", [] {
        ++built;
        return std::make_shared<int>(0);
    });
    CHECK_EQ(&a, &b);
    CHECK_EQ(built, 1);
}

TEST(skip_is_reported_as_skipped) { skip("this test checks that a skip is not a failure"); }

KIT_MAIN
