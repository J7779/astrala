// Port of tests/unit/test_appupdate.py (versions, feed parsing, freshness, the Updater, configuration, the loopback
// seam) plus hostile-input tests and a fixed-seed mutation loop over the feed path. Feeds are signed by the test
// kit's Ed25519 signer (kit/test_crypto.hpp; it replaced fixtures/sign_feeds.py): the C++ product only verifies.
#include <fstream>
#include <map>

#include "common.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/crypto/update_feed.hpp"
#include "astrala/feat_helpers/appupdate.hpp"
#include "astrala/proc/process.hpp"
#include "kit/test_crypto.hpp"
#include "test.hpp"

using namespace astrala;
using namespace std::chrono_literals;
namespace au = feat_helpers::appupdate;

namespace {

const std::string kFeedUrl = "https://updates.example.com/astrala/feed.json";
const std::string kSha(64, 'a');

Json feed(std::initializer_list<std::pair<const char*, Json>> over = {}) {
    Json f = Json::object({{"version", "99.1.0"}, {"released", "2027-01-15"}, {"notes", "Faster model loading.\n- Fixes"},
                           {"minimum_os", ""}, {"critical", false},
                           {"downloads", Json::object({{au::platform_key(), Json::object({{"url", "https://updates.example.com/Astrala-99.1.0.dmg"},
                                                                                             {"sha256", kSha}, {"size", 312000000}})}})},
                           {"issued", "2026-12-01T00:00:00Z"}});
    for (const auto& [k, v] : over) f.set(k, v);
    return f;
}
Json dl(std::initializer_list<std::pair<const char*, Json>> over) {
    Json d = Json::object({{"url", "https://updates.example.com/a.dmg"}, {"sha256", kSha}, {"size", 1}});
    for (const auto& [k, v] : over) d.set(k, v);
    return feed({{"downloads", Json::object({{au::platform_key(), d}})}});
}

struct Signed {
    std::string pub, other_pub;
    std::map<std::string, std::string> raw, other;
};

// Signs all feeds with two throwaway Ed25519 keys (the test kit's signer; it replaced fixtures/sign_feeds.py), as
// tools/sign_update_feed.py does: the signature covers appupdate.canonical(feed) = json.dumps(feed without
// "signature", sort_keys=True, separators=(",", ":"), ensure_ascii=False).
Signed sign(const std::map<std::string, Json>& feeds) {
    const kit::Ed25519Key key = kit::Ed25519Key::generate(), other = kit::Ed25519Key::generate();
    auto signed_text = [](const kit::Ed25519Key& k, const Json& f) {
        Json body = Json::object();
        for (const auto& [name, v] : f.members())
            if (name != "signature") body.set(name, v);
        const std::string canon = python_json_dumps(body, {.ensure_ascii = false, .sort_keys = true, .separators = std::pair{",", ":"}});
        const auto sig = k.sign(canon);
        Json out = f;
        out.set("signature", encoding::base64_encode(std::string(sig.begin(), sig.end())));
        return python_json_dumps(out);
    };
    Signed s;
    s.pub = key.public_base64();
    s.other_pub = other.public_base64();
    for (const auto& [k, v] : feeds) {
        s.raw[k] = signed_text(key, v);
        s.other[k] = signed_text(other, v);
    }
    return s;
}

std::string err_of(std::string_view raw, const std::string& pub, const std::vector<std::string>& hosts = {}) {
    auto v = crypto::verify_update_feed(raw, pub);
    if (!v) return v.error().message;
    auto f = au::parse_feed(*v, kFeedUrl, hosts);
    return f ? std::string() : f.error().message;
}

struct Fake {
    std::string raw;
    std::string error;        // fetch error (code "feed")
    std::string other_error;  // a non-feed failure
    int calls = 0;
};

au::Updater make(Fake& f, const std::string& pub, double* clock, std::string os = "27.2") {
    au::UpdaterOptions o;
    o.config = [pub] { return au::FeedConfig{kFeedUrl, pub, {}, "environment"}; };
    o.fetch = [&f](const std::string&, const std::string&) -> Result<std::string> {
        ++f.calls;
        if (!f.error.empty()) return std::unexpected(Error{"feed", f.error, 0});
        if (!f.other_error.empty()) return std::unexpected(Error{"RuntimeError", f.other_error, 0});
        return f.raw;
    };
    o.now = [clock] { return *clock; };
    o.version = "3.0.0";
    o.platform = au::platform_key();
    o.os_version = std::move(os);
    return au::Updater(std::move(o));
}

}   // namespace

