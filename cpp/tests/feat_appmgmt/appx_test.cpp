// App extras: preferences, palette (AA checks), the app lock (state machine, back-off, 423 gate), the launcher
// writing its plist into a scratch folder (launchctl never run), the service worker.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "appx.hpp"
#include "astrala/base/clock.hpp"
#include "features.hpp"
#include "helpers.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace appmgmt_test;
using astrala::Json;
using astrala::testing::TestApp;
namespace stdfs = std::filesystem;

namespace {

std::unique_ptr<TestApp> appx_app(std::string name, std::string mode = "local") {
    base_env();
    astrala::testing::TestAppOptions o;
    o.features = {&astrala::appmgmt::appx_feature(), &astrala::appmgmt::license_feature()};
    o.mode = std::move(mode);
    o.name = std::move(name);
    if (o.mode == "server") o.principal = astrala::app::Principal{.id = "u1", .email = "", .name = "U", .role = astrala::app::Role::user};
    return std::make_unique<TestApp>(std::move(o));
}

}   // namespace

TEST(appx_palette_and_colour) {
    using namespace astrala::appmgmt;
    CHECK(hex_colour_ok("#1a2b3c"));
    CHECK(hex_colour_ok("#1a2b3c\n"));   // Python's `$`
    CHECK(!hex_colour_ok("#1a2b3"));
    CHECK(!hex_colour_ok("1a2b3c"));
    CHECK(contrast("#000000", "#ffffff") > 20.9);
    const Json p = tonal_palette("#6750a4");
    REQUIRE(p.is_object());
    const Json checks = palette_checks(p);
    CHECK(checks.is_array() || checks.is_object());
}

TEST(appx_prefs_validation) {
    auto ok = astrala::appmgmt::clean_prefs(Json::object({{"bogus_key", Json(1)}}));
    CHECK(!ok.has_value());
}

TEST(appx_http_prefs_palette_badges_sw) {
    auto a = appx_app("appx-http");
    REQUIRE(a->ok());
    auto prefs = a->get("/api/appx/prefs");
    CHECK_EQ(prefs.status, 200);
    CHECK_EQ(a->put("/api/appx/prefs", "[1]").status, 400);
    CHECK_EQ(a->get("/api/appx/badges").json()["badges"].is_object(), true);
    CHECK_EQ(a->get("/api/appx/palette?hex=%236750a4").status, 200);
    CHECK_EQ(a->get("/api/appx/palette?hex=nope").status, 400);
    auto sw = a->get("/sw.js");
    CHECK_EQ(sw.status, 200);
    CHECK(sw.header("content-type").starts_with("text/javascript"));
    auto page = a->get("/lock");   // not locked: back to the app
    CHECK_EQ(page.status, 303);
    CHECK_EQ(page.header("location"), std::string("/"));
}

TEST(appx_lock_state_machine) {
    auto a = appx_app("appx-lock");
    REQUIRE(a->ok());
    CHECK_EQ(a->get("/api/appx/lock").json()["enabled"].bool_or(true), false);
    CHECK_EQ(a->put("/api/appx/lock", R"({"enabled":true})").status, 400);                  // passphrase first
    CHECK_EQ(a->put("/api/appx/lock", R"({"passphrase":"short"})").status, 400);
    CHECK_EQ(a->put("/api/appx/lock", R"({"passphrase":"correct horse","enabled":true,"idle_minutes":5})").status, 200);
    // changing it now needs the current passphrase
    CHECK_EQ(a->put("/api/appx/lock", R"({"current":"wrong one!","idle_minutes":3})").status, 403);
    CHECK_EQ(a->post("/api/appx/lock/lock", "{}").status, 200);
    // locked: the API answers 423, "/" redirects to /lock, the lock routes stay open
    auto refused = a->get("/api/appx/prefs");
    CHECK_EQ(refused.status, 423);
    CHECK_EQ(a->get("/api/appx/lock").status, 200);
    auto page = a->get("/lock");
    CHECK_EQ(page.status, 200);
    CHECK(!page.header("content-security-policy").empty());
    CHECK_EQ(page.header("x-frame-options"), std::string("DENY"));
    CHECK_EQ(a->get("/").status, 303);
    // wrong passphrases (the failed PUT above counted too): 403 until the fifth failure, then 429 (back-off)
    int forbidden = 0, limited = 0;
    for (int i = 0; i < 7; ++i) {
        const auto r = a->post("/api/appx/lock/unlock", R"({"passphrase":"nope nope"})");
        forbidden += r.status == 403 ? 1 : 0;
        limited += r.status == 429 ? 1 : 0;
    }
    CHECK_EQ(forbidden, 3);
    CHECK(limited >= 1);
    CHECK_EQ(a->post("/api/appx/lock/unlock", R"({"passphrase":"correct horse"})").status, 429);   // still waiting
}

