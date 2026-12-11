// Port of tests/unit/test_lanserve.py and tests/unit/test_lanserve_app.py (astrala/lanserve.py) onto
// feat_publish::lan (builder port-u2). Ports 18971-18973 only.
// Shape differences (the C++ gate is a pure function over an http::Request, not an ASGI middleware):
//  - Python's 404 / 403 / 401 are Verdict::not_found / bad_host / need_web_key; "the inner app saw nothing" is
//    "the verdict is not pass" (the LAN router answers before any handler on any other verdict).
//  - A raw target that differs from the decoded path is built by giving the synthetic request the raw target;
//    Python's root_path / missing raw_path have no counterpart (the C++ server always has the raw target).
//  - A target the HTTP parser itself refuses (embedded NUL) never reaches the gate: counted as refused.
//  - Python's install_hooks(security, auth) wrapping is CoreLanGate (host verdict) plus LanContext (no principal).
#include <algorithm>
#include <format>

#include "astrala/app/pipeline.hpp"
#include "astrala/feat_publish/lanserve.hpp"
#include "astrala/http/request.hpp"
#include "fakes.hpp"
#include "test.hpp"

using namespace astrala;
using namespace pubtest;
using namespace astrala::feat_publish;

namespace {

constexpr std::uint16_t kPort = 8790;
const std::string kSlug = "shop-helper";
const std::string kCid = "c_" + std::string(30, 'A');
const std::string kHost = std::format("192.168.1.20:{}", kPort);
const std::string kWebKey = "wk_aaaaaaaaaaaa_" + std::string(40, 'b');

lan::HostPolicy policy() { return lan::HostPolicy(kPort, {"192.168.1.20", "mac.local"}); }

using HeaderList = std::vector<std::pair<std::string, std::string>>;

// nullopt: the HTTP layer refused the request before the gate.
std::optional<http::Request> request(std::string_view method, std::string_view target, std::optional<std::string> host = kHost,
                                     const HeaderList& extra = {}) {
    http::Headers h;
    if (host) (void)h.add("Host", *host);
    for (const auto& [k, v] : extra) (void)h.add(k, v);
    auto r = http::Request::synthetic(method, target, std::move(h));
    if (!r) return std::nullopt;
    return std::move(*r);
}

std::optional<lan::Verdict> verdict(std::string_view method, std::string_view target, std::optional<std::string> host = kHost,
                                    const HeaderList& extra = {}) {
    const auto p = policy();
    auto r = request(method, target, std::move(host), extra);
    if (!r) return std::nullopt;
    return lan::gate(*r, p);
}

bool is(std::optional<lan::Verdict> v, lan::Verdict want) { return v && *v == want; }
// 404 before the app (or refused by the parser).
bool not_found(std::optional<lan::Verdict> v) { return !v || *v == lan::Verdict::not_found; }

testing::HttpReply on(std::uint16_t port, std::string_view method, std::string_view target, std::string_view host,
                      std::string_view extra = {}, std::string_view body = {}) {
    std::string head = std::format("Host: {}\r\n", host);
    head += extra;
    if (!body.empty()) head += "Content-Type: application/json\r\n";
    return testing::http_request(port, method, target, body, head, false);
}

}   // namespace

TEST(lanserve_published_surface_passes_and_is_marked) {
    const std::vector<std::pair<std::string, std::string>> allowed = {
        {"GET", "/a/" + kSlug}, {"HEAD", "/a/" + kSlug}, {"GET", "/embed/" + kSlug}, {"GET", "/healthz"},
        {"GET", "/icons/" + std::string(32, 'a') + ".png"}, {"GET", "/icons/" + std::string(32, '0') + "-64.png"},
        {"GET", "/favicon.ico"}, {"GET", "/static/js/pub-chat.js"}, {"GET", "/static/css/tokens.css"}, {"GET", "/static/widget.js"},
        {"POST", "/api/pub/session"}, {"POST", "/api/pub/chat"}, {"POST", "/api/pub/feedback"}, {"GET", "/api/pub/agent"},
        {"GET", "/api/pub/conversations/" + kCid}, {"OPTIONS", "/api/pub/chat"}, {"OPTIONS", "/v1/chat/completions"}};
    for (const auto& [m, p] : allowed) {
        const bool pass = is(verdict(m, p), lan::Verdict::pass);
        CHECK_EQ(std::format("{} {} {}", m, p, pass), std::format("{} {} true", m, p));
    }
}

