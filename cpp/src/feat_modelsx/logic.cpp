// WP-19 modelsx: pure logic. Python reference: astrala/modelsx.py (as of 2026-12-09, after security round 6). The
// HF -> MLX conversion (astrala/convert.py) was removed with MLX on 2026-12-10.
//
// Regular expressions of the Python module are written out as small matchers (each names the pattern it implements).
// Deliberate differences: the anchors of REPO_RE / NAME_RE / the model-id and HH:MM patterns do not accept the
// trailing newline Python's `$` lets through; Python's `\w` is approximated by ASCII word characters plus every
// non-ASCII code point; str.lower() of file names is ASCII-only.
#include "astrala/feat_modelsx/logic.hpp"

#include <time.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <charconv>
#include <cmath>
#include <format>
#include <limits>
#include <system_error>

#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/hash.hpp"

namespace astrala::feat_modelsx {

namespace stdfs = std::filesystem;

namespace {

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
bool is_alnum(char c) noexcept { return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
// \w of Python (str patterns), approximated: ASCII letters, digits, "_" and any byte of a non-ASCII code point.
bool is_word_byte(char c) noexcept { return is_alnum(c) || c == '_' || static_cast<unsigned char>(c) >= 0x80; }

Error invalid(std::string message) { return Error{"invalid", std::move(message), 400}; }

std::string lower_ascii(std::string_view s) { return text::to_lower_ascii(s); }

// The decimal string of an integer (Python str(int)).
std::string int_str(std::int64_t v) { return std::to_string(v); }

// SPLIT_RE = re.compile(r"-(\d{5})-of-(\d{5})\.gguf$", re.I): (part, count, offset of the match) when the name ends so.
struct SplitMatch {
    std::string part, count;
    std::size_t at = 0;
};
std::optional<SplitMatch> split_re(std::string_view name) {
    constexpr std::size_t kLen = 1 + 5 + 4 + 5 + 5;   // "-00001-of-00009.gguf"
    if (name.size() < kLen) return std::nullopt;
    const std::string_view tail = name.substr(name.size() - kLen);
    if (tail[0] != '-' || !text::iequals(tail.substr(6, 4), "-of-") || !text::iequals(tail.substr(15), ".gguf")) return std::nullopt;
    for (std::size_t i : {1U, 2U, 3U, 4U, 5U, 10U, 11U, 12U, 13U, 14U}) {
        if (!is_digit(tail[i])) return std::nullopt;
    }
    return SplitMatch{std::string(tail.substr(1, 5)), std::string(tail.substr(10, 5)), name.size() - kLen};
}

stdfs::path expanduser(std::string_view p) {
    if (p == "~" || p.starts_with("~/")) {
        const char* home = std::getenv("HOME");   // NOLINT(concurrency-mt-unsafe): read-only
        if (home != nullptr && *home != '\0') return stdfs::path(std::string(home) + std::string(p.substr(1)));
    }
    return stdfs::path(std::string(p));
}

// Python sorts Path objects by their parts (not by the joined string).
bool path_parts_less(const stdfs::path& a, const stdfs::path& b) {
    return std::ranges::lexicographical_compare(a, b, [](const stdfs::path& x, const stdfs::path& y) { return x.native() < y.native(); });
}

std::string python_stem(const std::string& name) {
    const auto i = name.rfind('.');
    if (i == std::string::npos || i == 0 || i + 1 == name.size()) return name;
    return name.substr(0, i);
}

bool regular_file(const stdfs::path& p) noexcept {
    std::error_code ec;
    return stdfs::is_regular_file(p, ec);
}

bool directory(const stdfs::path& p) noexcept {
    std::error_code ec;
    return stdfs::is_directory(p, ec);
}

std::vector<stdfs::path> list_dir(const stdfs::path& d) {
    std::vector<stdfs::path> out;
    std::error_code ec;
    for (stdfs::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) out.push_back(it->path());
    return out;
}

}   // namespace

// ================================================================================================ Python helpers

std::string py_repr(std::string_view s) {
    const bool has_single = s.find('\'') != std::string_view::npos;
    const bool has_double = s.find('"') != std::string_view::npos;
    const char quote = has_single && !has_double ? '"' : '\'';
    std::string out(1, quote);
    for (std::size_t i = 0; i < s.size(); ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c == '\\') out += "\\\\";
        else if (c == static_cast<unsigned char>(quote)) (out += '\\') += static_cast<char>(c);
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20 || c == 0x7f) out += std::format("\\x{:02x}", c);
        else if (c < 0x80) out += static_cast<char>(c);
        else {
            const auto cp = text::decode_utf8(s, i);
            if (!cp) {
                out += std::format("\\x{:02x}", c);   // surrogateescape-like: never happens for decoded JSON
                continue;
            }
            const char32_t v = cp->value;
            if ((v >= 0x80 && v <= 0xa0) || v == 0xad) out += std::format("\\x{:02x}", static_cast<unsigned>(v));
            else out += s.substr(i, cp->length);
            i += cp->length - 1;
        }
    }
    out += quote;
    return out;
}

namespace {
std::string py_repr_value(const Json& v) { return v.is_string() ? py_repr(v.str()) : py_str(v); }
}   // namespace

std::string py_str(const Json& v) {
    switch (v.kind()) {
        case Json::Kind::null: return "None";
        case Json::Kind::boolean: return v.bool_or(false) ? "True" : "False";
        case Json::Kind::integer: return int_str(v.int_or(0));
        case Json::Kind::real: return python_float_repr(v.double_or(0), false);
        case Json::Kind::string: return v.str();
        case Json::Kind::array: {
            std::string out = "[";
            bool first = true;
            for (const auto& x : v.items()) {
                if (!first) out += ", ";
                first = false;
                out += py_repr_value(x);
            }
            return out + "]";
        }
        case Json::Kind::object: {
            std::string out = "{";
            bool first = true;
            for (const auto& [k, x] : v.members()) {
                if (!first) out += ", ";
                first = false;
                out += py_repr(k) + ": " + py_repr_value(x);
            }
            return out + "}";
        }
    }
    return {};
}

