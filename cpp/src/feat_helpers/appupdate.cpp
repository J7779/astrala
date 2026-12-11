// Port of astrala/appupdate.py (versions, configuration, parse_feed, check_fresh, fetch_feed, Updater). The signature
// check itself is crypto::verify_update_feed (crypto library, same messages as Python verify()).
#include "astrala/feat_helpers/appupdate.hpp"

#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <sys/utsname.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <set>
#include <utility>

#include "astrala/base/encoding.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/update_feed.hpp"
#include "astrala/db/json.hpp"
#include "astrala/netclient/client.hpp"

namespace astrala::feat_helpers::appupdate {

using encoding::parse_url;

namespace {

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
bool is_alnum(char c) noexcept { return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool all_digits(std::string_view s) noexcept { return !s.empty() && std::ranges::all_of(s, is_digit); }

// (0|[1-9]\d{0,3})
std::optional<std::int64_t> version_number(std::string_view s) {
    if (s.empty() || s.size() > 4 || !all_digits(s)) return std::nullopt;
    if (s.size() > 1 && s.front() == '0') return std::nullopt;
    std::int64_t v = 0;
    for (char c : s) v = v * 10 + (c - '0');
    return v;
}

Error feed_error(std::string message) { return Error{"feed", std::move(message), 0}; }
std::unexpected<Error> bad(std::string_view what) {
    return std::unexpected(feed_error(std::format("The update information is malformed ({}).", what)));
}

// Days from 1970-01-01 of a proleptic Gregorian date (Howard Hinnant's days_from_civil).
std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) noexcept {
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? static_cast<unsigned>(-3) : 9U)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

bool valid_date(int y, int m, int d) noexcept {
    if (y < 1 || y > 9999 || m < 1 || m > 12 || d < 1) return false;
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int dim = kDays[m - 1];
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) dim = 29;
    return d <= dim;
}

int num(std::string_view s) noexcept {
    int v = 0;
    for (char c : s) v = v * 10 + (c - '0');
    return v;
}

// \d{4}-\d{2}-\d{2} that date.fromisoformat accepts.
bool valid_iso_date(std::string_view s) noexcept {
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
    if (!all_digits(s.substr(0, 4)) || !all_digits(s.substr(5, 2)) || !all_digits(s.substr(8, 2))) return false;
    return valid_date(num(s.substr(0, 4)), num(s.substr(5, 2)), num(s.substr(8, 2)));
}

// \d{1,3}(?:\.\d{1,3}){0,2}
bool valid_os(std::string_view s) {
    auto parts = text::split(s, '.');
    if (parts.empty() || parts.size() > 3) return false;
    return std::ranges::all_of(parts, [](std::string_view p) { return !p.empty() && p.size() <= 3 && all_digits(p); });
}

// [a-z0-9][a-z0-9-]{0,31}
bool valid_platform(std::string_view s) noexcept {
    if (s.empty() || s.size() > 32) return false;
    auto ok = [](char c) { return is_digit(c) || (c >= 'a' && c <= 'z'); };
    return ok(s.front()) && std::ranges::all_of(s.substr(1), [&](char c) { return ok(c) || c == '-'; });
}

// [a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?(\.[a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?)*
bool valid_host(std::string_view s) {
    if (s.empty()) return false;
    for (std::string_view label : text::split(s, '.')) {
        if (label.empty() || label.size() > 63) return false;
        auto ok = [](char c) { return is_digit(c) || (c >= 'a' && c <= 'z'); };
        if (!ok(label.front()) || !ok(label.back())) return false;
        if (!std::ranges::all_of(label, [&](char c) { return ok(c) || c == '-'; })) return false;
    }
    return true;
}

bool valid_sha(std::string_view s) noexcept {
    return s.size() == 64 && std::ranges::all_of(s, [](char c) { return is_digit(c) || (c >= 'a' && c <= 'f'); });
}

// Python str.isspace() for the code points str.strip() removes.
bool py_space(char32_t c) noexcept {
    return (c >= 0x09 && c <= 0x0d) || (c >= 0x1c && c <= 0x20) || c == 0x85 || c == 0xa0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}

std::vector<int> os_tuple(std::string_view v) {
    std::vector<int> out;
    std::size_t i = 0;
    while (i < v.size() && out.size() < 3) {
        if (!is_digit(v[i])) {
            ++i;
            continue;
        }
        std::size_t j = i;
        long long n = 0;
        while (j < v.size() && is_digit(v[j])) {
            if (n < 1'000'000'000) n = n * 10 + (v[j] - '0');
            ++j;
        }
        out.push_back(static_cast<int>(n));
        i = j;
    }
    return out;
}

std::string python_str(const Json& v) {   // f"{x}" for the values check_fresh prints
    if (v.is_null()) return "None";
    if (v.is_string()) return v.str();
    return v.dump();
}

}   // namespace

std::optional<VersionKey> version_key(std::string_view v) {
    if (v.size() > kMaxVersionLength) return std::nullopt;
    std::string_view core = v, pre;
    bool has_pre = false;
    if (auto dash = v.find('-'); dash != std::string_view::npos) {
        core = v.substr(0, dash);
        pre = v.substr(dash + 1);
        has_pre = true;
    }
    auto parts = text::split(core, '.');
    if (parts.size() != 3) return std::nullopt;
    VersionKey k;
    auto a = version_number(parts[0]), b = version_number(parts[1]), c = version_number(parts[2]);
    if (!a || !b || !c) return std::nullopt;
    k.major = *a;
    k.minor = *b;
    k.patch = *c;
    if (has_pre) {
        auto ids = text::split(pre, '.');
        if (ids.empty() || ids.size() > 5) return std::nullopt;
        for (std::string_view id : ids) {
            if (id.empty() || id.size() > 16 || !std::ranges::all_of(id, is_alnum)) return std::nullopt;
            if (all_digits(id)) {
                std::int64_t n = 0;
                for (char ch : id) n = n * 10 + (ch - '0');   // at most 16 digits: fits
                k.ids.emplace_back(0, n, "");
            } else {
                k.ids.emplace_back(1, 0, std::string(id));
            }
        }
        k.release = 0;
    }
    return k;
}

bool is_newer(std::string_view current, std::string_view candidate) {
    auto a = version_key(current), b = version_key(candidate);
    return a && b && *b > *a;
}

std::optional<double> parse_stamp(const Json& j) {
    if (!j.is_string()) return std::nullopt;
    std::string_view s = j.str();
    // \d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z
    if (s.size() != 20 || s[10] != 'T' || s[13] != ':' || s[16] != ':' || s[19] != 'Z') return std::nullopt;
    if (!valid_iso_date(s.substr(0, 10))) return std::nullopt;
    for (std::size_t p : {11U, 14U, 17U})
        if (!all_digits(s.substr(p, 2))) return std::nullopt;
    int hh = num(s.substr(11, 2)), mm = num(s.substr(14, 2)), ss = num(s.substr(17, 2));
    if (hh > 23 || mm > 59 || ss > 59) return std::nullopt;
    const std::int64_t days = days_from_civil(num(s.substr(0, 4)), static_cast<unsigned>(num(s.substr(5, 2))),
                                              static_cast<unsigned>(num(s.substr(8, 2))));
    return static_cast<double>(days * 86400 + hh * 3600 + mm * 60 + ss);
}

std::string platform_key() {
#if ASTRALA_WINDOWS
    SYSTEM_INFO si{};
    ::GetNativeSystemInfo(&si);
    const char* arch = si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "arm64"
                       : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "x64" : "unknown";
    return std::format("windows-{}", arch);
#else
    struct utsname u{};
    std::string arch = ::uname(&u) == 0 ? text::to_lower_ascii(u.machine) : std::string{};
    if (arch == "x86_64" || arch == "amd64") arch = "x64";
    else if (arch == "aarch64") arch = "arm64";
    return std::format("macos-{}", arch);
#endif
}

std::string user_agent(std::string_view version) { return std::format("Astrala/{} ({})", version, platform_key()); }

std::vector<std::string> parse_hosts(const Json& v) {
    std::vector<std::string_view> raw;
    std::vector<std::string> owned;
    if (v.is_string()) {
        for (auto p : text::split(v.str(), ',')) raw.push_back(p);
    } else if (v.is_array()) {
        for (const auto& x : v.items()) owned.push_back(x.is_string() ? x.str() : x.dump());
        for (const auto& s : owned) raw.push_back(s);
    } else {
        return {};
    }
    std::vector<std::string> out;
    for (std::size_t i = 0; i < raw.size() && i < kMaxHosts; ++i) {
        std::string h = text::to_lower_ascii(text::trim(raw[i]));
        while (!h.empty() && h.back() == '.') h.pop_back();
        if (!h.empty() && valid_host(h)) out.push_back(std::move(h));
    }
    return out;
}

FeedConfig resolve_config(const ConfigSources& s) {
    FeedConfig c;
    auto str_of = [](const Json* j) { return j && j->truthy() ? (j->is_string() ? j->str() : j->dump()) : std::string{}; };
    c.url = str_of(s.build.find("url"));
    c.public_key = str_of(s.build.find("public_key"));
    if (const Json* h = s.build.find("download_hosts")) c.download_hosts = parse_hosts(*h);
    c.source = "build";
    auto apply = [&](std::string_view u, std::string_view k, const std::vector<std::string>& hosts, bool hosts_set,
                     std::string_view src) {
        if (!text::trim(u).empty()) {
            c.url = std::string(text::trim(u));
            c.source = std::string(src);
        }
        if (!text::trim(k).empty()) c.public_key = std::string(text::trim(k));
        if (hosts_set) c.download_hosts = hosts;
    };
    {
        Json arr = Json::array();
        for (const auto& h : s.toml_hosts) arr.push_back(h);
        apply(s.toml_url, s.toml_key, parse_hosts(arr), !s.toml_hosts.empty(), "astrala.toml");
    }
    apply(s.env_url.value_or(""), s.env_key.value_or(""),
          s.env_hosts ? parse_hosts(Json(*s.env_hosts)) : std::vector<std::string>{},
          s.env_hosts.has_value() && !s.env_hosts->empty(), "environment");
    if (auto cps = text::decode_utf8_all(c.url); cps && cps->size() > kMaxUrl) {
        std::string cut;
        for (std::size_t i = 0; i < kMaxUrl; ++i) text::append_utf8(cut, (*cps)[i]);
        c.url = std::move(cut);
    }
    return c;
}

bool loopback_test(std::string_view url, std::string_view source, bool bundled) {
    if (source != "environment" || bundled) return false;
    auto p = parse_url(url);
    if (!p) return false;
    return (p->scheme == "http" || p->scheme == "https") && p->host == "127.0.0.1" && p->port.has_value() &&
           p->username.empty() && !p->password.has_value() && !p->has_userinfo;
}

std::string clean_text(std::string_view s) {
    auto cps = text::decode_utf8_all(s);
    if (!cps) return std::string(text::trim(text::repair_utf8(s)));
    std::u32string kept;
    for (char32_t c : *cps)
        if (c == U'\n' || c == U'\t' || (c >= 32 && c != 127)) kept.push_back(c);
    std::size_t b = 0, e = kept.size();
    while (b < e && py_space(kept[b])) ++b;
    while (e > b && py_space(kept[e - 1])) --e;
    std::string out;
    for (std::size_t i = b; i < e; ++i) text::append_utf8(out, kept[i]);
    return out;
}

Result<Json> parse_feed(const Json& data, std::string_view feed_url, const std::vector<std::string>& download_hosts) {
    const Json& v = data["version"];
    if (!v.is_string() || !version_key(v.str())) return bad("version");
    const Json& rel = data["released"];
    if (!rel.is_string() || !valid_iso_date(rel.str())) return bad("released");
    Json notes = data.contains("notes") ? data["notes"] : Json("");
    if (!notes.is_string() || text::utf8_length(notes.str()) > kMaxNotes) return bad("notes");
    Json mos = data.contains("minimum_os") ? data["minimum_os"] : Json("");
    if (mos.is_null()) mos = Json("");
    if (!mos.is_string() || (!mos.str().empty() && !valid_os(mos.str()))) return bad("minimum_os");
    Json crit = data.contains("critical") ? data["critical"] : Json(false);
    if (!crit.is_bool()) return bad("critical");
    const Json& issued = data["issued"];
    if (!issued.is_string() || !parse_stamp(issued)) return bad("issued");
    const Json& expires = data["expires"];
    if (!expires.is_null() && (!expires.is_string() || !parse_stamp(expires) || *parse_stamp(expires) <= *parse_stamp(issued)))
        return bad("expires");
    const Json& dls = data["downloads"];
    if (!dls.is_object() || dls.size() < 1 || dls.size() > kMaxDownloads) return bad("downloads");
    std::string feed_host;
    if (auto fu = parse_url(feed_url)) feed_host = text::to_lower_ascii(fu->host);
    std::set<std::string> allowed{feed_host};
    for (const auto& h : download_hosts) allowed.insert(text::to_lower_ascii(h));
    Json out_dl = Json::object();
    for (const auto& [plat, d] : dls.members()) {
        if (!valid_platform(plat) || !d.is_object()) return bad("downloads");
        const Json& url = d["url"];
        const Json& sha = d["sha256"];
        const Json& size = d["size"];
        const std::string where = std::format("download address for {}", plat);
        if (!url.is_string() || text::utf8_length(url.str()) > kMaxUrl) return bad(where);
        auto cps = text::decode_utf8_all(url.str());
        if (!cps || std::ranges::any_of(*cps, [](char32_t c) { return c <= 32 || c == 127; })) return bad(where);
        auto p = parse_url(url.str());
        if (!p) return bad(where);
        if (p->scheme != "https" || p->has_userinfo || !p->username.empty() || p->password ||
            (p->port && *p->port != 443) || p->host.empty())
            return bad(std::format("download address for {} must be https", plat));
        if (!allowed.contains(text::to_lower_ascii(p->host)))
            return std::unexpected(feed_error(std::format(
                "The update information points to a download on another host ({}); it was ignored.", p->host)));
        if (!sha.is_string() || !valid_sha(sha.str())) return bad(std::format("sha256 for {}", plat));
        if (!size.is_int() || size.int_or(0) <= 0 || size.int_or(0) > kMaxSize) return bad(std::format("size for {}", plat));
        out_dl.set(plat, Json::object({{"url", url}, {"sha256", sha}, {"size", size}}));
    }
    return Json::object({{"version", v}, {"released", rel}, {"notes", clean_text(notes.str())}, {"minimum_os", mos},
                         {"critical", crit}, {"downloads", out_dl}, {"issued", issued}, {"expires", expires}});
}

Status check_fresh(const Json& feed, const Json& floor, double now) {
    auto issued = parse_stamp(feed["issued"]);
    if (!issued) return std::unexpected(feed_error("The update information has no issue time; it was ignored."));
    if (*issued > now + kFutureSlack)
        return std::unexpected(feed_error(
            "The update information is dated in the future; it was ignored. Check this computer's clock."));
    std::optional<double> exp = feed["expires"].truthy() ? parse_stamp(feed["expires"]) : std::nullopt;
    if (exp && *exp <= now)
        return std::unexpected(feed_error(std::format(
            "The update information is out of date (it expired {}); it was ignored.", python_str(feed["expires"]))));
    if (floor.is_object() && floor["version"].truthy()) {
        const std::string fv = python_str(floor["version"]);
        auto a = version_key(feed["version"].str()), b = version_key(fv);
        const bool older_version = a && b && *a < *b;
        const double f_issued = parse_stamp(floor["issued"]).value_or(0.0);
        if (older_version || *issued < f_issued)
            return std::unexpected(feed_error(std::format(
                "The update information is older than what this app has already seen ({}, issued {}); it was ignored.",
                fv, python_str(floor["issued"]))));
    }
    return {};
}

Result<std::string> fetch_feed(const std::string& url, const std::string& source, std::string_view version, bool bundled) {
    using namespace std::chrono_literals;
    netclient::Request req{.method = "GET", .url = url,
                           .headers = {{"Accept", "application/json"}, {"Accept-Encoding", "identity"}},
                           .body = {}, .body_reader = {}, .body_size = std::nullopt};
    netclient::ClientOptions co;
    co.user_agent = user_agent(version);
    if (loopback_test(url, source, bundled)) {
        netclient::Policy pol = netclient::Policy::local_owner();
        pol.allowed_hosts = {"127.0.0.1"};
        pol.allowed_methods = {"GET"};
        netclient::Client client(pol, co);
        netclient::Limits lim{.max_body = kMaxFeed, .truncate_oversize = true,
                              .max_header_bytes = netclient::kDefaultMaxHeaderBytes, .max_redirects = 0,
                              .follow_redirects = false, .connect_timeout = 10s, .total_timeout = 10s, .stall = {}};
        auto r = client.fetch(req, lim);
        if (!r) {
            const char* kind = r.error().code == "timeout" ? "ReadTimeout" : "ConnectError";
            return std::unexpected(feed_error(std::format(
                "The update server could not be reached ({}). Are you offline?", kind)));
        }
        if (r->status >= 300 && r->status < 400) return std::unexpected(feed_error(std::string(kRedirected)));
        if (r->status != 200)
            return std::unexpected(feed_error(std::format("The update server answered HTTP {}.", r->status)));
        if (r->truncated || r->body.size() > kMaxFeed) return std::unexpected(feed_error(std::string(kTooLarge)));
        return std::move(r->body);
    }
    auto p = parse_url(url);
    if (!p || p->scheme != "https" || p->has_userinfo || !p->username.empty() || p->password ||
        (p->port && *p->port != 443) || p->host.empty())
        return std::unexpected(feed_error("The update address must be an https:// address on the standard port."));
    netclient::Policy pol = netclient::Policy::public_only();
    pol.allowed_ports = {443};
    pol.allowed_methods = {"GET"};
    netclient::Client client(pol, co);
    netclient::Limits lim{.max_body = kMaxFeed, .truncate_oversize = false,
                          .max_header_bytes = netclient::kDefaultMaxHeaderBytes, .max_redirects = 0,
                          .follow_redirects = false, .connect_timeout = 10s, .total_timeout = 10s, .stall = {}};
    auto r = client.fetch(req, lim);
    if (!r) {
        const std::string& m = r.error().message;
        if (text::icontains(m, "redirect")) return std::unexpected(feed_error(std::string(kRedirected)));
        if (r.error().code == "limit" || text::icontains(m, "too large"))
            return std::unexpected(feed_error(std::string(kTooLarge)));
        return std::unexpected(feed_error(std::format("The update server could not be reached safely: {}", m)));
    }
    if (r->status >= 300 && r->status < 400) return std::unexpected(feed_error(std::string(kRedirected)));
    if (r->status != 200) return std::unexpected(feed_error(std::format("The update server answered HTTP {}.", r->status)));
    return std::move(r->body);
}

// ---------------------------------------------------------------------------------------------------- Updater

Updater::Updater(UpdaterOptions options) : o_(std::move(options)) {
    if (!o_.now) o_.now = [] {
        return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    };
}

Json Updater::state() const {
    if (o_.db == nullptr) {
        std::lock_guard lk(mem_mu_);
        return mem_;
    }
    auto st = db::kv_get(*o_.db, kKvKey, Json::object());
    return st && st->is_object() ? *st : Json::object();
}

void Updater::save(const Json& st) {
    if (o_.db == nullptr) {
        std::lock_guard lk(mem_mu_);
        mem_ = st;
        return;
    }
    if (auto s = db::kv_set(*o_.db, kKvKey, st); !s && o_.log_error) o_.log_error(s.error().message);
}

bool Updater::auto_enabled() const {
    const Json st = state();
    const Json* a = st.find("auto");
    return !(a && a->is_bool() && !a->bool_or(true));
}

bool Updater::due(std::optional<double> now) const {
    const FeedConfig c = o_.config();
    if (c.url.empty() || c.public_key.empty() || !auto_enabled()) return false;
    const double t = now.value_or(o_.now());
    const Json st = state();
    const double last = st["last_auto"].truthy() ? st["last_auto"].double_or(0) : 0.0;
    const double d = t - last;
    return !(0 <= d && d < kDay);
}

Json Updater::check(bool automatic) {
    const FeedConfig c = o_.config();
    if (c.url.empty() || c.public_key.empty()) return status(true);
    {
        std::lock_guard lk(check_mu_);
        Json st = state();
        const double now = o_.now();
        if (automatic) st.set("last_auto", now);
        st.set("checked_at", now);
        auto outcome = [&]() -> Status {
            auto raw = o_.fetch(c.url, c.source);
            if (!raw) return std::unexpected(raw.error());
            auto verified = crypto::verify_update_feed(*raw, c.public_key);
            if (!verified) return std::unexpected(verified.error());
            auto feed = parse_feed(*verified, c.url, c.download_hosts);
            if (!feed) return std::unexpected(feed.error());
            if (auto f = check_fresh(*feed, st["accepted"], now); !f) return f;
            st.set("latest", *feed);
            // the highest (version, issue time) accepted so far: an older signed feed is never taken again
            st.set("accepted", Json::object({{"version", (*feed)["version"]}, {"issued", (*feed)["issued"]}}));
            st.set("error", Json());
            return {};
        }();
        if (!outcome) {
            const auto& e = outcome.error();
            if (e.code == "feed" || e.code == "update_feed") {
                st.set("error", e.message);
            } else {
                if (o_.log_error) o_.log_error(std::format("update check failed: {}", e.message));
                st.set("error", std::format("The update check failed ({}).", e.code));
            }
        }
        save(st);
    }
    return status(true);
}

Result<Json> Updater::skip(const Json& version) {
    Json st = state();
    const Json latest = st["latest"].is_object() ? st["latest"] : Json::object();
    if (!version.is_string() || !latest["version"].is_string() || version.str() != latest["version"].str())
        return fail("invalid", "That is not the version on offer.", 400);
    if (latest["critical"].truthy())
        return fail("conflict", "This is a critical update: it cannot be skipped. You can postpone it.", 409);
    st.set("skipped", version);
    save(st);
    return status(true);
}

Json Updater::remind() {
    Json st = state();
    st.set("remind_until", o_.now() + kRemindSeconds);
    save(st);
    return status(true);
}

Json Updater::set_auto(bool on) {
    Json st = state();
    st.set("auto", on);
    save(st);
    return status(true);
}

Json Updater::status(bool admin) const {
    const FeedConfig c = o_.config();
    const Json st = state();
    const double now = o_.now();
    const Json* a = st.find("auto");
    Json out = Json::object({
        {"current", o_.version}, {"platform", o_.platform}, {"configured", !c.url.empty() && !c.public_key.empty()},
        {"auto", !(a && a->is_bool() && !a->bool_or(true))}, {"checked_at", st["checked_at"]}, {"error", st["error"]},
        {"update_available", false}, {"prompt", false}, {"can_check", admin}});
    if (admin && !c.url.empty()) {
        auto p = parse_url(c.url);
        out.set("feed_host", p ? p->host : std::string{});
    }
    if (c.url.empty()) out.set("not_set_up", kNotSetUp);
    else if (c.public_key.empty()) out.set("not_set_up", kNoKey);
    const Json latest = out["configured"].bool_or(false) ? st["latest"] : Json();
    if (latest.is_object() && latest["version"].truthy()) {
        const std::string lv = latest["version"].is_string() ? latest["version"].str() : std::string{};
        const bool newer = is_newer(o_.version, lv);
        out.set("update_available", newer);
        Json l = Json::object({{"version", latest["version"]}, {"released", latest["released"]}});
        if (admin) {
            l.set("notes", latest["notes"]);
            l.set("minimum_os", latest["minimum_os"]);
            l.set("critical", latest["critical"]);
        }
        out.set("latest", l);
        if (admin) {
            const Json dl = latest["downloads"][o_.platform];
            const std::string mos = latest["minimum_os"].is_string() ? latest["minimum_os"].str() : std::string{};
            const std::string& osv = o_.os_version;
            std::string blocked;
            if (newer && !dl.truthy())
                blocked = std::format("This update has no download for this computer ({}).", o_.platform);
            else if (newer && !mos.empty() && !osv.empty() && os_tuple(osv) < os_tuple(mos))
                blocked = std::format("This update needs macOS {} or later; this Mac has {}.", mos, osv);
            const bool has_dl = newer && dl.truthy() && blocked.empty();
            out.set("download", has_dl ? dl : Json());
            out.set("blocked", blocked);
            const bool crit = latest["critical"].truthy();
            const bool skipped = st["skipped"].is_string() && st["skipped"].str() == lv && !crit;
            const double until = st["remind_until"].truthy() ? st["remind_until"].double_or(0) : 0.0;
            out.set("skipped", skipped);
            out.set("postponed_until", until > now ? Json(until) : Json());
            out.set("prompt", newer && has_dl && !skipped && until <= now);
        }
    }
    if (!admin) out.erase("error");
    return out;
}

}   // namespace astrala::feat_helpers::appupdate
