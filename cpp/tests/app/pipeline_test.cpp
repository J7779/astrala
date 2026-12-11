// The request pipeline end to end (ARCHITECTURE §4.2), over real HTTP on 127.0.0.1:0 with scratch data.
#include <cstdio>
#include <filesystem>
#include <string>

#include "astrala/db/database.hpp"
#include "internal.hpp"
#include "support.hpp"
#include "test.hpp"

using astrala::Json;
using astrala::testing::TestApp;
using astrala::testing::TestAppOptions;

namespace {

astrala::app::Principal person(astrala::app::Role role) {
    astrala::app::Principal p;
    p.id = role == astrala::app::Role::admin ? "admin1" : "user1";
    p.name = "P";
    p.email = "p@example.com";
    p.role = role;
    p.via = astrala::app::Via::session;
    return p;
}

Json server_cfg(Json server) {
    return Json::object({{"mode", "server"}, {"server", std::move(server)}});
}

}   // namespace

TEST(health_and_ready) {
    TestApp app;
    REQUIRE(app.ok());
    auto h = app.get("/healthz");
    CHECK_EQ(h.status, 200);
    CHECK_EQ(h.body, std::string(R"({"ok":true})"));
    CHECK_EQ(h.header("content-type"), std::string("application/json"));
    CHECK_EQ(h.header("x-content-type-options"), std::string("nosniff"));
    CHECK_EQ(h.header("x-frame-options"), std::string("DENY"));
    auto r = app.get("/readyz");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.body, std::string(R"({"ok":true,"version":"3.0.0"})"));
}

TEST(status_shape_local_owner) {
    TestApp app;
    REQUIRE(app.ok());
    auto r = app.get("/api/status");
    CHECK_EQ(r.status, 200);
    const Json j = r.json();
    CHECK_EQ(j["mode"].str(), std::string("local"));
    CHECK_EQ(j["version"].str(), std::string("3.0.0"));
    CHECK(j["features"]["loaded"].is_array());
    CHECK(j.contains("downloads_active"));
    CHECK_EQ(r.header("cache-control"), std::string("no-store"));
}

TEST(host_header_refused) {
    TestApp app;
    REQUIRE(app.ok());
    auto r = astrala::testing::http_request(app.port(), "GET", "/api/status", {}, "Host: evil.example\r\n", false);
    CHECK_EQ(r.status, 403);
    CHECK_EQ(r.body, std::string(R"({"error":"Unexpected Host header.","detail":"Unexpected Host header."})"));
    auto ok = astrala::testing::http_request(app.port(), "GET", "/api/status", {},
                                             std::format("Host: localhost:{}\r\n", app.port()), false);
    CHECK_EQ(ok.status, 200);
}

TEST(cross_origin_refused_for_writes) {
    TestApp app;
    REQUIRE(app.ok());
    auto r = app.put("/api/settings", "{}", "Origin: https://evil.example\r\n");
    CHECK_EQ(r.status, 403);
    CHECK_EQ(r.jstr("detail"), std::string("Cross-origin request refused."));
    auto site = app.get("/api/status", "Sec-Fetch-Site: cross-site\r\n");
    CHECK_EQ(site.status, 403);
    auto same = app.put("/api/settings", "{}", std::format("Origin: http://127.0.0.1:{}\r\n", app.port()));
    CHECK_EQ(same.status, 200);
}

TEST(body_too_large_shape) {
    TestApp app({.mode = "server", .principal = std::nullopt});
    REQUIRE(app.ok());
    // Anonymous in server mode: the guard runs first, so a guarded path is 401 whatever the body size
    // (test_large_body_cap_needs_a_real_credential) ...
    auto guarded = astrala::testing::http_request(app.port(), "POST", "/api/settings", {},
                                                  "Content-Length: 2000000\r\nContent-Type: application/json\r\n");
    CHECK_EQ(guarded.status, 401);
    CHECK_EQ(guarded.jstr("error"), std::string("Sign in first."));
    // ... while the keyed surface reaches the size check: 1 MiB cap, declared larger -> 413 before any byte is read.
    auto r = astrala::testing::http_request(app.port(), "POST", "/v1/anything", {},
                                            "Content-Length: 2000000\r\nContent-Type: application/json\r\n");
    CHECK_EQ(r.status, 413);
    CHECK_EQ(r.body, std::string(R"({"error":"Request body too large.","detail":"Request body too large."})"));
    CHECK_EQ(r.header("connection"), std::string("close"));
    CHECK_EQ(r.header("cache-control"), std::string("no-store"));
    CHECK_EQ(r.header("x-frame-options"), std::string("DENY"));
}

