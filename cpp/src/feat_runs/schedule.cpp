// Python matched: astrala/runs.py (parse_schedule, _cron_field, _cron_num, _hhmm, _UNITS, DAYS, _localize,
// next_run, min_gap, describe, decide, local_tz_name, zone).
// Deliberate differences (documented in cpp/docs/status/runs.md): non-ASCII digits (Python's \d / isdigit accept
// them) are not digits here; "every N" with more than 13 digits is refused; non-ASCII letters are not case-folded
// except U+212A KELVIN SIGN (Python lowers it to "k").
#include "schedule.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <limits>
#include <set>
#include <span>
#include <cstring>

#include "astrala/base/text.hpp"
#include "tz.hpp"

#if ASTRALA_WINDOWS
#include <unicode/ucal.h>
#endif

namespace astrala::feat_runs {

namespace {

constexpr std::string_view kDays[7] = {"mon", "tue", "wed", "thu", "fri", "sat", "sun"};
constexpr std::string_view kCronDays[7] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
constexpr std::string_view kMonths[12] = {"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"};
constexpr double kMinTimestamp = -62135596800.0;     // 0001-01-01
constexpr double kMaxTimestamp = 253370764800.0;     // 9998-12-31: leaves room for the 370-day search

Error invalid(std::string message) { return Error{"invalid", std::move(message), 400}; }

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
bool all_digits(std::string_view s) noexcept { return !s.empty() && std::ranges::all_of(s, is_digit); }

// Python str.isspace() for the code points that can occur (\s in a str pattern and str.strip()).
bool py_space(char32_t c) noexcept {
    return (c >= 0x09 && c <= 0x0d) || (c >= 0x1c && c <= 0x20) || c == 0x85 || c == 0xa0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}

std::size_t code_points(std::string_view s) noexcept {
    std::size_t n = 0;
    for (char c : s) {
        if ((static_cast<unsigned char>(c) & 0xc0) != 0x80) ++n;
    }
    return n;
}

// re.sub(r"\s+", " ", text.strip().lower())
std::string normalize(std::string_view text) {
    std::string out;
    bool pending_space = false;
    std::size_t i = 0;
    while (i < text.size()) {
        auto cp = text::decode_utf8(text, i);
        if (!cp) {   // not UTF-8 (only possible from a database row): keep the byte as is
            if (pending_space && !out.empty()) out.push_back(' ');
            pending_space = false;
            out.push_back(text[i]);
            ++i;
            continue;
        }
        if (py_space(cp->value)) {
            pending_space = true;
        } else {
            if (pending_space && !out.empty()) out.push_back(' ');
            pending_space = false;
            if (cp->value == 0x212a) out.push_back('k');   // KELVIN SIGN lowers to ASCII k
            else if (cp->value < 0x80) out.push_back(text::ascii_lower(static_cast<char>(cp->value)));
            else out.append(text.substr(i, cp->length));
        }
        i += cp->length;
    }
    return out;
}

// str(int(digits)) for an ASCII digit string of any length.
std::string int_text(std::string_view digits) {
    auto nz = digits.find_first_not_of('0');
    return nz == std::string_view::npos ? std::string("0") : std::string(digits.substr(nz));
}

// int(digits) clamped to `cap` (exact below it).
std::int64_t int_clamped(std::string_view digits, std::int64_t cap) noexcept {
    std::int64_t v = 0;
    for (char c : digits) {
        v = v * 10 + (c - '0');
        if (v > cap) return cap;
    }
    return v;
}

Result<std::pair<int, int>> hhmm(std::string_view s) {
    const auto t = text::trim(s);
    const auto colon = t.find(':');
    if (colon != std::string_view::npos) {
        const auto h = t.substr(0, colon), m = t.substr(colon + 1);
        if (all_digits(h) && h.size() <= 2 && all_digits(m) && m.size() == 2) {
            const int hv = static_cast<int>(int_clamped(h, 99)), mv = static_cast<int>(int_clamped(m, 99));
            if (hv <= 23 && mv <= 59) return std::pair{hv, mv};
        }
    }
    return std::unexpected(invalid(std::format("Use a 24-hour time like 09:30 (got '{}').", s)));
}

Result<int> cron_num(std::string_view x, int lo, int hi, std::span<const std::string_view> names) {
    if (!names.empty()) {
        const auto prefix = x.substr(0, std::min<std::size_t>(3, x.size()));
        // x[:3] slices code points in Python; a prefix that is not 3 ASCII letters never matches a name either way.
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (names[i] == prefix) return static_cast<int>(i) + lo;
        }
    }
    if (!all_digits(x)) return std::unexpected(invalid(std::format("'{}' is not a number.", x)));
    const std::int64_t n = int_clamped(x, 1'000'000);
    if (n < lo || n > hi) return std::unexpected(invalid(std::format("{} is out of range {}-{}.", int_text(x), lo, hi)));
    return static_cast<int>(n);
}

Result<std::vector<int>> cron_field(std::string_view s, int lo, int hi, std::span<const std::string_view> names) {
    std::set<int> out;
    for (auto raw : text::split(s, ',')) {
        std::string part(text::trim(raw));   // already lower case and without spaces
        std::int64_t step = 1;
        if (auto slash = part.find('/'); slash != std::string::npos) {
            std::string st = part.substr(slash + 1);
            part.resize(slash);
            if (!all_digits(st) || int_clamped(st, 1'000'000) < 1) return std::unexpected(invalid(std::format("Bad step in '{}'.", s)));
            step = int_clamped(st, 1'000'000);
        }
        int a = 0, b = 0;
        if (part == "*" || part.empty()) {
            a = lo;
            b = hi;
        } else if (auto dash = part.find('-'); dash != std::string::npos) {
            auto x = cron_num(std::string_view(part).substr(0, dash), lo, hi, names);
            if (!x) return std::unexpected(x.error());
            auto y = cron_num(std::string_view(part).substr(dash + 1), lo, hi, names);
            if (!y) return std::unexpected(y.error());
            a = *x;
            b = *y;
        } else {
            auto x = cron_num(part, lo, hi, names);
            if (!x) return std::unexpected(x.error());
            a = *x;
            b = step > 1 ? hi : a;
        }
        if (a > b) return std::unexpected(invalid(std::format("Bad range in '{}'.", s)));
        for (std::int64_t v = a; v <= b; v += step) out.insert(static_cast<int>(v));
    }
    return std::vector<int>(out.begin(), out.end());
}

// Second "regex": (daily|every day|weekdays|weekends|[a-z,]+)(?: at)? ([\d:, ]+) as a fullmatch.
struct WallMatch {
    std::string which, times;
};
std::optional<WallMatch> match_wall(std::string_view s) {
    auto tail_ok = [](std::string_view r) -> std::optional<std::string> {
        auto cls = [](std::string_view g) {
            return !g.empty() && std::ranges::all_of(g, [](char c) { return is_digit(c) || c == ':' || c == ',' || c == ' '; });
        };
        if (r.starts_with(" at ") && cls(r.substr(4))) return std::string(r.substr(4));
        if (r.starts_with(" ") && cls(r.substr(1))) return std::string(r.substr(1));
        return std::nullopt;
    };
    if (s.starts_with("every day")) {
        if (auto g = tail_ok(s.substr(9))) return WallMatch{"every day", *g};
    }
    std::size_t i = 0;
    while (i < s.size() && ((s[i] >= 'a' && s[i] <= 'z') || s[i] == ',')) ++i;
    if (i == 0) return std::nullopt;
    if (auto g = tail_ok(s.substr(i))) return WallMatch{std::string(s.substr(0, i)), *g};
    return std::nullopt;
}

std::int64_t unit_seconds(std::string_view u) noexcept {
    static constexpr std::pair<std::string_view, std::int64_t> kUnits[] = {
        {"s", 1}, {"sec", 1}, {"secs", 1}, {"second", 1}, {"seconds", 1}, {"m", 60}, {"min", 60}, {"mins", 60},
        {"minute", 60}, {"minutes", 60}, {"h", 3600}, {"hr", 3600}, {"hrs", 3600}, {"hour", 3600}, {"hours", 3600},
        {"d", 86400}, {"day", 86400}, {"days", 86400}};
    for (const auto& [k, v] : kUnits) {
        if (k == u) return v;
    }
    return 0;
}

// datetime.fromtimestamp's rounding (microseconds, half-even) then whole seconds.
std::int64_t py_seconds(double t) noexcept {
    double ip = 0;
    const double frac = std::modf(t, &ip);
    const double us = std::nearbyint(frac * 1e6);
    if (us >= 1e6) ip += 1;
    else if (us < 0) ip -= 1;
    return static_cast<std::int64_t>(ip);
}

}   // namespace

