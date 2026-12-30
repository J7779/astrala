// Python matched: astrala/features/appx.py (DEFAULT_PREFS, clean_prefs, load_prefs, save_prefs, contrast,
// tonal_palette, palette_checks, AppLock, LockGate, LOCK_PAGE, launch_agent_plist, sw_source, the routes) and
// Python's colorsys (rgb_to_hls / hls_to_rgb, ported for byte-identical palettes).
#include "appx.hpp"

#if !ASTRALA_WINDOWS
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>

#include "astrala/app/errors.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/base/clock.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/crypto/password.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/process.hpp"
#include "features.hpp"

namespace astrala::appmgmt {

using app::Context;
using app::HandlerResult;
using app::JsonReply;
using app::RawReply;
using app::Reply;

namespace {

constexpr std::array<std::string_view, 12> kNavPages = {"chat", "agents", "models", "analytics", "sessions", "compare",
                                                        "api",  "admin",  "create", "projects",  "workbench", "runs"};
constexpr std::array<std::string_view, 3> kOptionalPages = {"create", "workbench", "runs"};
constexpr std::array<std::string_view, 5> kPresets = {"default", "midnight", "aurora", "solar", "contrast"};
constexpr std::array<std::string_view, 4> kSplashes = {"classic", "constellation", "warp", "shooting"};
constexpr std::array<std::string_view, 8> kLangs = {"en", "es", "fr", "de", "pt", "ja", "zh-CN", "ar"};

template <std::size_t N>
bool one_of(const Json& v, const std::array<std::string_view, N>& set) {
    return v.is_string() && std::ranges::find(set, std::string_view(v.str())) != set.end();
}

std::size_t code_points(std::string_view s) noexcept {
    return static_cast<std::size_t>(std::ranges::count_if(s, [](char c) { return (static_cast<unsigned char>(c) & 0xC0U) != 0x80U; }));
}

// round(x, n) as Python (correctly rounded on the exact binary value).
double py_round(double x, int digits) {
    const std::string s = std::format("{:.{}f}", x, digits);
    return std::strtod(s.c_str(), nullptr);
}

// Python float x % 1.0.
double mod1(double x) {
    double m = std::fmod(x, 1.0);
    if (m != 0.0 && m < 0.0) m += 1.0;
    return m;
}

struct Rgb { double r, g, b; };

Rgb hex_rgb(std::string_view hex) {
    auto byte = [&](std::size_t i) {
        auto nib = [](char c) -> int { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
        return static_cast<double>(nib(hex[i]) * 16 + nib(hex[i + 1])) / 255.0;
    };
    return {byte(1), byte(3), byte(5)};
}

std::string rgb_hex(Rgb c) {
    auto one = [](double x) { return static_cast<int>(std::nearbyint(std::max(0.0, std::min(1.0, x)) * 255)); };
    return std::format("#{:02x}{:02x}{:02x}", one(c.r), one(c.g), one(c.b));
}

double lin(double c) { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); }

double luminance(std::string_view hex) {
    const Rgb c = hex_rgb(hex);
    return 0.2126 * lin(c.r) + 0.7152 * lin(c.g) + 0.0722 * lin(c.b);
}

struct Hls { double h, l, s; };

Hls rgb_to_hls(Rgb c) {
    const double maxc = std::max({c.r, c.g, c.b}), minc = std::min({c.r, c.g, c.b});
    const double sumc = maxc + minc, rangec = maxc - minc, l = sumc / 2.0;
    if (minc == maxc) return {0.0, l, 0.0};
    const double s = l <= 0.5 ? rangec / sumc : rangec / (2.0 - maxc - minc);
    const double rc = (maxc - c.r) / rangec, gc = (maxc - c.g) / rangec, bc = (maxc - c.b) / rangec;
    double h = 0;
    if (c.r == maxc) h = bc - gc;
    else if (c.g == maxc) h = 2.0 + rc - bc;
    else h = 4.0 + gc - rc;
    return {mod1(h / 6.0), l, s};
}

double hls_v(double m1, double m2, double hue) {
    hue = mod1(hue);
    if (hue < 1.0 / 6.0) return m1 + (m2 - m1) * hue * 6.0;
    if (hue < 0.5) return m2;
    if (hue < 2.0 / 3.0) return m1 + (m2 - m1) * (2.0 / 3.0 - hue) * 6.0;
    return m1;
}

Rgb hls_to_rgb(double h, double l, double s) {
    if (s == 0.0) return {l, l, l};
    const double m2 = l <= 0.5 ? l * (1.0 + s) : l + s - (l * s);
    const double m1 = 2.0 * l - m2;
    return {hls_v(m1, m2, h + 1.0 / 3.0), hls_v(m1, m2, h), hls_v(m1, m2, h - 1.0 / 3.0)};
}

std::string tone(double h, double s, double l) {
    return rgb_hex(hls_to_rgb(h, std::max(0.0, std::min(1.0, l)), std::max(0.0, std::min(1.0, s))));
}

std::string fit(double h, double s, double l, const std::vector<std::string>& against, double target, double step) {
    for (int i = 0; i < 200; ++i) {
        const std::string c = tone(h, s, l);
        if (std::ranges::all_of(against, [&](const std::string& x) { return contrast(c, x) >= target; })) return c;
        l += step;
        if (l < 0 || l > 1) break;
    }
    return step < 0 ? "#000000" : "#ffffff";
}

const std::vector<std::string>& surfaces(std::string_view mode) {
    static const std::vector<std::string> light{"#fcf8ff", "#ebe6f0", "#ffffff"};
    static const std::vector<std::string> dark{"#131318", "#2a2930", "#0e0d13"};
    return mode == "light" ? light : dark;
}

HandlerResult body_object(Context& ctx) {
    auto body = ctx.json_any();
    if (!body || !body->is_object()) return std::unexpected(app::http_error(400, "Expected a JSON object."));
    return Reply(JsonReply{std::move(*body), 200, {}});
}

std::string truncate_chars(std::string_view s, std::size_t n) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0U) != 0x80U) {
            if (count == n) return std::string(s.substr(0, i));
            ++count;
        }
    }
    return std::string(s);
}