TEST(appupdate_version_order) {
    const char* order[] = {"0.9.9", "3.0.0", "3.0.1", "3.1.0-alpha", "3.1.0-alpha.1", "3.1.0-alpha.beta", "3.1.0-beta.2",
                           "3.1.0-beta.10", "3.1.0-rc.1", "3.1.0", "3.10.0", "10.0.0"};
    for (std::size_t i = 0; i + 1 < std::size(order); ++i) {
        CHECK(au::version_key(order[i]).has_value());
        CHECK(*au::version_key(order[i]) < *au::version_key(order[i + 1]));
    }
    CHECK(au::is_newer("3.0.0", "3.0.1") && !au::is_newer("3.0.1", "3.0.0") && !au::is_newer("3.0.0", "3.0.0"));
    CHECK(au::is_newer("3.1.0-rc.1", "3.1.0") && !au::is_newer("3.1.0", "3.1.0-rc.9"));
    for (const char* bad : {"3.1", "v3.1.0", "03.1.0", "3.1.0-", "3.1.0+build", "3.1.0 ", "", "1.2.3.4",
                            "3.1.0-aaaaaaaaaaaaaaaaa", "3.1.0-a..b", "12345.0.0", "3.1.0-a.b.c.d.e.f"}) {
        CHECK(!au::version_key(bad).has_value());
        CHECK(!au::is_newer("3.0.0", bad));
    }
}

TEST(appupdate_stamps_and_clean_text) {
    CHECK_EQ(au::parse_stamp(Json("1970-01-02T00:00:00Z")).value_or(0), 86400.0);
    CHECK_EQ(au::parse_stamp(Json("2026-12-01T00:00:00Z")).value_or(0), 1796083200.0);
    for (const char* bad : {"2026-12-01", "2026-13-01T00:00:00Z", "2026-02-30T00:00:00Z", "2026-12-01T24:00:00Z",
                            "2026-12-01T00:00:60Z", "2026-12-01T00:00:00+00:00", "0000-01-01T00:00:00Z", " 2026-12-01T00:00:00Z"})
        CHECK(!au::parse_stamp(Json(bad)).has_value());
    CHECK(!au::parse_stamp(Json(5)).has_value());
    CHECK_EQ(au::clean_text("  \x01hello\x7f\tworld\n\xc2\xa0"), std::string("hello\tworld"));
    CHECK_EQ(au::parse_hosts(Json(" CDN.example.com., bad host,ok.example.org")),
             (std::vector<std::string>{"cdn.example.com", "ok.example.org"}));
}

