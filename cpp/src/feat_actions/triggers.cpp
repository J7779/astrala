// Trigger engine. Python reference: astrala/triggers.py (schedules, webhook tokens and signatures, ReplayCache,
// RateLimiter, payload_text, folder snapshot, clean_folder, clean_trigger, pack/split_preapproved, public_trigger,
// public_run).
#if !ASTRALA_WINDOWS
#include <dirent.h>
#include <sys/stat.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <format>
#include <set>

#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/hash.hpp"
#include "common.hpp"
#include "engine.hpp"

namespace astrala::feat_actions {

namespace {

Error trig_error(std::string m) { return Error{"action", std::move(m), 400}; }

// A naive (wall-clock) minute-resolution time, as Python's naive datetime.
struct Naive {
    int y = 1970, mo = 1, d = 1, h = 0, mi = 0;
};
std::int64_t days_from_civil(int y, int m, int d) noexcept {
    y -= m <= 2 ? 1 : 0;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const int yoe = y - era * 400;
    const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<std::int64_t>(era) * 146097 + doe - 719468;
}
Naive civil_from_days(std::int64_t z) noexcept {
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<int>(z - era * 146097);
    const int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int mp = (5 * doy + 2) / 153;
    Naive n;
    n.d = doy - (153 * mp + 2) / 5 + 1;
    n.mo = mp + (mp < 10 ? 3 : -9);
    n.y = static_cast<int>(yoe + era * 400) + (n.mo <= 2 ? 1 : 0);
    return n;
}
std::int64_t to_minutes(const Naive& n) noexcept { return days_from_civil(n.y, n.mo, n.d) * 1440 + n.h * 60 + n.mi; }
Naive from_minutes(std::int64_t m) noexcept {
    std::int64_t days = m >= 0 ? m / 1440 : (m - 1439) / 1440;
    Naive n = civil_from_days(days);
    const std::int64_t rest = m - days * 1440;
    n.h = static_cast<int>(rest / 60);
    n.mi = static_cast<int>(rest % 60);
    return n;
}
int weekday_sun0(const Naive& n) noexcept {   // (weekday() + 1) % 7
    const std::int64_t days = days_from_civil(n.y, n.mo, n.d);   // 1970-01-01 was a Thursday (4)
    return static_cast<int>(((days % 7) + 7 + 4) % 7);
}
bool contains(const std::vector<int>& v, int x) { return std::ranges::binary_search(v, x); }

bool day_ok(const Schedule& s, const Naive& t) {
    if (!contains(s.sets[3], t.mo)) return false;
    const bool dom_ok = contains(s.sets[2], t.d), dow_ok = contains(s.sets[4], weekday_sun0(t));
    if (s.dom_star || s.dow_star) return dom_ok && dow_ok;
    return dom_ok || dow_ok;
}

// next_fire over naive minutes (no time zone): the next fire strictly after `after_min` (+1 minute rule).
std::optional<std::int64_t> next_fire_naive(const Schedule& s, std::int64_t after_min) {
    if (s.every) return after_min + s.seconds / 60;
    Naive t = from_minutes(after_min + 1);
    for (int i = 0; i < 366 * 5; ++i) {
        if (day_ok(s, t)) {
            for (int h : s.sets[1]) {
                if (h < t.h) continue;
                for (int m : s.sets[0]) {
                    if (h == t.h && m < t.mi) continue;
                    Naive r = t;
                    r.h = h;
                    r.mi = m;
                    return to_minutes(r);
                }
            }
        }
        Naive nx = from_minutes(to_minutes(t) + 1440);
        nx.h = 0;
        nx.mi = 0;
        t = nx;
    }
    return std::nullopt;
}

Result<std::vector<int>> field(std::string_view text, int lo, int hi) {
    std::set<int> out;
    std::size_t i = 0;
    while (true) {
        const std::size_t j = text.find(',', i);
        const std::string_view part0 = text.substr(i, j == std::string_view::npos ? std::string_view::npos : j - i);
        const std::string_view part = py_strip(part0);
        // (\*|\d{1,2}(?:-\d{1,2})?)(?:/(\d{1,2}))?
        auto bad = [&] { return std::unexpected(trig_error(std::format("Cannot read the schedule field {}.", py_repr(Json(std::string(text)))))); };
        std::size_t k = 0;
        auto num = [&](int& v) {
            const std::size_t k0 = k;
            v = 0;
            while (k < part.size() && ascii_digit(part[k]) && k - k0 < 3) v = v * 10 + (part[k++] - '0');
            return k > k0 && k - k0 <= 2;
        };
        int a = 0, b = 0, step = 1;
        bool star = false, ranged = false, has_step = false;
        if (k < part.size() && part[k] == '*') {
            star = true;
            ++k;
        } else {
            if (!num(a)) return bad();
            b = a;
            if (k < part.size() && part[k] == '-') {
                ++k;
                if (!num(b)) return bad();
                ranged = true;
            }
        }
        if (k < part.size() && part[k] == '/') {
            ++k;
            if (!num(step)) return bad();
            has_step = true;
        }
        if (k != part.size()) return bad();
        if (step < 1) return std::unexpected(trig_error("A schedule step must be at least 1."));
        if (star) {
            a = lo;
            b = hi;
        } else if (!ranged && has_step) {
            b = hi;
        }
        if (hi == 6 && b == 7) {
            b = a <= 6 ? 6 : 0;
            out.insert(0);
        }
        if (!(lo <= a && a <= hi && lo <= b && b <= hi && a <= b))
            return std::unexpected(trig_error(std::format("The schedule value {} is out of range {}-{}.", py_repr(Json(std::string(part0))), lo, hi)));
        for (int x = a; x <= b; x += step) out.insert(x);
        if (j == std::string_view::npos) break;
        i = j + 1;
    }
    return std::vector<int>(out.begin(), out.end());
}

std::string collapse_ws_lower(std::string_view s) {
    std::string out;
    bool ws = false;
    for (char c : py_strip(s)) {
        if (py_space(c)) {
            ws = true;
            continue;
        }
        if (ws) out += ' ';
        ws = false;
        out += text::ascii_lower(c);
    }
    return out;
}

double local_timestamp(std::int64_t naive_minutes) {
    const Naive n = from_minutes(naive_minutes);
    std::tm tm{};
    tm.tm_year = n.y - 1900;
    tm.tm_mon = n.mo - 1;
    tm.tm_mday = n.d;
    tm.tm_hour = n.h;
    tm.tm_min = n.mi;
    tm.tm_isdst = -1;
    return static_cast<double>(std::mktime(&tm));
}

}   // namespace

Result<Schedule> parse_schedule(std::string_view spec) {
    std::string s = collapse_ws_lower(spec);
    if (s == "@hourly") s = "0 * * * *";
    else if (s == "@daily") s = "0 0 * * *";
    else if (s == "@weekly") s = "0 0 * * 0";
    else if (s == "@monthly") s = "0 0 1 * *";
    const auto too_often = [] { return std::unexpected(trig_error(std::format("A schedule may run at most every {} minutes.", kMinInterval / 60))); };
    if (s.starts_with("every ")) {
        std::string_view r = std::string_view(s).substr(6);
        std::size_t k = 0;
        long n = 0;
        while (k < r.size() && ascii_digit(r[k]) && k < 5) n = n * 10 + (r[k++] - '0');
        if (k >= 1 && k <= 4) {
            std::string_view unit = r.substr(k);
            if (unit.starts_with(' ')) unit.remove_prefix(1);
            static constexpr std::string_view kUnits[] = {"m", "min", "mins", "minute", "minutes", "h", "hr", "hrs", "hour", "hours"};
            if (std::ranges::find(kUnits, unit) != std::end(kUnits)) {
                const long secs = n * (unit.starts_with('h') ? 3600 : 60);
                if (secs < kMinInterval) return too_often();
                Schedule out;
                out.every = true;
                out.seconds = secs;
                return out;
            }
        }
    }
    std::vector<std::string_view> parts;
    for (std::size_t i = 0;;) {
        const std::size_t j = s.find(' ', i);
        parts.push_back(std::string_view(s).substr(i, j == std::string::npos ? std::string::npos : j - i));
        if (j == std::string::npos) break;
        i = j + 1;
    }
    if (parts.size() != 5) return std::unexpected(trig_error("Use five cron fields (minute hour day month weekday) or 'every N minutes'."));
    static constexpr int kLo[] = {0, 0, 1, 1, 0}, kHi[] = {59, 23, 31, 12, 6};
    Schedule sched;
    for (std::size_t i = 0; i < 5; ++i) {
        auto f = field(parts[i], kLo[i], kHi[i]);
        if (!f) return std::unexpected(f.error());
        sched.sets[i] = std::move(*f);
    }
    sched.dom_star = parts[2] == "*";
    sched.dow_star = parts[4] == "*";
    std::int64_t t = to_minutes(Naive{2026, 1, 5, 0, 0});
    std::vector<std::int64_t> fires;
    for (int i = 0; i < 6; ++i) {
        auto n = next_fire_naive(sched, t);
        if (!n) return std::unexpected(trig_error("That schedule never fires."));
        t = *n;
        fires.push_back(t);
    }
    std::vector<std::int64_t> gaps;
    for (std::size_t i = 1; i < fires.size(); ++i) gaps.push_back((fires[i] - fires[i - 1]) * 60);
    const auto& minutes = sched.sets[0];
    if (minutes.size() > 1) {
        std::int64_t g = INT64_MAX;
        for (std::size_t i = 0; i < minutes.size(); ++i) {
            const int next = i + 1 < minutes.size() ? minutes[i + 1] : minutes[0] + 60;
            g = std::min<std::int64_t>(g, (next - minutes[i]) * 60);
        }
        gaps.push_back(g);
    }
    if (*std::ranges::min_element(gaps) < kMinInterval) return too_often();
    return sched;
}

std::optional<double> next_fire(const Schedule& s, double after) {
    const auto secs = static_cast<std::time_t>(std::floor(after));
    std::tm tm{};
#if ASTRALA_WINDOWS
    localtime_s(&tm, &secs);
#else
    localtime_r(&secs, &tm);
#endif
    if (s.every) {
        tm.tm_sec += static_cast<int>(s.seconds);
        tm.tm_isdst = -1;
        return static_cast<double>(std::mktime(&tm)) + (after - std::floor(after));
    }
    const std::int64_t m = to_minutes(Naive{tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min});
    auto n = next_fire_naive(s, m);
    if (!n) return std::nullopt;
    return local_timestamp(*n);
}

Result<double> next_run_ts(std::string_view spec, double after) {
    auto s = parse_schedule(spec);
    if (!s) return std::unexpected(s.error());
    auto n = next_fire(*s, after);
    if (!n) return std::unexpected(trig_error("That schedule never fires."));
    return *n;
}

std::string new_token() { return ids::token_urlsafe(32); }

std::string token_hash(std::string_view token) { return crypto::sha256_hex(std::string("astrala-trigger:") + std::string(token)); }

std::string sign_body(std::string_view secret, std::string_view body, std::optional<std::string_view> timestamp) {
    crypto::HmacSha256 h(secret);
    if (timestamp) {
        h.update(*timestamp);
        h.update(std::string_view("."));
    }
    h.update(body);
    const auto d = h.finish();
    return "sha256=" + crypto::codec::hex_encode(d);
}

std::optional<std::string> verify_signature(std::string_view secret, std::string_view body, std::optional<std::string_view> header,
                                            std::optional<std::string_view> timestamp, double now) {
    if (!header || header->empty() || secret.empty()) return std::string("Bad signature");
    const std::string_view ts = py_strip(timestamp.value_or(""));
    if (ts.size() < 9 || ts.size() > 11 || !std::ranges::all_of(ts, [](char c) { return ascii_digit(c); }))
        return std::string("A signed call needs the X-Astrala-Timestamp header (unix seconds) that was signed with the body.");
    std::string h(py_strip(*header));
    if (!h.starts_with("sha256=")) h = "sha256=" + h;
    if (!crypto::constant_time_equal(sign_body(secret, body, ts), h)) return std::string("Bad signature");
    std::int64_t t = 0;
    for (char c : ts) t = t * 10 + (c - '0');
    if (std::fabs(now - static_cast<double>(t)) > static_cast<double>(kSignatureWindow))
        return std::string("The signed timestamp is too old or too far ahead.");
    return std::nullopt;
}

std::string signature_digest(std::string_view header) {
    std::string h(py_strip(header));
    if (h.starts_with("sha256=")) h = h.substr(7);
    return crypto::sha256_hex(to_lower_ascii(h));
}

std::string payload_text(std::string_view raw, std::string_view content_type) {
    const std::string text = text::repair_utf8(raw);
    if (to_lower_ascii(content_type).find("json") != std::string::npos || text.empty() || text.starts_with('{') || text.starts_with('[')) {
        if (auto j = Json::parse(text)) return cp_head(python_json_dumps(*j, PythonDumpOptions{.ensure_ascii = false, .indent = 1}), kWebhookMaxBytes);
    }
    return cp_head(text, kWebhookMaxBytes);
}

Result<std::string> clean_folder(const Json& path) {
    if (!path.is_string() || py_strip(path.str()).empty() || cp_len(path.str()) > 1000 || path.str().find('\0') != std::string::npos)
        return std::unexpected(trig_error("A folder path is required."));
    std::string p(py_strip(path.str()));
#if ASTRALA_WINDOWS
    const char* home_env = std::getenv("USERPROFILE");
#else
    const char* home_env = std::getenv("HOME");
#endif
    const std::string home = home_env != nullptr ? std::string(home_env) : std::string();
    if (p == "~" || p.starts_with("~/")) p = home + p.substr(1);
    std::error_code ec;
    const auto real = std::filesystem::weakly_canonical(std::filesystem::absolute(p, ec), ec);
    if (ec || !real.is_absolute() || !std::filesystem::is_directory(real, ec)) return std::unexpected(trig_error("That folder does not exist."));
    const std::string r = real.string();
    const auto home_real = std::filesystem::weakly_canonical(home, ec).string();
    for (auto pre : {"/System", "/private/etc", "/etc", "/dev", "/proc"})
        if (r.starts_with(pre)) return std::unexpected(trig_error("Pick a specific folder, not a system folder or your whole home folder."));
#if ASTRALA_WINDOWS
    for (const char* var : {"SystemRoot", "ProgramFiles", "ProgramFiles(x86)", "ProgramData"}) {
        const char* dir = std::getenv(var);
        if (dir != nullptr && *dir != '\0' && text::to_lower_ascii(r + "\\").starts_with(text::to_lower_ascii(std::string(dir) + "\\")))
            return std::unexpected(trig_error("Pick a specific folder, not a system folder or your whole home folder."));
    }
#endif
    if (real == real.root_path() || r == home_real) return std::unexpected(trig_error("Pick a specific folder, not a system folder or your whole home folder."));
    return r;
}

namespace {
bool tool_name_ok(std::string_view s) {
    if (s.empty() || s.size() > 100 || !ascii_alpha(s[0])) return false;
    return std::ranges::all_of(s, [](char c) { return ascii_alnum(c) || c == '_' || c == '.' || c == '-'; });
}
}   // namespace

Result<Json> clean_trigger(const Json& body, std::optional<std::string_view> kind_in) {
    if (!body.is_object()) return std::unexpected(trig_error("Bad trigger."));
    const std::string kind = kind_in ? std::string(*kind_in) : py_str_or_empty(body["kind"]);
    if (kind != "schedule" && kind != "webhook" && kind != "folder")
        return std::unexpected(trig_error("A trigger is a schedule, a webhook or a folder watch."));
    std::string name = cp_head(py_strip(py_str_or_empty(body["name"])), 80);
    if (name.empty()) name = std::string(1, text::ascii_upper(kind[0])) + kind.substr(1);
    const std::string prompt(py_strip(py_str_or_empty(body["prompt"])));
    if (prompt.empty() || cp_len(prompt) > kMaxPrompt) return std::unexpected(trig_error(std::format("The prompt is 1 to {} characters.", kMaxPrompt)));
    const Json* en = body.find("enabled");
    Json out = Json::object({{"kind", kind}, {"name", name}, {"prompt", prompt}, {"enabled", en == nullptr ? true : en->truthy()}});
    if (kind == "schedule") {
        const std::string sch = cp_head(py_strip(py_str_or_empty(body["schedule"])), 100);
        out.set("schedule", sch);
        if (auto s = parse_schedule(sch); !s) return std::unexpected(s.error());
    }
    if (kind == "folder") {
        auto f = clean_folder(body["folder"].truthy() ? body["folder"] : Json(""));
        if (!f) return std::unexpected(f.error());
        out.set("folder", *f);
    }
    const Json pre = body["preapproved"].truthy() ? body["preapproved"] : Json::array();
    bool ok = pre.is_array() && pre.size() <= 50;
    std::set<std::string> pre_set;
    if (ok)
        for (const auto& x : pre.items()) {
            if (!x.is_string() || !valid_action_name(x.str())) ok = false;
            else pre_set.insert(x.str());
        }
    if (!ok) return std::unexpected(trig_error("Pre-approved actions are a list of action names."));
    Json pre_out = Json::array();
    for (const auto& x : pre_set) pre_out.push_back(x);
    out.set("preapproved", pre_out);
    const Json tools = body["tools"].truthy() ? body["tools"] : Json::array();
    ok = tools.is_array() && tools.size() <= 30;
    std::set<std::string> tool_set;
    if (ok)
        for (const auto& x : tools.items()) {
            if (!x.is_string() || !tool_name_ok(x.str())) ok = false;
            else tool_set.insert(x.str());
        }
    if (!ok) return std::unexpected(trig_error("Pre-approved tools are a list of tool names."));
    Json tools_out = Json::array();
    for (const auto& x : tool_set) tools_out.push_back(x);
    out.set("tools", tools_out);
    return out;
}

std::string pack_preapproved(const Json& actions, const Json& tools) {
    std::set<std::string> a, t;
    for (const auto& x : actions.items())
        if (x.is_string()) a.insert(x.str());
    for (const auto& x : tools.items())
        if (x.is_string()) t.insert(x.str());
    Json out = Json::array();
    for (const auto& x : a) out.push_back(x);
    for (const auto& x : t) out.push_back("tool:" + x);
    return python_json_dumps(out);
}

std::pair<std::vector<std::string>, std::vector<std::string>> split_preapproved(const Json& raw) {
    Json items;
    if (raw.is_string()) {
        auto p = Json::parse(raw.str().empty() ? std::string_view("[]") : std::string_view(raw.str()));
        items = p ? std::move(*p) : Json::array();
    } else if (raw.is_array()) {
        items = raw;
    }
    std::vector<std::string> acts, tools;
    for (const auto& x : items.items()) {
        if (!x.is_string()) continue;
        if (x.str().starts_with("tool:")) tools.push_back(x.str().substr(5));
        else acts.push_back(x.str());
    }
    return {acts, tools};
}

Json public_trigger(const Json& r) {
    auto [acts, tools] = split_preapproved(r["preapproved"]);
    Json a = Json::array(), t = Json::array();
    for (auto& x : acts) a.push_back(x);
    for (auto& x : tools) t.push_back(x);
    return Json::object({{"id", r["id"]}, {"agent_id", r["agent_id"]}, {"name", r["name"]}, {"kind", r["kind"]},
                         {"enabled", r["enabled"].truthy()}, {"prompt", r["prompt"]}, {"schedule", r["schedule"]}, {"folder", r["folder"]},
                         {"hmac", r["_has_hmac"].truthy()}, {"preapproved", a}, {"tools", t},
                         {"paused", r["paused_reason"].truthy() ? r["paused_reason"] : Json()}, {"next_run", r["next_run"]},
                         {"last_run", r["last_run"]}, {"created", r["created"]}});
}

Json public_run(const Json& r) {
    Json out = Json::object();
    for (auto k : {"id", "trigger_id", "agent_id", "session_id", "status", "source", "started", "finished", "output", "error"}) out.set(k, r[k]);
    return out;
}

Result<Json> folder_snapshot(const std::string& path, std::size_t limit) {
    std::error_code ec;
    std::filesystem::directory_iterator it(path, ec);
    if (ec) return std::unexpected(Error{"io", "The folder cannot be read.", 0});
    Json out = Json::object();
    std::size_t i = 0;
    for (const auto& e : it) {
        if (i++ >= limit) break;
        const std::string name = e.path().filename().string();
        if (name.starts_with('.')) continue;
#if ASTRALA_WINDOWS
        // Windows: the entry itself (a symlink or junction is not a regular file here, as lstat + S_ISREG).
        std::error_code fec;
        const auto st = e.symlink_status(fec);
        if (fec || !std::filesystem::is_regular_file(st)) continue;
        const auto size = e.file_size(fec);
        if (fec) continue;
        const auto mtime = e.last_write_time(fec);
        if (fec) continue;
        const auto secs = std::chrono::floor<std::chrono::seconds>(std::chrono::file_clock::to_sys(mtime));
        out.set(name, Json::array());
        out.find_mutable(name)->push_back(static_cast<long long>(size));
        out.find_mutable(name)->push_back(static_cast<long long>(secs.time_since_epoch().count()));
#else
        struct stat st {};
        if (::lstat(e.path().c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        out.set(name, Json::array());
        out.find_mutable(name)->push_back(static_cast<long long>(st.st_size));
        out.find_mutable(name)->push_back(static_cast<long long>(st.st_mtime));
#endif
    }
    return out;
}

Json folder_changes(const Json& old_snap, const Json& new_snap) {
    std::vector<std::string> names;
    for (const auto& [n, v] : new_snap.members()) {
        const Json* o = old_snap.find(n);
        if (o == nullptr || !(*o == v)) names.push_back(n);
    }
    std::ranges::sort(names);
    Json out = Json::array();
    for (std::size_t i = 0; i < names.size() && i < 100; ++i) out.push_back(names[i]);
    return out;
}

bool RateLimiter::full(const std::string& key, double now) {
    std::scoped_lock l(mu_);
    auto it = hits_.find(key);
    if (it == hits_.end()) return false;
    return static_cast<std::size_t>(std::ranges::count_if(it->second, [&](double t) { return t > now - 60; })) >= per_minute_;
}

bool RateLimiter::allow(const std::string& key, double now) {
    std::scoped_lock l(mu_);
    auto& hits = hits_[key];
    std::erase_if(hits, [&](double t) { return t <= now - 60; });
    if (hits.size() >= per_minute_) return false;
    hits.push_back(now);
    if (hits_.size() > kLimiterKeys) {
        std::erase_if(hits_, [&](const auto& kv) { return kv.second.empty() || kv.second.back() <= now - 60; });
    }
    return true;
}

bool ReplayCache::add(const std::string& key, double now) {
    std::scoped_lock l(mu_);
    if (seen_.size() >= limit_ || (!seen_.empty() && seen_.size() % 512 == 0)) {
        std::erase_if(seen_, [&](const auto& kv) { return kv.second <= now; });
        if (seen_.size() >= limit_) return false;
    }
    if (auto it = seen_.find(key); it != seen_.end() && it->second > now) return false;
    seen_[key] = now + keep_;
    return true;
}

}   // namespace astrala::feat_actions