// str(body.get(key) or "")[:1024] for the passphrase fields.
std::string pass_of(const Json& body, std::string_view key) {
    const Json& v = body[key];
    if (v.is_string()) return truncate_chars(v.str(), kLockPassMax);
    if (v.is_null() || (v.is_bool() && !v.bool_or(false)) || (v.is_int() && v.int_or(0) == 0)) return "";
    if (v.is_bool()) return "True";
    if (v.is_int()) return std::to_string(v.int_or(0));
    return truncate_chars(v.dump(), kLockPassMax);
}

HandlerResult too_many(double wait) {
    const std::string msg = "Too many attempts. Try again shortly.";
    return Reply(JsonReply{Json::object({{"error", Json(msg)}, {"detail", Json(msg)}, {"retry_after", Json(py_round(wait, 1))}}),
                           429, {{"Retry-After", std::to_string(static_cast<std::int64_t>(wait) + 1)}}});
}

std::string xml_escape(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out += c;
    }
    return out;
}

std::string executable_path() {
    auto p = proc::current_executable();   // canonical (macOS _NSGetExecutablePath, Linux /proc/self/exe)
    return p ? p->string() : std::string();
}

}   // namespace

// ------------------------------------------------------------------ preferences

Json default_prefs() {
    return Json::object({{"preset", Json("default")}, {"accent_hex", Json("")}, {"density", Json("comfortable")},
                         {"font_scale", Json(1.0)}, {"motion", Json("system")}, {"splash", Json("classic")},
                         {"lang", Json("")}, {"nav_order", Json::array()}, {"nav_pinned", Json::array()},
                         {"tour_done", Json(false)}, {"whatsnew_seen", Json("")}, {"advanced", Json(false)}});
}

