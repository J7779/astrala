// The LAN listener (astrala/lanserve.py): only the published surface exists there, everything else is 404 before
// any handler, Host checked, credentials other than web keys removed, the main port never reachable through it.
// Ports 18950-18999 only.
#include "astrala/feat_publish/lanserve.hpp"
#include "astrala/http/request.hpp"
#include "fakes.hpp"
#include "test.hpp"

using namespace astrala;
using namespace pubtest;
using namespace astrala::feat_publish;

namespace {

constexpr std::uint16_t kLanPort = 18951;

testing::HttpReply on_lan(std::string_view method, std::string_view target, std::string_view host, std::string_view extra = {},
                       std::string_view body = {}) {
    std::string head = host.empty() ? std::string() : std::format("Host: {}\r\n", host);
    head += extra;
    if (!body.empty()) head += "Content-Type: application/json\r\n";
    return testing::http_request(kLanPort, method, target, body, head, false);
}

std::string host() { return std::format("kiosk.lan:{}", kLanPort); }

}   // namespace

TEST(gate_is_deny_by_default) {
    lan::HostPolicy policy(kLanPort, {"kiosk.lan"});
    const auto verdict = [&](std::string_view method, std::string_view target, std::string hostv, std::string extra = "") {
        http::Headers h;
        if (!hostv.empty()) (void)h.add("Host", hostv);
        if (!extra.empty()) (void)h.add("Authorization", extra);
        auto r = http::Request::synthetic(method, target, std::move(h));
        return r ? lan::gate(*r, policy) : lan::Verdict::not_found;
    };
    const std::string h = host();
    CHECK(verdict("GET", "/healthz", h) == lan::Verdict::pass);
    CHECK(verdict("GET", "/api/status", h) == lan::Verdict::not_found);
    CHECK(verdict("GET", "/api/publish/ag_a", h) == lan::Verdict::not_found);
    CHECK(verdict("GET", "/a/shop-helper/", h) == lan::Verdict::not_found);
    CHECK(verdict("GET", "/a/shop%2Dhelper", h) == lan::Verdict::not_found);     // encoded: raw target must match
    CHECK(verdict("GET", "/static/../a/shop-helper", h) == lan::Verdict::not_found);
    CHECK(verdict("GET", "//a/shop-helper", h) == lan::Verdict::not_found);
    CHECK(verdict("get", "/healthz", h) == lan::Verdict::not_found);
    CHECK(verdict("GET", "/static/js/app.js", h) == lan::Verdict::not_found);
    CHECK(verdict("GET", "/healthz", "evil.example:18951") == lan::Verdict::bad_host);
    CHECK(verdict("GET", "/healthz", "kiosk.lan:8080") == lan::Verdict::bad_host);
    CHECK(verdict("GET", "/healthz", "") == lan::Verdict::bad_host);
    CHECK(verdict("POST", "/v1/chat/completions", h) == lan::Verdict::need_web_key);
    CHECK(verdict("POST", "/v1/chat/completions", h, "Bearer ak_personal_key_123456") == lan::Verdict::need_web_key);
    CHECK(verdict("POST", "/v1/chat/completions", h, "Bearer wk_aaaaaaaaaaaa_bbbbbbbbbbbb") == lan::Verdict::pass);
    CHECK(lan::header_dropped("cookie", "a=b"));
    CHECK(lan::header_dropped("x-forwarded-for", "1.2.3.4"));
    CHECK(lan::header_dropped("authorization", "Bearer ak_personal"));
    CHECK(!lan::header_dropped("authorization", "Bearer ws_abcdefghij"));
}