TEST(appupdate_feed_parsing_matches_python) {
    std::map<std::string, Json> feeds{
        {"good", feed()},
        {"big", feed({{"notes", std::string(au::kMaxFeed + 10, 'x')}})},
        {"v_int", feed({{"version", 99}})}, {"v_prefix", feed({{"version", "v99.0.0"}})}, {"v_short", feed({{"version", "99.0"}})},
        {"r_bad", feed({{"released", "2027-13-40"}})}, {"r_int", feed({{"released", 20270115}})}, {"r_fmt", feed({{"released", "15/01/2027"}})},
        {"n_list", feed({{"notes", Json::array()}})}, {"n_long", feed({{"notes", std::string(au::kMaxNotes + 1, 'x')}})},
        {"os_int", feed({{"minimum_os", 27}})}, {"os_text", feed({{"minimum_os", "macOS 27"}})},
        {"c_text", feed({{"critical", "yes"}})}, {"c_int", feed({{"critical", 1}})},
        {"d_empty", feed({{"downloads", Json::object()}})}, {"d_list", feed({{"downloads", Json::array()}})},
        {"d_name", feed({{"downloads", Json::object({{"Mac OS", Json::object()}})}})},
        {"u_http", dl({{"url", "http://updates.example.com/a.dmg"}})}, {"u_cred", dl({{"url", "https://user:pw@updates.example.com/a.dmg"}})},
        {"u_port", dl({{"url", "https://updates.example.com:8443/a.dmg"}})}, {"u_js", dl({{"url", "javascript:alert(1)"}})},
        {"u_other", dl({{"url", "https://evil.example.net/a.dmg"}})}, {"u_suffix", dl({{"url", "https://updates.example.com.evil.net/a.dmg"}})},
        {"s_upper", dl({{"sha256", std::string(64, 'A')}})}, {"s_short", dl({{"sha256", std::string(62, 'a')}})},
        {"z_text", dl({{"size", "123"}})}, {"z_bool", dl({{"size", true}})}, {"z_zero", dl({{"size", 0}})},
        {"z_float", dl({{"size", 5.0}})}, {"cdn", dl({{"url", "https://cdn.example.org/a.dmg"}})},
        {"i_missing", feed({{"issued", Json()}})}, {"e_before", feed({{"expires", "2026-11-01T00:00:00Z"}})},
        {"e_bad", feed({{"expires", "tomorrow"}})},
    };
    Signed s = sign(feeds);
    REQUIRE(!s.pub.empty());
    auto ok = crypto::verify_update_feed(s.raw["good"], s.pub);
    REQUIRE(ok.has_value());
    auto parsed = au::parse_feed(*ok, kFeedUrl, {});
    REQUIRE(parsed.has_value());
    CHECK_EQ(std::string((*parsed)["version"].str()), std::string("99.1.0"));
    CHECK_EQ(std::string((*parsed)["notes"].str()), std::string("Faster model loading.\n- Fixes"));
    CHECK((*parsed)["expires"].is_null());
    CHECK(err_of(s.other["good"], s.pub).find("not signed with Astrala's key") != std::string::npos);
    CHECK(err_of(s.raw["big"], s.pub).find("256 KB") != std::string::npos);
    CHECK(err_of("{nope", s.pub).find("not valid JSON") != std::string::npos);
    CHECK(err_of(R"({"a": NaN})", s.pub).find("not valid JSON") != std::string::npos);
    CHECK(err_of(R"({"version": "1.0.0", "version": "99.0.0"})", s.pub).find("duplicated") != std::string::npos);
    CHECK(err_of("[1, 2]", s.pub).find("not a JSON object") != std::string::npos);
    CHECK(err_of(s.raw["good"], "").find("no signing key") != std::string::npos);
    const std::map<std::string, std::string> expect{
        {"v_int", "(version)"}, {"v_prefix", "(version)"}, {"v_short", "(version)"}, {"r_bad", "(released)"},
        {"r_int", "(released)"}, {"r_fmt", "(released)"}, {"n_list", "(notes)"}, {"n_long", "(notes)"},
        {"os_int", "(minimum_os)"}, {"os_text", "(minimum_os)"}, {"c_text", "(critical)"}, {"c_int", "(critical)"},
        {"d_empty", "(downloads)"}, {"d_list", "(downloads)"}, {"d_name", "(downloads)"}, {"u_http", "must be https"},
        {"u_cred", "must be https"}, {"u_port", "must be https"}, {"u_js", "must be https"}, {"u_other", "another host"},
        {"u_suffix", "another host"}, {"s_upper", "sha256"}, {"s_short", "sha256"}, {"z_text", "size"},
        {"z_bool", "size"}, {"z_zero", "size"}, {"z_float", "size"}, {"i_missing", "(issued)"},
        {"e_before", "(expires)"}, {"e_bad", "(expires)"}};
    for (const auto& [name, frag] : expect) {
        const std::string e = err_of(s.raw[name], s.pub);
        if (e.find(frag) == std::string::npos) std::fprintf(stderr, "case %s: %s\n", name.c_str(), e.c_str());
        CHECK(e.find(frag) != std::string::npos);
    }
    CHECK(!err_of(s.raw["cdn"], s.pub).empty());
    CHECK(err_of(s.raw["cdn"], s.pub, {"cdn.example.org"}).empty());
}

