// Port of the tests/unit/test_appupdate.py assertions that appupdate_test.cpp does not make (builder port-u1,
// 2026-12-10): the app's own version parses, a re-ordered / pretty-printed signed feed verifies, every signature and
// key rejection, the fetch receives (url, source), checked_at, the daily clock is not moved by a manual check, the
// environment URL keeps the toml key, the loopback seam's private-address case, and the loopback URL from "build".
#include <map>

#include "astrala/app/version.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/crypto/update_feed.hpp"
#include "astrala/feat_helpers/appupdate.hpp"
#include "kit/test_crypto.hpp"
#include "test.hpp"

using namespace astrala;
namespace au = feat_helpers::appupdate;

namespace {

const std::string kUrl = "https://updates.example.com/astrala/feed.json";
const std::string kSha = [] {
    std::string s;
    for (int i = 0; i < 32; ++i) s += "ab";
    return s;
}();

Json pfeed(std::initializer_list<std::pair<const char*, Json>> over = {}) {
    Json f = Json::object({{"version", "99.1.0"}, {"released", "2027-01-15"}, {"notes", "Faster.\n- Fixes"},
                           {"minimum_os", ""},
                           {"downloads", Json::object({{au::platform_key(), Json::object({{"url", "https://updates.example.com/Astrala-99.1.0.dmg"},
                                                                                             {"sha256", kSha}, {"size", 123}})}})},
                           {"critical", false}, {"issued", "2026-12-01T00:00:00Z"}});
    for (const auto& [k, v] : over) f.set(k, v);
    return f;
}

std::string canon(const Json& f) {
    Json body = Json::object();
    for (const auto& [name, v] : f.members())
        if (name != "signature") body.set(name, v);
    return python_json_dumps(body, {.ensure_ascii = false, .sort_keys = true, .separators = std::pair{",", ":"}});
}

Json with_sig(const kit::Ed25519Key& k, const Json& f) {
    const auto sig = k.sign(canon(f));
    Json out = f;
    out.set("signature", encoding::base64_encode(std::string(sig.begin(), sig.end())));
    return out;
}

std::string signed_text(const kit::Ed25519Key& k, const Json& f) { return python_json_dumps(with_sig(k, f)); }

std::string err_of(std::string_view raw, const std::string& pub) {
    auto v = crypto::verify_update_feed(raw, pub);
    if (!v) return v.error().message;
    auto f = au::parse_feed(*v, kUrl, {});
    return f ? std::string() : f.error().message;
}

bool has(const std::string& s, std::string_view frag) { return s.find(frag) != std::string::npos; }

}   // namespace

// test_app_version_is_valid
TEST(appupdate_ported_app_version_is_valid) { CHECK(au::version_key(app::kVersion).has_value()); }

// test_good_feed: key order and whitespace of the published file do not matter
TEST(appupdate_ported_good_feed_any_key_order) {
    const auto k = kit::Ed25519Key::generate();
    const std::string pub = k.public_base64();
    auto v = crypto::verify_update_feed(signed_text(k, pfeed()), pub);
    REQUIRE(v.has_value());
    auto out = au::parse_feed(*v, kUrl, {});
    REQUIRE(out.has_value());
    CHECK_EQ(std::string((*out)["version"].str()), std::string("99.1.0"));
    CHECK_EQ(std::string((*out)["downloads"][au::platform_key()]["sha256"].str()), kSha);
    // reversed member order, indent=4
    const Json s = with_sig(k, pfeed());
    std::vector<std::pair<std::string, Json>> members(s.members().begin(), s.members().end());
    Json rev = Json::object();
    for (auto it = members.rbegin(); it != members.rend(); ++it) rev.set(it->first, it->second);
    const std::string pretty = python_json_dumps(rev, {.indent = 4});
    CHECK(pretty.find('\n') != std::string::npos);
    auto pv = crypto::verify_update_feed(pretty, pub);
    REQUIRE(pv.has_value());
    CHECK_EQ(std::string((*pv)["version"].str()), std::string("99.1.0"));
}

