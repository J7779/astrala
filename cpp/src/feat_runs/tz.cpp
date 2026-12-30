// Python matched: zoneinfo/_zoneinfo.py (ZoneInfo._load_file, _ts_to_local, _find_trans, fromutc, _TZStr,
// _parse_tz_str, _parse_dst_start_end, _parse_transition_time, _parse_tz_delta, _DayOffset, _CalendarOffset),
// zoneinfo/_common.py (load_data, _TZifHeader), zoneinfo/_tzpath.py (_validate_tzfile_path, TZPATH).
#include "tz.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <utility>

#if ASTRALA_WINDOWS
#include "astrala/proc/guardian.hpp"   // current_executable
#endif

namespace astrala::feat_runs {

namespace {

// ------------------------------------------------------------------------------------------------ byte reader
class Reader {
public:
    explicit Reader(std::string_view b) noexcept : b_(b) {}
    [[nodiscard]] bool take(std::size_t n, std::string_view& out) noexcept {
        if (n > b_.size() - pos_) return false;
        out = b_.substr(pos_, n);
        pos_ += n;
        return true;
    }
    [[nodiscard]] bool skip(std::size_t n) noexcept {
        if (n > b_.size() - pos_) return false;
        pos_ += n;
        return true;
    }
    [[nodiscard]] bool u32(std::uint32_t& v) noexcept {
        std::string_view s;
        if (!take(4, s)) return false;
        v = 0;
        for (char c : s) v = (v << 8) | static_cast<unsigned char>(c);
        return true;
    }
    [[nodiscard]] bool i64(std::int64_t& v) noexcept {
        std::string_view s;
        if (!take(8, s)) return false;
        std::uint64_t u = 0;
        for (char c : s) u = (u << 8) | static_cast<unsigned char>(c);
        v = static_cast<std::int64_t>(u);   // two's complement (well-defined since C++20)
        return true;
    }
    [[nodiscard]] bool i32(std::int64_t& v) noexcept {
        std::uint32_t u = 0;
        if (!u32(u)) return false;
        v = static_cast<std::int32_t>(u);
        return true;
    }
    [[nodiscard]] bool byte(unsigned char& v) noexcept {
        std::string_view s;
        if (!take(1, s)) return false;
        v = static_cast<unsigned char>(s[0]);
        return true;
    }

private:
    std::string_view b_;
    std::size_t pos_ = 0;
};

struct Header {
    int version = 1;
    std::uint32_t isutcnt = 0, isstdcnt = 0, leapcnt = 0, timecnt = 0, typecnt = 0, charcnt = 0;
};

Result<Header> read_header(Reader& r) {
    std::string_view magic;
    if (!r.take(4, magic) || magic != "TZif") return fail("invalid", "Invalid TZif file: magic not found");
    unsigned char v = 0;
    if (!r.byte(v)) return fail("invalid", "Invalid TZif file: truncated");
    Header h;
    if (v == 0) h.version = 1;
    else if (v >= '0' && v <= '9') h.version = v - '0';   // int(b"2") in Python
    else return fail("invalid", "Invalid TZif file: bad version");
    if (!r.skip(15)) return fail("invalid", "Invalid TZif file: truncated");
    for (auto* f : {&h.isutcnt, &h.isstdcnt, &h.leapcnt, &h.timecnt, &h.typecnt, &h.charcnt}) {
        if (!r.u32(*f)) return fail("invalid", "Invalid TZif file: truncated");
    }
    if (h.timecnt > kMaxTzTransitions || h.typecnt > kMaxTzTypes || h.charcnt > kMaxTzifBytes ||
        h.leapcnt > kMaxTzTransitions || h.isutcnt > kMaxTzTypes || h.isstdcnt > kMaxTzTypes)
        return fail("invalid", "Invalid TZif file: counts out of range");
    return h;
}

bool digits(std::string_view s) noexcept {
    return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; });
}

int to_int(std::string_view s) noexcept {   // caller checked: at most 3 ASCII digits
    int v = 0;
    for (char c : s) v = v * 10 + (c - '0');
    return v;
}