TEST(lan_listener_serves_only_the_published_surface) {
    World w("lan");
    REQUIRE(w.app->ok());
    (void)w.app->post("/api/publish/ag_a/publish", "{}");
    const std::string secret = w.app->post("/api/publish/ag_a/keys", "{}").json()["secret"].str();
    (void)w.app->post("/api/publish/ag_a/keys", R"({"kind":"page"})");
    auto api = w.app->services().find<PublishApi>();
    REQUIRE(api != nullptr);
    lan::LanServer server(api);
    server.set_address_source([] { return std::pair<Json, std::optional<std::string>>(Json::array(), std::string("mac.local")); });
    auto st = server.start("127.0.0.1", kLanPort, {"kiosk.lan"}, w.app->services());
    REQUIRE(st.has_value());
    CHECK(server.running());
    CHECK_EQ(on_lan("GET", "/healthz", host()).status, 200);
    CHECK_EQ(on_lan("GET", "/healthz", std::format("localhost:{}", kLanPort)).status, 200);
    CHECK_EQ(on_lan("GET", "/healthz", std::format("mac.local:{}", kLanPort)).status, 200);
    CHECK_EQ(on_lan("GET", "/healthz", "evil.example").status, 403);
    // the main app's routes do not exist here
    for (const char* p : {"/api/status", "/api/publish/ag_a", "/api/lanserve", "/", "/static/js/app.js", "/readyz", "/api/chats"}) {
        auto r = on_lan("GET", p, host());
        CHECK_EQ(std::string(p) + " " + std::to_string(r.status), std::string(p) + " 404");
    }
    CHECK_EQ(on_lan("POST", "/api/publish/ag_a/keys", host(), "", "{}").status, 404);
    // the published surface works
    CHECK_EQ(on_lan("GET", "/a/shop-helper", host()).status, 200);
    auto agent = on_lan("GET", "/api/pub/agent", host(), std::format("Authorization: Bearer {}\r\n", secret));
    CHECK_EQ(agent.status, 200);
    CHECK(agent.body.find("SECRET-INSTRUCTIONS") == std::string::npos);
    auto chat = on_lan("POST", "/api/pub/chat", host(), std::format("Authorization: Bearer {}\r\n", secret), R"({"message":"hi","stream":false})");
    CHECK_EQ(chat.status, 200);
    auto streamed = on_lan("POST", "/api/pub/chat", host(), std::format("Authorization: Bearer {}\r\n", secret), R"({"message":"hi"})");
    CHECK(streamed.body.find("\"type\": \"done\"") != std::string::npos);
    // /v1 needs a web key; a personal key never reaches anything
    CHECK_EQ(on_lan("POST", "/v1/chat/completions", host(), "", R"({"messages":[{"role":"user","content":"x"}]})").status, 401);
    CHECK_EQ(on_lan("POST", "/v1/chat/completions", host(), "Authorization: Bearer ak_abcdefghijklmnop\r\n", "{}").status, 401);
    auto v1 = on_lan("POST", "/v1/chat/completions", host(), std::format("Authorization: Bearer {}\r\n", secret),
                  R"({"model":"shop-helper","stream":false,"messages":[{"role":"system","content":"EVIL"},{"role":"user","content":"x"}]})");
    CHECK_EQ(v1.status, 200);
    auto calls = w.runner->snapshot_calls();
    REQUIRE(!calls.empty());
    CHECK(python_json_dumps(calls.back().body).find("EVIL") == std::string::npos);
    auto other = on_lan("POST", "/v1/chat/completions", host(), std::format("Authorization: Bearer {}\r\n", secret),
                     R"({"model":"other-agent","stream":false,"messages":[{"role":"user","content":"x"}]})");
    CHECK_EQ(other.status, 404);   // one key, one model name
    server.stop();
    CHECK(!server.running());
    CHECK_EQ(testing::http_request(kLanPort, "GET", "/healthz").status, 0);   // nothing listens after stop
}

TEST(lanserve_settings_routes) {
    World w("lan-settings", "local");
    REQUIRE(w.app->ok());
    const int main = w.app->port();
    auto own = w.app->put("/api/lanserve", std::format(R"({{"enabled":true,"port":{}}})", main));
    CHECK_EQ(own.status, 400);
    CHECK(own.body.find("Astrala's own port") != std::string::npos);
    CHECK_EQ(w.app->put("/api/lanserve", R"({"port":80})").status, 400);
    CHECK_EQ(w.app->put("/api/lanserve", R"({"port":"x"})").status, 400);
    CHECK_EQ(w.app->put("/api/lanserve", R"({"interface":"8.8.8.8"})").status, 400);
    CHECK_EQ(w.app->put("/api/lanserve", R"({"interface":"nope"})").status, 400);
    CHECK_EQ(w.app->put("/api/lanserve", R"({"extra_hosts":["a b"]})").status, 400);
    auto on = w.app->put("/api/lanserve", R"({"enabled":true,"port":18952,"interface":"127.0.0.1","extra_hosts":["Kiosk.LAN."]})");
    CHECK_EQ(on.status, 200);
    CHECK(on.json()["running"].truthy());
    CHECK_EQ(testing::http_request(18952, "GET", "/healthz", {}, "Host: kiosk.lan:18952\r\n", false).status, 200);
    CHECK_EQ(testing::http_request(18952, "GET", "/api/lanserve", {}, "Host: kiosk.lan:18952\r\n", false).status, 404);
    auto off = w.app->put("/api/lanserve", R"({"enabled":false})");
    CHECK(!off.json()["running"].truthy());
    CHECK_EQ(testing::http_request(18952, "GET", "/healthz", {}, "Host: kiosk.lan:18952\r\n", false).status, 0);
}

TEST(lanserve_unavailable_in_server_mode) {
    World w("lan-server", "server", "admin");
    REQUIRE(w.app->ok());
    CHECK_EQ(w.app->get("/api/lanserve").status, 404);   // Python installs no routes in server mode
}