double py_round(double x, int ndigits) noexcept {
    if (!std::isfinite(x)) return x;
    char buf[400];
    const auto r = std::to_chars(std::begin(buf), std::end(buf), x, std::chars_format::fixed, ndigits);
    if (r.ec != std::errc{}) return x;
    double out = x;
    (void)std::from_chars(std::begin(buf), r.ptr, out);
    return out;
}

namespace {
// Removes Python's digit-group underscores ("1_000"); nullopt when an underscore is not between two digits.
std::optional<std::string> strip_underscores(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '_') {
            if (i == 0 || i + 1 == s.size() || !is_digit(s[i - 1]) || !is_digit(s[i + 1])) return std::nullopt;
            continue;
        }
        out += s[i];
    }
    return out;
}
}   // namespace

std::optional<double> py_float(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1.0 : 0.0;
    if (v.is_number()) return v.double_or(0);
    if (!v.is_string()) return std::nullopt;
    std::string_view s = text::trim(v.str());
    bool neg = false;
    if (!s.empty() && (s[0] == '+' || s[0] == '-')) {
        neg = s[0] == '-';
        s.remove_prefix(1);
    }
    const std::string low = lower_ascii(s);
    double out = 0;
    if (low == "inf" || low == "infinity") out = std::numeric_limits<double>::infinity();
    else if (low == "nan") out = std::numeric_limits<double>::quiet_NaN();
    else {
        if (s.empty() || !(is_digit(s[0]) || s[0] == '.')) return std::nullopt;
        const auto clean = strip_underscores(s);
        if (!clean) return std::nullopt;
        const auto r = std::from_chars(clean->data(), clean->data() + clean->size(), out, std::chars_format::general);
        if (r.ptr != clean->data() + clean->size()) return std::nullopt;
        if (r.ec == std::errc::result_out_of_range) {
            // Python: overflow is inf, underflow is 0.0
            const bool exp_negative = clean->find("e-") != std::string::npos || clean->find("E-") != std::string::npos;
            out = exp_negative ? 0.0 : std::numeric_limits<double>::infinity();
        } else if (r.ec != std::errc{}) {
            return std::nullopt;
        }
    }
    return neg ? -out : out;
}

std::optional<std::int64_t> py_int(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_int()) return v.int_or(0);
    if (v.is_number()) {
        const double d = v.double_or(0);
        if (!std::isfinite(d) || std::fabs(d) >= 9.2e18) return std::nullopt;
        return static_cast<std::int64_t>(d);   // int() truncates toward zero
    }
    if (!v.is_string()) return std::nullopt;
    std::string_view s = text::trim(v.str());
    bool neg = false;
    if (!s.empty() && (s[0] == '+' || s[0] == '-')) {
        neg = s[0] == '-';
        s.remove_prefix(1);
    }
    if (s.empty() || !is_digit(s.front())) return std::nullopt;
    const auto clean = strip_underscores(s);
    if (!clean || !std::ranges::all_of(*clean, is_digit)) return std::nullopt;
    std::int64_t out = 0;
    const auto r = std::from_chars(clean->data(), clean->data() + clean->size(), out);
    if (r.ec != std::errc{} || r.ptr != clean->data() + clean->size()) return std::nullopt;
    return neg ? -out : out;
}

std::size_t py_len(std::string_view s) noexcept { return text::utf8_length(s); }

std::string py_head(std::string_view s, std::size_t n) {
    std::size_t i = 0, count = 0;
    while (i < s.size() && count < n) {
        const auto cp = text::decode_utf8(s, i);
        i += cp ? cp->length : 1;
        ++count;
    }
    return std::string(s.substr(0, i));
}

std::string thousands(std::int64_t n) {
    const std::string digits = n < 0 ? std::to_string(n).substr(1) : std::to_string(n);
    std::string out;
    const std::size_t len = digits.size();
    for (std::size_t i = 0; i < len; ++i) {
        if (i != 0 && (len - i) % 3 == 0) out += ',';
        out += digits[i];
    }
    return n < 0 ? "-" + out : out;
}

// ================================================================================================ settings

Json default_settings() {
    return Json::object({
        {"fit_mode", "warn"},
        {"ram_fraction", 0.75},
        {"helper_model", ""},
        {"pressure_unload", true},
        {"battery_mode", false},
        {"battery_max_gb", 8.0},
        {"battery_model", ""},
        {"preload_enabled", false},
        {"preload", Json::array()},
        {"auto_context", false},
        {"routing", Json::object({{"enabled", false}, {"default", ""}, {"vision", ""}, {"small", ""}, {"small_max_tokens", 200},
                                  {"long", ""}, {"long_min_tokens", 16000}})},
        {"fallback", Json::array()},
    });
}

Result<std::string> model_id_or_empty(const Json& v) {
    if (v.is_null() || (v.is_string() && v.str().empty())) return std::string();
    auto bad = [&] { return invalid("Not a model id: " + py_repr(py_head(py_str(v), 60))); };
    if (!v.is_string() || py_len(v.str()) > kMaxModelIdChars) return std::unexpected(bad());
    // ^[\w.\-]+::[^\x00-\x1f]+$
    const std::string& s = v.str();
    const auto colon = s.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= s.size() || s[colon + 1] != ':' || colon + 2 >= s.size())
        return std::unexpected(bad());
    for (std::size_t i = 0; i < colon; ++i) {
        if (!is_word_byte(s[i]) && s[i] != '.' && s[i] != '-') return std::unexpected(bad());
    }
    for (std::size_t i = colon + 2; i < s.size(); ++i) {
        if (static_cast<unsigned char>(s[i]) < 0x20) return std::unexpected(bad());
    }
    return s;
}

