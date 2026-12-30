// Port of tests/unit/test_appx.py (astrala/features/appx.py, static/manifest.webmanifest, static/locales,
// static/js/i18n.js, static/css/tokens.css + appx.css) onto astrala::appmgmt. Builder port-u2.
// Differences, as the C++ library is specified:
//  - appx.contrast("red", "#fff") raises ValueError in Python; C++ contrast() takes checked input, so the refusal is
//    hex_colour_ok("red") == false (what every caller checks first).
//  - The random-colour sweep uses std::mt19937(7), not Python's random.Random(7): 300 other colours, same property.
//  - launch_agent_plist starts the astrala-server binary (LaunchAgentSpec), not python3 + server.py.
//  - The i18n module is run in node through astrala::proc when /opt/homebrew/bin/node or /usr/local/bin/node exists
//    (Python skipped without node as well); the script writes its JSON to a scratch file.
#include <filesystem>
#include <fstream>
#include <random>
#include <regex>
#include <set>
#include <sstream>

#include "appx.hpp"
#include "astrala/crypto/password.hpp"
#include "astrala/db/json.hpp"
#include "astrala/proc/process.hpp"
#include "features.hpp"
#include "helpers.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace appmgmt_test;
using astrala::Json;
using astrala::testing::TestApp;
namespace am = astrala::appmgmt;
namespace stdfs = std::filesystem;

