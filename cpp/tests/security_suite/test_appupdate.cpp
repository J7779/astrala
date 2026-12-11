// Port of tests/security/test_appupdate.py (slice X1). Security of Astrala's own update check (astrala/appupdate.py,
// astrala/features/appupdate.py -> astrala::feat_helpers::appupdate, src/feat_helpers/register.cpp): the feed address
// and key cannot be set through any settings route, redirects (to another host or to a private address) and private
// addresses are refused, the loopback test seam is environment-only and never in the app bundle, and an unsigned or
// foreign-host feed offers nothing.
//
// The `public_net` tests replaced netguard's DNS lookup and transport with fakes (monkeypatch). appupdate::fetch_feed
// builds its own netclient::Client with the system resolver and has no such seam, and the tests may not use the
// network, so the ones that need a public name to resolve wait for that seam (see the status file); the literal
// private addresses need no lookup and are checked against the real fetch.
#include <format>
#include <regex>
#include <string>
#include <vector>

#include "astrala/app/store_impl.hpp"
#include "astrala/feat_helpers/appupdate.hpp"
#include "kit/fake_feeds.hpp"
#include "kit/kit.hpp"

using namespace astrala::kit;
namespace AU = astrala::feat_helpers::appupdate;

namespace {

constexpr std::string_view kVersion = "4.0.0";

std::vector<std::string> paths_of(const std::vector<Json>& requests) {
    std::vector<std::string> out;
    for (const auto& r : requests) out.push_back(r["path"].str());
    return out;
}

struct Feed {
    FakeFeed f;
    Feed() { f.publish(); }
    ~Feed() { f.stop(); }
};

}   // namespace

// ------------------------------------------------------------------ the address is not a user setting

TEST(test_config_never_reads_the_settings_store) {
    const auto root = repo_root() / "cpp";
    const std::string src = read_file(root / "src/feat_helpers/appupdate.cpp") + read_file(root / "src/feat_helpers/register.cpp") +
                            read_file(root / "include/astrala/feat_helpers/appupdate.hpp");
    // register.cpp also registers the "helpers" feature; only its appupdate part is checked
    const std::regex re(R"(svc_?\.settings\(\)|update_settings|\bdefault_settings\(|kv_get\([^,]*,\s*"settings)");
    std::smatch m;
    ASSERT_MSG(!std::regex_search(src, m, re), m.str());
    std::vector<std::string> bad;
    const std::regex word("update|feed", std::regex::icase);
    for (const auto& [k, v] : astrala::app::default_settings("").members())
        if (std::regex_search(k, word)) bad.push_back(k);
    CHECK(bad.empty());
}

TEST(test_settings_routes_cannot_set_the_feed) {
    if (server_bin().empty()) skip("no server binary");
    Feed fd;
    auto& feed = fd.f;
    Server srv(make_data("appupdate-sec", {.lfm = false}), {.env = {{"ASTRALA_UPDATE_AUTO_DELAY", "0"}}});
    srv.start();
    Client c(srv.base());
    const Json evil = obj({{"update_url", feed.base() + "/feed.json"},
                           {"feed_url", feed.base() + "/feed.json"},
                           {"update_feed", feed.base()},
                           {"updates", obj({{"feed_url", feed.base() + "/feed.json"}, {"feed_public_key", feed.pub()}})},
                           {"feed_public_key", feed.pub()}});
    (void)c.http().put("/api/settings", {.json = evil});
    for (const auto& body : {evil, obj({{"auto", true}, {"url", feed.base()}}), obj({{"auto", true}, {"public_key", feed.pub()}})})
        CHECK_EQ(c.http().post("/api/appupdate/settings", {.json = body}).status_code, 400);
    const Json st = c.post("/api/appupdate/check");
    CHECK(st["configured"] == Json(false) && st["not_set_up"] == Json(AU::kNotSetUp));
    ASSERT_MSG(feed.requests().empty(), "the app fetched an address that came from a settings route");
    const Json s = c.get("/api/settings");
    CHECK(!s.contains("update_url") && !s.contains("feed_url"));
    srv.stop();
}

// ------------------------------------------------------------------ redirects and private addresses