Result<Json> clean_preload(const Json& v) {
    if (!v.is_array() || v.size() > kMaxPreloadEntries) return std::unexpected(invalid("preload must be a list of at most 16 entries"));
    Json out = Json::array();
    for (const auto& e : v.items()) {
        if (!e.is_object()) return std::unexpected(invalid("each preload entry must be an object"));
        const Json& tv = e["time"];
        const std::string t = tv.truthy() ? py_str(tv) : std::string();
        // ^([01]\d|2[0-3]):[0-5]\d$
        const bool time_ok = t.size() == 5 && t[2] == ':' && is_digit(t[0]) && is_digit(t[1]) && is_digit(t[3]) && is_digit(t[4]) &&
                             (t[0] <= '1' || (t[0] == '2' && t[1] <= '3')) && t[3] <= '5';
        if (!time_ok) return std::unexpected(invalid("preload time must be HH:MM"));
        const Json days = e["days"].truthy() ? e["days"] : Json::array();
        std::set<std::int64_t> ds;
        bool days_ok = days.is_array();
        if (days_ok) {
            for (const auto& d : days.items()) {
                if (!(d.is_int() || d.is_bool())) {
                    days_ok = false;
                    break;
                }
                const std::int64_t n = d.is_bool() ? (d.bool_or(false) ? 1 : 0) : d.int_or(-1);
                if (n < 0 || n > 6) {
                    days_ok = false;
                    break;
                }
                ds.insert(n);
            }
        }
        if (!days_ok) return std::unexpected(invalid("preload days must be numbers 0 (Monday) to 6 (Sunday)"));
        auto model = model_id_or_empty(e["model"]);
        if (!model) return std::unexpected(model.error());
        Json dl = Json::array();
        for (auto d : ds) dl.push_back(Json(static_cast<long long>(d)));
        if (!model->empty()) out.push_back(Json::object({{"model", *model}, {"time", t}, {"days", std::move(dl)}}));
    }
    return out;
}

Result<Json> clean_routing(const Json& v) {
    if (!v.is_object()) return std::unexpected(invalid("routing must be an object"));
    const Json d = default_settings()["routing"];
    Json out = d;
    for (const auto& [k, x] : v.members()) {
        if (!d.contains(k)) return std::unexpected(invalid("Unknown routing key: " + k));
        if (k == "enabled") {
            out.set(k, Json(x.truthy()));
        } else if (k.ends_with("_tokens")) {
            const auto n = py_int(x);
            if (!n) return std::unexpected(invalid(k + " must be a number"));
            out.set(k, Json(static_cast<long long>(std::clamp<std::int64_t>(*n, 1, kMaxRoutingTokens))));
        } else {
            auto m = model_id_or_empty(x);
            if (!m) return std::unexpected(m.error());
            out.set(k, Json(*m));
        }
    }
    return out;
}

Result<Json> clean_settings(const Json& patch, const Json& current) {
    const Json defaults = default_settings();
    Json out = defaults;
    for (const auto& [k, v] : current.members()) out.set(k, v);
    for (const auto& [k, v0] : patch.members()) {
        const Json* d = defaults.find(k);
        if (d == nullptr) return std::unexpected(invalid("Unknown setting: " + k));
        Json v = v0;
        if (k == "fit_mode") {
            if (!(v.is_string() && (v.str() == "off" || v.str() == "warn" || v.str() == "refuse")))
                return std::unexpected(invalid("fit_mode must be off, warn or refuse"));
        } else if (d->is_bool()) {
            v = Json(v.truthy());
        } else if (d->kind() == Json::Kind::real) {
            const auto f = py_float(v);
            if (!f) return std::unexpected(invalid(k + " must be a number"));
            const bool ram = k == "ram_fraction";
            const double lo = ram ? 0.2 : 0.0, hi = ram ? 0.95 : 1024.0;
            if (!(lo <= *f && *f <= hi))
                return std::unexpected(invalid(std::format("{} must be between {} and {}", k, ram ? "0.2" : "0.0", ram ? "0.95" : "1024.0")));
            v = Json(*f);
        } else if (d->is_string()) {
            auto m = model_id_or_empty(v);
            if (!m) return std::unexpected(m.error());
            v = Json(*m);
        } else if (k == "preload") {
            auto p = clean_preload(v);
            if (!p) return std::unexpected(p.error());
            v = std::move(*p);
        } else if (k == "routing") {
            auto r = clean_routing(v);
            if (!r) return std::unexpected(r.error());
            v = std::move(*r);
        } else if (k == "fallback") {
            if (!v.is_array() || v.size() > kMaxFallback) return std::unexpected(invalid("fallback must be a list of at most 8 models"));
            Json list = Json::array();
            for (const auto& x : v.items()) {
                if (!x.truthy()) continue;
                auto m = model_id_or_empty(x);
                if (!m) return std::unexpected(m.error());
                list.push_back(Json(*m));
            }
            v = std::move(list);
        }
        out.set(k, std::move(v));
    }
    return out;
}

// ================================================================================================ memory estimates

std::vector<stdfs::path> gguf_parts(std::string_view path) {
    if (path.empty()) return {};
#if ASTRALA_WINDOWS
    if (!text::is_valid_utf8(path)) return {};   // file names are UTF-16 there: fs::path throws, no file has the name
#endif
    const stdfs::path p = expanduser(path);
    const std::string name = p.filename().string();
    const auto m = split_re(name);
    if (!m) return {p};
    std::int64_t n = 0;
    (void)std::from_chars(m->count.data(), m->count.data() + m->count.size(), n);
    std::vector<stdfs::path> out;
    const std::string stem = name.substr(0, m->at);
    for (std::int64_t i = 1; i <= std::min(n, kMaxSplitParts); ++i)
        out.push_back(p.parent_path() / std::format("{}-{:05d}-of-{:05d}.gguf", stem, i, n));
    return out;
}