bool is_alpha(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

// [a-zA-Z]+ | <[a-zA-Z0-9+-]+>  at pos; returns the end or npos.
std::size_t abbr_end(std::string_view s, std::size_t pos) noexcept {
    if (pos >= s.size()) return std::string_view::npos;
    if (s[pos] == '<') {
        std::size_t i = pos + 1;
        while (i < s.size() && (is_alpha(s[i]) || is_digit(s[i]) || s[i] == '+' || s[i] == '-')) ++i;
        if (i == pos + 1 || i >= s.size() || s[i] != '>') return std::string_view::npos;
        return i + 1;
    }
    std::size_t i = pos;
    while (i < s.size() && is_alpha(s[i])) ++i;
    return i == pos ? std::string_view::npos : i;
}

// [+-]?\d{1,3}(?::\d{2}(?::\d{2})?)?  at pos (greedy; see the regex's backtracking note in the caller).
std::size_t offset_end(std::string_view s, std::size_t pos) noexcept {
    std::size_t i = pos;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
    std::size_t d = i;
    while (d < s.size() && d - i < 3 && is_digit(s[d])) ++d;
    if (d == i) return std::string_view::npos;
    i = d;
    for (int part = 0; part < 2; ++part) {
        if (i + 3 <= s.size() && s[i] == ':' && is_digit(s[i + 1]) && is_digit(s[i + 2])) {
            i += 3;
        } else {
            break;
        }
    }
    return i;
}

// (sign, h, m, s) of "[+-]?\d{1,3}(:\d{2}(:\d{2})?)?" as a whole string; nullopt when it does not match.
struct Hms {
    bool minus = false;
    bool plus = false;
    int h = 0, m = 0, s = 0;
};
std::optional<Hms> parse_hms(std::string_view t) noexcept {
    Hms out;
    std::size_t i = 0;
    if (i < t.size() && (t[i] == '+' || t[i] == '-')) {
        out.minus = t[i] == '-';
        out.plus = t[i] == '+';
        ++i;
    }
    std::size_t d = i;
    while (d < t.size() && is_digit(t[d])) ++d;
    if (d == i || d - i > 3) return std::nullopt;
    out.h = to_int(t.substr(i, d - i));
    i = d;
    if (i == t.size()) return out;
    if (t.size() - i < 3 || t[i] != ':' || !is_digit(t[i + 1]) || !is_digit(t[i + 2])) return std::nullopt;
    out.m = to_int(t.substr(i + 1, 2));
    i += 3;
    if (i == t.size()) return out;
    if (t.size() - i != 3 || t[i] != ':' || !is_digit(t[i + 1]) || !is_digit(t[i + 2])) return std::nullopt;
    out.s = to_int(t.substr(i + 1, 2));
    return out;
}

Result<std::int64_t> tz_delta(std::string_view t) {
    auto hms = parse_hms(t);
    if (!hms) return fail("invalid", "bad offset");
    std::int64_t total = hms->h * 3600LL + hms->m * 60LL + hms->s;
    if (hms->h > 24) return fail("invalid", "Offset hours must be in [0, 24]");
    if (!hms->minus) total = -total;   // POSIX: +5 is 5 hours west
    return total;
}

Result<TzRuleDate> parse_start_end(std::string_view text) {
    std::string_view date = text, time;
    bool has_time = false;
    if (auto slash = text.find('/'); slash != std::string_view::npos) {
        date = text.substr(0, slash);
        time = text.substr(slash + 1);
        has_time = true;
    }
    TzRuleDate out;
    if (date.starts_with("M")) {
        // M(\d{1,2})\.(\d)\.(\d)
        auto rest = date.substr(1);
        auto dot = rest.find('.');
        if (dot == std::string_view::npos) return fail("invalid", "Invalid dst start/end date");
        auto ms = rest.substr(0, dot), tail = rest.substr(dot + 1);
        if (!digits(ms) || ms.size() > 2 || tail.size() != 3 || !is_digit(tail[0]) || tail[1] != '.' || !is_digit(tail[2]))
            return fail("invalid", "Invalid dst start/end date");
        out.kind = TzRuleDate::Kind::calendar;
        out.m = to_int(ms);
        out.w = tail[0] - '0';
        out.d = tail[2] - '0';
        if (out.m < 1 || out.m > 12 || out.w < 1 || out.w > 5 || out.d > 6) return fail("invalid", "Invalid dst start/end date");
    } else {
        bool julian = false;
        if (date.starts_with("J")) {
            julian = true;
            date = date.substr(1);
        }
        if (!digits(date) || date.size() > 3) return fail("invalid", "Invalid dst start/end date");
        out.kind = julian ? TzRuleDate::Kind::julian : TzRuleDate::Kind::day;
        out.day = to_int(date);
        if (out.day < (julian ? 1 : 0) || out.day > 365) return fail("invalid", "d out of range");
    }
    if (has_time) {
        auto hms = parse_hms(time);
        if (!hms) return fail("invalid", "Invalid time");
        if (hms->h > 167) return fail("invalid", "Hour must be in [0, 167]");
        std::int64_t secs = hms->h * 3600LL + hms->m * 60LL + hms->s;
        out.seconds = hms->minus ? -secs : secs;
    }
    return out;
}

constexpr std::array<int, 13> kDaysBeforeMonth{-1, 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};

// _post_epoch_days_before_year(year): days from 1970-01-01 to year-01-01, minus one (Python's quirk kept).
std::int64_t days_before_year(std::int64_t year) noexcept { return days_from_civil(year, 1, 1) - 1; }

// year_to_epoch of a rule date: local seconds of the transition in `year`.
std::int64_t year_to_epoch(const TzRuleDate& d, std::int64_t year) noexcept {
    if (d.kind == TzRuleDate::Kind::calendar) {
        const std::int64_t first = days_from_civil(year, static_cast<unsigned>(d.m), 1);
        const int first_day = weekday_mon0(first);   // calendar.monthrange: 0 = Monday
        static constexpr std::array<int, 13> mdays{0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        int dim = mdays[static_cast<std::size_t>(d.m)] + ((d.m == 2 && is_leap(year)) ? 1 : 0);
        int month_day = ((d.d - (first_day + 1)) % 7 + 7) % 7 + 1;
        month_day += (d.w - 1) * 7;
        if (month_day > dim) month_day -= 7;
        const std::int64_t ordinal = days_before_year(year) + kDaysBeforeMonth[static_cast<std::size_t>(d.m)] +
                                     ((d.m > 2 && is_leap(year)) ? 1 : 0) + month_day;
        return ordinal * 86400 + d.seconds;
    }
    std::int64_t day = d.day;
    if (d.kind == TzRuleDate::Kind::julian && day >= 60 && is_leap(year)) day += 1;
    return (days_before_year(year) + day) * 86400 + d.seconds;
}

std::int64_t year_of_seconds(std::int64_t secs) noexcept { return civil_from_days(floor_div(secs, 86400)).y; }

}   // namespace

// ------------------------------------------------------------------------------------------------ calendar
std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {
    std::int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) --q;
    return q;
}