TEST(lanserve_everything_else_is_404) {
    const std::vector<std::string> denied = {
        "/", "/index.html", "/api/status", "/api/chats", "/api/settings", "/api/lanserve", "/api/publish/x", "/api/agents",
        "/api/admin/users", "/v1/models", "/v1/embeddings", "/ollama/api/tags", "/auth/login", "/login", "/readyz",
        "/static/js/app.js", "/static/index.html", "/static/js/settings.js", "/static/", "/static", "/static/vendor/fonts/icons.txt",
        "//api/status", "//a/" + kSlug, "/a//" + kSlug, "/a/" + kSlug + "/", "/a/" + kSlug + ".", "/a/" + kSlug + "/..",
        "/a/../api/status", "/a/%2e%2e/api/status", "/static/js/../../server.py", "/static/js/./pub-chat.js",
        "/A/" + kSlug, "/API/pub/chat", "/Static/widget.js", "/static/JS/pub-chat.js", "/HEALTHZ", "/healthz.",
        "/healthz/", "/a/SHOP-helper", "/a/ab", "/a/-bad-", "/embed/" + kSlug + "/x", "/api/pub/chat/", "/api/pub/agent.",
        "/api/pub/conversations/../../api/chats", "/api/pub/conversations/x", "/icons/../server.py", "/icons/abc.png",
        "/v1/chat/completions/", "/v1//chat/completions", "/a/" + kSlug + std::string(1, '\0'), "/a/" + kSlug + "%00"};
    for (const auto& p : denied) {
        for (const char* m : {"GET", "POST", "HEAD", "OPTIONS", "PUT", "DELETE"}) {
            const bool nf = not_found(verdict(m, p, kHost, {{"authorization", "Bearer " + kWebKey}}));
            CHECK_EQ(std::format("{} {} {}", m, p, nf), std::format("{} {} true", m, p));
        }
    }
}

TEST(lanserve_wrong_methods_are_404) {
    const std::vector<std::pair<std::string, std::string>> wrong = {
        {"POST", "/a/" + kSlug}, {"DELETE", "/api/pub/chat"}, {"GET", "/api/pub/chat"}, {"PUT", "/api/pub/feedback"},
        {"GET", "/v1/chat/completions"}, {"POST", "/healthz"}, {"POST", "/static/widget.js"}, {"TRACE", "/a/" + kSlug},
        {"get", "/a/" + kSlug}};
    for (const auto& [m, p] : wrong) CHECK(not_found(verdict(m, p)));
}

TEST(lanserve_raw_path_must_match_the_decoded_path) {
    CHECK(not_found(verdict("GET", "/a/%73hop-helper")));
    CHECK(not_found(verdict("GET", "/a/..%2fapi/status")));
    CHECK(not_found(verdict("POST", "/api/pub%2fchat")));
    // absolute-URI request line: the raw target differs from the path
    CHECK(not_found(verdict("GET", "http://evil.example/a/" + kSlug)));
    CHECK(not_found(verdict("GET", "http://192.168.1.20:8790/api/status")));
    CHECK(is(verdict("GET", "/a/" + kSlug), lan::Verdict::pass));
}