std::int64_t file_size(std::string_view path) noexcept {
    try {
        if (path.empty()) return 0;
        std::error_code ec;
        const auto sz = stdfs::file_size(expanduser(path), ec);
        if (ec || sz > static_cast<std::uintmax_t>(std::numeric_limits<std::int64_t>::max())) {
            // Python stat().st_size also works for directories; file_size refuses them.
            const auto st = stdfs::status(expanduser(path), ec);
            return (!ec && stdfs::is_directory(st)) ? 0 : 0;
        }
        return static_cast<std::int64_t>(sz);
    } catch (...) {
        return 0;
    }
}

std::vector<std::string> lora_paths(const std::map<std::string, std::string, std::less<>>& values) {
    std::vector<std::string> out;
    auto get = [&](std::string_view k) -> std::string_view {
        const auto it = values.find(k);
        return it == values.end() ? std::string_view{} : std::string_view(it->second);
    };
    for (auto p : text::split(get("lora"), ',')) {
        const auto t = text::trim(p);
        if (!t.empty()) out.emplace_back(t);
    }
    for (auto p : text::split(get("lora-scaled"), ',')) {
        const auto t = text::trim(p);
        if (t.empty()) continue;
        // re.search(r":[\d.]+$") then rsplit(":", 1)[0]
        const auto colon = t.rfind(':');
        const bool scaled = colon != std::string_view::npos && colon + 1 < t.size() &&
                            std::ranges::all_of(t.substr(colon + 1), [](char c) { return is_digit(c) || c == '.'; });
        out.emplace_back(scaled ? t.substr(0, colon) : t);
    }
    return out;
}

double calibration(const std::vector<std::pair<std::int64_t, std::int64_t>>& samples) noexcept {
    std::vector<double> ratios;
    for (const auto& [e, m] : samples) {
        if (e != 0 && m != 0 && e > 0) ratios.push_back(static_cast<double>(m) / static_cast<double>(e));
    }
    if (ratios.empty()) return 1.0;
    std::ranges::sort(ratios);
    const std::size_t n = ratios.size();
    const double med = n % 2 == 1 ? ratios[n / 2] : (ratios[n / 2 - 1] + ratios[n / 2]) / 2.0;
    return std::max(0.7, std::min(1.6, med));
}

Json estimate(const EstimateInput& in) {
    const bool approx = !in.kv_bytes.has_value();
    std::int64_t kv = 0;
    if (in.kv_bytes) {
        kv = *in.kv_bytes;
    } else {
        const std::int64_t ctx = in.context && *in.context != 0 ? *in.context : 4096;
        kv = ctx * kFallbackKvPerToken;
        if (in.weights != 0) kv = std::min(kv, static_cast<std::int64_t>(static_cast<double>(in.weights) * 0.6));
    }
    const double fixed = in.provider == "llamacpp" ? kOverheadFixedLlamacpp : in.provider == "mlx" ? kOverheadFixedMlx : kOverheadFixedOther;
    const auto overhead = static_cast<std::int64_t>(fixed + static_cast<double>(in.weights) * kOverheadFraction);
    const std::int64_t raw = in.weights + kv + in.projector + in.draft + in.lora + overhead;
    const auto total = static_cast<std::int64_t>(static_cast<double>(raw) * in.factor);
    return Json::object({{"weights", static_cast<long long>(in.weights)},
                         {"kv", static_cast<long long>(kv)},
                         {"projector", static_cast<long long>(in.projector)},
                         {"draft", static_cast<long long>(in.draft)},
                         {"lora", static_cast<long long>(in.lora)},
                         {"overhead", static_cast<long long>(overhead)},
                         {"raw", static_cast<long long>(raw)},
                         {"factor", py_round(in.factor, 3)},
                         {"total", static_cast<long long>(total)},
                         {"context", in.context ? Json(static_cast<long long>(*in.context)) : Json()},
                         {"approximate", approx || in.weights == 0}});
}

std::pair<std::int64_t, std::string> limit_bytes(std::optional<std::int64_t> total_ram, double budget_gb, double ram_fraction,
                                                 bool on_battery, bool battery_mode, double battery_max_gb) {
    std::int64_t lim = 0;
    std::string why = "unknown RAM";
    if (total_ram && *total_ram != 0) {
        lim = static_cast<std::int64_t>(static_cast<double>(*total_ram) * ram_fraction);
        why = std::format("{}% of RAM", static_cast<std::int64_t>(ram_fraction * 100));
    }
    if (budget_gb != 0 && budget_gb > 0) {
        const auto b = static_cast<std::int64_t>(budget_gb * kGB);
        if (lim == 0 || b < lim) {
            lim = b;
            why = "memory budget";
        }
    }
    if (on_battery && battery_mode && battery_max_gb > 0) {
        const auto b = static_cast<std::int64_t>(battery_max_gb * kGB);
        if (lim == 0 || b < lim) {
            lim = b;
            why = "battery limit";
        }
    }
    return {lim, why};
}

std::string verdict(std::int64_t total, std::int64_t limit) {
    if (limit == 0 || total == 0) return "unknown";
    if (static_cast<double>(total) <= static_cast<double>(limit) * 0.85) return "ok";
    if (total <= limit) return "tight";
    return "too-large";
}

std::optional<std::int64_t> auto_context(std::optional<std::int64_t> kv_per_1k, std::int64_t fixed, std::int64_t free,
                                         std::optional<std::int64_t> ctx_max, std::int64_t floor, std::int64_t step) {
    if (!kv_per_1k || *kv_per_1k <= 0) return std::nullopt;
    const std::int64_t room = free - fixed;
    if (room <= 0) return std::nullopt;
    const double q = static_cast<double>(room) / static_cast<double>(*kv_per_1k) * 1000.0;
    if (!(q < 9.2e18)) return std::nullopt;
    std::int64_t n = static_cast<std::int64_t>(q) / step * step;
    if (ctx_max && *ctx_max != 0) n = std::min(n, *ctx_max);
    if (n >= floor) return n;
    return std::nullopt;
}