// test_signature_rejections
TEST(appupdate_ported_signature_rejections) {
    const auto k = kit::Ed25519Key::generate(), other = kit::Ed25519Key::generate();
    const std::string pub = k.public_base64(), other_pub = other.public_base64();
    Json tampered = with_sig(k, pfeed());
    tampered.set("notes", "tampered");
    CHECK(has(err_of(python_json_dumps(tampered), pub), "not signed with Astrala's key"));
    CHECK(has(err_of(signed_text(other, pfeed()), pub), "not signed with Astrala's key"));
    CHECK(has(err_of(python_json_dumps(pfeed()), pub), "not signed"));                       // no signature at all
    Json pct = pfeed();
    pct.set("signature", "%%%");
    CHECK(has(err_of(python_json_dumps(pct), pub), "not signed"));
    Json short_sig = pfeed();
    short_sig.set("signature", encoding::base64_encode(std::string(63, 'x')));
    CHECK(has(err_of(python_json_dumps(short_sig), pub), "not signed"));
    CHECK(has(err_of(signed_text(k, pfeed()), ""), "no signing key"));
    CHECK(has(err_of(signed_text(k, pfeed()), "not-base64!"), "no signing key"));
    CHECK(has(err_of(signed_text(k, pfeed()), encoding::base64_encode("short")), "no signing key"));
    CHECK(!err_of(signed_text(k, pfeed()), other_pub).empty());
}

// test_check_offers_newer_and_skip_remind (fetch arguments, checked_at), test_errors_are_plain_and_keep_last_result
// (the last result is kept after garbage), test_daily_limit (a manual check does not move the daily clock),
// test_equal_and_older_versions_not_offered (no prompt).
TEST(appupdate_ported_updater_details) {
    const auto k = kit::Ed25519Key::generate();
    const std::string pub = k.public_base64();
    double clock = *au::parse_stamp(Json("2026-12-09T00:00:00Z"));
    std::vector<std::pair<std::string, std::string>> calls;
    std::string raw = signed_text(k, pfeed());
    au::UpdaterOptions o;
    o.config = [pub] { return au::FeedConfig{kUrl, pub, {}, "environment"}; };
    o.fetch = [&](const std::string& url, const std::string& source) -> Result<std::string> {
        calls.emplace_back(url, source);
        return raw;
    };
    o.now = [&clock] { return clock; };
    o.version = "3.0.0";
    o.platform = au::platform_key();
    o.os_version = "27.2";
    au::Updater u(std::move(o));
    Json st = u.check(true);
    REQUIRE(calls.size() == 1);
    CHECK_EQ(calls[0].first, kUrl);
    CHECK_EQ(calls[0].second, std::string("environment"));
    CHECK(st["checked_at"].double_or(0) > 0);
    const double last_auto = u.state()["last_auto"].double_or(-1);
    CHECK_EQ(last_auto, clock);
    clock += 3600;
    (void)u.check();   // manual
    CHECK_EQ(u.state()["last_auto"].double_or(-1), last_auto);
    CHECK(u.state()["last_auto"].double_or(0) < u.state()["checked_at"].double_or(0) + 1);
    CHECK(!u.due());
    raw = "garbage";
    st = u.check();
    CHECK_EQ(std::string(st["error"].str()), std::string("The update information is not valid JSON."));
    CHECK_EQ(std::string(st["latest"]["version"].str()), std::string("99.1.0"));
    for (const char* v : {"3.0.0", "0.0.1"}) {
        std::string r2 = signed_text(k, pfeed({{"version", v}}));
        au::UpdaterOptions o2;
        o2.config = [pub] { return au::FeedConfig{kUrl, pub, {}, "environment"}; };
        o2.fetch = [&r2](const std::string&, const std::string&) -> Result<std::string> { return r2; };
        o2.now = [&clock] { return clock; };
        o2.version = "3.0.0";
        o2.platform = au::platform_key();
        au::Updater u2(std::move(o2));
        Json s2 = u2.check();
        CHECK(s2["error"].is_null() && !s2["update_available"].bool_or(true) && !s2["prompt"].bool_or(true));
    }
}

// test_config_sources (the environment URL keeps the toml key), test_loopback_seam (private address, "build"),
// test_fetch_refuses_non_https (the loopback address from the build config)
TEST(appupdate_ported_config_and_seam_details) {
    au::ConfigSources s;
    s.build = Json::object({{"url", ""}, {"public_key", ""}, {"download_hosts", Json::array()}});
    s.toml_url = "https://feed.example.com/f.json";
    s.toml_key = "QUJD";
    s.env_url = "https://other.example.com/f.json";
    auto c = au::resolve_config(s);
    CHECK_EQ(c.source, std::string("environment"));
    CHECK_EQ(c.public_key, std::string("QUJD"));
    CHECK(!au::loopback_test("http://127.0.0.1:9000/f.json", "build", false));
    CHECK(!au::loopback_test("http://10.0.0.1:9000/f.json", "environment", false));
    auto r = au::fetch_feed("http://127.0.0.1:9000/f.json", "build", "3.0.0", false);
    REQUIRE(!r.has_value());
    CHECK(has(r.error().message, "https://"));
}