Result<Schedule> parse_schedule(std::string_view text) {
    const std::string generic_empty =
        "Enter a schedule, e.g. 'every 30m', 'daily 09:00', 'weekdays 08:30' or '*/15 * * * *'.";
    if (code_points(text) > kMaxScheduleChars) return std::unexpected(invalid(generic_empty));
    const std::string s = normalize(text);
    if (s.empty()) return std::unexpected(invalid(generic_empty));

    // every (\d+) ?([a-z]+)
    if (s.starts_with("every ")) {
        std::size_t i = 6, d = 6;
        while (d < s.size() && is_digit(s[d])) ++d;
        if (d > i) {
            std::size_t u = d;
            if (u < s.size() && s[u] == ' ') ++u;
            std::size_t e = u;
            while (e < s.size() && s[e] >= 'a' && s[e] <= 'z') ++e;
            if (e > u && e == s.size()) {
                const auto num = std::string_view(s).substr(i, d - i);
                const std::int64_t unit = unit_seconds(std::string_view(s).substr(u));
                const auto stripped = int_text(num);
                if (unit == 0 || stripped == "0" || stripped.size() > kMaxIntervalDigits)
                    return std::unexpected(invalid("Use every N minutes / hours / days, e.g. 'every 15m'."));
                Schedule out;
                out.kind = Schedule::Kind::interval;
                out.seconds = int_clamped(stripped, std::numeric_limits<std::int64_t>::max() / 86400) * unit;
                return out;
            }
        }
    }
    if (auto m = match_wall(s)) {
        const auto tokens = text::split(s, ' ');
        if (tokens.size() <= 8 && m->times.find(':') != std::string::npos) {
            std::vector<int> days;
            if (m->which == "daily" || m->which == "every day") days = {0, 1, 2, 3, 4, 5, 6};
            else if (m->which == "weekdays") days = {0, 1, 2, 3, 4};
            else if (m->which == "weekends") days = {5, 6};
            else {
                for (auto d : text::split(m->which, ',')) {
                    const auto p = d.substr(0, std::min<std::size_t>(3, d.size()));
                    auto it = std::ranges::find(kDays, p);
                    if (it == std::end(kDays))
                        return std::unexpected(invalid(std::format("Unknown day '{}'. Use mon, tue, wed, thu, fri, sat, sun.", d)));
                    days.push_back(static_cast<int>(it - std::begin(kDays)));
                }
            }
            std::set<std::pair<int, int>> times;
            // re.split(r"[ ,]+", group.strip()), empty pieces dropped
            const auto g = text::trim(m->times);
            std::size_t i = 0;
            while (i < g.size()) {
                while (i < g.size() && (g[i] == ' ' || g[i] == ',')) ++i;
                std::size_t j = i;
                while (j < g.size() && g[j] != ' ' && g[j] != ',') ++j;
                if (j > i) {
                    auto t = hhmm(g.substr(i, j - i));
                    if (!t) return std::unexpected(t.error());
                    times.insert(*t);
                }
                i = j;
            }
            if (times.empty() || times.size() > kMaxWallTimes) return std::unexpected(invalid("Give one to 24 times."));
            std::ranges::sort(days);
            days.erase(std::unique(days.begin(), days.end()), days.end());
            Schedule out;
            out.kind = Schedule::Kind::wall;
            out.days = std::move(days);
            out.times.assign(times.begin(), times.end());
            return out;
        }
    }
    const auto parts = text::split(s, ' ');
    if (parts.size() == 5) {
        Schedule out;
        out.kind = Schedule::Kind::cron;
        auto mi = cron_field(parts[0], 0, 59, {});
        if (!mi) return std::unexpected(mi.error());
        auto h = cron_field(parts[1], 0, 23, {});
        if (!h) return std::unexpected(h.error());
        auto dom = cron_field(parts[2], 1, 31, {});
        if (!dom) return std::unexpected(dom.error());
        auto mon = cron_field(parts[3], 1, 12, kMonths);
        if (!mon) return std::unexpected(mon.error());
        auto dow = cron_field(parts[4] == "7" ? std::string_view("0") : parts[4], 0, 7, kCronDays);
        if (!dow) return std::unexpected(dow.error());
        std::set<int> d7;
        for (int d : *dow) d7.insert(d % 7);
        out.minute = std::move(*mi);
        out.hour = std::move(*h);
        out.dom = std::move(*dom);
        out.month = std::move(*mon);
        out.dow.assign(d7.begin(), d7.end());
        out.dom_any = parts[2] == "*";
        out.dow_any = parts[4] == "*";
        return out;
    }
    return std::unexpected(invalid("Could not read that schedule. Examples: 'every 30m', 'daily 09:00', 'weekdays 08:30', "
                                   "'mon,fri 18:00', '*/15 * * * *'."));
}