TEST(lanserve_host_header_validation) {
    const std::vector<std::pair<std::string, bool>> cases = {
        {kHost, true}, {"mac.local:8790", true}, {"MAC.LOCAL:8790", true}, {"mac.local.:8790", true},
        {"192.168.1.20", false}, {"192.168.1.20:80", false}, {"192.168.1.20:8080", false}, {"192.168.1.21:8790", false},
        {"evil.example:8790", false}, {"192.168.1.20.evil.example:8790", false}, {"localhost:8790", false},
        {"127.0.0.1:8790", false}, {"[::1]:8790", false}, {"", false}, {"mac.local:8790:1", false}, {"mac.local:abc", false},
        {"mac.local:8790/", false}, {"mac local:8790", false}, {"user@mac.local:8790", false}, {"mac.local..:8790", false}};
    for (const auto& [h, ok] : cases) {
        const auto v = verdict("GET", "/a/" + kSlug, h);
        const bool good = is(v, lan::Verdict::pass);
        const bool bad = is(v, lan::Verdict::bad_host) || (!v && !ok);   // the HTTP layer may refuse a malformed value
        CHECK_EQ(std::format("{}: {} {}", h, good, bad), std::format("{}: {} {}", h, ok, !ok));
    }
}

TEST(lanserve_missing_or_duplicate_host_is_refused) {
    CHECK(is(verdict("GET", "/a/" + kSlug, std::nullopt), lan::Verdict::bad_host));
    CHECK(is(verdict("GET", "/a/" + kSlug, kHost, {{"host", "mac.local:8790"}}), lan::Verdict::bad_host));
}

TEST(lanserve_names_for_all_interfaces_and_a_single_address) {
    Json addrs = Json::array();
    addrs.push_back(Json::object({{"ip", "192.168.1.20"}, {"iface", "en0"}}));
    addrs.push_back(Json::object({{"ip", "10.0.0.7"}, {"iface", "en1"}}));
    Json extra = Json::array();
    for (const char* e : {"kiosk.lan", "Bad Name", "*"}) extra.push_back(e);
    CHECK(lan::host_names("all", extra, addrs, std::string("mac.local")) ==
          (std::set<std::string>{"192.168.1.20", "10.0.0.7", "127.0.0.1", "localhost", "mac.local", "kiosk.lan"}));
    CHECK(lan::host_names("10.0.0.7", Json::array(), addrs, std::string("mac.local")) == (std::set<std::string>{"10.0.0.7", "mac.local"}));
    CHECK(lan::host_names("127.0.0.1", Json::array(), addrs, std::nullopt) == (std::set<std::string>{"127.0.0.1", "localhost"}));
    CHECK_EQ(lan::clean_name(Json("Kiosk.LAN.")).value_or("null"), std::string("kiosk.lan"));
    CHECK(!lan::clean_name(Json("999.1.1.1")));
    CHECK(!lan::clean_name(Json("a b")));
    CHECK(!lan::clean_name(Json("localhost")));
    CHECK(!lan::clean_name(Json(std::string(300, 'x'))));
    CHECK(!lan::clean_name(Json(5)));
}

TEST(lanserve_credentials_are_sanitised) {
    // what the handler sees = the headers header_dropped() keeps (LanContext::header / the gate's kept copy)
    const HeaderList first = {{"cookie", "astrala_token=secret"}, {"x-api-key", "ak_owner"}, {"x-forwarded-for", "127.0.0.1"},
                              {"x-forwarded-host", "localhost"}, {"forwarded", "for=127.0.0.1"}, {"x-real-ip", "127.0.0.1"},
                              {"authorization", "Bearer " + kWebKey}, {"origin", "http://192.168.1.20:8790"}, {"host", kHost}};
    std::set<std::string> kept;
    for (const auto& [k, v] : first)
        if (!lan::header_dropped(k, v)) kept.insert(k);
    CHECK(kept == (std::set<std::string>{"host", "authorization", "origin"}));
    CHECK(lan::header_dropped("authorization", "Bearer ak_personal_key_123456"));   // personal API keys never pass
    CHECK(lan::header_dropped("x-astrala-key", "ak_x123456789"));
    CHECK(!lan::header_dropped("authorization", "Bearer wb_eyJrIjoiYWJjIn0.sig"));    // the page bootstrap token passes
}