Json fit_for_size(std::int64_t size, std::optional<std::int64_t> params, std::optional<std::int64_t> context, std::int64_t limit) {
    std::int64_t ctx = context && *context != 0 ? *context : 8192;
    ctx = std::min<std::int64_t>(ctx, 32768);
    std::int64_t kv_per_tok = 65536;
    if (params && *params != 0) {
        const double root = std::pow(static_cast<double>(*params), 0.5) * 4;
        const std::int64_t r = std::isfinite(root) ? static_cast<std::int64_t>(std::min(root, 9e18)) : 524288;
        kv_per_tok = std::max<std::int64_t>(16384, std::min<std::int64_t>(524288, r));
    }
    Json est = estimate(EstimateInput{.weights = size, .provider = "llamacpp", .kv_bytes = ctx * kv_per_tok, .context = ctx});
    est.set("approximate", Json(true));
    est.set("verdict", Json(verdict(est["total"].int_or(0), limit)));
    return est;
}

// ================================================================================================ pressure / power

std::optional<std::string> parse_pressure_sysctl(std::string_view textv) {
    const auto n = py_int(Json(std::string(textv)));
    if (!n) return std::nullopt;
    if (*n == 1) return "normal";
    if (*n == 2) return "warn";
    if (*n == 4) return "critical";
    return std::nullopt;
}

std::optional<std::string> parse_memory_pressure(std::string_view t) {
    // re.search(r"free percentage:\s*(\d+)%")
    constexpr std::string_view kKey = "free percentage:";
    for (std::size_t at = t.find(kKey); at != std::string_view::npos; at = t.find(kKey, at + 1)) {
        std::size_t i = at + kKey.size();
        while (i < t.size() && text::is_ascii_space(t[i])) ++i;
        const std::size_t start = i;
        while (i < t.size() && is_digit(t[i])) ++i;
        if (i == start || i >= t.size() || t[i] != '%') continue;
        const auto free = py_int(Json(std::string(t.substr(start, i - start))));
        if (!free) continue;
        return *free < 10 ? "critical" : *free < 20 ? "warn" : "normal";
    }
    return std::nullopt;
}

Json parse_pmset(std::string_view t) {
    std::optional<std::string> src;
    constexpr std::string_view kKey = "drawing from '";
    for (std::size_t at = t.find(kKey); at != std::string_view::npos && !src; at = t.find(kKey, at + 1)) {
        const std::size_t s = at + kKey.size();
        const std::size_t e = t.find('\'', s);
        if (e != std::string_view::npos && e > s) src = std::string(t.substr(s, e - s));
    }
    std::optional<std::int64_t> pct;
    for (std::size_t i = 0; i < t.size() && !pct; ++i) {
        if (t[i] != '%') continue;
        std::size_t s = i;
        while (s > 0 && is_digit(t[s - 1])) --s;
        if (s < i) pct = py_int(Json(std::string(t.substr(s, i - s))));
    }
    const bool has_battery = t.find("InternalBattery") != std::string_view::npos;
    const bool on_battery = src && lower_ascii(*src).find("battery") != std::string::npos;
    return Json::object({{"source", src ? Json(*src) : Json()},
                         {"on_battery", on_battery},
                         {"has_battery", has_battery},
                         {"percent", pct && has_battery ? Json(static_cast<long long>(*pct)) : Json()}});
}

// ================================================================================================ preload schedule

LocalTime local_time(double unix_seconds) noexcept {
    const auto t = static_cast<time_t>(std::floor(unix_seconds));
    struct tm tmv{};
#if ASTRALA_WINDOWS
    if (localtime_s(&tmv, &t) != 0) return {};
#else
    if (localtime_r(&t, &tmv) == nullptr) return {};
#endif
    return LocalTime{tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, (tmv.tm_wday + 6) % 7};
}

Json due_preloads(const Json& entries, const LocalTime& now, std::map<std::string, std::string>& fired) {
    const std::string today = std::format("{:04d}-{:02d}-{:02d}", now.year, now.month, now.day);
    const std::string hm = std::format("{:02d}:{:02d}", now.hour, now.minute);
    Json out = Json::array();
    for (const auto& e : entries.items()) {
        const std::string key = py_str(e["model"]) + "@" + py_str(e["time"]);
        bool day_ok = true;
        if (e["days"].truthy()) {
            day_ok = std::ranges::any_of(e["days"].items(), [&](const Json& d) { return d.is_number() && d.double_or(-1) == now.wday; });
        }
        const auto f = fired.find(key);
        if (!(e["time"].is_string() && e["time"].str() == hm) || !day_ok || (f != fired.end() && f->second == today)) continue;
        fired[key] = today;
        out.push_back(e);
    }
    return out;
}

// ================================================================================================ arena / Elo