TEST(static_index_redirects) {
    TestApp app;
    REQUIRE(app.ok());
    auto r = app.get("/static/index.html");
    CHECK_EQ(r.status, 307);
    CHECK_EQ(r.header("location"), std::string("/"));
    auto s = app.get("/static/js/app.js", "Accept-Encoding: gzip\r\n");
    CHECK_EQ(s.status, 200);
    CHECK_EQ(s.header("content-encoding"), std::string("gzip"));
    CHECK_EQ(s.header("cache-control"), std::string("no-cache"));
    auto missing = app.get("/static/nope.js");
    CHECK_EQ(missing.status, 404);
}

TEST(shell_has_nonce_csp) {
    TestApp app;
    REQUIRE(app.ok());
    auto r = app.get("/", "Accept: text/html\r\n");
    CHECK_EQ(r.status, 200);
    const std::string csp = r.header("content-security-policy");
    const auto at = csp.find("'nonce-");
    REQUIRE(at != std::string::npos);
    const std::string nonce = csp.substr(at + 7, csp.find('\'', at + 7) - at - 7);
    CHECK(r.body.find(std::format("nonce=\"{}\"", nonce)) != std::string::npos);
    CHECK(r.body.find("id=\"bootstrap\"") != std::string::npos);
    CHECK_EQ(r.header("cache-control"), std::string("no-store"));
}

TEST(not_found_html_and_json) {
    TestApp app;
    REQUIRE(app.ok());
    auto html = app.get("/no/such/page", "Accept: text/html\r\n");
    CHECK_EQ(html.status, 404);
    CHECK(html.header("content-type").starts_with("text/html"));
    CHECK(html.body.find("There is nothing at this address.") != std::string::npos);
    auto api = app.get("/api/no-such-thing");
    CHECK_EQ(api.status, 404);
    CHECK_EQ(api.body, std::string(R"({"detail":"Not Found"})"));
}

TEST(validation_422_shapes) {
    TestApp app;
    REQUIRE(app.ok());
    auto bad = app.put("/api/settings", "{\"a\": ");
    CHECK_EQ(bad.status, 422);
    const Json d = bad.json()["detail"];
    REQUIRE(d.is_array());
    CHECK_EQ(d[0]["type"].str(), std::string("json_invalid"));
    CHECK_EQ(d[0]["loc"][0].str(), std::string("body"));
    auto list = app.put("/api/settings", "[1]");
    CHECK_EQ(list.status, 422);
    const Json ld = list.json();
    CHECK_EQ(ld["detail"][0]["type"].str(), std::string("dict_type"));
}

TEST(settings_roundtrip_and_filter) {
    TestApp app;
    REQUIRE(app.ok());
    auto r = app.put("/api/settings", R"({"temperature": 0.33, "nonsense": 1, "permission_mode": "evil", "retention_days": 5})");
    CHECK_EQ(r.status, 200);
    const Json j = r.json();
    CHECK_EQ(j["temperature"].double_or(0), 0.33);
    CHECK(!j.contains("nonsense"));
    CHECK_EQ(j["permission_mode"].str(), std::string("ask"));
    CHECK_EQ(j["retention_days"].int_or(0), 28);
    CHECK(!j.contains("hf_token"));
    CHECK_EQ(j["has_hf_token"].bool_or(true), false);
    CHECK_EQ(app.get("/api/settings").json()["temperature"].double_or(0), 0.33);
}