TEST(lanserve_openai_route_needs_a_web_key_here) {
    CHECK(is(verdict("POST", "/v1/chat/completions"), lan::Verdict::need_web_key));
    CHECK(is(verdict("POST", "/v1/chat/completions", kHost, {{"authorization", "Bearer ak_owner_key_12345"}}), lan::Verdict::need_web_key));
    CHECK(is(verdict("POST", "/v1/chat/completions", kHost, {{"authorization", "Basic d2s6eA=="}}), lan::Verdict::need_web_key));
    CHECK(is(verdict("POST", "/v1/chat/completions", kHost, {{"authorization", "Bearer " + kWebKey}}), lan::Verdict::pass));
    CHECK(is(verdict("POST", "/v1/chat/completions", kHost, {{"x-astrala-key", kWebKey}}), lan::Verdict::pass));
}

TEST(lanserve_allow_list_text_lists_every_rule) {
    std::string text;
    for (const Json& line : lan::allow_list().items()) text += std::string(line.string_or("")) + "\n";
    CHECK(text.find("/api/pub/") != std::string::npos);
    CHECK(text.find("/v1/chat/completions") != std::string::npos);
    CHECK(text.find("/static/js/pub-chat.js") != std::string::npos);
    // len(allow_list()) == len(ROUTES) + len(STATIC_FILES): compared with Python's list in lan_helpers_match_python
}

TEST(lanserve_hooks_use_the_gate_host_verdict_for_lan_requests) {
    // test_hooks_make_a_lan_request_nobody_and_use_the_gate_host_verdict + test_host_check_uses_the_gate_verdict_only_for_lan_requests
    auto p = std::make_shared<lan::HostPolicy>(kPort, std::set<std::string>{"192.168.1.20", "mac.local"});
    lan::CoreLanGate g(p);
    auto good = request("GET", "/a/" + kSlug);
    auto bad = request("GET", "/a/" + kSlug, "evil.example:8790");
    REQUIRE(good && bad);
    CHECK(g.host_ok(*good));
    CHECK(!g.host_ok(*bad));
    lan::CoreLanGate none(nullptr);
    CHECK(!none.host_ok(*good));   // no policy: every LAN request refused
    // loopback listener: loopback names only (security.host_allowed), never the LAN names
    World w("lan-ported-host", "local");
    REQUIRE(w.app->ok());
    const auto& cfg = w.app->services().config();
    CHECK(!app::security::host_allowed(*good, cfg));
    auto loop = request("GET", "/a/" + kSlug, "127.0.0.1:8080");
    REQUIRE(loop.has_value());
    CHECK(app::security::host_allowed(*loop, cfg));
}