namespace {

stdfs::path root() { return stdfs::path(ASTRALA_APP_ROOT); }
stdfs::path static_dir() { return root() / "static"; }

std::string slurp(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

Json load_json(const stdfs::path& p) {
    auto j = Json::parse(slurp(p));
    return j ? *j : Json();
}

double min_check(const Json& checks) {
    double m = 1e9;
    if (checks.is_object())
        for (const auto& [k, v] : checks.members()) m = std::min(m, v.double_or(0));
    else
        for (const auto& v : checks.items()) m = std::min(m, v.is_number() ? v.double_or(0) : v["ratio"].double_or(0));
    return m;
}

std::set<std::string> placeholders(const std::string& s) {
    static const std::regex re(R"(\{(\w+)\})");
    std::set<std::string> out;
    for (auto it = std::sregex_iterator(s.begin(), s.end(), re); it != std::sregex_iterator(); ++it) out.insert((*it)[1].str());
    return out;
}

std::map<std::string, std::string> hex_vars(const std::string& body) {
    static const std::regex re(R"((--[a-z0-9-]+):\s*(#[0-9a-fA-F]{6}))");
    std::map<std::string, std::string> out;
    for (auto it = std::sregex_iterator(body.begin(), body.end(), re); it != std::sregex_iterator(); ++it) out[(*it)[1].str()] = (*it)[2].str();
    return out;
}

// A seam installed before appx: what tmp_db.kv_set("appx.lock", ...) did before appx.install.
struct LockSeed {
    astrala::app::Feature f;
    explicit LockSeed(std::string hash) {
        f.name = "appx_ported_lock_seed";
        f.order = -100;
        f.install = [hash](astrala::app::Routes&, astrala::app::Services& svc) -> astrala::Status {
            return astrala::db::kv_set(svc.db(), "appx.lock",
                                       Json::object({{"enabled", true}, {"hash", hash}, {"idle_minutes", 0}, {"on_start", true}}));
        };
    }
};

std::unique_ptr<TestApp> seeded_app(const astrala::app::Feature& seed, std::string name, std::string mode) {
    base_env();
    astrala::testing::TestAppOptions o;
    o.features = {&seed, &am::appx_feature(), &am::license_feature()};
    o.mode = mode;
    o.name = std::move(name);
    if (mode == "server") o.principal = astrala::app::Principal{.id = "a1", .email = "", .name = "A", .role = astrala::app::Role::admin};
    return std::make_unique<TestApp>(std::move(o));
}

}   // namespace

TEST(appx_ported_contrast_reference_values) {
    CHECK(std::abs(am::contrast("#000000", "#ffffff") - 21.0) <= 0.01);
    CHECK(std::abs(am::contrast("#ffffff", "#ffffff") - 1.0) <= 1e-6);
    CHECK(std::abs(am::contrast("#777777", "#ffffff") - 4.48) <= 0.01);
    CHECK(am::contrast("#767676", "#ffffff") >= 4.5);
    CHECK(!am::hex_colour_ok("red"));
    CHECK(!am::hex_colour_ok("#fff"));
}

TEST(appx_ported_palette_is_aa_for_named_colours) {
    for (const char* hex : {"#ff0000", "#ffff00", "#00ff00", "#00ffff", "#0000ff", "#ff00ff", "#ffffff", "#000000", "#7a66f0", "#27c2ae",
                            "#ffc35a", "#808080", "#123456"}) {
        const Json pal = am::tonal_palette(hex);
        std::set<std::string> keys;
        for (const auto& [k, v] : pal.members()) keys.insert(k);
        CHECK(keys == (std::set<std::string>{"light", "dark"}));
        const double m = min_check(am::palette_checks(pal));
        CHECK_EQ(std::format("{} {}", hex, m >= 4.5), std::format("{} true", hex));
    }
}

TEST(appx_ported_palette_is_aa_for_random_colours) {
    std::mt19937 rng(7);
    for (int i = 0; i < 300; ++i) {
        const std::string hex = std::format("#{:06x}", rng() % 0x1000000U);
        const double m = min_check(am::palette_checks(am::tonal_palette(hex)));
        if (m < 4.5) CHECK_EQ(hex + " below AA", std::string());
    }
}

TEST(appx_ported_clean_prefs_accepts_and_rejects) {
    auto ok = am::clean_prefs(Json::parse(R"({"preset":"midnight","accent_hex":"#AABBCC","density":"compact","font_scale":1.1,
        "motion":"reduce","splash":"warp","lang":"ar","nav_order":["runs","chat","chat"],"nav_pinned":["chat"],"tour_done":true,
        "whatsnew_seen":"3.0.0","advanced":true})").value());
    REQUIRE(ok.has_value());
    CHECK((*ok)["accent_hex"] == Json("#aabbcc"));
    CHECK((*ok)["nav_order"] == Json::parse(R"(["runs","chat"])").value());
    CHECK((*ok)["advanced"] == Json(true));
    CHECK(am::default_prefs()["advanced"] == Json(false));   // Simple mode unless the account asks for more
    for (std::string_view bad : {R"({"preset":"neon"})", R"({"font_scale":3})", R"({"font_scale":true})", R"({"lang":"xx"})",
                                 R"({"accent_hex":"red"})", R"({"nav_order":["chat","../etc"]})", R"({"nav_order":"chat"})",
                                 R"({"tour_done":"yes"})", R"({"advanced":1})", R"({"nope":1})", R"({"motion":"fast"})", R"({"density":"tiny"})"}) {
        CHECK_EQ(std::format("{} {}", bad, am::clean_prefs(Json::parse(bad).value()).has_value()), std::format("{} false", bad));
    }
    CHECK(!am::clean_prefs(Json::object({{"whatsnew_seen", std::string(40, 'x')}})).has_value());
}

TEST(appx_ported_lock_on_start_and_server_mode) {
    auto hash = astrala::crypto::hash_password("correct horse");
    REQUIRE(hash.has_value());
    LockSeed seed(*hash);
    {
        auto a = seeded_app(seed.f, "appx-ported-onstart", "local");
        REQUIRE(a->ok());
        CHECK(a->get("/api/appx/lock").json()["locked"].truthy());   // locked at start
        CHECK_EQ(a->get("/api/appx/prefs").status, 423);
    }
    {
        auto a = seeded_app(seed.f, "appx-ported-server", "server");
        REQUIRE(a->ok());
        const Json st = a->get("/api/appx/lock").json();
        CHECK(!st["locked"].truthy());                                 // server mode: sign-in, not the lock
        CHECK_EQ(a->get("/api/appx/prefs").status, 200);
        CHECK_EQ(a->put("/api/appx/lock", R"({"enabled":false})").status, 400);
    }
}

TEST(appx_ported_sw_source_has_version_and_no_api_caching) {
    auto src = am::sw_source(root().string(), "1.2.3");
    REQUIRE(src.has_value());
    CHECK(src->find("__ASTRALA_SW_VERSION__") == std::string::npos);
    CHECK(src->find("astrala-shell-") != std::string::npos);
    CHECK(src->find("/api/") != std::string::npos);
    CHECK(src->find("navigate") != std::string::npos);
}

TEST(appx_ported_manifest_is_valid) {
    const Json m = load_json(static_dir() / "manifest.webmanifest");
    REQUIRE(m.is_object());
    for (const char* key : {"name", "short_name", "start_url", "scope", "display", "icons", "theme_color", "background_color", "id"})
        CHECK_EQ(std::format("{} {}", key, m.contains(key)), std::format("{} true", key));
    std::set<std::string> purposes;
    std::set<std::uint32_t> sizes;
    for (const Json& icon : m["icons"].items()) {
        purposes.insert(std::string(icon["purpose"].string_or("any")));
        std::string src(icon["src"].string_or(""));
        if (src.starts_with("/static/")) src = src.substr(8);
        const auto path = static_dir() / src;
        CHECK_EQ(std::format("{} {}", src, stdfs::is_regular_file(path)), std::format("{} true", src));
        if (icon["type"] == Json("image/png")) {
            const std::string sz(icon["sizes"].string_or(""));
            const auto x = sz.find('x');
            REQUIRE(x != std::string::npos);
            const std::uint32_t w = static_cast<std::uint32_t>(std::stoul(sz.substr(0, x)));
            const std::uint32_t h = static_cast<std::uint32_t>(std::stoul(sz.substr(x + 1)));
            const std::string head = slurp(path).substr(0, 24);
            REQUIRE(head.size() == 24U);
            CHECK(head.starts_with(std::string("\x89PNG\r\n\x1a\n", 8)));
            auto be32 = [&](std::size_t at) {
                std::uint32_t v = 0;
                for (std::size_t i = 0; i < 4; ++i) v = (v << 8U) | static_cast<unsigned char>(head[at + i]);
                return v;
            };
            CHECK_EQ(be32(16), w);
            CHECK_EQ(be32(20), h);
            sizes.insert(w);
        }
    }
    CHECK(purposes.contains("maskable"));
    CHECK(sizes.contains(192U) && sizes.contains(512U));
    for (const Json& s : m["shortcuts"].items()) CHECK(s["url"].string_or("").starts_with("/#/"));
}

TEST(appx_ported_launch_agent_plist) {
    am::LaunchAgentSpec s;
    s.program = "/opt/astrala/astrala-server";
    s.root = "/opt/astrala";
    s.port = 8123;
    s.data_dir = "/tmp/d";
    s.home = "/Users/x";
    const std::string p = am::launch_agent_plist(s);
    CHECK(p.find("<key>Label</key>\n\t<string>" + std::string(am::kLaunchLabel) + "</string>") != std::string::npos);
    CHECK(p.find("<key>RunAtLoad</key>\n\t<true/>") != std::string::npos);
    CHECK(p.find("<key>ProgramArguments</key>\n\t<array>\n\t\t<string>/opt/astrala/astrala-server</string>\n\t\t<string>--port</string>\n"
                 "\t\t<string>8123</string>\n\t</array>") != std::string::npos);
    CHECK(p.find("<key>ASTRALA_DATA</key>\n\t\t<string>/tmp/d</string>") != std::string::npos);
}

TEST(appx_ported_every_locale_has_every_shell_key) {
    const Json en = load_json(static_dir() / "locales" / "en.json");
    REQUIRE(en.is_object());
    CHECK(en.size() > 40U);
    for (const char* code : {"en", "es", "fr", "de", "pt", "ja", "zh-CN", "ar"}) {
        CHECK(am::clean_prefs(Json::object({{"lang", code}})).has_value());   // appx.LANGS
        const Json data = load_json(static_dir() / "locales" / (std::string(code) + ".json"));
        REQUIRE(data.is_object());
        for (const auto& [k, v] : en.members()) CHECK_EQ(std::format("{} {} {}", code, k, data.contains(k)), std::format("{} {} true", code, k));
        for (const auto& [k, v] : data.members()) {
            CHECK_EQ(std::format("{} {} {}", code, k, en.contains(k)), std::format("{} {} true", code, k));
            const bool text = v.is_string() && v.str().find_first_not_of(" \t\r\n") != std::string::npos;
            CHECK_EQ(std::format("{} {} {}", code, k, text), std::format("{} {} true", code, k));
            if (v.is_string() && en.contains(k)) CHECK(placeholders(v.str()) == placeholders(std::string(en[k].string_or(""))));
        }
    }
}

TEST(appx_ported_i18n_module_fallback_in_node) {
    std::optional<stdfs::path> node;
    for (const char* c : {"/opt/homebrew/bin/node", "/usr/local/bin/node"})
        if (stdfs::is_regular_file(c)) node = c;
    if (!node) {
        std::fprintf(stderr, "  skipped: node not installed\n");
        return;
    }
    const auto dir = stdfs::path(astrala::testing::scratch_base()) / "appx-ported-node";
    std::error_code ec;
    stdfs::remove_all(dir, ec);
    stdfs::create_directories(dir, ec);
    const auto out = dir / "out.json";
    const std::string script = std::format(R"(
import {{ makeTranslator, pickLanguage, isRtl }} from 'file://{}';
import {{ writeFileSync }} from 'node:fs';
const en = {{ 'a': 'Hello {{name}}', 'b': 'Only English' }};
const es = {{ 'a': 'Hola {{name}}' }};
const t = makeTranslator(es, en);
const out = [t('a', {{ name: 'Ana' }}), t('b'), t('missing.key'), t('missing.key', null, 'Fallback'),
  pickLanguage(['es-MX', 'en']), pickLanguage(['zh-Hans-CN']), pickLanguage(['zh-TW', 'pt-BR']), pickLanguage(['xx']),
  isRtl('ar'), isRtl('fr')];
writeFileSync('{}', JSON.stringify(out));
)", (static_dir() / "js" / "i18n.js").string(), out.string());
    std::ofstream(dir / "t.mjs") << script;
    astrala::proc::SpawnOptions sp;
    sp.argv = {node->string(), (dir / "t.mjs").string()};
    auto p = astrala::proc::Process::spawn(sp);
    REQUIRE(p.has_value());
    auto st = p->wait_for(std::chrono::seconds(30));
    REQUIRE(st.has_value());
    CHECK(st->success());
    CHECK(load_json(out) == Json::parse(R"(["Hola Ana","Only English","missing.key","Fallback","es","zh-CN","pt","en",true,false])").value());
    stdfs::remove_all(dir, ec);
}

TEST(appx_ported_theme_presets_meet_aa) {
    const std::string tokens = slurp(static_dir() / "css" / "tokens.css");
    const std::string appx = slurp(static_dir() / "css" / "appx.css");
    auto base = [&](std::string_view theme) {
        const std::string sel = theme == "light" ? ":root, [data-theme='light'] {" : "[data-theme='dark'] {";
        const auto at = tokens.find(sel);
        if (at == std::string::npos) return std::map<std::string, std::string>();
        const auto start = at + sel.size();
        return hex_vars(tokens.substr(start, tokens.find('}', start) - start));
    };
    static const std::regex block(R"((\[data-preset='[a-z]+'\]\[data-theme='[a-z]+'\])\s*\{([^}]*)\})");
    int blocks = 0;
    const std::vector<std::pair<std::string, std::string>> pairs = {
        {"--on-surface", "--surface"}, {"--on-surface-variant", "--surface"}, {"--on-surface", "--surface-high"},
        {"--primary", "--surface"}, {"--on-primary", "--primary"}, {"--on-primary-container", "--primary-container"},
        {"--on-secondary-container", "--secondary-container"}};
    for (auto it = std::sregex_iterator(appx.begin(), appx.end(), block); it != std::sregex_iterator(); ++it) {
        ++blocks;
        const std::string sel = (*it)[1].str();
        auto merged = base(sel.find("dark") != std::string::npos ? "dark" : "light");
        for (const auto& [k, v] : hex_vars((*it)[2].str())) merged[k] = v;
        for (const auto& [fg, bg] : pairs) {
            REQUIRE(merged.contains(fg) && merged.contains(bg));
            const double c = am::contrast(merged[fg], merged[bg]);
            CHECK_EQ(std::format("{} {} {} {}", sel, fg, bg, c >= 4.5), std::format("{} {} {} true", sel, fg, bg));
        }
    }
    CHECK(blocks >= 6);
}
