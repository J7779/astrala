// HTTP tests of the appupdate routes on a scratch folder (TestApp, real HTTP), against a loopback fake feed
// (the test kit's FakeFeed = tests/appupdate_fake_feed.py, on a free port). Ported from
// tests/integration/test_appupdate_server.py and the HTTP parts of tests/security/test_appupdate.py.
#include <cstdlib>

#include "http/testenv.hpp"
#include "common.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"
#include "support.hpp"
#include "kit/fake_feeds.hpp"
#include "programs.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_helpers_core();
const astrala::app::Feature& astrala_feature_appupdate();

using namespace astrala;
using astrala::testing::TestApp;

namespace {

app::Principal person(app::Role role) {
    app::Principal p;
    p.id = role == app::Role::admin ? "admin1" : "user1";
    p.name = "P";
    p.email = "p@example.com";
    p.role = role;
    p.via = app::Via::session;
    return p;
}


}   // namespace

TEST(routes_unconfigured_and_validation) {
    ::unsetenv("ASTRALA_UPDATE_URL");
    ::unsetenv("ASTRALA_UPDATE_PUBKEY");
    TestApp app({.features = {&astrala_feature_helpers_core(), &astrala_feature_appupdate()}, .mode = "local",
                 .scratch = ASTRALA_WP25_SCRATCH, .name = "routes-local"});
    REQUIRE(app.ok());
    std::fprintf(stderr, "status: %s\n", app.get("/api/status").body.c_str());
    auto st = app.get("/api/appupdate");
    CHECK_EQ(st.status, 200);
    CHECK(!st.json()["configured"].bool_or(true));
    CHECK_EQ(st.jstr("not_set_up"), std::string("Update checks are not set up for this build."));
    CHECK_EQ(st.jstr("current"), std::string(app.services().version()));
    CHECK(st.json()["can_check"].bool_or(false));
    auto chk = app.post("/api/appupdate/check", "");
    CHECK_EQ(chk.status, 200);
    CHECK(chk.json()["checked_at"].is_null());   // nothing fetched
    CHECK_EQ(app.post("/api/appupdate/settings", R"({"auto": "yes"})").jstr("detail"),
             std::string("The only update setting is 'auto' (true or false)."));
    CHECK_EQ(app.post("/api/appupdate/settings", R"({"auto": true, "url": "https://evil"})").status, 400);
    CHECK_EQ(app.post("/api/appupdate/settings", "[1]").jstr("detail"), std::string("Expected a JSON object."));
    CHECK_EQ(app.post("/api/appupdate/settings", "{nope").jstr("detail"), std::string("Expected a JSON object."));
    auto big = app.post("/api/appupdate/skip", std::string(R"({"version": ")") + std::string(3000, 'x') + "\"}");
    CHECK_EQ(big.status, 413);
    CHECK_EQ(big.jstr("detail"), std::string("Request too large."));
    auto off = app.post("/api/appupdate/settings", R"({"auto": false})");
    CHECK_EQ(off.status, 200);
    CHECK(!off.json()["auto"].bool_or(true));
    CHECK_EQ(app.post("/api/appupdate/skip", R"({"version": "1.0.0"})").jstr("detail"),
             std::string("That is not the version on offer."));
    CHECK_EQ(app.post("/api/appupdate/remind", "").status, 200);
    // the helpers feature plugged the host
    CHECK(app.services().helpers().program("browser").ends_with(std::string("browser") + astrala::testing::kExe));   // a C++ helper program
}

TEST(routes_check_against_fake_feed_and_roles) {
    kit::FakeFeed feed;   // the test kit's fake update server (it replaced fixtures/feed_server.py)
    feed.publish();
    const std::string base = feed.base();
    ::setenv("ASTRALA_UPDATE_URL", (base + "/feed.json").c_str(), 1);
    ::setenv("ASTRALA_UPDATE_PUBKEY", feed.pub().c_str(), 1);
    {
        TestApp app({.features = {&astrala_feature_helpers_core(), &astrala_feature_appupdate()}, .mode = "local",
                     .scratch = ASTRALA_WP25_SCRATCH, .name = "routes-feed"});
        REQUIRE(app.ok());
        auto st = app.post("/api/appupdate/check", "");
        CHECK_EQ(st.status, 200);
        const Json j = st.json();
        CHECK(j["error"].is_null());
        CHECK(j["update_available"].bool_or(false) && j["prompt"].bool_or(false));
        CHECK_EQ(std::string(j["latest"]["version"].str()), std::string("99.1.0"));
        CHECK_EQ(std::string(j["download"]["url"].str()), std::string("https://127.0.0.1/Astrala-99.1.0.dmg"));
        CHECK_EQ(std::string(j["feed_host"].str()), std::string("127.0.0.1"));
        auto skip = app.post("/api/appupdate/skip", R"({"version": "99.1.0"})");
        CHECK(skip.json()["skipped"].bool_or(false) && !skip.json()["prompt"].bool_or(true));
        // a redirect is refused with Python's text
        ::setenv("ASTRALA_UPDATE_URL", (base + "/redirect-foreign").c_str(), 1);
        CHECK(app.post("/api/appupdate/check", "").jstr("error").starts_with("The update address answered with a redirect."));
        ::setenv("ASTRALA_UPDATE_URL", (base + "/big").c_str(), 1);
        CHECK_EQ(app.post("/api/appupdate/check", "").jstr("error"),
                 std::string("The update information is larger than 256 KB; it was not read."));
        ::setenv("ASTRALA_UPDATE_URL", (base + "/status/503").c_str(), 1);
        CHECK_EQ(app.post("/api/appupdate/check", "").jstr("error"), std::string("The update server answered HTTP 503."));
        ::setenv("ASTRALA_UPDATE_URL", "http://127.0.0.1:18749/feed.json", 1);   // nobody listens
        CHECK(app.post("/api/appupdate/check", "").jstr("error").find("Are you offline?") != std::string::npos);
        // the last good result is kept
        { Json k = app.get("/api/appupdate").json(); CHECK_EQ(std::string(k["latest"]["version"].str()), std::string("99.1.0")); }
        // bundled: the loopback seam is off, so the http address is refused
        ::setenv("ASTRALA_BUNDLED", "1", 1);
        ::setenv("ASTRALA_UPDATE_URL", (base + "/feed.json").c_str(), 1);
        CHECK_EQ(app.post("/api/appupdate/check", "").jstr("error"),
                 std::string("The update address must be an https:// address on the standard port."));
        ::unsetenv("ASTRALA_BUNDLED");
    }
    {
        TestApp user({.features = {&astrala_feature_helpers_core(), &astrala_feature_appupdate()}, .mode = "server",
                      .principal = person(app::Role::user), .scratch = ASTRALA_WP25_SCRATCH, .name = "routes-user"});
        REQUIRE(user.ok());
        auto st = user.get("/api/appupdate");
        CHECK_EQ(st.status, 200);
        CHECK(!st.json().contains("error") && !st.json().contains("feed_host"));
        CHECK(!st.json()["can_check"].bool_or(true));
        for (const char* p : {"/api/appupdate/check", "/api/appupdate/remind", "/api/appupdate/skip", "/api/appupdate/settings"})
            CHECK_EQ(user.post(p, "{}").status, 403);
    }
    ::unsetenv("ASTRALA_UPDATE_URL");
    ::unsetenv("ASTRALA_UPDATE_PUBKEY");
}
