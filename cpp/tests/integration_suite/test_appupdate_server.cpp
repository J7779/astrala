// Port of tests/integration/test_appupdate_server.py: Settings -> Updates on real servers with a loopback fake feed
// (the kit's FakeFeed, the C++ form of tests/appupdate_fake_feed.py: its own Ed25519 key, signs what it publishes).
#include "i1_util.hpp"

using namespace astrala::kit;
using namespace i1;

namespace {

constexpr std::string_view kVersion = "3.0.0";   // astrala.__version__
constexpr std::string_view AB32 = "abababababababababababababababababababababababababababababababab";   // "ab" * 32
constexpr std::string_view NOT_SET_UP = "Update checks are not set up for this build.";   // appupdate.NOT_SET_UP

// feed.env(**more)
std::vector<std::pair<std::string, std::string>> feed_env(const FakeFeed& f, std::vector<std::pair<std::string, std::string>> more) {
    auto e = f.env();
    e.insert(e.end(), more.begin(), more.end());
    return e;
}

bool wait_for_pred(const std::function<bool()>& pred, double timeout = 15.0) {
    const double t0 = now_s();
    while (now_s() - t0 < timeout) {
        if (pred()) return true;
        sleep_s(0.1);
    }
    return false;
}

struct World {
    std::unique_ptr<FakeFeed> feed;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Client> c;
    ~World() {
        if (srv) srv->stop();
        if (feed) feed->stop();
    }
};
World& S() {
    return fixture<World>("S", [] {
        auto w = std::make_shared<World>();
        w->feed = std::make_unique<FakeFeed>();
        w->feed->publish();
        w->srv = std::make_unique<Server>(make_data("appupdate-local", {.lfm = false}),
                                          ServerOptions{.env = feed_env(*w->feed, {{"ASTRALA_UPDATE_AUTO_DELAY", "0.3"}})});
        w->srv->start();
        w->c = std::make_unique<Client>(w->srv->base());
        return w;
    });
}

}   // namespace

TEST(test_automatic_check_runs_once) {
    auto& w = S();
    auto& c = *w.c;
    ASSERT_MSG(wait_for_pred([&] { return w.feed->feed_requests().size() >= 1; }), "the automatic check did not run");
    const Json st = c.get("/api/appupdate");
    REQUIRE(st["configured"].truthy() && st["auto"] == Json(true) && st["current"] == Json(kVersion));
    REQUIRE(st["update_available"].truthy() && st["prompt"].truthy() && st["latest"]["version"] == Json("99.1.0"));
    REQUIRE(st["download"]["url"] == Json("https://127.0.0.1/Astrala-99.1.0.dmg") && st["download"]["sha256"] == Json(AB32));
    REQUIRE(starts(st["latest"]["notes"], "Faster") && st["feed_host"] == Json("127.0.0.1") && st["error"].is_null());
    // what was sent: only the version and platform, no cookie, no query string
    const auto req = w.feed->feed_requests().at(0);
    REQUIRE(req["path"] == Json("/feed.json") &&
            req["headers"]["user-agent"] == Json(std::format("Astrala/{} ({})", kVersion, platform_key())));
    REQUIRE(!req["headers"].contains("cookie") && !req["headers"].contains("authorization"));
}

TEST(test_manual_check_skip_remind) {
    auto& w = S();
    auto& c = *w.c;
    const auto n = w.feed->feed_requests().size();
    Json st = c.post("/api/appupdate/check");
    REQUIRE(w.feed->feed_requests().size() == n + 1 && st["prompt"].truthy());
    REQUIRE(c.http().post("/api/appupdate/skip", {.json = obj({{"version", "1.0.0"}})}).status_code == 400);
    st = c.post("/api/appupdate/skip", obj({{"version", "99.1.0"}}));
    REQUIRE(st["skipped"].truthy() && !st["prompt"].truthy());
    REQUIRE(!c.post("/api/appupdate/check")["prompt"].truthy());   // still skipped after a new check
    w.feed->publish({.version = "99.2.0"});
    st = c.post("/api/appupdate/check");
    REQUIRE(st["prompt"].truthy() && st["latest"]["version"] == Json("99.2.0"));   // a newer version is offered again
    st = c.post("/api/appupdate/remind");
    REQUIRE(!st["prompt"].truthy() && st["postponed_until"].double_or(0) > wall_s() + 3600);
}

TEST(test_critical_and_errors) {
    auto& w = S();
    auto& c = *w.c;
    w.feed->publish({.version = "99.3.0", .critical = true});
    Json st = c.post("/api/appupdate/check");
    REQUIRE(st["latest"]["critical"] == Json(true));
    const auto r = c.http().post("/api/appupdate/skip", {.json = obj({{"version", "99.3.0"}})});
    REQUIRE(r.status_code == 409 && has(r.json()["detail"], "cannot be skipped"));
    REQUIRE(c.http().post("/api/appupdate/remind").status_code == 200);
    // a tampered feed: the last good result stays, the error is plain words
    const std::string good = Http(w.feed->base()).get("/feed.json").text;   // feed.body
    std::string bad = good;
    for (auto p = bad.find("Faster"); p != std::string::npos; p = bad.find("Faster", p)) bad.replace(p, 6, "Slower");
    w.feed->set_body(bad);
    st = c.post("/api/appupdate/check");
    REQUIRE(has(st["error"], "not signed with Astrala's key") && st["latest"]["version"] == Json("99.3.0"));
    w.feed->set_body(good);
}