Status check_zone(std::string_view name) {
    if (!load_zone(name)) return std::unexpected(invalid(std::format("Unknown time zone: {}", name)));
    return {};
}

Result<std::optional<double>> next_run(const Schedule& s, double after, std::string_view tz, std::optional<double> anchor) {
    if (s.kind == Schedule::Kind::interval) {
        const auto step = static_cast<double>(s.seconds);
        if (!anchor) return std::optional<double>(after + step);
        const double q = std::floor((after - *anchor) / step);   // float // int
        double n = q + 1;
        if (!(n >= 1)) n = 1;
        return std::optional<double>(*anchor + n * step);
    }
    auto zone = load_zone(tz);
    if (!zone) return std::unexpected(invalid(std::format("Unknown time zone: {}", tz)));
    if (!(after >= kMinTimestamp && after <= kMaxTimestamp)) return std::unexpected(invalid("year is out of range"));
    const std::int64_t utc = py_seconds(after);
    const std::int64_t start = floor_div(utc + (*zone)->offset_at_utc(utc), 86400);
    for (int i = 0; i < kNextRunDays; ++i) {
        const std::int64_t day = start + i;
        std::vector<std::pair<int, int>> times;
        if (s.kind == Schedule::Kind::wall) {
            if (std::ranges::find(s.days, weekday_mon0(day)) == s.days.end()) continue;
            times = s.times;
        } else {
            const Civil c = civil_from_days(day);
            if (std::ranges::find(s.month, static_cast<int>(c.m)) == s.month.end()) continue;
            const int dow = (weekday_mon0(day) + 1) % 7;
            const bool dom_ok = std::ranges::find(s.dom, static_cast<int>(c.d)) != s.dom.end();
            const bool dow_ok = std::ranges::find(s.dow, dow) != s.dow.end();
            const bool ok = (s.dom_any || s.dow_any) ? (dom_ok && dow_ok) : (dom_ok || dow_ok);
            if (!ok) continue;
            for (int h : s.hour) {
                for (int m : s.minute) times.emplace_back(h, m);
            }
        }
        for (const auto& [h, m] : times) {
            const std::int64_t local = day * 86400 + h * 3600LL + m * 60LL;
            const auto t = static_cast<double>(local - (*zone)->offset_for_local_fold0(local));
            if (t > after) return std::optional<double>(t);   // duplicates (a skipped hour) are never > after twice
        }
    }
    return std::optional<double>();
}