Json elo_table(const std::vector<Battle>& battles, double k, double start) {
    struct Stat {
        std::int64_t win = 0, loss = 0, tie = 0, bad = 0;
    };
    std::vector<std::string> order;                     // rating insertion order
    std::map<std::string, double, std::less<>> rating;
    std::map<std::string, Stat, std::less<>> stats;
    auto votes_has = [](std::string_view v) { return std::ranges::find(kVotes, v) != std::end(kVotes); };
    for (const auto& b : battles) {
        if (!b.left || !b.right || b.left->empty() || b.right->empty() || *b.left == *b.right || !b.vote || !votes_has(*b.vote)) continue;
        const std::string& a = *b.left;
        const std::string& c = *b.right;
        const std::string& v = *b.vote;
        const double ra = rating.contains(a) ? rating[a] : start;
        const double rc = rating.contains(c) ? rating[c] : start;
        const double ea = 1 / (1 + std::pow(10.0, (rc - ra) / 400));
        const double sa = v == "left" ? 1.0 : v == "right" ? 0.0 : 0.5;
        if (!rating.contains(a)) order.push_back(a);
        rating[a] = ra + k * (sa - ea);
        if (!rating.contains(c)) order.push_back(c);
        rating[c] = rc + k * ((1 - sa) - (1 - ea));
        auto bump = [&](const std::string& m, std::string_view res) {
            Stat& s = stats[m];
            if (res == "win") ++s.win;
            else if (res == "loss") ++s.loss;
            else if (res == "tie") ++s.tie;
            else ++s.bad;
        };
        bump(a, v == "left" ? "win" : v == "right" ? "loss" : std::string_view(v));
        bump(c, v == "left" ? "loss" : v == "right" ? "win" : std::string_view(v));
    }
    struct Row {
        std::string model;
        double rating;
        Stat s;
    };
    std::vector<Row> rows;
    for (const auto& m : order) rows.push_back(Row{m, py_round(rating[m], 1), stats[m]});
    std::ranges::stable_sort(rows, [](const Row& x, const Row& y) {
        if (x.rating != y.rating) return x.rating > y.rating;
        return x.model < y.model;
    });
    Json out = Json::array();
    for (const auto& r : rows) {
        out.push_back(Json::object({{"model", r.model},
                                    {"rating", r.rating},
                                    {"battles", static_cast<long long>(r.s.win + r.s.loss + r.s.tie + r.s.bad)},
                                    {"win", static_cast<long long>(r.s.win)},
                                    {"loss", static_cast<long long>(r.s.loss)},
                                    {"tie", static_cast<long long>(r.s.tie)},
                                    {"bad", static_cast<long long>(r.s.bad)}}));
    }
    return out;
}

Result<std::pair<std::string, std::string>> pick_pair(const std::vector<std::string>& pool0,
                                                      const std::function<std::uint64_t(std::uint64_t)>& below) {
    std::set<std::string> uniq(pool0.begin(), pool0.end());
    std::vector<std::string> pool(uniq.begin(), uniq.end());
    if (pool.size() < 2) return std::unexpected(invalid("The arena needs at least two different models in the pool."));
    auto draw = [&](std::uint64_t n) { return below ? below(n) % n : ids::random_below(n); };
    const std::size_t i = draw(pool.size());
    std::size_t j = draw(pool.size() - 1);
    if (j >= i) ++j;
    return std::pair{pool[i], pool[j]};
}

// ================================================================================================ routing / fallback

std::int64_t rough_tokens(std::string_view t) noexcept {
    return std::max<std::int64_t>(0, static_cast<std::int64_t>(static_cast<double>(py_len(t)) / 3.6));
}

Json route(const RouteInput& in) {
    auto ok = [&](const Json& m) { return m.is_string() && !m.str().empty() && in.available.contains(m.str()); };
    auto res = [](const Json& model, std::string_view reason, std::string note) {
        return Json::object({{"model", model}, {"reason", std::string(reason)}, {"note", std::move(note)}});
    };
    const Json def = in.default_model ? Json(*in.default_model) : Json();
    if (in.has_image) {
        for (const Json& m : {in.rules["vision"], def}) {
            if (ok(m) && in.vision_ok && in.vision_ok(m.str())) return res(m, "vision", "An image is attached.");
        }
        return res(Json(), "vision", "No vision model is configured or available.");
    }
    const std::int64_t long_min = py_int(in.rules["long_min_tokens"].truthy() ? in.rules["long_min_tokens"] : Json(0)).value_or(0);
    if (ok(in.rules["long"]) && in.tokens >= long_min && long_min > 0)
        return res(in.rules["long"], "long", std::format("About {} tokens.", thousands(in.tokens)));
    if (in.on_battery && ok(Json(in.battery_model))) return res(Json(in.battery_model), "battery", "Running on battery.");
    const std::int64_t small_max = py_int(in.rules["small_max_tokens"].truthy() ? in.rules["small_max_tokens"] : Json(0)).value_or(0);
    if (ok(in.rules["small"]) && in.tokens <= small_max)
        return res(in.rules["small"], "short", std::format("Short question ({} tokens).", in.tokens));
    const Json m = ok(in.rules["default"]) ? in.rules["default"] : def;
    return res(ok(m) ? m : Json(), "default", "");
}

std::vector<std::string> fallback_order(std::string_view primary, const Json& chain, const std::set<std::string, std::less<>>& available) {
    std::vector<std::string> out;
    if (!primary.empty()) out.emplace_back(primary);
    for (const auto& m : chain.items()) {
        if (m.is_string() && available.contains(m.str()) && std::ranges::find(out, m.str()) == out.end()) out.push_back(m.str());
    }
    return out;
}

// ================================================================================================ disk usage