bool is_leap(std::int64_t y) noexcept { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) noexcept {
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = floor_div(y, 400);
    const std::int64_t yoe = y - era * 400;
    const std::int64_t mp = m > 2 ? m - 3 : m + 9;
    const std::int64_t doy = (153 * mp + 2) / 5 + d - 1;
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

Civil civil_from_days(std::int64_t z) noexcept {
    z += 719468;
    const std::int64_t era = floor_div(z, 146097);
    const std::int64_t doe = z - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t y = yoe + era * 400;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const auto d = static_cast<unsigned>(doy - (153 * mp + 2) / 5 + 1);
    const auto m = static_cast<unsigned>(mp < 10 ? mp + 3 : mp - 9);
    return {y + (m <= 2 ? 1 : 0), m, d};
}

int weekday_mon0(std::int64_t days) noexcept {   // 1970-01-01 was a Thursday (3)
    return static_cast<int>(((days % 7) + 7 + 3) % 7);
}

// ------------------------------------------------------------------------------------------------ POSIX TZ
Result<TzRule> parse_posix_tz(std::string_view text) {
    const std::string bad = "is not a valid TZ string";
    std::string_view offset_str = text, start_end;
    bool has_rules = false;
    if (auto comma = text.find(','); comma != std::string_view::npos) {
        offset_str = text.substr(0, comma);
        start_end = text.substr(comma + 1);
        has_rules = true;
    }
    // fullmatch of std (stdoff (dst dstoff?)?)?
    std::size_t i = abbr_end(offset_str, 0);
    if (i == std::string_view::npos) return fail("invalid", bad);
    TzRule rule;
    if (i == offset_str.size()) return fail("invalid", "Invalid STD offset");
    std::size_t j = offset_end(offset_str, i);
    if (j == std::string_view::npos) return fail("invalid", bad);
    auto stdoff = tz_delta(offset_str.substr(i, j - i));
    if (!stdoff) return fail("invalid", "Invalid STD offset");
    rule.std_off = *stdoff;
    if (j == offset_str.size()) {
        if (has_rules) return fail("invalid", "Transition rule present without DST");
        return rule;
    }
    std::size_t k = abbr_end(offset_str, j);
    if (k == std::string_view::npos) return fail("invalid", bad);
    if (k == offset_str.size()) {
        rule.dst_off = rule.std_off + 3600;
    } else {
        std::size_t e = offset_end(offset_str, k);
        if (e == std::string_view::npos || e != offset_str.size()) return fail("invalid", bad);
        auto dstoff = tz_delta(offset_str.substr(k, e - k));
        if (!dstoff) return fail("invalid", "Invalid DST offset");
        rule.dst_off = *dstoff;
    }
    if (!has_rules) return fail("invalid", "Missing transition rules");
    auto comma = start_end.find(',');
    if (comma == std::string_view::npos) return fail("invalid", "Invalid TZ string");
    auto a = parse_start_end(start_end.substr(0, comma));
    if (!a) return fail("invalid", "Invalid TZ string");
    auto b = parse_start_end(start_end.substr(comma + 1));
    if (!b) return fail("invalid", "Invalid TZ string");
    rule.start = *a;
    rule.end = *b;
    return rule;
}

// ------------------------------------------------------------------------------------------------ TZif
Result<Zone> Zone::from_tzif(std::string_view bytes) {
    if (bytes.size() > kMaxTzifBytes) return fail("invalid", "zone file too large");
    Reader r(bytes);
    auto h = read_header(r);
    if (!h) return std::unexpected(h.error());
    std::size_t time_size = 4;
    if (h->version >= 2) {
        // Skip the version-1 data block (all counts were bounded above, so this cannot overflow).
        const std::size_t skip = std::size_t{h->timecnt} * 5 + std::size_t{h->typecnt} * 6 + h->charcnt +
                                 std::size_t{h->leapcnt} * 8 + h->isstdcnt + h->isutcnt;
        if (!r.skip(skip)) return fail("invalid", "Invalid TZif file: truncated");
        h = read_header(r);
        if (!h) return std::unexpected(h.error());
        time_size = 8;
    }
    Zone z;
    std::vector<std::int64_t> trans(h->timecnt);
    for (auto& t : trans) {
        bool ok = time_size == 8 ? r.i64(t) : r.i32(t);
        if (!ok) return fail("invalid", "Invalid TZif file: truncated");
    }
    std::vector<unsigned char> idx(h->timecnt);
    for (auto& v : idx) {
        if (!r.byte(v)) return fail("invalid", "Invalid TZif file: truncated");
    }
    std::vector<TzType> types(h->typecnt);
    for (auto& t : types) {
        unsigned char isdst = 0, abbr = 0;
        if (!r.i32(t.utcoff) || !r.byte(isdst) || !r.byte(abbr)) return fail("invalid", "Invalid TZif file: truncated");
        t.isdst = static_cast<signed char>(isdst) != 0;
    }
    if (!r.skip(h->charcnt)) return fail("invalid", "Invalid TZif file: truncated");
    std::optional<TzRule> footer;
    if (h->version >= 2) {
        const std::size_t skip = std::size_t{h->isutcnt} + h->isstdcnt + std::size_t{h->leapcnt} * 12;
        unsigned char nl = 0;
        if (!r.skip(skip) || !r.byte(nl) || nl != '\n') return fail("invalid", "Invalid TZif file: footer");
        std::string tz;
        while (true) {
            unsigned char c = 0;
            if (!r.byte(c)) return fail("invalid", "Invalid TZif file: footer");
            if (c == '\n') break;
            if (tz.size() >= 255) return fail("invalid", "Invalid TZif file: footer too long");
            tz.push_back(static_cast<char>(c));
        }
        if (!tz.empty()) {
            auto rule = parse_posix_tz(tz);
            if (!rule) return std::unexpected(rule.error());
            footer = *rule;
        }
    }
    for (auto i : idx) {
        if (i >= types.size()) return fail("invalid", "Invalid TZif file: type index out of range");
    }
    z.trans_utc_ = trans;
    for (auto i : idx) z.ttinfos_.push_back(types[i]);
    // _ts_to_local: fold-0 wall times use the larger of the offsets around each transition.
    if (!trans.empty()) {
        z.trans_local0_ = trans;
        std::int64_t off0 = types.size() > 1 ? std::max(types[0].utcoff, types[idx[0]].utcoff) : types[0].utcoff;
        z.trans_local0_[0] += off0;
        for (std::size_t i = 1; i < idx.size(); ++i) {
            z.trans_local0_[i] += std::max(types[idx[i - 1]].utcoff, types[idx[i]].utcoff);
        }
    }
    for (const auto& t : types) {
        if (!t.isdst) {
            z.before_ = t;
            break;
        }
    }
    if (!z.before_ && !z.ttinfos_.empty()) z.before_ = z.ttinfos_.front();
    if (footer) {
        if (footer->dst_off) {
            z.after_is_rule_ = true;
            z.after_rule_ = *footer;
        } else {
            z.after_fixed_ = TzType{footer->std_off, false};
        }
    } else {
        if (z.ttinfos_.empty() && types.empty()) return fail("invalid", "No time zone information found.");
        z.after_fixed_ = !z.ttinfos_.empty() ? z.ttinfos_.back() : types.back();
    }
    return z;
}

std::int64_t Zone::rule_offset_local(std::int64_t ts) const noexcept {
    const auto& r = after_rule_;
    const std::int64_t dst_off = *r.dst_off;
    const std::int64_t dst_diff = dst_off - r.std_off;
    const std::int64_t year = year_of_seconds(ts);
    std::int64_t start = year_to_epoch(r.start, year), end = year_to_epoch(r.end, year);
    // fold = 0: `fold == (dst_diff >= 0)` is true only for negative DST.
    if (dst_diff < 0) end -= dst_diff;
    else start += dst_diff;
    const bool isdst = start < end ? (start <= ts && ts < end) : !(end <= ts && ts < start);
    return isdst ? dst_off : r.std_off;
}

std::int64_t Zone::rule_offset_utc(std::int64_t ts) const noexcept {
    const auto& r = after_rule_;
    const std::int64_t dst_off = *r.dst_off;
    const std::int64_t year = year_of_seconds(ts);
    std::int64_t start = year_to_epoch(r.start, year) - r.std_off, end = year_to_epoch(r.end, year) - dst_off;
    const bool isdst = start < end ? (start <= ts && ts < end) : !(end <= ts && ts < start);
    return isdst ? dst_off : r.std_off;
}

std::int64_t Zone::offset_at_utc(std::int64_t ts) const noexcept {
    const std::size_t n = trans_utc_.size();
    if (n >= 1 && ts < trans_utc_[0]) return before_ ? before_->utcoff : 0;
    if (n == 0 || ts > trans_utc_.back()) return after_is_rule_ ? rule_offset_utc(ts) : after_fixed_.utcoff;
    const auto it = std::ranges::upper_bound(trans_utc_, ts);
    const auto i = static_cast<std::size_t>(it - trans_utc_.begin());
    return ttinfos_[i - 1].utcoff;
}

std::int64_t Zone::offset_for_local_fold0(std::int64_t ts) const noexcept {
    const std::size_t n = trans_local0_.size();
    if (n != 0 && ts < trans_local0_[0]) return before_ ? before_->utcoff : 0;
    if (n == 0 || ts > trans_local0_.back()) return after_is_rule_ ? rule_offset_local(ts) : after_fixed_.utcoff;
    const auto it = std::ranges::upper_bound(trans_local0_, ts);
    const auto i = static_cast<std::size_t>(it - trans_local0_.begin());
    return ttinfos_[i - 1].utcoff;
}

// ------------------------------------------------------------------------------------------------ loading
bool valid_zone_key(std::string_view key) noexcept {
    if (key.empty() || key.size() > kMaxTzNameBytes || key.front() == '/') return false;
    if (key.find('\0') != std::string_view::npos) return false;
    std::size_t start = 0;
    while (true) {
        const auto slash = key.find('/', start);
        const auto part = key.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (part.empty() || part == "." || part == "..") return false;
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    return true;
}

Result<std::shared_ptr<const Zone>> load_zone_from(std::string_view name, const std::vector<std::string>& folders) {
    if (!valid_zone_key(name)) return fail("invalid", "ZoneInfo keys must be normalized relative paths");
    for (const auto& folder : folders) {
        std::error_code ec;
        const std::filesystem::path p = std::filesystem::path(folder) / std::string(name);
        if (!std::filesystem::is_regular_file(p, ec)) continue;   // follows symlinks, as os.path.isfile
        const auto size = std::filesystem::file_size(p, ec);
        if (ec || size > kMaxTzifBytes) return fail("invalid", "Invalid TZif file");
        std::ifstream in(p, std::ios::binary);
        if (!in) return fail("invalid", "unreadable zone file");
        std::string bytes(static_cast<std::size_t>(size), '\0');
        in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<std::size_t>(in.gcount()));
        auto z = Zone::from_tzif(bytes);
        if (!z) return std::unexpected(z.error());
        return std::make_shared<const Zone>(std::move(*z));
    }
    return fail("invalid", "No time zone found with key");
}

#if ASTRALA_WINDOWS
namespace {
// Windows keeps no zoneinfo folder: Astrala ships one in resources\\zoneinfo (deploy/windows/package.sh), and a build
// folder has the same (src/feat_runs/CMakeLists.txt). It is looked for above the program.
std::vector<std::string> shipped_zone_folders() {
    std::vector<std::string> out;
    const auto exe = proc::current_executable();
    if (!exe) return out;
    std::filesystem::path dir = exe->parent_path();
    for (int up = 0; up < 5 && !dir.empty(); ++up) {
        std::error_code ec;
        const auto zones = dir / "resources" / "zoneinfo";
        if (std::filesystem::is_directory(zones, ec)) out.push_back(zones.string());
        if (dir == dir.parent_path()) break;
        dir = dir.parent_path();
    }
    return out;
}
}   // namespace
#endif

Result<std::shared_ptr<const Zone>> load_zone(std::string_view name) {
    static std::mutex mu;   // guards cache
    static std::map<std::string, std::shared_ptr<const Zone>, std::less<>> cache;
    {
        std::lock_guard lock(mu);
        if (auto it = cache.find(name); it != cache.end()) return it->second;
    }
#if ASTRALA_WINDOWS
    static const std::vector<std::string> kTzPath = shipped_zone_folders();
#else
    static const std::vector<std::string> kTzPath{"/usr/share/zoneinfo", "/usr/lib/zoneinfo", "/usr/share/lib/zoneinfo",
                                                  "/etc/zoneinfo"};
#endif
    auto z = load_zone_from(name, kTzPath);
    if (!z) return z;
    std::lock_guard lock(mu);
    if (cache.size() >= kZoneCacheEntries) cache.clear();
    cache.emplace(std::string(name), *z);
    return z;
}

}   // namespace astrala::feat_runs