TEST(server_mode_sign_in_and_roles) {
    {
        TestApp anon({.mode = "server"});
        REQUIRE(anon.ok());
        auto api = anon.get("/api/status");
        CHECK_EQ(api.status, 401);
        CHECK_EQ(api.jstr("error"), std::string("Sign in first."));
        auto page = anon.get("/", "Accept: text/html\r\n");
        CHECK_EQ(page.status, 303);
        CHECK_EQ(page.header("location"), std::string("/login"));
        CHECK_EQ(anon.get("/healthz").status, 200);
    }
    {
        TestApp user({.mode = "server", .principal = person(astrala::app::Role::user)});
        REQUIRE(user.ok());
        CHECK_EQ(user.get("/api/status").status, 200);
        auto sec = user.get("/api/admin/security");
        CHECK_EQ(sec.status, 403);
        CHECK_EQ(sec.jstr("error"), std::string("Your account is not allowed to do this."));
        auto put = user.put("/api/settings", R"({"offline": true, "max_steps": 3})");
        CHECK_EQ(put.status, 403);
        CHECK_EQ(put.jstr("detail"), std::string("Only an administrator can change: max_steps, offline"));
        const Json s = user.get("/api/settings").json();
        CHECK(!s.contains("cwd"));
        CHECK(!s.contains("download_dir"));
        const Json st = user.get("/api/status").json();
        CHECK(!st.contains("features"));
    }
    {
        TestApp admin({.mode = "server", .principal = person(astrala::app::Role::admin)});
        REQUIRE(admin.ok());
        auto sec = admin.get("/api/admin/security");
        CHECK_EQ(sec.status, 200);
        CHECK(sec.json()["checks"].is_array());
        CHECK_EQ(sec.jstr("mode"), std::string("server"));
    }
}

TEST(https_only_behind_proxy) {
    Json proxies = Json::array();
    proxies.push_back("127.0.0.1");
    const Json cfg = server_cfg(Json::object({{"trusted_proxies", std::move(proxies)},
                                              {"public_url", "https://ai.example.com"}}));
    TestApp app({.mode = "server", .config = cfg, .principal = person(astrala::app::Role::user)});
    REQUIRE(app.ok());
    auto get = astrala::testing::http_request(app.port(), "GET", "/api/status?x=1", {},
                                              "X-Forwarded-Proto: http\r\nHost: ai.example.com\r\n", false);
    CHECK_EQ(get.status, 308);
    CHECK_EQ(get.header("location"), std::string("https://ai.example.com/api/status?x=1"));
    CHECK_EQ(get.header("cache-control"), std::string("no-store"));
    auto post = app.put("/api/settings", "{}", "X-Forwarded-Proto: http\r\n");
    CHECK_EQ(post.status, 403);
    CHECK_EQ(post.jstr("error"), std::string("HTTPS is required."));
    auto https = astrala::testing::http_request(app.port(), "GET", "/api/status", {},
                                                "Host: ai.example.com\r\nX-Forwarded-Proto: https\r\n", false);
    CHECK_EQ(https.status, 200);
    CHECK(https.header("strict-transport-security").starts_with("max-age="));
}

TEST(legacy_token_mode) {
    TestApp app({.token = std::string("sekret-token-1")});
    REQUIRE(app.ok());
    CHECK_EQ(app.get("/healthz").status, 200);
    auto no = app.get("/api/status");
    CHECK_EQ(no.status, 401);
    CHECK_EQ(no.body, std::string("{\"error\":\"Unauthorized. Open the link with ?token=\xe2\x80\xa6 printed at startup.\"}"));
    CHECK_EQ(app.get("/api/status", "Authorization: Bearer wrong\r\n").status, 401);
    CHECK_EQ(app.get("/api/status", "Authorization: Bearer sekret-token-1\r\n").status, 200);
    auto link = app.get("/?token=sekret-token-1");
    CHECK_EQ(link.status, 307);
    const std::string cookie = link.header("set-cookie");
    CHECK(cookie.find("astrala_token=sekret-token-1") != std::string::npos);
    CHECK(cookie.find("HttpOnly") != std::string::npos);
    CHECK_EQ(app.get("/api/status", "Cookie: astrala_token=sekret-token-1\r\n").status, 200);
}