Result<double> min_gap(const Schedule& s, std::string_view tz, double now) {
    if (s.kind == Schedule::Kind::interval) return static_cast<double>(s.seconds);
    auto t = next_run(s, now, tz);
    if (!t) return std::unexpected(t.error());
    double gap = std::numeric_limits<double>::infinity();
    std::optional<double> cur = *t;
    for (int i = 0; i < kMinGapSamples; ++i) {
        if (!cur) break;
        auto n = next_run(s, *cur, tz);
        if (!n) return std::unexpected(n.error());
        if (!*n) break;
        gap = std::min(gap, **n - *cur);
        cur = *n;
    }
    return gap;
}

std::string describe(const Schedule& s) {
    if (s.kind == Schedule::Kind::interval) {
        for (auto [unit, n] : {std::pair<std::string_view, std::int64_t>{"day", 86400}, {"hour", 3600}, {"minute", 60}}) {
            if (s.seconds % n == 0) {
                const std::int64_t k = s.seconds / n;
                return std::format("Every {} {}{}", k, unit, k != 1 ? "s" : "");
            }
        }
        return std::format("Every {} seconds", s.seconds);
    }
    if (s.kind == Schedule::Kind::wall) {
        std::string times;
        for (const auto& [h, m] : s.times) {
            if (!times.empty()) times += ", ";
            times += std::format("{:02d}:{:02d}", h, m);
        }
        std::string which;
        if (s.days.size() == 7) which = "Daily";
        else if (s.days == std::vector<int>{0, 1, 2, 3, 4}) which = "Weekdays";
        else if (s.days == std::vector<int>{5, 6}) which = "Weekends";
        else {
            for (int d : s.days) {
                if (!which.empty()) which += ", ";
                std::string name(kDays[static_cast<std::size_t>(d)]);
                name[0] = text::ascii_upper(name[0]);
                which += name;
            }
        }
        return std::format("{} at {}", which, times);
    }
    return "Cron";
}