TEST(test_settings_only_auto) {
    auto& c = *S().c;
    REQUIRE(c.post("/api/appupdate/settings", obj({{"auto", false}}))["auto"] == Json(false));
    for (const Json& bad : {J(R"({"auto": "yes"})"), J(R"({"url": "https://evil.example/feed.json"})"),
                            J(R"({"auto": true, "url": "https://evil.example/f"})"), Json::object()})
        REQUIRE(c.http().post("/api/appupdate/settings", {.json = bad}).status_code == 400);
    REQUIRE(c.post("/api/appupdate/settings", obj({{"auto", true}}))["auto"] == Json(true));
}

TEST(test_daily_limit_survives_restart) {   // after the others: restarts the server
    auto& w = S();
    const auto n = w.feed->feed_requests().size();
    w.srv->stop();
    w.srv->start();
    sleep_s(2.0);   // the automatic check is due 0.3 s after start
    ASSERT_MSG(w.feed->feed_requests().size() == n, "the automatic check ran again within a day");
    REQUIRE(w.c->get("/api/appupdate")["latest"]["version"] == Json("99.3.0"));
}

TEST(test_component_update_routes_off_by_default) {
    auto& c = *S().c;
    const Json data = c.get("/api/engines");
    REQUIRE(data["maintainer"] == Json(false) && data["components"].truthy() && !nth(data["components"], 0).contains("versions"));
    for (const char* path : {"/api/engines/check", "/api/engines/preview", "/api/engines/install", "/api/engines/runtime"}) {
        const auto r = c.http().post(path, {.json = obj({{"id", "ddgs"}, {"version", "1.0.0"}, {"tag", "bundled"}})});
        ASSERT_MSG(r.status_code == 404 && has(r.json()["detail"], "ship with the app"), path);
    }
    for (const char* path : {"/api/engines/job", "/api/engines/history"}) REQUIRE(c.http().get(path).status_code == 404);
    REQUIRE(c.get("/api/engines/setup-llama")["pin"].truthy());   // the first-run llama.cpp path stays
}

TEST(test_not_configured_fetches_nothing) {
    FakeFeed feed;
    feed.publish();
    Server srv(make_data("appupdate-none", {.lfm = false}), {.env = {{"ASTRALA_UPDATE_AUTO_DELAY", "0"}}});
    srv.start();
    Client c(srv.base());
    const Json st = c.post("/api/appupdate/check");
    REQUIRE(st["configured"] == Json(false) && st["not_set_up"] == Json(NOT_SET_UP) && !st["update_available"].truthy());
    REQUIRE(feed.requests().empty());
    srv.stop();
    feed.stop();
}

TEST(test_server_mode_roles) {
    FakeFeed feed;
    feed.publish();
    ServerMode sm("appupdate-srv");
    for (auto& [k, v] : feed_env(feed, {{"ASTRALA_UPDATE_AUTO_DELAY", "3600"}})) env_set(sm.server.env(), k, v);
    sm.start();
    const Json st = sm.admin->post("/api/appupdate/check");
    REQUIRE(st["prompt"].truthy() && st["download"].truthy());
    for (Api* who : {sm.user_a.get(), sm.builder.get()}) {
        const Json got = who->get("/api/appupdate");   // everyone reads the last result...
        REQUIRE(got["latest"]["version"] == Json("99.1.0") && got["update_available"].truthy());
        REQUIRE(!got["prompt"].truthy() && !got.contains("download") && !got["latest"].contains("notes") && !got["can_check"].truthy());
        for (const auto& [path, body] : std::vector<std::pair<std::string, Json>>{
                 {"/api/appupdate/check", Json::object()}, {"/api/appupdate/skip", obj({{"version", "99.1.0"}})},
                 {"/api/appupdate/remind", Json::object()}, {"/api/appupdate/settings", obj({{"auto", false}})}})
            ASSERT_MSG(who->http().post(path, {.json = body}).status_code == 403, path);   // ...only admins act
    }
    const int an = sm.anon->http().get("/api/appupdate").status_code;
    REQUIRE(an == 401 || an == 403);
    REQUIRE(sm.user_a->http().post("/api/engines/restart").status_code == 403);
    REQUIRE(sm.admin->http().post("/api/engines/check", {.json = Json::object()}).status_code == 404);
    REQUIRE(feed.feed_requests().size() == 1);
    sm.stop();
    feed.stop();
}

KIT_MAIN