Json disk_report(const Json& entries, const std::map<std::string, double, std::less<>>& last_used, double now, std::int64_t unused_days) {
    struct Model {
        Json row;
        std::int64_t size;
        bool external;
        std::optional<double> lu;
    };
    struct Repo {
        Json repo;
        std::int64_t size = 0, models = 0;
        std::vector<std::string> roots;
    };
    std::vector<Model> models;
    std::vector<std::pair<std::string, Repo>> repos;   // insertion order, key = py_str(repo or name)
    std::vector<std::pair<std::pair<std::string, std::int64_t>, std::vector<Json>>> by_file;
    auto lookup = [&](const Json& k) -> std::optional<double> {
        if (!k.is_string()) return std::nullopt;
        const auto it = last_used.find(k.str());
        if (it == last_used.end() || it->second == 0) return std::nullopt;
        return it->second;
    };
    for (const auto& e : entries.items()) {
        const std::int64_t size = py_int(e["size"].truthy() ? e["size"] : Json(0)).value_or(0);
        const Json name = e["name"].truthy() ? e["name"] : e["repo"];
        std::optional<double> lu = lookup(name);
        if (!lu) lu = lookup(e["repo"].truthy() ? e["repo"] : Json(""));
        const bool ext = e["external"].truthy();
        Json row = Json::object({{"name", name},
                                 {"repo", e["repo"]},
                                 {"type", e["type"]},
                                 {"size", static_cast<long long>(size)},
                                 {"root", e["root"]},
                                 {"last_used", lu ? Json(*lu) : Json()},
                                 {"days_unused", lu ? Json(static_cast<long long>(std::floor((now - *lu) / 86400))) : Json()},
                                 {"external", ext}});
        models.push_back(Model{std::move(row), size, ext, lu});
        const Json rkey = e["repo"].truthy() ? e["repo"] : name;
        const std::string key = py_str(rkey);
        auto it = std::ranges::find_if(repos, [&](const auto& p) { return p.first == key; });
        if (it == repos.end()) {
            repos.emplace_back(key, Repo{rkey, 0, 0, {}});
            it = std::prev(repos.end());
        }
        it->second.size += size;
        it->second.models += 1;
        const std::string root = e["root"].truthy() ? py_str(e["root"]) : std::string();
        if (std::ranges::find(it->second.roots, root) == it->second.roots.end()) it->second.roots.push_back(root);
        if (e["type"].is_string() && e["type"].str() == "gguf" && e["path"].truthy()) {
            const std::pair<std::string, std::int64_t> fk{lower_ascii(stdfs::path(py_str(e["path"])).filename().string()), size};
            auto f = std::ranges::find_if(by_file, [&](const auto& p) { return p.first == fk; });
            if (f == by_file.end()) {
                by_file.emplace_back(fk, std::vector<Json>{});
                f = std::prev(by_file.end());
            }
            f->second.push_back(name);
        }
    }
    struct Dup {
        Json row;
        std::int64_t wasted;
    };
    std::vector<Dup> dups;
    for (const auto& [key, names] : by_file) {
        if (names.size() > 1 && key.second != 0) {
            std::set<std::string> uniq;
            for (const auto& n : names) uniq.insert(py_str(n));
            Json ms = Json::array();
            for (const auto& n : uniq) ms.push_back(Json(n));
            const auto wasted = key.second * static_cast<std::int64_t>(names.size() - 1);
            dups.push_back(Dup{Json::object({{"file", key.first},
                                             {"size", static_cast<long long>(key.second)},
                                             {"models", std::move(ms)},
                                             {"wasted", static_cast<long long>(wasted)}}),
                               wasted});
        }
    }
    for (const auto& [key, r] : repos) {
        const auto nroots = static_cast<std::int64_t>(r.roots.size());
        if (nroots > 1) {
            const std::int64_t wasted = r.size / nroots * (nroots - 1);
            dups.push_back(Dup{Json::object({{"file", Json()},
                                             {"repo", r.repo},
                                             {"size", static_cast<long long>(r.size)},
                                             {"models", [&] { Json a = Json::array(); a.push_back(r.repo); return a; }()},
                                             {"wasted", static_cast<long long>(wasted)},
                                             {"roots", static_cast<long long>(nroots)}}),
                               wasted});
        }
    }
    Json unused = Json::array();
    for (const auto& m : models) {
        if (!m.external && (!m.lu || now - *m.lu > static_cast<double>(unused_days) * 86400)) unused.push_back(m.row);
    }
    std::int64_t total = 0;
    for (const auto& m : models) {
        if (!m.external) total += m.size;
    }
    std::vector<const Model*> sorted;
    for (const auto& m : models) sorted.push_back(&m);
    std::ranges::stable_sort(sorted, [](const Model* a, const Model* b) { return a->size > b->size; });
    Json mrows = Json::array();
    for (const auto* m : sorted) mrows.push_back(m->row);
    std::vector<const Repo*> rsorted;
    for (const auto& [k, r] : repos) rsorted.push_back(&r);
    std::ranges::stable_sort(rsorted, [](const Repo* a, const Repo* b) { return a->size > b->size; });
    Json rrows = Json::array();
    for (const auto* r : rsorted) {
        rrows.push_back(Json::object({{"repo", r->repo},
                                      {"size", static_cast<long long>(r->size)},
                                      {"models", static_cast<long long>(r->models)},
                                      {"roots", static_cast<long long>(r->roots.size())}}));
    }
    std::ranges::stable_sort(dups, [](const Dup& a, const Dup& b) { return a.wasted > b.wasted; });
    Json drows = Json::array();
    for (const auto& d : dups) drows.push_back(d.row);
    return Json::object({{"total", static_cast<long long>(total)},
                         {"models", std::move(mrows)},
                         {"repos", std::move(rrows)},
                         {"duplicates", std::move(drows)},
                         {"unused", std::move(unused)},
                         {"unused_days", static_cast<long long>(unused_days)}});
}

// ================================================================================================ external GGUF

bool is_gguf(const stdfs::path& path) noexcept {
    try {
        // Only the 4-byte magic: fs::read_file(path, 4) refuses any file larger than its cap.
        std::error_code ec;
        if (!stdfs::is_regular_file(path, ec)) return false;
        std::ifstream in(path, std::ios::binary);
        std::array<char, 4> magic{};
        if (!in.read(magic.data(), static_cast<std::streamsize>(magic.size()))) return false;
        return std::string_view(magic.data(), magic.size()) == "GGUF";
    } catch (...) {
        return false;
    }
}