TEST(lanserve_listener_starts_stops_reports_a_busy_port_and_body_limit) {
    constexpr std::uint16_t port = 18971;
    World w("lan-ported-listener");
    REQUIRE(w.app->ok());
    (void)w.app->post("/api/publish/ag_a/publish", "{}");
    const std::string secret = w.app->post("/api/publish/ag_a/keys", "{}").json()["secret"].str();
    (void)w.app->post("/api/publish/ag_a/keys", R"({"kind":"page"})");
    auto api = w.app->services().find<PublishApi>();
    REQUIRE(api != nullptr);
    lan::LanServer srv(api);
    srv.set_address_source([] { return std::pair<Json, std::optional<std::string>>(Json::array(), std::nullopt); });
    REQUIRE(srv.start("127.0.0.1", port, {}, w.app->services()).has_value());
    CHECK(srv.running());
    CHECK(srv.bound() == (std::optional<std::pair<std::string, std::uint16_t>>{{"127.0.0.1", port}}));
    const std::string h = std::format("127.0.0.1:{}", port);
    CHECK_EQ(on(port, "GET", "/a/" + kSlug, h).status, 200);
    CHECK_EQ(on(port, "GET", "/api/status", h).status, 404);
    CHECK_EQ(on(port, "GET", "/a/" + kSlug, "evil.example").status, 403);
    // test_body_limit_applies_before_the_app (BODY_LIMIT 512 KiB here)
    const std::string big(static_cast<std::size_t>(lan::kBodyLimit) + 4096, 'x');
    // C++ answers a request without a key 401 before reading any body (Python: 413 first); with a key the cap is 413.
    const int anon = on(port, "POST", "/api/pub/chat", h, "", big).status;
    CHECK(anon == 413 || anon == 401);
    CHECK_EQ(on(port, "POST", "/api/pub/chat", h, std::format("Authorization: Bearer {}\r\n", secret), big).status, 413);
    // a second listener on the same port: a clear error, nothing else breaks
    lan::LanServer other(api);
    other.set_address_source([] { return std::pair<Json, std::optional<std::string>>(Json::array(), std::nullopt); });
    auto busy = other.start("127.0.0.1", port, {}, w.app->services());
    REQUIRE(!busy.has_value());
    CHECK(busy.error().message.find("already in use") != std::string::npos);
    CHECK(srv.running());
    srv.stop();
    CHECK(!srv.running());
    CHECK_EQ(testing::http_request(port, "GET", "/healthz").status, 0);
    // start again on the same port right away (restart after a toggle)
    REQUIRE(srv.start("127.0.0.1", port, {}, w.app->services()).has_value());
    CHECK(srv.running());
    srv.stop();
}

// tests/unit/test_lanserve_app.py

TEST(lanserve_app_a_lan_request_is_never_the_local_owner) {
    constexpr std::uint16_t port = 18972;
    World w("lan-ported-owner", "local");
    REQUIRE(w.app->ok());
    CHECK(!w.app->services().config().is_server());
    auto api = w.app->services().find<PublishApi>();
    REQUIRE(api != nullptr);
    lan::LanServer srv(api);
    srv.set_address_source([] { return std::pair<Json, std::optional<std::string>>(Json::array(), std::nullopt); });
    REQUIRE(srv.start("127.0.0.1", port, {}, w.app->services()).has_value());
    const std::string h = std::format("127.0.0.1:{}", port);
    CHECK_EQ(w.app->get("/api/lanserve").status, 200);                 // loopback: the owner shortcut still applies
    CHECK_EQ(on(port, "GET", "/api/pub/agent", h).status, 401);         // LAN listener: nobody
    srv.stop();
}

TEST(lanserve_app_gate_in_front_of_the_real_app) {
    constexpr std::uint16_t port = 18973;
    World w("lan-ported-gate", "local");
    REQUIRE(w.app->ok());
    auto api = w.app->services().find<PublishApi>();
    REQUIRE(api != nullptr);
    lan::LanServer srv(api);
    srv.set_address_source([] { return std::pair<Json, std::optional<std::string>>(Json::array(), std::nullopt); });
    REQUIRE(srv.start("127.0.0.1", port, {"testserver"}, w.app->services()).has_value());
    const std::string h = std::format("testserver:{}", port);
    auto health = on(port, "GET", "/healthz", h);
    CHECK_EQ(health.status, 200);
    CHECK(health.json() == Json::object({{"ok", true}}));
    for (const char* p : {"/", "/api/status", "/api/chats", "/api/lanserve", "/v1/models", "/static/js/app.js", "/a/../api/status",
                          "/a/%2e%2e/api/status", "//api/status", "/API/status", "/static/js/../js/app.js"}) {
        const int s = on(port, "GET", p, h).status;
        CHECK_EQ(std::format("{} {}", p, s), std::format("{} 404", p));
    }
    CHECK_EQ(on(port, "PUT", "/api/lanserve", h, "", R"({"enabled":false})").status, 404);
    CHECK_EQ(on(port, "GET", "/static/widget.js", h).status, 200);
    CHECK_EQ(on(port, "POST", "/v1/chat/completions", h, "", "{}").status, 401);
    CHECK_EQ(on(port, "GET", "/healthz", "evil.example").status, 403);
    srv.stop();
}