Result<TickDecision> decide(std::optional<double> due, double created, std::string_view tz, const Schedule& s, double now,
                            double grace) {
    if (!due || *due > now) return TickDecision{false, 0, due};
    std::optional<double> anchor;
    if (s.kind == Schedule::Kind::interval) anchor = created;
    auto nxt = next_run(s, now, tz.empty() ? std::string_view("UTC") : tz, anchor);
    if (!nxt) return std::unexpected(nxt.error());
    if (now - *due > grace) return TickDecision{false, 1, *nxt};
    return TickDecision{true, 0, *nxt};
}

std::string local_tz_name() {
    if (const char* tz = std::getenv("TZ"); tz != nullptr && *tz != '\0') {
        std::string name(tz, ::strnlen(tz, kMaxTzNameBytes + 1));
        if (load_zone(name)) return name;
    }
#if ASTRALA_WINDOWS
    UErrorCode status = U_ZERO_ERROR;
    std::array<UChar, 128> host{};
    const auto len = ucal_getHostTimeZone(host.data(), static_cast<std::int32_t>(host.size()), &status);
    if (U_SUCCESS(status) && len > 0 && len < static_cast<std::int32_t>(host.size())) {
        std::string name;
        for (std::int32_t i = 0; i < len; ++i) name.push_back(static_cast<char>(host[static_cast<std::size_t>(i)]));   // ASCII names
        if (load_zone(name)) return name;
    }
#endif
    std::error_code ec;
    const auto link = std::filesystem::canonical("/etc/localtime", ec);
    if (!ec) {
        const std::string p = link.string();
        if (auto at = p.find("zoneinfo/"); at != std::string::npos) {
            std::string name = p.substr(at + 9);
            if (load_zone(name)) return name;
        }
    }
    return "UTC";
}

}   // namespace astrala::feat_runs