TEST(appupdate_check_fresh_rules) {
    const double now = *au::parse_stamp(Json("2026-12-09T00:00:00Z"));
    Json f = Json::object({{"version", "99.1.0"}, {"issued", "2026-12-01T00:00:00Z"}, {"expires", Json()}});
    CHECK(au::check_fresh(f, Json(), now).has_value());
    Json fut = f;
    fut.set("issued", "2026-12-11T00:00:00Z");
    CHECK(au::check_fresh(fut, Json(), now).error().message.find("dated in the future") != std::string::npos);
    fut.set("issued", "2026-12-09T23:00:00Z");   // within the day of clock slack
    CHECK(au::check_fresh(fut, Json(), now).has_value());
    Json exp = f;
    exp.set("expires", "2026-12-08T00:00:00Z");
    auto expired = au::check_fresh(exp, Json(), now);
    CHECK_EQ(std::string(expired.error().message),
             std::string("The update information is out of date (it expired 2026-12-08T00:00:00Z); it was ignored."));
    Json floor = Json::object({{"version", "99.2.0"}, {"issued", "2026-11-01T00:00:00Z"}});
    auto replay = au::check_fresh(f, floor, now);
    CHECK_EQ(std::string(replay.error().message),
             std::string("The update information is older than what this app has already seen (99.2.0, issued "
                         "2026-11-01T00:00:00Z); it was ignored."));
    floor = Json::object({{"version", "99.1.0"}, {"issued", "2026-12-05T00:00:00Z"}});
    CHECK(!au::check_fresh(f, floor, now).has_value());   // same version, older issue time: a replay
    floor = Json::object({{"version", "99.0.0"}, {"issued", "2026-11-05T00:00:00Z"}});
    CHECK(au::check_fresh(f, floor, now).has_value());
}