Json scan_ollama(const stdfs::path& root, std::size_t limit) {
    Json out = Json::array();
    const stdfs::path man = root / "manifests";
    if (!directory(man)) return out;
    std::vector<stdfs::path> all;
    std::error_code ec;
    for (stdfs::recursive_directory_iterator it(man, stdfs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
        all.push_back(it->path());
        if (all.size() > 100'000) break;   // a bounded walk (Python's rglob has no bound)
    }
    std::ranges::sort(all, path_parts_less);
    for (const auto& f : all) {
        if (out.size() >= limit || !regular_file(f)) continue;
        std::error_code e2;
        if (stdfs::file_size(f, e2) > kMaxManifestBytes || e2) continue;
        auto textv = fs::read_file(f, kMaxManifestBytes + 1);
        if (!textv) continue;
        auto data = Json::parse(*textv);
        if (!data || !data->is_object()) continue;
        const Json* layer = nullptr;
        for (const auto& x : (*data)["layers"].items()) {
            if (x.is_object() && x["mediaType"].is_string() && x["mediaType"].str() == "application/vnd.ollama.image.model") {
                layer = &x;
                break;
            }
        }
        if (layer == nullptr) continue;
        const std::string digest = py_str((*layer)["digest"]);
        if (digest.size() != 7 + 64 || !digest.starts_with("sha256:") ||
            !std::ranges::all_of(std::string_view(digest).substr(7), [](char c) { return is_digit(c) || (c >= 'a' && c <= 'f'); }))
            continue;
        const stdfs::path blob = root / "blobs" / ("sha256-" + digest.substr(7));
        if (!regular_file(blob) || !is_gguf(blob)) continue;
        std::vector<std::string> rel;
        for (const auto& part : f.lexically_relative(man)) rel.push_back(part.string());
        std::string name = rel.size() >= 2 ? rel[rel.size() - 2] + ":" + rel.back() : f.filename().string();
        if (rel.size() >= 3 && rel[rel.size() - 3] != "library") name = rel[rel.size() - 3] + "/" + name;
        out.push_back(Json::object({{"source", "ollama"},
                                    {"name", name},
                                    {"path", blob.string()},
                                    {"size", static_cast<long long>(file_size(blob.string()))}}));
    }
    return out;
}

Json scan_lmstudio(const std::vector<stdfs::path>& roots, std::size_t limit) {
    Json out = Json::array();
    auto ggufs_in = [](const stdfs::path& d) {
        std::vector<stdfs::path> v;
        for (const auto& c : list_dir(d)) {
            const std::string n = c.filename().string();
            if (n.ends_with(".gguf")) v.push_back(c);
        }
        std::ranges::sort(v, path_parts_less);
        return v;
    };
    for (const auto& root : roots) {
        if (!directory(root)) continue;
        std::vector<stdfs::path> files;
        for (const auto& a : list_dir(root)) {
            if (!directory(a)) continue;
            for (const auto& b : list_dir(a)) {
                if (!directory(b)) continue;
                for (const auto& c : ggufs_in(b)) files.push_back(c);
            }
        }
        std::ranges::sort(files, path_parts_less);
        for (const auto& f : files) {
            if (out.size() >= limit) break;
            const std::string name = f.filename().string();
            const std::string low = lower_ascii(name);
            const auto sm = split_re(name);
            if (low.find("mmproj") != std::string::npos || (sm && sm->part != "00001")) continue;
            if (!regular_file(f) || !is_gguf(f)) continue;
            const std::string pub = f.parent_path().parent_path().filename().string();
            const std::string repo = f.parent_path().filename().string();
            std::optional<std::string> mm;
            for (const auto& x : ggufs_in(f.parent_path())) {
                if (lower_ascii(x.filename().string()).find("mmproj") != std::string::npos) {
                    mm = x.string();
                    break;
                }
            }
            std::int64_t size = 0;
            for (const auto& p : gguf_parts(f.string())) size += file_size(p.string());
            out.push_back(Json::object({{"source", "lmstudio"},
                                        {"name", pub + "/" + repo + "/" + python_stem(name)},
                                        {"path", f.string()},
                                        {"size", static_cast<long long>(size)},
                                        {"mmproj", mm ? Json(*mm) : Json()}}));
        }
    }
    return out;
}

ExternalRoots external_roots(const stdfs::path& home, std::optional<std::string> ollama_env) {
    ExternalRoots r;
    r.ollama = ollama_env && !ollama_env->empty() ? stdfs::path(*ollama_env) : home / ".ollama" / "models";
    r.lmstudio = {home / ".lmstudio" / "models", home / ".cache" / "lm-studio" / "models"};
    return r;
}

std::string import_section_name(const Json& item) {
    const std::string s = py_str(item["source"]) + "/" + py_str(item["name"]);
    // re.sub(r"[^A-Za-z0-9_.\-/]+", "-", s)[:120].strip("-")
    std::string out;
    bool in_run = false;
    for (std::size_t i = 0; i < s.size();) {
        const char c = s[i];
        const bool keep = is_alnum(c) || c == '_' || c == '.' || c == '-' || c == '/';
        const auto cp = text::decode_utf8(s, i);
        const std::size_t len = (static_cast<unsigned char>(c) >= 0x80 && cp) ? cp->length : 1;
        if (keep) {
            out += c;
            in_run = false;
        } else if (!in_run) {
            out += '-';
            in_run = true;
        }
        i += len;
    }
    if (out.size() > 120) out.resize(120);   // all ASCII after the substitution
    return std::string(text::trim_chars(out, "-"));
}

// ================================================================================================ chat templates

Json sample_conversation() {
    return Json::array()
        .push_back(Json::object({{"role", "system"}, {"content", "You are a helpful assistant."}}))
        .push_back(Json::object({{"role", "user"}, {"content", "What is the capital of France?"}}))
        .push_back(Json::object({{"role", "assistant"}, {"content", "Paris."}}))
        .push_back(Json::object({{"role", "user"}, {"content", "And of Italy?"}}));
}

// ================================================================================================ benchmark prompt

std::string bench_prompt(std::int64_t target_tokens) {
    constexpr std::string_view kBase =
        "The quick brown fox jumps over the lazy dog while the river flows past seven old mills. "
        "Engineers measure throughput, latency and memory before they trust a number. ";
    const auto words = static_cast<std::size_t>(std::max<std::int64_t>(10, static_cast<std::int64_t>(static_cast<double>(target_tokens) * 0.75)));
    const std::size_t per = text::split_whitespace(kBase).size();
    const std::size_t copies = (words + per - 1) / per;
    std::vector<std::string_view> all;
    for (std::size_t i = 0; i < copies; ++i) {
        for (auto w : text::split_whitespace(kBase)) all.push_back(w);
    }
    all.resize(std::min(all.size(), words));
    return text::join(all, " ") + "\n\nSummarize the text above in three short sentences.";
}

}   // namespace astrala::feat_modelsx