PARAM_TEST(test_loopback_seam_refuses_redirects, std::string,
           {{"/redirect-foreign", "/redirect-foreign"}, {"/redirect-private", "/redirect-private"}}) {
    Feed fd;
    const auto r = AU::fetch_feed(fd.f.base() + param, "environment", kVersion, false);
    REQUIRE(!r.has_value());   // FeedError
    CHECK_EQ(r.error().message, std::string(AU::kRedirected));
    CHECK_EQ(paths_of(fd.f.requests()), std::vector<std::string>{param});   // the redirect target was never requested
}

TEST(test_loopback_seam_caps_size) {
    Feed fd;
    const auto r = AU::fetch_feed(fd.f.base() + "/big", "environment", kVersion, false);
    REQUIRE(!r.has_value());
    ASSERT_MSG(r.error().message.find("256 KB") != std::string::npos, r.error().message);
}

TEST(test_loopback_only_from_environment_and_never_bundled) {
    Feed fd;
    for (const char* source : {"build", "astrala.toml"}) {
        const auto r = AU::fetch_feed(fd.f.base() + "/feed.json", source, kVersion, false);
        REQUIRE(!r.has_value());
        ASSERT_MSG(r.error().message.find("https://") != std::string::npos, r.error().message);
    }
    // ASTRALA_BUNDLED=1
    const auto r = AU::fetch_feed(fd.f.base() + "/feed.json", "environment", kVersion, true);
    REQUIRE(!r.has_value());
    ASSERT_MSG(r.error().message.find("https://") != std::string::npos, r.error().message);
    CHECK(fd.f.requests().empty());
}

TEST(test_public_fetch_and_headers) {
    skip("waits for a resolver/transport seam in appupdate::fetch_feed (Python monkeypatched netguard's DNS and "
         "transport; the test may not resolve updates.example.com)");
}

PARAM_TEST(test_public_redirects_refused, std::string,
           {{"/redirect", "/redirect"}, {"/redirect-same", "/redirect-same"}, {"/redirect-private", "/redirect-private"}}) {
    skip("waits for a resolver/transport seam in appupdate::fetch_feed (" + param + " is served by a fake public host)");
}

PARAM_TEST(test_private_addresses_refused, std::string,
           {{"inside.example.com", "inside.example.com"},
            {"meta.example.com", "meta.example.com"},
            {"127.0.0.1", "127.0.0.1"},
            {"10.1.2.3", "10.1.2.3"},
            {"localhost", "localhost"}}) {
    if (param.ends_with(".example.com"))
        skip("waits for a resolver seam in appupdate::fetch_feed (the fake DNS answer for " + param +
             " is a private address)");
    const auto r = AU::fetch_feed(std::format("https://{}/feed.json", param), "build", kVersion, false);
    REQUIRE(!r.has_value());
    ASSERT_MSG(r.error().message.find("could not be reached safely") != std::string::npos, r.error().message);
}

TEST(test_unsigned_or_foreign_feed_offers_nothing) {
    Feed fd;
    auto& feed = fd.f;
    // ASTRALA_UPDATE_URL / ASTRALA_UPDATE_PUBKEY from the environment, everything else as the build has it
    auto make = [&] {
        AU::UpdaterOptions o;
        o.config = [&] {
            AU::ConfigSources s;
            s.env_url = feed.base() + "/feed.json";
            s.env_key = feed.pub();
            return AU::resolve_config(s);
        };
        o.fetch = [](const std::string& url, const std::string& source) { return AU::fetch_feed(url, source, kVersion, false); };
        o.version = std::string(kVersion);
        o.platform = AU::platform_key();
        return std::make_unique<AU::Updater>(std::move(o));
    };
    const Json published = feed.publish();
    Json body = published;   // json.loads(feed.body) without "signature" (publish() returns the unsigned feed)
    body.erase("signature");
    feed.set_body(astrala::python_json_dumps(body));
    Json st = make()->check();
    ASSERT_MSG(st["error"].str().find("not signed") != std::string::npos && !st["update_available"].truthy() &&
                   !st["prompt"].truthy(),
               dumps(st));
    feed.publish({.extra = obj({{"downloads", obj({{AU::platform_key(), obj({{"url", "https://evil.example.net/Astrala.dmg"},
                                                                              {"sha256", [] { std::string s; for (int i = 0; i < 32; ++i) s += "ab"; return s; }()},
                                                                              {"size", 1}})}})}})});
    st = make()->check();
    ASSERT_MSG(st["error"].str().find("another host") != std::string::npos && !st["prompt"].truthy(), dumps(st));
}

KIT_MAIN