TEST(appupdate_updater_flow) {
    Signed s = sign({{"a", feed()}, {"b", feed({{"version", "99.2.0"}, {"issued", "2026-12-02T00:00:00Z"}})},
                     {"crit", feed({{"critical", true}})}, {"same", feed({{"version", "3.0.0"}})},
                     {"older", feed({{"version", "0.0.1"}})},
                     {"plan9", feed({{"downloads", Json::object({{"plan9-mips", Json::object({{"url", "https://updates.example.com/x"}, {"sha256", kSha}, {"size", 5}})}})}})},
                     {"os28", feed({{"minimum_os", "28.0"}})}, {"os27", feed({{"minimum_os", "27.1"}})},
                     {"replay", feed({{"issued", "2026-11-01T00:00:00Z"}})}});
    REQUIRE(!s.pub.empty());
    double clock = *au::parse_stamp(Json("2026-12-09T00:00:00Z"));
    // not configured: nothing is fetched
    {
        Fake f{.raw = s.raw["a"], .error = {}, .other_error = {}, .calls = 0};
        au::UpdaterOptions o;
        o.config = [] { return au::FeedConfig{}; };
        o.fetch = [&f](const std::string&, const std::string&) -> Result<std::string> { ++f.calls; return f.raw; };
        o.now = [&clock] { return clock; };
        o.version = "3.0.0";
        au::Updater u(std::move(o));
        Json st = u.check();
        CHECK_EQ(f.calls, 0);
        CHECK(!st["configured"].bool_or(true));
        CHECK_EQ(std::string(st["not_set_up"].str()), std::string(au::kNotSetUp));
        CHECK(!u.due());
    }
    Fake f{.raw = s.raw["a"], .error = {}, .other_error = {}, .calls = 0};
    au::Updater u = make(f, s.pub, &clock);
    CHECK(u.due());
    Json st = u.check(true);
    CHECK_EQ(f.calls, 1);
    CHECK(st["update_available"].bool_or(false) && st["prompt"].bool_or(false) && st["error"].is_null());
    CHECK_EQ(std::string(st["download"]["sha256"].str()), kSha);
    CHECK(st["latest"]["notes"].str().starts_with("Faster"));
    CHECK_EQ(std::string(st["feed_host"].str()), std::string("updates.example.com"));
    CHECK(!u.due());
    CHECK(!u.due(clock + au::kDay - 60));
    CHECK(u.due(clock + au::kDay + 1));
    CHECK_EQ(int(u.skip(Json("98.0.0")).error().status), 400);
    { auto r5 = u.skip(Json(5)); CHECK_EQ(std::string(r5.error().message), std::string("That is not the version on offer.")); }
    st = *u.skip(Json("99.1.0"));
    CHECK(st["skipped"].bool_or(false) && !st["prompt"].bool_or(true) && st["update_available"].bool_or(false));
    f.raw = s.raw["b"];
    st = u.check();
    CHECK(st["prompt"].bool_or(false) && !st["skipped"].bool_or(true));
    st = u.remind();
    CHECK(!st["prompt"].bool_or(true));
    CHECK(st["postponed_until"].double_or(0) > clock + au::kRemindSeconds - 60);
    clock += au::kRemindSeconds + 1;
    CHECK(u.status(true)["prompt"].bool_or(false));
    // non-admin view
    Json pub = u.status(false);
    CHECK(pub["update_available"].bool_or(false) && !pub["prompt"].bool_or(true));
    CHECK(!pub.contains("download") && !pub["latest"].contains("notes") && !pub.contains("error"));
    CHECK(!pub["can_check"].bool_or(true));
    CHECK(!pub.contains("feed_host"));
    // a replayed older feed is refused and the last result kept
    f.raw = s.raw["a"];
    st = u.check();
    CHECK(st["error"].str().find("older than what this app has already seen") != std::string::npos);
    CHECK_EQ(std::string(st["latest"]["version"].str()), std::string("99.2.0"));
    f.raw = "garbage";
    st = u.check();
    CHECK_EQ(std::string(st["error"].str()), std::string("The update information is not valid JSON."));
    f.raw.clear();
    f.other_error = "boom";
    { Json c5 = u.check(); CHECK_EQ(std::string(c5["error"].str()), std::string("The update check failed (RuntimeError).")); }
    // switching the automatic check off
    (void)u.set_auto(false);
    CHECK(!u.due(clock + 10 * au::kDay));
    CHECK(!u.status(true)["auto"].bool_or(true));
    // critical: cannot be skipped, can be postponed
    Fake fc{.raw = s.raw["crit"], .error = {}, .other_error = {}, .calls = 0};
    au::Updater uc = make(fc, s.pub, &clock);
    CHECK(uc.check()["latest"]["critical"].bool_or(false));
    CHECK_EQ(int(uc.skip(Json("99.1.0")).error().status), 409);
    CHECK(!uc.remind()["prompt"].bool_or(true));
    // equal / older versions are not offered
    for (const char* k : {"same", "older"}) {
        Fake fx{.raw = s.raw[k], .error = {}, .other_error = {}, .calls = 0};
        au::Updater ux = make(fx, s.pub, &clock);
        Json sx = ux.check();
        CHECK(sx["error"].is_null() && !sx["update_available"].bool_or(true) && sx["download"].is_null());
    }
    // platform and minimum OS
    Fake fp{.raw = s.raw["plan9"], .error = {}, .other_error = {}, .calls = 0};
    au::Updater up = make(fp, s.pub, &clock);
    Json sp = up.check();
    CHECK(sp["update_available"].bool_or(false) && !sp["prompt"].bool_or(true));
    CHECK(sp["blocked"].str().find("no download for this computer") != std::string::npos);
    Fake fo{.raw = s.raw["os28"], .error = {}, .other_error = {}, .calls = 0};
    au::Updater uo = make(fo, s.pub, &clock, "27.2");
    CHECK(uo.check()["blocked"].str().find("needs macOS 28.0") != std::string::npos);
    Fake fo2{.raw = s.raw["os27"], .error = {}, .other_error = {}, .calls = 0};
    au::Updater uo2 = make(fo2, s.pub, &clock, "27.2");
    CHECK(uo2.check()["prompt"].bool_or(false));
}