bool hex_colour_ok(std::string_view hex) noexcept {
    if (hex.size() == 8 && hex.back() == '\n') hex.remove_suffix(1);
    return hex.size() == 7 && hex[0] == '#' &&
           std::ranges::all_of(hex.substr(1), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
}

Result<Json> clean_prefs(const Json& patch) {
    if (!patch.is_object()) return fail("invalid", "Expected an object.", 400);
    const Json defaults = default_prefs();
    Json out = Json::object();
    for (const auto& [k, v0] : patch.members()) {
        Json v = v0;
        if (defaults.find(k) == nullptr) return fail("invalid", std::format("Unknown preference: {}", k), 400);
        if ((k == "preset" && !one_of(v, kPresets)) || (k == "splash" && !one_of(v, kSplashes)))
            return fail("invalid", std::format("{}: unknown value", k), 400);
        if (k == "density" && !(v.is_string() && (v.str() == "comfortable" || v.str() == "compact")))
            return fail("invalid", "density: comfortable or compact", 400);
        if (k == "motion" && !(v.is_string() && (v.str() == "system" || v.str() == "reduce" || v.str() == "full")))
            return fail("invalid", "motion: system, reduce or full", 400);
        if (k == "lang" && !(v.is_string() && v.str().empty()) && !one_of(v, kLangs))
            return fail("invalid", "lang: unsupported language", 400);
        if (k == "accent_hex" && !(v.is_string() && v.str().empty()) && !(v.is_string() && hex_colour_ok(v.str())))
            return fail("invalid", "accent_hex: #rrggbb or empty", 400);
        if (k == "font_scale") {
            if (v.is_bool() || !v.is_number() || !(v.double_or(0) >= 0.85 && v.double_or(0) <= 1.3))
                return fail("invalid", "font_scale: 0.85 to 1.3", 400);
            v = Json(py_round(v.double_or(1.0), 3));
        }
        if (k == "nav_order" || k == "nav_pinned") {
            if (!v.is_array() || v.size() > kNavPages.size()) return fail("invalid", std::format("{}: a list of page names", k), 400);
            Json pages = Json::array();
            std::vector<std::string> seen;
            for (std::size_t i = 0; i < v.size(); ++i) {
                if (!one_of(v[i], kNavPages)) return fail("invalid", std::format("{}: a list of page names", k), 400);
                if (std::ranges::find(seen, v[i].str()) == seen.end()) {
                    seen.push_back(v[i].str());
                    pages.push_back(v[i]);
                }
            }
            v = std::move(pages);
        }
        if (k == "tour_done" && !v.is_bool()) return fail("invalid", "tour_done: true or false", 400);
        if (k == "advanced" && !v.is_bool()) return fail("invalid", "advanced: true or false", 400);
        if (k == "whatsnew_seen" && !(v.is_string() && code_points(v.str()) <= 32))
            return fail("invalid", "whatsnew_seen: a version string", 400);
        if (k == "accent_hex") {
            std::string lower = v.str();
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            v = Json(std::move(lower));
        }
        out.set(k, std::move(v));
    }
    return out;
}

Json load_prefs(app::Services& svc, std::string_view user_id) {
    Json prefs = default_prefs();
    auto row = svc.db().one("SELECT data FROM appx_prefs WHERE user_id = ?", {db::Value(user_id)});
    if (row && *row) {
        const std::string* text = (**row)["data"].as_text();
        if (text != nullptr) {
            if (auto stored = Json::parse(*text); stored && stored->is_object()) {
                Json known = Json::object();
                for (const auto& [k, v] : stored->members())
                    if (prefs.find(k) != nullptr) known.set(k, v);
                if (auto clean = clean_prefs(known))
                    for (const auto& [k, v] : clean->members()) prefs.set(k, v);
            }
        }
    }
    return prefs;
}

Result<Json> save_prefs(app::Services& svc, std::string_view user_id, const Json& patch) {
    Json prefs = load_prefs(svc, user_id);
    auto clean = clean_prefs(patch);
    if (!clean) return std::unexpected(clean.error());
    for (const auto& [k, v] : clean->members()) prefs.set(k, v);
    auto r = svc.db().execute(
        "INSERT INTO appx_prefs (user_id, data, updated) VALUES (?, ?, ?) "
        "ON CONFLICT(user_id) DO UPDATE SET data = excluded.data, updated = excluded.updated",
        {db::Value(user_id), db::Value(python_json_dumps(prefs)), db::Value(svc.clock().now())});
    if (!r) return std::unexpected(r.error());
    return prefs;
}

// ------------------------------------------------------------------ colour

double contrast(std::string_view a, std::string_view b) {
    const double la = luminance(a), lb = luminance(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

Json tonal_palette(std::string_view hex) {
    const Hls hls = rgb_to_hls(hex_rgb(hex));
    const double h = hls.h, l0 = hls.l;
    const double s = std::max(0.18, std::min(hls.s, 0.85));
    auto with_white = [](std::vector<std::string> v) {
        v.emplace_back("#ffffff");
        return v;
    };
    Json out = Json::object();
    {
        const std::string primary = fit(h, s, std::min(l0, 0.5), with_white(surfaces("light")), kWcagAA, -0.01);
        const std::string pc = tone(h, std::min(s, 0.7), 0.9);
        const std::string opc = fit(h, s, 0.2, {pc}, kWcagAA, -0.01);
        const std::string sec = fit(h, s * 0.25, 0.42, with_white(surfaces("light")), kWcagAA, -0.01);
        const std::string sc = tone(h, s * 0.35, 0.9);
        const std::string osc = fit(h, s * 0.3, 0.15, {sc}, kWcagAA, -0.01);
        out.set("light", Json::object({{"--primary", Json(primary)}, {"--on-primary", Json("#ffffff")},
                                       {"--primary-container", Json(pc)}, {"--on-primary-container", Json(opc)},
                                       {"--secondary", Json(sec)}, {"--on-secondary", Json("#ffffff")},
                                       {"--secondary-container", Json(sc)}, {"--on-secondary-container", Json(osc)},
                                       {"--inverse-primary", Json(tone(h, s, 0.8))}, {"--chart-1", Json(primary)}}));
    }
    {
        const std::string primary = fit(h, s, std::max(l0, 0.72), surfaces("dark"), kWcagAA, 0.01);
        const std::string onp = fit(h, s, 0.2, {primary}, kWcagAA, -0.01);
        const std::string pc = tone(h, std::min(s, 0.6), 0.3);
        const std::string opc = fit(h, s, 0.88, {pc}, kWcagAA, 0.01);
        const std::string sec = fit(h, s * 0.25, 0.78, surfaces("dark"), kWcagAA, 0.01);
        const std::string sc = tone(h, s * 0.25, 0.28);
        const std::string osc = fit(h, s * 0.3, 0.88, {sc}, kWcagAA, 0.01);
        out.set("dark", Json::object({{"--primary", Json(primary)}, {"--on-primary", Json(onp)},
                                      {"--primary-container", Json(pc)}, {"--on-primary-container", Json(opc)},
                                      {"--secondary", Json(sec)},
                                      {"--on-secondary", Json(fit(h, s * 0.25, 0.2, {sec}, kWcagAA, -0.01))},
                                      {"--secondary-container", Json(sc)}, {"--on-secondary-container", Json(osc)},
                                      {"--inverse-primary", Json(tone(h, s, 0.4))}, {"--chart-1", Json(primary)}}));
    }
    return out;
}

Json palette_checks(const Json& pal) {
    constexpr std::pair<std::string_view, std::string_view> pairs[] = {
        {"--on-primary", "--primary"}, {"--on-primary-container", "--primary-container"},
        {"--on-secondary", "--secondary"}, {"--on-secondary-container", "--secondary-container"}};
    Json out = Json::object();
    for (const auto& [mode, roles] : pal.members()) {
        for (const auto& [fg, bg] : pairs)
            out.set(std::format("{}:{}/{}", mode, fg, bg), Json(py_round(contrast(roles[fg].str(), roles[bg].str()), 2)));
        const auto& surf = surfaces(mode);
        for (std::size_t i = 0; i < surf.size(); ++i)
            out.set(std::format("{}:--primary/surface{}", mode, i), Json(py_round(contrast(roles["--primary"].str(), surf[i]), 2)));
    }
    return out;
}

// ------------------------------------------------------------------ LaunchAgent

std::string launch_agent_plist(const LaunchAgentSpec& spec) {
    // plistlib.dumps(sort_keys=True): EnvironmentVariables, KeepAlive, Label, ProcessType, ProgramArguments, RunAtLoad,
    // StandardErrorPath, StandardOutPath, WorkingDirectory.
    const std::string logs = spec.home + "/Library/Logs/Astrala.log";
    std::string out =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n\t<key>EnvironmentVariables</key>\n";
    if (spec.data_dir) {
        out += "\t<dict>\n\t\t<key>ASTRALA_DATA</key>\n\t\t<string>" + xml_escape(*spec.data_dir) + "</string>\n\t</dict>\n";
    } else {
        out += "\t<dict/>\n";
    }
    out += "\t<key>KeepAlive</key>\n\t<false/>\n";
    out += "\t<key>Label</key>\n\t<string>" + std::string(kLaunchLabel) + "</string>\n";
    out += "\t<key>ProcessType</key>\n\t<string>Interactive</string>\n";
    out += "\t<key>ProgramArguments</key>\n\t<array>\n";
    std::vector<std::string> args{spec.program};   // launch_agent_plist: no --host (local mode's default address)
    if (spec.port) {
        args.emplace_back("--port");
        args.push_back(std::to_string(*spec.port));
    }
    for (const auto& a : args) out += "\t\t<string>" + xml_escape(a) + "</string>\n";
    out += "\t</array>\n";
    out += "\t<key>RunAtLoad</key>\n\t<true/>\n";
    out += "\t<key>StandardErrorPath</key>\n\t<string>" + xml_escape(logs) + "</string>\n";
    out += "\t<key>StandardOutPath</key>\n\t<string>" + xml_escape(logs) + "</string>\n";
    out += "\t<key>WorkingDirectory</key>\n\t<string>" + xml_escape(spec.root) + "</string>\n";
    out += "</dict>\n</plist>\n";
    return out;
}

AppxOptions default_appx_options() {
    AppxOptions o;
    const char* dir = std::getenv("ASTRALA_LAUNCHAGENTS_DIR");   // NOLINT(concurrency-mt-unsafe)
    const char* home = std::getenv("HOME");                      // NOLINT(concurrency-mt-unsafe)
    o.launch_agents_dir = (dir != nullptr && *dir != '\0') ? std::string(dir)
                                                           : std::string(home != nullptr ? home : "") + "/Library/LaunchAgents";
    if (std::getenv("ASTRALA_NO_LAUNCHCTL") == nullptr) {   // NOLINT(concurrency-mt-unsafe)
        o.launchctl = [](const std::vector<std::string>& args) {
            proc::SpawnOptions sp;
            sp.argv = {"/bin/launchctl"};
            sp.argv.insert(sp.argv.end(), args.begin(), args.end());
            (void)proc::run_capture(std::move(sp), proc::CaptureLimits{.timeout = std::chrono::seconds(20)});
        };
    }
    o.program = executable_path();
    return o;
}

// ------------------------------------------------------------------ lock

AppLock::AppLock(app::Services& svc) : svc_(svc), last_activity_(clock::monotonic()) {}

Json AppLock::config() {
    std::lock_guard lock(mutex_);
    if (!cfg_) {
        auto stored = db::kv_get(svc_.db(), "appx.lock");
        if (stored && stored->is_object()) cfg_ = *stored;
        else cfg_ = Json::object({{"enabled", Json(false)}, {"hash", Json("")}, {"idle_minutes", Json(15)}, {"on_start", Json(true)}});
    }
    return *cfg_;
}

void AppLock::save(const Json& cfg) {
    std::lock_guard lock(mutex_);
    (void)db::kv_set(svc_.db(), "appx.lock", cfg);
    cfg_ = cfg;
}

bool AppLock::active() {
    if (svc_.config().is_server()) return false;
    const Json c = config();
    const Json& h = c["hash"];
    const bool has_hash = h.is_string() ? !h.str().empty() : (!h.is_null() && !(h.is_bool() && !h.bool_or(false)));
    const Json& e = c["enabled"];
    const bool enabled = e.is_bool() ? e.bool_or(false) : (e.is_int() ? e.int_or(0) != 0 : (e.is_string() && !e.str().empty()));
    return enabled && has_hash;
}

void AppLock::check_idle_locked() {
    if (!active()) {
        locked_ = false;
        return;
    }
    const std::int64_t idle = config()["idle_minutes"].int_or(0);
    if (idle > 0 && clock::monotonic() - last_activity_ > std::chrono::seconds(idle * 60)) locked_ = true;
}

bool AppLock::is_locked() {
    std::lock_guard lock(mutex_);
    check_idle_locked();
    return locked_;
}

void AppLock::set_locked(bool locked) {
    std::lock_guard lock(mutex_);
    locked_ = locked;
}

void AppLock::touch() {
    std::lock_guard lock(mutex_);
    last_activity_ = clock::monotonic();
}

void AppLock::activity() {
    std::lock_guard lock(mutex_);
    if (!is_locked()) last_activity_ = clock::monotonic();
}

std::pair<bool, double> AppLock::check(std::string_view passphrase) {
    std::lock_guard lock(mutex_);   // no interleaving between the check and the count
    const auto now = clock::monotonic();
    auto seconds = [](auto d) { return std::chrono::duration<double>(d).count(); };
    if (now < retry_at_) return {false, seconds(retry_at_ - now)};
    const Json c = config();
    const std::optional<std::string_view> stored =
        (c["hash"].is_string() && !c["hash"].str().empty()) ? std::optional<std::string_view>(c["hash"].str()) : std::nullopt;
    if (crypto::verify_password(passphrase, stored)) {
        fails_ = 0;
        retry_at_ = {};
        return {true, 0.0};
    }
    ++fails_;
    if (fails_ >= kLockMaxFreeFails) {
        const double wait = std::min(kLockMaxBackoff, std::pow(2.0, static_cast<double>(fails_ - kLockMaxFreeFails + 1)));
        retry_at_ = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(wait));
    }
    return {false, std::max(0.0, seconds(retry_at_ - now))};
}

std::pair<bool, double> AppLock::unlock(std::string_view passphrase) {
    std::lock_guard lock(mutex_);
    auto r = check(passphrase);
    if (r.first) {
        locked_ = false;
        last_activity_ = clock::monotonic();
    }
    return r;
}

// Python's bool(value) for a JSON value.
static bool py_truthy(const Json& v) {
    switch (v.kind()) {
        case Json::Kind::null: return false;
        case Json::Kind::boolean: return v.bool_or(false);
        case Json::Kind::integer:
        case Json::Kind::real: return v.double_or(0) != 0;
        case Json::Kind::string: return !v.str().empty();
        case Json::Kind::array:
        case Json::Kind::object: return v.size() != 0;
    }
    return false;
}

Json AppLock::state() {
    std::lock_guard lock(mutex_);
    const Json c = config();
    const Json* on_start = c.find("on_start");
    return Json::object({{"available", Json(!svc_.config().is_server())},
                         {"enabled", Json(active())},
                         {"locked", Json(is_locked())},
                         {"idle_minutes", Json(c["idle_minutes"].int_or(0))},
                         {"on_start", Json(on_start == nullptr || py_truthy(*on_start))}});
}

bool AppLock::web_key_request(const Context& ctx) {
    const auto auth = ctx.header("authorization");
    const auto xkey = ctx.header("x-astrala-key");
    std::string token;
    if (auth) {
        const std::string_view a = *auth;
        const auto sp = a.find(' ');
        std::string_view scheme = sp == std::string_view::npos ? a : a.substr(0, sp);
        std::string_view cred = sp == std::string_view::npos ? std::string_view() : a.substr(sp + 1);
        while (!cred.empty() && std::isspace(static_cast<unsigned char>(cred.front())) != 0) cred.remove_prefix(1);
        while (!cred.empty() && std::isspace(static_cast<unsigned char>(cred.back())) != 0) cred.remove_suffix(1);
        std::string low(scheme);
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (low == "bearer" && !cred.empty()) token = std::string(cred);
    }
    if (token.empty() && xkey) {
        std::string_view x = *xkey;
        while (!x.empty() && std::isspace(static_cast<unsigned char>(x.front())) != 0) x.remove_prefix(1);
        while (!x.empty() && std::isspace(static_cast<unsigned char>(x.back())) != 0) x.remove_suffix(1);
        token = std::string(x);
    }
    if (token.empty() || token.size() > 700 || !(token.starts_with("wk_") || token.starts_with("ws_"))) return false;
    return svc_.publisher().authenticate(token).has_value();
}

bool AppLock::refuses(const Context& ctx) {
    const std::string_view path = ctx.path(), method = ctx.method();
    const bool api = path.starts_with("/api/");
    const bool model_api = !api && (path == "/v1" || path.starts_with("/v1/") || path == "/ollama" || path.starts_with("/ollama/"));
    if (!(api || model_api || path == "/") || !is_locked()) return false;
    if (api) {
        if ((method == "GET" && path == "/api/appx/lock") || (method == "POST" && path == "/api/appx/lock/unlock")) return false;
        constexpr std::string_view pub = "/api/pub/";
        if (path.starts_with(pub)) {
            const std::string_view rest = path.substr(pub.size());
            if (rest == "session" || rest == "chat" || rest == "feedback" || rest == "agent") return false;
            if (rest.starts_with("conversations/") && rest.size() > 14 && rest.substr(14).find('/') == std::string_view::npos)
                return false;
        }
        return true;
    }
    if (model_api) {
        if (method == "OPTIONS") return false;   // CORS preflight for web keys: no credentials, no data
        const bool v1 = (method == "GET" && path == "/v1/models") || (method == "POST" && path == "/v1/chat/completions");
        return !(v1 && web_key_request(ctx));
    }
    return true;
}

std::optional<app::RawReply> AppLock::page_gate(const Context& ctx) {
    if (ctx.path() != "/" || ctx.listener() == "lan" || !refuses(ctx)) return std::nullopt;
    return app::RawReply{303, "", {{"Location", "/lock"}, {"Cache-Control", "no-store"}}, std::string()};
}

std::optional<JsonReply> AppLock::gate(const Context& ctx) {
    if (ctx.path() == "/" || ctx.listener() == "lan" || !refuses(ctx)) return std::nullopt;   // "/": page_gate
    const std::string msg = "Astrala is locked.";
    return JsonReply{Json::object({{"error", Json(msg)}, {"detail", Json(msg)}, {"locked", Json(true)}}), 423,
                     {{"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"}, {"X-Astrala-Locked", "1"}}};
}

std::string lock_page_html(std::string_view nonce) {
    std::string page = R"(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="color-scheme" content="light dark"><title>Astrala is locked</title>
<link rel="icon" href="/static/brand/favicon.svg" type="image/svg+xml">
<link rel="stylesheet" href="/static/css/tokens.css"><link rel="stylesheet" href="/static/css/base.css">
<link rel="stylesheet" href="/static/css/appx.css">
</head><body class="lock-body">
<main class="lock-card" aria-labelledby="lock-title">
  <img src="/static/brand/icon.svg" alt="" width="64" height="64">
  <h1 id="lock-title" class="title-l">Astrala is locked</h1>
  <p class="body-m muted">Enter your passphrase to continue.</p>
  <form id="lock-form" class="lock-form" autocomplete="off">
    <input class="input" id="lock-pass" type="password" name="passphrase" aria-label="Passphrase" autocomplete="current-password" required autofocus>
    <button class="btn filled" type="submit">Unlock</button>
  </form>
  <p class="lock-msg body-s" id="lock-msg" role="alert"></p>
</main>
<script nonce="{nonce}" src="/static/js/applock.js"></script>
</body></html>)";
    const std::string_view mark = "{nonce}";
    const auto at = page.find(mark);
    page.replace(at, mark.size(), nonce);   // the nonce is base64url: nothing to escape
    return page;
}

Result<std::string> sw_source(std::string_view root, std::string_view version) {
    const std::filesystem::path stat = std::filesystem::path(root) / "static";
    crypto::Sha256 h;
    h.update(version);
    for (const std::string_view rel : {"index.html", "js/app.js", "css/app.css", "css/appx.css", "offline.html", "sw.js"}) {
        if (auto data = fs::read_file(stat / rel, 64 * 1024 * 1024)) h.update(std::string_view(*data));
    }
    const auto digest = h.finish();
    std::string hex;
    for (const auto b : digest) hex += std::format("{:02x}", static_cast<unsigned>(b));
    auto src = fs::read_file(stat / "sw.js", 4 * 1024 * 1024);
    if (!src) return std::unexpected(src.error());
    const std::string repl = std::format("{}-{}", version, hex.substr(0, 12));
    std::string out;
    const std::string_view mark = "__ASTRALA_SW_VERSION__";
    std::string_view rest = *src;
    for (auto at = rest.find(mark); at != std::string_view::npos; at = rest.find(mark)) {
        out += rest.substr(0, at);
        out += repl;
        rest.remove_prefix(at + mark.size());
    }
    out += rest;
    return out;
}

// ------------------------------------------------------------------ routes

Status install_appx_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<AppLock> lock,
                           std::shared_ptr<AppxOptions> options) {
    {
        const Json c = lock->config();
        lock->set_locked(lock->active() && (c.find("on_start") == nullptr || py_truthy(c["on_start"])));
    }
    app::Services* s = &svc;
    if (auto st = routes.get("/sw.js", [s](Context&) -> HandlerResult {
            auto src = sw_source(s->paths().root, s->version());
            if (!src) return std::unexpected(app::http_error(500, "Internal Server Error"));
            return Reply(RawReply{200, "text/javascript; charset=utf-8",
                                  {{"Cache-Control", "no-cache"}, {"Service-Worker-Allowed", "/"}}, std::move(*src)});
        }); !st) return st;
    if (auto st = routes.get("/lock", [lock](Context& ctx) -> HandlerResult {
            if (!lock->is_locked())
                return Reply(RawReply{303, "", {{"Location", "/"}, {"Cache-Control", "no-store"}}, std::string()});
            const std::string nonce(ctx.csp_nonce());
            std::vector<std::pair<std::string, std::string>> h;
            auto csp = app::security::csp(nonce);
            if (csp) h.emplace_back("Content-Security-Policy", *csp);
            h.emplace_back("X-Content-Type-Options", "nosniff");
            h.emplace_back("Referrer-Policy", "same-origin");
            h.emplace_back("Permissions-Policy", std::string(app::security::kPermissionsPolicy));
            h.emplace_back("Cross-Origin-Opener-Policy", "same-origin");
            h.emplace_back("X-Frame-Options", "DENY");
            if (ctx.is_https()) h.emplace_back("Strict-Transport-Security", std::string(app::security::kHsts));
            h.emplace_back("Cache-Control", "no-store");
            return Reply(RawReply{200, "text/html; charset=utf-8", std::move(h), lock_page_html(nonce)});
        }); !st) return st;
    if (auto st = routes.get("/api/appx/prefs", [s](Context& ctx) -> HandlerResult {
            return Reply(JsonReply{load_prefs(*s, ctx.me().id), 200, {}});
        }); !st) return st;
    if (auto st = routes.put("/api/appx/prefs", [s](Context& ctx) -> HandlerResult {
            auto body = body_object(ctx);
            if (!body) return body;
            auto saved = save_prefs(*s, ctx.me().id, std::get<JsonReply>(*body).body);
            if (!saved) return std::unexpected(app::http_error(saved.error().status == 400 ? 400 : 500, saved.error().message));
            return Reply(JsonReply{std::move(*saved), 200, {}});
        }); !st) return st;
    if (auto st = routes.get("/api/appx/nav", [s](Context& ctx) -> HandlerResult {
            Json pages = Json::object();
            for (const auto name : kOptionalPages) {
                std::error_code ec;
                bool ok = std::filesystem::is_regular_file(
                    std::filesystem::path(s->paths().root) / "static" / "js" / "pages" / (std::string(name) + ".js"), ec);
                if (name == "workbench" && s->config().is_server() && !ctx.me().is_admin()) ok = false;
                pages.set(name, Json(ok));
            }
            return Reply(JsonReply{Json::object({{"pages", std::move(pages)}}), 200, {}});
        }); !st) return st;
    if (auto st = routes.get("/api/appx/badges", [s](Context& ctx) -> HandlerResult {
            // features' nav_badges(svc, principal), registered with Services::add_nav_badges: only nav pages, only
            // positive integers (not booleans), at most 999 each.
            const Json got = s->nav_badges(ctx.me());
            Json out = Json::object();
            if (got.is_object()) {
                for (const auto& [page, n] : got.members()) {
                    if (!one_of(Json(page), kNavPages) || !n.is_int() || n.is_bool() || n.int_or(0) <= 0) continue;
                    out.set(page, Json(std::min<std::int64_t>(999, n.int_or(0))));
                }
            }
            return Reply(JsonReply{Json::object({{"badges", std::move(out)}}), 200, {}});
        }); !st) return st;
    if (auto st = routes.get("/api/appx/palette", [](Context& ctx) -> HandlerResult {
            const std::string hex(ctx.query("hex").value_or(""));
            if (!hex_colour_ok(hex)) return std::unexpected(app::http_error(400, "hex: #rrggbb"));
            std::string low = hex;
            for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            Json pal = tonal_palette(low);
            Json checks = palette_checks(pal);
            bool aa = true;
            for (const auto& [k, v] : checks.members()) aa = aa && v.double_or(0) >= kWcagAA;
            return Reply(JsonReply{Json::object({{"palette", std::move(pal)}, {"checks", std::move(checks)}, {"aa", Json(aa)}}), 200, {}});
        }); !st) return st;
    if (auto st = routes.get("/api/appx/lock", [lock](Context&) -> HandlerResult {
            return Reply(JsonReply{lock->state(), 200, {}});
        }); !st) return st;
    if (auto st = routes.post("/api/appx/lock/activity", [lock](Context&) -> HandlerResult {
            lock->activity();
            return Reply(JsonReply{Json::object({{"locked", Json(lock->is_locked())}}), 200, {}});
        }); !st) return st;
    if (auto st = routes.post("/api/appx/lock/lock", [lock](Context&) -> HandlerResult {
            if (!lock->active()) return std::unexpected(app::http_error(400, "The app lock is not set up."));
            lock->set_locked(true);
            return Reply(JsonReply{lock->state(), 200, {}});
        }); !st) return st;
    if (auto st = routes.post("/api/appx/lock/unlock", [lock](Context& ctx) -> HandlerResult {
            auto body = body_object(ctx);
            if (!body) return body;
            if (!lock->active()) return Reply(JsonReply{lock->state(), 200, {}});
            const auto [ok, wait] = lock->unlock(pass_of(std::get<JsonReply>(*body).body, "passphrase"));
            if (!ok) {
                if (wait > 0) return too_many(wait);
                return Reply(JsonReply{Json::object({{"error", Json("Wrong passphrase.")}}), 403, {}});
            }
            return Reply(JsonReply{lock->state(), 200, {}});
        }); !st) return st;
    if (auto st = routes.put("/api/appx/lock", [s, lock](Context& ctx) -> HandlerResult {
            if (s->config().is_server())
                return std::unexpected(app::http_error(400, "The app lock is for local mode. Server mode uses sign-in."));
            auto parsed = body_object(ctx);
            if (!parsed) return parsed;
            const Json body = std::get<JsonReply>(*parsed).body;
            const Json cur = lock->config();
            if (cur["hash"].is_string() && !cur["hash"].str().empty()) {   // same limiter as unlocking
                const auto [ok, wait] = lock->check(pass_of(body, "current"));
                if (!ok) {
                    if (wait > 0) return too_many(wait);
                    return std::unexpected(app::http_error(403, "The current passphrase is wrong."));
                }
            }
            Json next = cur;
            if (const Json* v = body.find("idle_minutes")) {
                if (v->is_bool() || !v->is_int() || v->int_or(-1) < 0 || v->int_or(-1) > 1440)
                    return std::unexpected(app::http_error(400, "idle_minutes: 0 (never) to 1440"));
                next.set("idle_minutes", *v);
            }
            if (const Json* v = body.find("on_start")) {
                if (!v->is_bool()) return std::unexpected(app::http_error(400, "on_start: true or false"));
                next.set("on_start", *v);
            }
            if (const Json* v = body.find("passphrase"); v != nullptr && !v->is_null()) {
                if (!v->is_string() || code_points(v->str()) < 8 || code_points(v->str()) > 256)
                    return std::unexpected(app::http_error(400, "The passphrase needs 8 to 256 characters."));
                auto hashed = crypto::hash_password(v->str());
                if (!hashed) return std::unexpected(app::http_error(400, "The passphrase needs 8 to 256 characters."));
                next.set("hash", Json(*hashed));
            }
            if (const Json* v = body.find("enabled")) {
                if (!v->is_bool()) return std::unexpected(app::http_error(400, "enabled: true or false"));
                if (v->bool_or(false) && !(next["hash"].is_string() && !next["hash"].str().empty()))
                    return std::unexpected(app::http_error(400, "Choose a passphrase first."));
                next.set("enabled", *v);
                if (!v->bool_or(false)) next.set("hash", Json(""));
            }
            lock->save(next);
            lock->touch();
            lock->set_locked(false);
            return Reply(JsonReply{lock->state(), 200, {}});
        }); !st) return st;

    auto launcher_state = [s, options]() {
        const bool supported = options->darwin && !s->config().is_server();
        std::error_code ec;
        const bool exists = std::filesystem::is_regular_file(
            std::filesystem::path(options->launch_agents_dir) / (std::string(kLaunchLabel) + ".plist"), ec);
        return Json::object({{"supported", Json(supported)}, {"enabled", Json(supported && exists)}, {"label", Json(kLaunchLabel)}});
    };
    if (auto st = routes.get("/api/appx/launcher", [launcher_state](Context&) -> HandlerResult {
            return Reply(JsonReply{launcher_state(), 200, {}});
        }); !st) return st;
    return routes.post("/api/appx/launcher", [s, options, launcher_state](Context& ctx) -> HandlerResult {
        auto parsed = body_object(ctx);
        if (!parsed) return parsed;
        const Json body = std::get<JsonReply>(*parsed).body;
        if (!launcher_state()["supported"].bool_or(false))
            return std::unexpected(app::http_error(400, "Launch at login is available in local mode on macOS."));
        const Json& enabled = body["enabled"];
        if (!enabled.is_bool()) return std::unexpected(app::http_error(400, "enabled: true or false"));
        const std::filesystem::path dir(options->launch_agents_dir);
        const std::filesystem::path path = dir / (std::string(kLaunchLabel) + ".plist");
#if ASTRALA_WINDOWS
        const std::string domain = "gui/0";   // never reached: launch at login is macOS only (supported is false)
#else
        const std::string domain = std::format("gui/{}", ::getuid());
#endif
        const std::string target = std::format("{}/{}", domain, kLaunchLabel);
        if (enabled.bool_or(false)) {
            if (auto st = fs::create_directories(dir, 0755); !st) return std::unexpected(app::http_error(500, "Internal Server Error"));
            LaunchAgentSpec spec;
            spec.program = options->program;
            spec.root = s->paths().root;
            spec.host = s->config().server.host;
            spec.port = s->config().server.port;
            if (const char* d = std::getenv("ASTRALA_DATA"); d != nullptr) spec.data_dir = std::string(d);   // NOLINT
            if (const char* h = std::getenv("HOME"); h != nullptr) spec.home = h;                            // NOLINT
            if (auto st = fs::write_file_atomic(path, launch_agent_plist(spec), 0644); !st)
                return std::unexpected(app::http_error(500, "Internal Server Error"));
            if (options->launchctl) {
                options->launchctl({"bootout", target});
                options->launchctl({"bootstrap", domain, path.string()});
            }
        } else {
            if (options->launchctl) options->launchctl({"bootout", target});
            std::error_code ec;
            if (std::filesystem::is_regular_file(path, ec)) std::filesystem::remove(path, ec);
        }
        return Reply(JsonReply{launcher_state(), 200, {}});
    });
}

}   // namespace astrala::appmgmt