TEST(appx_lock_unlock_ok_and_idle) {
    auto a = appx_app("appx-lock2");
    REQUIRE(a->ok());
    REQUIRE(a->put("/api/appx/lock", R"({"passphrase":"correct horse","enabled":true,"idle_minutes":1})").status == 200);
    CHECK_EQ(a->post("/api/appx/lock/lock", "{}").status, 200);
    CHECK_EQ(a->get("/api/appx/nav").status, 423);
    auto u = a->post("/api/appx/lock/unlock", R"({"passphrase":"correct horse"})");
    CHECK_EQ(u.status, 200);
    CHECK_EQ(u.json()["locked"].bool_or(true), false);
    CHECK_EQ(a->get("/api/appx/nav").status, 200);
    // turn it off again
    CHECK_EQ(a->put("/api/appx/lock", R"({"current":"correct horse","enabled":false})").status, 200);
}

TEST(appx_lock_server_mode_refused) {
    auto a = appx_app("appx-srv", "server");
    REQUIRE(a->ok());
    CHECK_EQ(a->get("/api/appx/lock").json()["available"].bool_or(true), false);
    CHECK_EQ(a->post("/api/appx/launcher", R"({"enabled":true})").status, 403);   // admin only
}

TEST(appx_launcher_scratch_only) {
    auto a = appx_app("appx-launch");
    REQUIRE(a->ok());
#if !defined(__APPLE__)
    // Launch at login is a macOS LaunchAgent: elsewhere it is reported unsupported and refused.
    std::fputs("NOTE appx_launcher_scratch_only: launch at login is macOS only; checking that it is refused\n", stderr);
    CHECK_EQ(a->get("/api/appx/launcher").json()["supported"].bool_or(true), false);
    CHECK_EQ(a->post("/api/appx/launcher", R"({"enabled":true})").status, 400);
    return;
#endif
    const char* dir = std::getenv("ASTRALA_LAUNCHAGENTS_DIR");   // NOLINT(concurrency-mt-unsafe)
    REQUIRE(dir != nullptr);
    CHECK(std::string(dir).find(".test-data") != std::string::npos);
    CHECK_EQ(a->post("/api/appx/launcher", R"({"enabled":"yes"})").status, 400);
    auto on = a->post("/api/appx/launcher", R"({"enabled":true})");
    CHECK_EQ(on.status, 200);
    CHECK_EQ(on.json()["enabled"].bool_or(false), true);
    const auto plist = stdfs::path(dir) / "com.astrala.server.plist";
    CHECK(stdfs::is_regular_file(plist));
    auto off = a->post("/api/appx/launcher", R"({"enabled":false})");
    CHECK_EQ(off.json()["enabled"].bool_or(true), false);
    CHECK(!stdfs::exists(plist));
}

TEST(appx_plist_text) {
    astrala::appmgmt::LaunchAgentSpec s;
    s.program = "/Applications/Astrala.app/Contents/MacOS/astrala-server";
    s.root = "/r";
    s.host = "127.0.0.1";
    s.port = 8080;
    s.home = "/Users/x";
    const std::string p = astrala::appmgmt::launch_agent_plist(s);
    CHECK(p.starts_with("<?xml"));
    CHECK(p.find("<string>com.astrala.server</string>") != std::string::npos);
    CHECK(p.find("<string>--port</string>") != std::string::npos);
    CHECK(p.find("<string>8080</string>") != std::string::npos);
}

TEST(appx_badges_merge_providers) {
    auto a = appx_app("appx-badges");
    REQUIRE(a->ok());
    CHECK_EQ(a->get("/api/appx/badges").json()["badges"].size(), 0u);
    a->services().add_nav_badges("test", [](const astrala::app::Principal&) {
        return Json::object({{"chat", Json(3)}, {"agents", Json(5000)}, {"bogus", Json(2)}, {"runs", Json(true)},
                             {"models", Json(0)}, {"admin", Json("7")}});
    });
    const Json b = a->get("/api/appx/badges").json()["badges"];
    CHECK_EQ(b.size(), 2u);
    CHECK_EQ(b["chat"].int_or(0), 3);
    CHECK_EQ(b["agents"].int_or(0), 999);
}

TEST(appx_lock_page_matches_python) {
    // fixtures/lock_page_NONCE.html = astrala.features.appx.lock_page_html("NONCE") from the Python server.
    std::ifstream f(std::string(ASTRALA_APPMGMT_FIXTURES) + "/lock_page_NONCE.html", std::ios::binary);
    REQUIRE(f.good());
    const std::string want((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK_EQ(astrala::appmgmt::lock_page_html("NONCE"), want);
}