TEST(appupdate_config_sources_and_seam) {
    au::ConfigSources s;
    s.build = Json::object({{"url", ""}, {"public_key", ""}, {"download_hosts", Json::array()}});
    auto c = au::resolve_config(s);
    CHECK(c.url.empty() && c.public_key.empty() && c.source == "build");
    s.toml_url = "https://feed.example.com/f.json";
    s.toml_key = "QUJD";
    s.toml_hosts = {"CDN.example.com", "bad host"};
    c = au::resolve_config(s);
    CHECK_EQ(c.url, std::string("https://feed.example.com/f.json"));
    CHECK_EQ(c.public_key, std::string("QUJD"));
    CHECK_EQ(c.download_hosts, std::vector<std::string>{"cdn.example.com"});
    CHECK_EQ(c.source, std::string("astrala.toml"));
    s.env_url = " http://127.0.0.1:18720/feed.json ";
    s.env_hosts = "";
    c = au::resolve_config(s);
    CHECK_EQ(c.source, std::string("environment"));
    CHECK_EQ(c.url, std::string("http://127.0.0.1:18720/feed.json"));
    CHECK_EQ(c.download_hosts, std::vector<std::string>{"cdn.example.com"});
    CHECK(au::loopback_test("http://127.0.0.1:18720/feed.json", "environment", false));
    CHECK(!au::loopback_test("http://127.0.0.1:18720/feed.json", "environment", true));
    CHECK(!au::loopback_test("http://127.0.0.1:18720/feed.json", "astrala.toml", false));
    CHECK(!au::loopback_test("http://127.0.0.1/feed.json", "environment", false));
    CHECK(!au::loopback_test("http://u:p@127.0.0.1:18720/feed.json", "environment", false));
    CHECK(!au::loopback_test("http://localhost:18720/feed.json", "environment", false));
    CHECK(au::user_agent("3.0.0") == "Astrala/3.0.0 (" + au::platform_key() + ")");
    for (const char* url : {"http://updates.example.com/f.json", "https://updates.example.com:8443/f.json",
                            "https://u:p@updates.example.com/f.json", "ftp://updates.example.com/f.json"}) {
        auto r = au::fetch_feed(url, "astrala.toml", "3.0.0", false);
        REQUIRE(!r.has_value());
        CHECK_EQ(std::string(r.error().message), std::string("The update address must be an https:// address on the standard port."));
    }
    // a private address is refused before any connection (netguard rules through netclient)
    auto r = au::fetch_feed("https://10.0.0.1/f.json", "astrala.toml", "3.0.0", false);
    REQUIRE(!r.has_value());
    CHECK(r.error().message.starts_with("The update server could not be reached safely"));
}

TEST(appupdate_mutation_loop) {
    Signed s = sign({{"a", feed()}});
    REQUIRE(!s.pub.empty());
    const std::string base = s.raw["a"];
    std::uint64_t x = 0x5eed2500abcdULL;
    auto next = [&x] {
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        return x * 0x2545F4914F6CDD1DULL;
    };
    int accepted = 0;
    for (int i = 0; i < 3000; ++i) {
        std::string m = base;
        const int edits = static_cast<int>(next() % 4) + 1;
        for (int e = 0; e < edits && !m.empty(); ++e) {
            const std::size_t at = static_cast<std::size_t>(next() % m.size());
            switch (next() % 3) {
                case 0: m[at] = static_cast<char>(next() & 0xff); break;
                case 1: m.insert(m.begin() + static_cast<std::ptrdiff_t>(at), static_cast<char>(next() & 0xff)); break;
                default: m.erase(at, 1); break;
            }
        }
        auto v = crypto::verify_update_feed(m, s.pub);
        if (v) {
            auto p = au::parse_feed(*v, kFeedUrl, {});
            if (p) {
                ++accepted;
                (void)au::check_fresh(*p, Json(), 0);
            }
        }
    }
    CHECK(accepted < 3000);
    for (std::size_t cut = 0; cut < base.size(); ++cut) CHECK(!crypto::verify_update_feed(base.substr(0, cut), s.pub).has_value());
    // parse_feed on arbitrary verified-looking objects never crashes
    for (int i = 0; i < 2000; ++i) {
        Json f = feed();
        const char* keys[] = {"version", "released", "notes", "minimum_os", "critical", "issued", "expires", "downloads"};
        const Json vals[] = {Json(), Json(1), Json("x"), Json::array(), Json::object(), Json(true), Json(1e300), Json(-1)};
        f.set(keys[next() % 8], vals[next() % 8]);
        (void)au::parse_feed(f, kFeedUrl, {});
    }
}