TEST(routes_table_and_policy) {
    TestApp app({.listen = false});
    REQUIRE(app.ok());
    const Json rows = app.app().route_table();
    bool health = false, settings_put = false;
    for (const auto& r : rows.items()) {
        if (r["path"].str() == "/healthz") health = r["role"].str() == "public";
        if (r["path"].str() == "/api/settings" && r["method"].str() == "PUT") settings_put = r["role"].str() == "user";
        CHECK(r["method"].str() != "HEAD");
        // route_table.py's "explicit": whether a policy rule names the route. Every core route is classified.
        // (the role is looked up for the path with every {placeholder} filled in, never for the raw pattern).
        CHECK(r.contains("explicit"));
        CHECK(r["explicit"].is_bool());
        if (!r["explicit"].bool_or(false)) {
            std::fprintf(stderr, "route without an explicit policy rule: %s %s\n", r["method"].str().c_str(),
                         r["path"].str().c_str());
        }
        CHECK(r["explicit"].bool_or(false));
    }
    CHECK(health);
    CHECK(settings_put);
}

// ---------------------------------------------------------------- feature registration and SSE

namespace {

using namespace astrala::app;

constexpr PolicyRule kThingPolicy[] = {
    {methods(Method::get), R"(^/api/things(/|$))", Role::user},
    {methods(Method::post), R"(^/api/things/(stream|echo)$)", Role::user},
};
constexpr SchemaStep kThingSchema[] = {
    {"CREATE TABLE IF NOT EXISTS things (id TEXT PRIMARY KEY)", {}, {}, {}},
    {{}, "things", "colour", "TEXT DEFAULT ''"},
};

const Feature& things_feature() {
    static const Feature f{
        .name = "things", .order = 100, .policy = kThingPolicy, .schema = kThingSchema,
        .install = [](Routes& routes, Services&) -> astrala::Status {
            if (auto st = routes.post("/api/things/echo", [](Context& ctx) -> HandlerResult {
                    auto body = ctx.json_any();
                    if (!body) return std::unexpected(body.error());
                    return Reply(JsonReply{Json::object({{"ok", true}}), 200, {}});
                }); !st) return st;
            if (auto st = routes.get("/api/things/{n}", [](Context& ctx) -> HandlerResult {
                    auto n = ctx.path_int("n");
                    if (!n) return std::unexpected(n.error());
                    return Reply(JsonReply{Json::object({{"n", *n}}), 200, {}});
                }); !st) return st;
            return routes.add(methods(Method::post), "/api/things/stream", [](Context& ctx) -> HandlerResult {
                auto run = ctx.services().runs().start(RunSpec{"", ctx.me(), "test",
                    [](const EmitFn& emit, std::stop_token) -> astrala::Status {
                        (void)emit(Json::object({{"type", "text"}, {"text", "hi"}}));
                        (void)emit(Json::object({{"type", "done"}}));
                        return {};
                    }});
                if (!run) return std::unexpected(to_http_error(run.error()));
                return Reply(StreamReply{std::move(*run), {}, true});
            }, RouteOptions{.stream = true});
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    return f;
}

const Feature& broken_feature() {
    static const Feature f{
        .name = "broken", .order = 101, .policy = {}, .schema = {},
        .install = [](Routes& routes, Services&) -> astrala::Status {
            (void)routes.get("/api/broken", [](Context&) -> HandlerResult { return Reply(JsonReply{Json(), 200, {}}); });
            return astrala::fail("invalid", "boom");
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    return f;
}

}   // namespace

TEST(feature_install_policy_schema_and_rollback) {
    TestApp app({.features = {&things_feature(), &broken_feature()}});
    REQUIRE(app.ok());
    auto r = app.get("/api/things/7");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.body, std::string(R"({"n":7})"));
    auto bad = app.get("/api/things/x");
    CHECK_EQ(bad.status, 422);
    CHECK_EQ(app.get("/api/broken").status, 404);   // rolled back
    const Json st = app.get("/api/status").json();
    CHECK_EQ(st["features"]["loaded"][0].str(), std::string("things"));
    CHECK_EQ(st["features"]["errors"]["broken"].str(), std::string("install: boom"));
    CHECK(app.services().db().one("SELECT colour FROM things").has_value());
}

TEST(sse_stream_frames) {
    TestApp app({.features = {&things_feature()}});
    REQUIRE(app.ok());
    auto r = app.post("/api/things/stream", "{}");
    CHECK_EQ(r.status, 200);
    CHECK(r.header("content-type").starts_with("text/event-stream"));
    CHECK(r.body.find("data: {\"type\": \"start\", \"request_id\": \"") == 0);
    CHECK(r.body.find("data: {\"type\": \"text\", \"text\": \"hi\"}\n\n") != std::string::npos);
    CHECK(r.body.ends_with("data: {\"type\": \"done\"}\n\n"));
}

TEST(chunked_body_counted_while_read) {
    Json server = Json::object({{"allow_insecure_http", true}, {"max_body_mb", 1}, {"max_upload_mb", 1}});
    TestApp app({.features = {&things_feature()}, .mode = "server",
                 .config = Json::object({{"mode", "server"}, {"server", std::move(server)}}),
                 .principal = person(Role::user)});
    CHECK_EQ(app.error(), std::string());
    REQUIRE(app.ok());
    auto chunked = [](std::size_t total) {
        std::string out;
        const std::string piece(300000, ' ');
        std::size_t sent = 0;
        out += "1\r\n[\r\n";
        while (sent < total) {
            out += std::format("{:x}\r\n{}\r\n", piece.size(), piece);
            sent += piece.size();
        }
        out += "1\r\n]\r\n0\r\n\r\n";
        return out;
    };
    const std::string head = "Transfer-Encoding: chunked\r\nContent-Type: application/json\r\n";
    auto small = astrala::testing::http_request(app.port(), "POST", "/api/things/echo", chunked(600000), head);
    CHECK_EQ(small.status, 200);
    auto big = astrala::testing::http_request(app.port(), "POST", "/api/things/echo", chunked(1800000), head);
    CHECK_EQ(big.status, 413);
    CHECK_EQ(big.body, std::string(R"({"error":"Request body too large.","detail":"Request body too large."})"));
    // No route matches: the body is never read and the router's answer stands (Python: 404/405, not 413).
    auto none = astrala::testing::http_request(app.port(), "POST", "/v1/anything", chunked(1800000), head);
    CHECK_EQ(none.status, 404);
}

// Pen-test list .test-data/pentest/p2_guard.py (Python answers in out2/p2_guard.out): encoded separators are decoded
// for the policy lookup (as Python's guard sees scope["path"]) and never reach a handler.
TEST(encoded_separator_paths_match_python_guard) {
    struct Case {
        const char* target;
        int anon;
        int user;
    };
    // Python: 401/403, 401/403, 404/404, 405/405 (C++: 404, the flagged path never matches a route), 401/403.
    const Case cases[] = {{"/api/admin/users%2f", 401, 403},
                          {"/api/admin%2fusers", 401, 403},
                          {"/api/admin%2Fusers", 401, 403},
                          {"/static/..%2fapi/admin/users", 404, 404},
                          {"/api/pub/..%2fadmin/users", 404, 404},
                          {"/api/admin%5Cusers", 401, 403},
                          {"/api/admin/users%5c", 401, 403},
                          // Deliberate difference: dot segments are normalised before the guard (Python: 404/404).
                          {"/a/../api/admin/users", 401, 403}};
    Json server = Json::object({{"allow_insecure_http", true}});
    TestApp anon({.features = {&things_feature()}, .mode = "server",
                  .config = Json::object({{"mode", "server"}, {"server", server}})});
    TestApp user({.features = {&things_feature()}, .mode = "server",
                  .config = Json::object({{"mode", "server"}, {"server", server}}), .principal = person(Role::user)});
    TestApp admin({.features = {&things_feature()}, .mode = "server",
                   .config = Json::object({{"mode", "server"}, {"server", server}}), .principal = person(Role::admin)});
    REQUIRE(anon.ok() && user.ok() && admin.ok());
    for (const Case& c : cases) {
        const auto a = astrala::testing::http_request(anon.port(), "GET", c.target, "", "Accept: application/json\r\n");
        const auto u = astrala::testing::http_request(user.port(), "GET", c.target, "", "Accept: application/json\r\n");
        const auto m = astrala::testing::http_request(admin.port(), "GET", c.target, "", "Accept: application/json\r\n");
        if (a.status != c.anon || u.status != c.user || m.status != 404)
            std::fprintf(stderr, "  %s: anon %d user %d admin %d\n", c.target, a.status, u.status, m.status);
        CHECK_EQ(a.status, c.anon);
        CHECK_EQ(u.status, c.user);
        CHECK_EQ(m.status, 404);   // even an admin is never served a flagged path
    }
}

namespace {
constexpr PolicyRule kUploadPolicy[] = {{methods(Method::post), R"(^/api/upload/open$)", Role::public_},
                                        {methods(Method::post), R"(^/api/upload/mine$)", Role::user}};
const Feature& upload_feature() {
    static const Feature f{
        .name = "upload", .order = 100, .policy = kUploadPolicy, .schema = {},
        .install = [](Routes& routes, Services&) -> astrala::Status {
            const RouteOptions streaming{.stream = false, .max_body = 3 * 1024 * 1024, .streaming_body = true};
            auto handler = [](Context& ctx) -> HandlerResult {
                auto saved = ctx.body_to_file();
                if (!saved) return std::unexpected(saved.error());
                const bool exists = std::filesystem::exists(saved->temp_path);
                return Reply(JsonReply{Json::object({{"size", static_cast<std::int64_t>(saved->size)}, {"exists", exists}}), 200, {}});
            };
            if (auto st = routes.post("/api/upload/open", handler, streaming); !st) return st;
            return routes.post("/api/upload/mine", handler, streaming);
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    return f;
}
std::string chunked_body(std::size_t total) {
    std::string out;
    const std::string piece(256 * 1024, 'x');
    for (std::size_t sent = 0; sent < total; sent += piece.size()) out += std::format("{:x}\r\n{}\r\n", piece.size(), piece);
    return out + "0\r\n\r\n";
}
}   // namespace

// A streaming route: min(caller's cap, route's max_body) while reading; the anonymous 1 MB cap holds whenever no
// credential checks out, even with a cookie header.
TEST(streaming_route_caps_while_reading) {
    Json server = Json::object({{"allow_insecure_http", true}, {"max_body_mb", 4}, {"max_upload_mb", 4}});
    const Json cfg = Json::object({{"mode", "server"}, {"server", server}});
    TestApp user({.features = {&upload_feature()}, .mode = "server", .config = cfg, .principal = person(Role::user)});
    TestApp anon({.features = {&upload_feature()}, .mode = "server", .config = cfg});
    REQUIRE(user.ok() && anon.ok());
    const std::string te = "Transfer-Encoding: chunked\r\nContent-Type: application/octet-stream\r\nCookie: astrala_session=x\r\n";
    auto ok = astrala::testing::http_request(user.port(), "POST", "/api/upload/mine", chunked_body(2560 * 1024), te);
    CHECK_EQ(ok.status, 200);
    CHECK_EQ(ok.json()["size"].int_or(0), std::int64_t{2560 * 1024});
    CHECK(ok.json()["exists"].bool_or(false));
    auto over_route = astrala::testing::http_request(user.port(), "POST", "/api/upload/mine", chunked_body(3584 * 1024), te);
    CHECK_EQ(over_route.status, 413);
    CHECK_EQ(over_route.body, std::string(R"({"error":"Request body too large.","detail":"Request body too large."})"));
    auto declared = astrala::testing::http_request(user.port(), "POST", "/api/upload/mine", std::string(3584 * 1024, 'x'),
                                                   "Content-Type: application/octet-stream\r\n");
    CHECK_EQ(declared.status, 413);
    // Anonymous (and a cookie that does not check out): the 1 MB cap, before any credential is known.
    const std::string anon_te = "Transfer-Encoding: chunked\r\nContent-Type: application/octet-stream\r\n";
    CHECK_EQ(astrala::testing::http_request(anon.port(), "POST", "/api/upload/open", chunked_body(512 * 1024), anon_te).status, 200);
    CHECK_EQ(astrala::testing::http_request(anon.port(), "POST", "/api/upload/open", chunked_body(1536 * 1024), anon_te).status, 413);
    CHECK_EQ(astrala::testing::http_request(anon.port(), "POST", "/api/upload/open", chunked_body(1536 * 1024), te).status, 413);
    CHECK_EQ(astrala::testing::http_request(anon.port(), "POST", "/api/upload/mine", chunked_body(1536 * 1024), te).status, 401);
    // Nothing is left in the upload folder after the requests.
    std::size_t left = 0;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(user.services().paths().runtime + "/uploads-tmp", ec)) left += e.is_regular_file() ? 1 : 0;
    CHECK_EQ(left, std::size_t{0});
}

// The guard's policy lookup and the router decide on the same string (Request::path(): percent-decoded per segment,
// then "." / ".." / empty segments resolved by http::normalize_path_flagged). Path shapes from the lead's list, sent
// anonymously, as a user and as an admin in server mode, over real feature routes (feat_chats, feat_dataops when
// built) and stand-ins with feat_auth's admin route templates (feat_auth itself would replace the test sign-in).
#if ASTRALA_HAVE_CHATS
astrala::app::FeatureSet astrala_features_chats();
#endif
#if ASTRALA_HAVE_DATAOPS
const astrala::app::Feature& astrala_feature_dataops();
#endif
namespace {
const Feature& auth_shapes_feature() {
    static const Feature f{
        .name = "auth_shapes", .order = 100, .policy = {}, .schema = {},
        .install = [](Routes& routes, Services&) -> astrala::Status {
            auto ok = [](Context&) -> HandlerResult { return Reply(JsonReply{Json::object({{"ran", true}}), 200, {}}); };
            for (const char* t : {"/api/admin/users", "/api/admin/users/{user_id}", "/api/pub/{agent_id}", "/api/pub/{agent_id}/info"}) {
                if (auto st = routes.get(t, ok); !st) return st;
            }
            return routes.put("/api/admin/users/{user_id}", ok);
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    return f;
}
}   // namespace

TEST(guard_and_router_decide_on_one_path) {
    std::vector<const Feature*> features = {&auth_shapes_feature()};
#if ASTRALA_HAVE_CHATS
    for (const Feature* f : astrala_features_chats()) features.push_back(f);
#endif
#if ASTRALA_HAVE_DATAOPS
    features.push_back(&astrala_feature_dataops());
#endif
    const char* shapes[] = {"/api/chats/..", "/api/chats/../admin/users", "/api/pub/../admin/users",
                            "/api/admin/users/../../pub/x", "/api/pub/x/../../admin/users", "/api/chats/%2e%2e/admin/users",
                            "/api/chats/.%2e/admin/users", "/api//admin/users", "/api/admin/users/", "/api/admin/./users",
                            "//api/admin/users", "/api/admin/users;x=1", "/API/admin/users", "/api/admin/users%00",
                            "/api/admin%2fusers", "/api/admin/users/.", "/api/admin/users/%2e", "/api/admin/users/%2e%2e",
                            "/api/pub/./info", "/api/pub/%2e/info", "/api/chats/%2E", "/api/dataops/backups/..%2Fconfig.json"};
    const Json cfg = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    std::mutex m;
    std::vector<astrala::app::GuardTrace> traces;   // guarded by m
    astrala::app::set_guard_trace([&](const astrala::app::GuardTrace& t) {
        std::lock_guard lock(m);
        traces.push_back(t);
    });
    std::string table = "\n  shape | anon | user | admin | handler (admin)\n";
    {
        TestApp anon({.features = features, .mode = "server", .config = cfg, .name = "shapes_anon"});
        TestApp user({.features = features, .mode = "server", .config = cfg, .principal = person(Role::user), .name = "shapes_user"});
        TestApp admin({.features = features, .mode = "server", .config = cfg, .principal = person(Role::admin), .name = "shapes_admin"});
        REQUIRE(anon.ok() && user.ok() && admin.ok());
        for (const char* shape : shapes) {
            int st[3] = {};
            std::string ran;
            int i = 0;
            for (TestApp* a : {&anon, &user, &admin}) {
                {
                    std::lock_guard lock(m);
                    traces.clear();
                }
                st[i++] = astrala::testing::http_request(a->port(), "GET", shape, "", "Accept: application/json\r\n").status;
                // Item 32: the same shape dispatched in-process as the same principal goes through the same guard
                // and router; its traces join the HTTP ones in the one-path check below.
                if (a != &anon) {
                    const int via_dispatch = [&] {
                        auto d = a->services().dispatch(person(a == &user ? Role::user : Role::admin), "GET", shape);
                        return d ? d->status : d.error().status;
                    }();
                    CHECK_EQ(via_dispatch, st[i - 1]);
                }
                std::lock_guard lock(m);
                for (const auto& t : traces) {
                    CHECK_EQ(t.policy_path, t.router_path);   // one string for both decisions
                    for (const auto& [k, v] : t.params) {
                        if (v == "." || v == "..") ::astrala::test::report("param bound to dot segment", std::format("{} {}={}", shape, k, v), std::source_location::current());
                    }
                    if (!t.route_pattern.empty()) {
                        // The handler ran under the row the guard applied to the very string it was routed on.
                        CHECK(t.need == admin.services().policy().required_role("GET", t.router_path));
                        if (a == &admin) ran = t.route_pattern + " <- " + t.router_path;
                    }
                }
            }
            table += std::format("  {} | {} | {} | {} | {}\n", shape, st[0], st[1], st[2], ran.empty() ? "-" : ran);
        }
    }
    astrala::app::set_guard_trace({});
    std::fputs(table.c_str(), stderr);
}

// Item 22: a feature ports _v1_principal's --token rule from request_flags(ctx).token_mode / token_ok and checks a
// value with access_token_matches (the token itself is never handed out).
namespace {
constexpr PolicyRule kTokenProbePolicy[] = {{methods(Method::get), R"(^/v1/probe$)", Role::public_}};
const Feature& token_probe_feature() {
    static const Feature f{
        .name = "token_probe", .order = 100, .policy = kTokenProbePolicy, .schema = {},
        .install = [](Routes& routes, Services&) -> astrala::Status {
            return routes.get("/v1/probe", [](Context& ctx) -> HandlerResult {
                const auto flags = astrala::app::request_flags(ctx);
                if (flags.token_mode && !flags.token_ok)
                    return std::unexpected(HttpError{401, Json("Send the access token as a Bearer token."), {}});
                const std::string tried(ctx.header("x-try").value_or(""));
                return Reply(JsonReply{Json::object({{"mode", flags.token_mode}, {"ok", flags.token_ok},
                                                     {"matches", astrala::app::access_token_matches(ctx, tried)}}), 200, {}});
            });
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    return f;
}
}   // namespace

TEST(access_token_mode_for_features) {
    {
        TestApp app({.features = {&token_probe_feature()}, .token = std::string("sekret-token-1"), .name = "tok_on"});
        REQUIRE(app.ok());
        auto no = app.get("/v1/probe");   // /v1 passes the middleware (published agents' web keys); the handler refuses
        CHECK_EQ(no.status, 401);
        CHECK_EQ(no.jstr("detail"), std::string("Send the access token as a Bearer token."));
        auto yes = app.get("/v1/probe", "Authorization: Bearer sekret-token-1\r\nX-Try: sekret-token-1\r\n");
        CHECK_EQ(yes.status, 200);
        CHECK(yes.json()["mode"].bool_or(false) && yes.json()["ok"].bool_or(false) && yes.json()["matches"].bool_or(false));
        auto wrong = app.get("/v1/probe", "Authorization: Bearer sekret-token-1\r\nX-Try: sekret-token-2\r\n");
        CHECK(!wrong.json()["matches"].bool_or(true));
        CHECK(yes.body.find("sekret") == std::string::npos);
    }
    {
        TestApp app({.features = {&token_probe_feature()}, .name = "tok_off"});
        REQUIRE(app.ok());
        auto r = app.get("/v1/probe", "X-Try: anything\r\n");
        CHECK_EQ(r.status, 200);
        CHECK(!r.json()["mode"].bool_or(true) && !r.json()["matches"].bool_or(true));
    }
}
