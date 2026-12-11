#include <cstdlib>
// astrala_jinja builtins: filters, tests, Python str/list/dict methods, globals, str.format and %-formatting.
// Python reference: jinja2 3.1.6 filters.py / tests.py / utils.py (Cycler, Joiner, Namespace) / defaults.py,
// CPython 3.14 unicodeobject.c (str methods, PyUnicode_Format), Objects/stringlib/unicode_format.h (str.format),
// Python/formatter_unicode.c (format specs), cpp/helpers/template.py (guarded filters, tojson, range, strftime_now).
#include <algorithm>
#include <charconv>
#include <cmath>
#include <ctime>
#include <format>
#include <limits>

#include "runtime.hpp"

namespace astrala::jinja::detail {

namespace {

#if ASTRALA_WINDOWS
// The UCRT strftime stops the program (invalid parameter handler) on a conversion it does not know, where glibc and
// macOS copy it through. Templates are untrusted, so the format is checked first; Python on Windows also refuses
// such formats (ValueError: Invalid format string).
bool ucrt_strftime_format_ok(std::string_view fmt) noexcept {
    constexpr std::string_view kKnown = "aAbBcCdDeFgGhHIjmMnprRStTuUVwWxXyYzZ%";
    for (std::size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%') continue;
        if (++i == fmt.size()) return false;
        if (fmt[i] == '#') {   // Microsoft flag, then the conversion
            if (++i == fmt.size()) return false;
        } else if (fmt[i] == 'E' || fmt[i] == 'O') {   // C modifiers, only before the conversions C allows
            const std::string_view allowed = fmt[i] == 'E' ? "cCxXyY" : "deHImMSuUVwWy";
            if (++i == fmt.size() || allowed.find(fmt[i]) == std::string_view::npos) return false;
        }
        if (kKnown.find(fmt[i]) == std::string_view::npos) return false;
    }
    return true;
}
#endif

constexpr std::int64_t kMaxFormatWidth = 64 * 1024 * 1024;
constexpr std::int64_t kSandboxMaxRange = 100'000;          // jinja2 sandbox MAX_RANGE (unbounded environments)
constexpr std::size_t kStrftimeFormatChars = 200;

Value callable(std::string name, Value self = {}) {
    auto c = std::make_shared<CallableData>();
    c->name = std::move(name);
    c->self = std::move(self);
    Value v;
    v.kind = VK::callable;
    v.p = std::move(c);
    return v;
}

Value make_iter(List items, std::optional<Error> error = std::nullopt, std::string type = "generator") {
    auto it = std::make_shared<IterData>();
    it->items = std::move(items);
    it->error = std::move(error);
    it->type_name = std::move(type);
    Value v;
    v.kind = VK::iter;
    v.p = std::move(it);
    return v;
}

Value make_dict(std::vector<std::pair<Value, Value>> entries) {
    auto d = std::make_shared<DictData>();
    for (auto& [k, v] : entries) {
        if (k.kind == VK::string) {
            auto it = d->str_index.find(k.sv());
            if (it != d->str_index.end()) {
                d->entries[it->second].second = std::move(v);
                continue;
            }
            d->str_index.emplace(k.sv(), d->entries.size());
        }
        d->entries.emplace_back(std::move(k), std::move(v));
    }
    return Value::dict_of(std::move(d));
}

std::string html_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '\'': out += "&#39;"; break;
            case '"': out += "&#34;"; break;
            default: out.push_back(c);
        }
    }
    return out;
}

// Python str.splitlines boundaries
bool line_break(char32_t c) {
    return c == '\n' || c == '\r' || c == 0x0B || c == 0x0C || c == 0x1C || c == 0x1D || c == 0x1E || c == 0x85 ||
           c == 0x2028 || c == 0x2029;
}

std::vector<std::u32string> splitlines(std::u32string_view s, bool keepends) {
    std::vector<std::u32string> out;
    std::size_t i = 0, start = 0;
    while (i < s.size()) {
        if (line_break(s[i])) {
            std::size_t eol = i;
            if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') ++i;
            ++i;
            out.emplace_back(s.substr(start, (keepends ? i : eol) - start));
            start = i;
        } else {
            ++i;
        }
    }
    if (start < s.size()) out.emplace_back(s.substr(start));
    return out;
}

// Python's int(str, base) syntax. nullopt: ValueError.
std::optional<std::int64_t> parse_py_int(std::string_view text, int base, bool& overflow) {
    overflow = false;
    std::u32string cps = decode(text);
    std::size_t a = 0, b = cps.size();
    while (a < b && py_isspace(cps[a])) ++a;
    while (b > a && py_isspace(cps[b - 1])) --b;
    if (a == b) return std::nullopt;
    bool neg = false;
    if (cps[a] == '+' || cps[a] == '-') {
        neg = cps[a] == '-';
        ++a;
    }
    if (base == 0 || base == 16 || base == 8 || base == 2) {
        if (b - a >= 2 && cps[a] == '0') {
            char32_t p = cps[a + 1] | 0x20;
            int pb = p == 'x' ? 16 : p == 'o' ? 8 : p == 'b' ? 2 : 0;
            if (pb && (base == 0 || base == pb)) {
                base = pb;
                a += 2;
                if (a < b && cps[a] == '_') ++a;
            }
        }
        if (base == 0) {
            base = 10;
            // base 0: a decimal with leading zeros is invalid unless it is all zeros
            bool all_zero = true;
            for (std::size_t k = a; k < b; ++k) all_zero = all_zero && (cps[k] == '0' || cps[k] == '_');
            if (b - a > 1 && cps[a] == '0' && !all_zero) return std::nullopt;
        }
    }
    if (base < 2 || base > 36 || a == b) return std::nullopt;
    unsigned __int128 v = 0;
    bool prev_us = true;
    for (std::size_t k = a; k < b; ++k) {
        char32_t c = cps[k];
        if (c == '_') {
            if (prev_us) return std::nullopt;
            prev_us = true;
            continue;
        }
        int d = -1;
        if (c >= '0' && c <= '9') d = static_cast<int>(c - '0');
        else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') d = static_cast<int>((c | 0x20) - 'a' + 10);
        else if (py_isdecimal(c)) return std::nullopt;   // non-ASCII digits: not supported here (treated as invalid)
        if (d < 0 || d >= base) return std::nullopt;
        prev_us = false;
        v = v * static_cast<unsigned>(base) + static_cast<unsigned>(d);
        if (v > (static_cast<unsigned __int128>(1) << 64)) overflow = true;
    }
    if (prev_us) return std::nullopt;
    if (overflow) return std::nullopt;
    if (neg) {
        if (v > (static_cast<unsigned __int128>(1) << 63)) {
            overflow = true;
            return std::nullopt;
        }
        return v == (static_cast<unsigned __int128>(1) << 63) ? INT64_MIN : -static_cast<std::int64_t>(v);
    }
    if (v > static_cast<unsigned __int128>(INT64_MAX)) {
        overflow = true;
        return std::nullopt;
    }
    return static_cast<std::int64_t>(v);
}

// Python float(str). nullopt: ValueError.
std::optional<double> parse_py_float(std::string_view text) {
    std::u32string cps = decode(text);
    std::size_t a = 0, b = cps.size();
    while (a < b && py_isspace(cps[a])) ++a;
    while (b > a && py_isspace(cps[b - 1])) --b;
    if (a == b) return std::nullopt;
    std::string s;
    for (std::size_t k = a; k < b; ++k) {
        if (cps[k] >= 0x80) return std::nullopt;
        s.push_back(static_cast<char>(cps[k]));
    }
    std::string low;
    for (char c : s) low.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c));
    std::string_view body = low;
    bool neg = false;
    if (!body.empty() && (body[0] == '+' || body[0] == '-')) {
        neg = body[0] == '-';
        body.remove_prefix(1);
    }
    if (body == "inf" || body == "infinity") return neg ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
    if (body == "nan") return std::numeric_limits<double>::quiet_NaN();
    // digits with single underscores between digits, optional fraction and exponent
    std::string clean;
    char prev = '\0';
    bool seen_digit = false;
    for (std::size_t k = 0; k < s.size(); ++k) {
        char c = s[k];
        if (c == '_') {
            if (!(prev >= '0' && prev <= '9') || k + 1 >= s.size() || !(s[k + 1] >= '0' && s[k + 1] <= '9')) return std::nullopt;
            prev = c;
            continue;
        }
        if (!((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-')) return std::nullopt;
        seen_digit = seen_digit || (c >= '0' && c <= '9');
        clean.push_back(c);
        prev = c;
    }
    if (!seen_digit) return std::nullopt;
    double d = 0.0;
    const char* first = clean.data();
    const char* last = clean.data() + clean.size();
    if (*first == '+') ++first;
    auto r = std::from_chars(first, last, d);
    if (r.ec == std::errc::result_out_of_range) {
        // overflow gives inf, underflow 0.0, as Python
        bool negative = *first == '-';
        bool tiny = clean.find("e-") != std::string::npos || clean.find("E-") != std::string::npos;
        return tiny ? (negative ? -0.0 : 0.0) : (negative ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity());
    }
    if (r.ec != std::errc() || r.ptr != last) return std::nullopt;
    return d;
}

// ------------------------------------------------------------------------------------------------ number formatting

struct Spec {
    char32_t fill = ' ';
    char align = '\0';
    char sign = '\0';
    bool z = false;
    bool alt = false;
    bool zero = false;
    std::int64_t width = -1;
    char grouping = '\0';
    std::int64_t precision = -1;
    char type = '\0';
};

R<Spec> parse_spec(std::string_view spec_s, std::string_view tname) {
    std::u32string s = decode(spec_s);
    Spec sp;
    std::size_t i = 0;
    auto is_align = [](char32_t c) { return c == '<' || c == '>' || c == '=' || c == '^'; };
    if (s.size() >= 2 && is_align(s[1])) {
        sp.fill = s[0];
        sp.align = static_cast<char>(s[1]);
        i = 2;
    } else if (!s.empty() && is_align(s[0])) {
        sp.align = static_cast<char>(s[0]);
        i = 1;
    }
    if (i < s.size() && (s[i] == '+' || s[i] == '-' || s[i] == ' ')) sp.sign = static_cast<char>(s[i++]);
    if (i < s.size() && s[i] == 'z') {
        sp.z = true;
        ++i;
    }
    if (i < s.size() && s[i] == '#') {
        sp.alt = true;
        ++i;
    }
    if (i < s.size() && s[i] == '0') {
        sp.zero = true;
        if (sp.align == '\0') {
            sp.fill = '0';
            sp.align = '=';
        }
        ++i;
    }
    auto read_int = [&](std::int64_t& out) {
        std::size_t start = i;
        std::int64_t v = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            v = v * 10 + static_cast<std::int64_t>(s[i] - '0');
            if (v > kMaxFormatWidth) v = kMaxFormatWidth + 1;
            ++i;
        }
        if (i > start) out = v;
        return i > start;
    };
    read_int(sp.width);
    if (i < s.size() && (s[i] == ',' || s[i] == '_')) sp.grouping = static_cast<char>(s[i++]);
    if (i < s.size() && s[i] == '.') {
        ++i;
        if (!read_int(sp.precision)) return err("value", "Format specifier missing precision");
    }
    if (i < s.size()) sp.type = static_cast<char>(s[i] < 0x80 ? s[i] : '?'), ++i;
    if (i < s.size()) return err("value", std::format("Invalid format specifier '{}' for object of type '{}'", spec_s, tname));
    if (sp.width > kMaxFormatWidth || sp.precision > kMaxFormatWidth)
        return err("limit", "Template error: it needs too much memory.");
    return sp;
}

std::string group_digits(std::string_view digits, char sep, int every) {
    std::string out;
    int n = static_cast<int>(digits.size());
    for (int k = 0; k < n; ++k) {
        out.push_back(digits[static_cast<std::size_t>(k)]);
        int rest = n - k - 1;
        if (rest > 0 && rest % every == 0) out.push_back(sep);
    }
    return out;
}

// Pads `body` (with `prefix` = sign and base prefix, kept left of '=' padding) to the spec's width.
std::string pad(const Spec& sp, std::string_view prefix, std::string_view body, char default_align) {
    char align = sp.align ? sp.align : default_align;
    std::size_t len = cp_count(prefix) + cp_count(body);
    std::string fill;
    append_cp(fill, sp.fill);
    std::size_t w = sp.width < 0 ? 0 : static_cast<std::size_t>(sp.width);
    if (len >= w) return std::string(prefix) + std::string(body);
    std::size_t padn = w - len;
    std::string out;
    auto rep = [&](std::size_t n) {
        for (std::size_t k = 0; k < n; ++k) out += fill;
    };
    switch (align) {
        case '<': out = std::string(prefix) + std::string(body); rep(padn); break;
        case '^': rep(padn / 2); out += std::string(prefix) + std::string(body); rep(padn - padn / 2); break;
        case '=': out = std::string(prefix); rep(padn); out += body; break;
        default: rep(padn); out += std::string(prefix) + std::string(body); break;
    }
    return out;
}

// Digits of a double for e/f/g/% types (no sign), as Python's PyOS_double_to_string.
std::string float_digits(double v, char type, std::int64_t precision, bool alt) {
    std::string spec = "{:";
    if (alt) spec += "#";
    spec += std::format(".{}", precision);
    spec.push_back(type);
    spec += "}";
    return std::vformat(spec, std::make_format_args(v));
}

R<std::string> format_float(double v, const Spec& sp_in) {
    Spec sp = sp_in;
    char type = sp.type;
    bool neg = std::signbit(v) && !std::isnan(v);
    double a = std::fabs(v);
    std::string body;
    if (type == '\0' && sp.precision < 0) {
        body = python_float_repr(a, false);
    } else if (type == '\0' || type == 'n') {
        std::int64_t p = sp.precision < 0 ? 6 : (sp.precision == 0 ? 1 : sp.precision);
        if (type == 'n') {
            body = float_digits(a, 'g', p, sp.alt);
        } else if (!std::isfinite(a)) {
            body = std::isnan(a) ? "nan" : "inf";
        } else {
            // like 'g', but fixed notation keeps one digit after the point and switches at exp >= p - 1
            std::string e = float_digits(a, 'e', p - 1, false);
            int exp = std::stoi(e.substr(e.find('e') + 1));
            if (exp >= -4 && exp < p - 1 + (a == 0.0 ? 1 : 0)) {
                body = float_digits(a, 'f', std::max<std::int64_t>(p - 1 - exp, 0), false);
                if (!sp.alt) {
                    if (body.find('.') != std::string::npos) {
                        while (body.back() == '0') body.pop_back();
                        if (body.back() == '.') body += "0";
                    } else {
                        body += ".0";
                    }
                }
            } else {
                body = float_digits(a, 'g', p, sp.alt);
                if (body.find('e') == std::string::npos) body = float_digits(a, 'e', p - 1, sp.alt);
                if (!sp.alt) {
                    std::size_t epos = body.find('e');
                    std::string mant = body.substr(0, epos), ex = body.substr(epos);
                    if (mant.find('.') != std::string::npos) {
                        while (mant.back() == '0') mant.pop_back();
                        if (mant.back() == '.') mant.pop_back();
                    }
                    body = mant + ex;
                }
            }
        }
    } else if (type == '%') {
        body = float_digits(a * 100.0, 'f', sp.precision < 0 ? 6 : sp.precision, sp.alt) + "%";
    } else if (std::string_view("eEfFgG").find(type) != std::string_view::npos) {
        std::int64_t p = sp.precision < 0 ? 6 : sp.precision;
        body = float_digits(a, type, p, sp.alt);
    } else {
        return err("value", std::format("Unknown format code '{}' for object of type 'float'", type));
    }
    if (sp.z && neg && std::stod(body.find_first_of("0123456789") == std::string::npos ? "1" : body) == 0.0) neg = false;
    if (sp.grouping && std::isfinite(a)) {
        std::size_t end = body.find_first_not_of("0123456789");
        std::string intpart = body.substr(0, end);
        body = group_digits(intpart, sp.grouping, 3) + (end == std::string::npos ? "" : body.substr(end));
    }
    std::string sign = neg ? "-" : sp.sign == '+' ? "+" : sp.sign == ' ' ? " " : "";
    if (sp.zero && sp.grouping && sp.align == '=' && sp.fill == '0') {
        // zero padding with grouping inserts separators into the padding (rare); not supported
        return err("unsupported", "zero padding together with a thousands separator is not supported");
    }
    return pad(sp, sign, body, '>');
}

R<std::string> format_int(std::int64_t v, const Spec& sp) {
    char type = sp.type;
    if (std::string_view("eEfFgG%").find(type) != std::string_view::npos && type != '\0')
        return format_float(static_cast<double>(v), sp);
    if (sp.precision >= 0) return err("value", "Precision not allowed in integer format specifier");
    bool neg = v < 0;
    unsigned long long a = neg ? 0ULL - static_cast<unsigned long long>(v) : static_cast<unsigned long long>(v);
    std::string digits, prefix;
    switch (type) {
        case '\0': case 'd': case 'n': digits = std::format("{}", a); break;
        case 'b': digits = std::format("{:b}", a); if (sp.alt) prefix = "0b"; break;
        case 'o': digits = std::format("{:o}", a); if (sp.alt) prefix = "0o"; break;
        case 'x': digits = std::format("{:x}", a); if (sp.alt) prefix = "0x"; break;
        case 'X': digits = std::format("{:X}", a); if (sp.alt) prefix = "0X"; break;
        case 'c': {
            if (v < 0 || v > 0x10FFFF) return err("overflow", "%c arg not in range(0x110000)");
            std::string one;
            append_cp(one, static_cast<char32_t>(v));
            return pad(sp, "", one, '<');
        }
        default: return err("value", std::format("Unknown format code '{}' for object of type 'int'", type));
    }
    if (sp.grouping) {
        if (sp.grouping == ',' && type != '\0' && type != 'd') return err("value", std::format("Cannot specify ',' with '{}'.", type));
        digits = group_digits(digits, sp.grouping, (type == 'b' || type == 'o' || type == 'x' || type == 'X') ? 4 : 3);
    }
    std::string sign = neg ? "-" : sp.sign == '+' ? "+" : sp.sign == ' ' ? " " : "";
    return pad(sp, sign + prefix, digits, '>');
}

std::string ascii_of(std::string_view repr_text) {
    std::string out;
    for (char32_t c : decode(repr_text)) {
        if (c < 0x80) out.push_back(static_cast<char>(c));
        else if (c < 0x100) out += std::format("\\x{:02x}", static_cast<unsigned>(c));
        else if (c < 0x10000) out += std::format("\\u{:04x}", static_cast<unsigned>(c));
        else out += std::format("\\U{:08x}", static_cast<unsigned>(c));
    }
    return out;
}

std::u32string strip_set(std::u32string_view s, const std::u32string* chars, bool left, bool right) {
    auto in = [&](char32_t c) { return chars ? chars->find(c) != std::u32string::npos : py_isspace(c); };
    std::size_t a = 0, b = s.size();
    if (left) {
        while (a < b && in(s[a])) ++a;
    }
    if (right) {
        while (b > a && in(s[b - 1])) --b;
    }
    return std::u32string(s.substr(a, b - a));
}

// Python slice-style bounds for str methods with start/end arguments.
void sub_bounds(std::int64_t n, const Value* start, const Value* end, std::int64_t& a, std::int64_t& b) {
    auto adj = [&](const Value* v, std::int64_t dflt) {
        if (!v || v->kind == VK::none) return dflt;
        std::int64_t x = v->as_int();
        if (x < 0) x = std::max<std::int64_t>(x + n, 0);
        return std::min(x, n);
    };
    a = adj(start, 0);
    b = adj(end, n);
}

std::int64_t u32find(std::u32string_view h, std::u32string_view n, std::int64_t a, std::int64_t b, bool reverse) {
    if (a > b) return -1;
    std::u32string_view w = h.substr(static_cast<std::size_t>(a), static_cast<std::size_t>(b - a));
    std::size_t r = reverse ? w.rfind(n) : w.find(n);
    return r == std::u32string_view::npos ? -1 : static_cast<std::int64_t>(r) + a;
}

}   // namespace

// ================================================================================================== guards

St Interp::too_big(const Value& v) const {
    if (v.kind == VK::integer && (v.i > opt.limits.big_number || v.i < -opt.limits.big_number))
        return err("security", "a number in the template is too large");
    if (v.kind == VK::real && std::fabs(v.d) > 1e15) return err("security", "a number in the template is too large");
    return {};
}

St Interp::too_big_args(const Args& a) const {
    for (const Value& v : a.pos) {
        if (auto st = too_big(v); !st) return st;
    }
    for (const auto& [k, v] : a.kw) {
        if (auto st = too_big(v); !st) return st;
    }
    return {};
}

// ================================================================================================== argument binding

namespace {

struct Bound {
    std::vector<std::optional<Value>> v;
    [[nodiscard]] const Value* get(std::size_t i) const { return i < v.size() && v[i] ? &*v[i] : nullptr; }
};

R<Bound> bind(std::string_view fname, const Args& args, std::initializer_list<std::string_view> names, std::size_t required,
              bool allow_extra_pos = false) {
    Bound b;
    b.v.resize(names.size());
    std::vector<std::string_view> nm(names);
    if (args.pos.size() > nm.size() && !allow_extra_pos)
        return err("type", std::format("{}() takes {} positional arguments but {} were given", fname, nm.size(), args.pos.size()));
    for (std::size_t k = 0; k < args.pos.size() && k < nm.size(); ++k) b.v[k] = args.pos[k];
    for (const auto& [key, val] : args.kw) {
        auto it = std::find(nm.begin(), nm.end(), key);
        if (it == nm.end()) return err("type", std::format("{}() got an unexpected keyword argument '{}'", fname, key));
        auto idx = static_cast<std::size_t>(it - nm.begin());
        if (b.v[idx]) return err("type", std::format("{}() got multiple values for argument '{}'", fname, key));
        b.v[idx] = val;
    }
    for (std::size_t k = 0; k < required; ++k) {
        if (!b.v[k]) return err("type", std::format("{}() missing 1 required positional argument: '{}'", fname, nm[k]));
    }
    return b;
}

std::int64_t int_or(const Value* v, std::int64_t d) { return v && v->is_int() ? v->as_int() : d; }

}   // namespace

// ================================================================================================== filters

bool filter_exists(std::string_view name) noexcept {
    static constexpr std::string_view names[] = {
        "abs", "attr", "batch", "capitalize", "center", "count", "d", "default", "dictsort", "e", "escape",
        "filesizeformat", "first", "float", "forceescape", "format", "groupby", "indent", "int", "join", "last",
        "length", "list", "lower", "items", "map", "min", "max", "pprint", "random", "reject", "rejectattr", "replace",
        "reverse", "round", "safe", "select", "selectattr", "slice", "sort", "string", "striptags", "sum", "title",
        "trim", "truncate", "unique", "upper", "urlencode", "urlize", "wordcount", "wordwrap", "xmlattr", "tojson"};
    return std::find(std::begin(names), std::end(names), name) != std::end(names);
}

bool test_exists(std::string_view name) noexcept {
    static constexpr std::string_view names[] = {
        "odd", "even", "divisibleby", "defined", "undefined", "filter", "test", "none", "boolean", "false", "true",
        "integer", "float", "lower", "upper", "string", "mapping", "number", "sequence", "iterable", "callable",
        "sameas", "escaped", "in", "==", "eq", "equalto", "!=", "ne", ">", "gt", "greaterthan", "ge", ">=", "<", "lt",
        "lessthan", "<=", "le"};
    return std::find(std::begin(names), std::end(names), name) != std::end(names);
}

namespace {

// make_attrgetter's attribute path: "a.b.0" -> ["a", "b", 0]
List attribute_parts(const Value& attr) {
    List parts;
    if (attr.kind == VK::none) return parts;
    if (attr.kind != VK::string) {
        parts.push_back(attr);
        return parts;
    }
    std::string_view s = attr.sv();
    std::size_t start = 0;
    while (true) {
        std::size_t dot = s.find('.', start);
        std::string_view part = s.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
        bool digits = !part.empty() && std::all_of(part.begin(), part.end(), [](char c) { return c >= '0' && c <= '9'; });
        if (digits && part.size() < 18) {
            std::int64_t v = 0;
            for (char c : part) v = v * 10 + (c - '0');
            parts.push_back(Value::integer(v));
        } else {
            parts.push_back(Value::str(std::string(part)));
        }
        if (dot == std::string_view::npos) break;
        start = dot + 1;
    }
    return parts;
}

}   // namespace

R<Value> Interp::call_filter(std::string_view name, const Value& value, Args args) {
    if (opt.bounded && name != "tojson") {
        if (auto st = too_big(value); !st) return std::unexpected(st.error());
        if (auto st = too_big_args(args); !st) return std::unexpected(st.error());
    }
    if (auto st = tick(); !st) return std::unexpected(st.error());
    auto soft_str = [&](const Value& v) -> R<std::string> { return to_str(v); };
    auto string_result = [&](std::string s) -> R<Value> {
        if (auto st = check_string(s.size()); !st) return std::unexpected(st.error());
        return Value::str(std::move(s));
    };
    auto attrgetter = [&](const Value& attribute, bool lower, const Value* dflt) {
        List parts = attribute_parts(attribute);
        return [this, parts, lower, dflt](const Value& item) -> R<Value> {
            Value cur = item;
            for (const Value& p : parts) {
                auto n = getitem(cur, p);
                if (!n) return n;
                cur = std::move(*n);
                if (dflt && dflt->kind != VK::none && cur.kind == VK::undefined) cur = *dflt;
            }
            if (lower && cur.kind == VK::string) cur = Value::str(py_lower(cur.sv()));
            return cur;
        };
    };
    if (value.kind == VK::markup && name != "e" && name != "escape" && name != "safe" && name != "string" &&
        name != "length" && name != "count" && name != "default" && name != "d" && name != "tojson")
        return err("unsupported", std::format("the {} filter on a Markup string is not supported", name));

    if (name == "abs") {
        if (auto b = bind("abs", args, {}, 0); !b) return std::unexpected(b.error());
        if (value.kind == VK::real) return Value::real(std::fabs(value.d));
        if (value.is_int()) {
            if (value.as_int() == INT64_MIN) return err("unsupported", "integers beyond 64 bits are not supported");
            return Value::integer(value.as_int() < 0 ? -value.as_int() : value.as_int());
        }
        if (value.kind == VK::undefined) return undefined_error(value);
        return err("type", std::format("bad operand type for abs(): '{}'", type_name(value)));
    }
    if (name == "attr") {
        auto b = bind("do_attr", args, {"name"}, 1);
        if (!b) return std::unexpected(b.error());
        const Value& n = *b->get(0);
        if (n.kind != VK::string) return err("type", "attribute name must be string");
        if (value.kind == VK::undefined) return undefined_error(value);
        std::string_view a = n.sv();
        if (a.size() > 4 && a.starts_with("__") && a.ends_with("__"))
            return Value::undefined(std::string(a), std::format("access to attribute '{}' of '{}' object is unsafe.", a, type_name(value)),
                                    object_type_repr(value), true, true);
        auto m = method_of(value, a);
        if (!m) return std::unexpected(m.error());
        if (*m) return **m;
        if (value.kind == VK::ns) {
            if (Value* v = value.ns()->find(a)) return *v;
        }
        if (value.kind == VK::loop) return getattr(value, a);
        return Value::undefined(std::string(a), {}, object_type_repr(value), true);
    }
    if (name == "batch" || name == "slice") {
        auto b = bind(name == "batch" ? "do_batch" : "do_slice", args, {name == "batch" ? "linecount" : "slices", "fill_with"}, 1);
        if (!b) return std::unexpected(b.error());
        const Value& cnt = *b->get(0);
        if (!cnt.is_int()) return err("type", std::format("'{}' object cannot be interpreted as an integer", type_name(cnt)));
        const Value* fill = b->get(1);
        bool has_fill = fill && fill->kind != VK::none;
        auto items = iterate(value);
        if (!items) return std::unexpected(items.error());
        List out;
        std::int64_t n = cnt.as_int();
        if (name == "batch") {
            List tmp;
            for (auto& x : *items) {
                if (static_cast<std::int64_t>(tmp.size()) == n) {
                    out.push_back(Value::list(std::move(tmp)));
                    tmp.clear();
                }
                tmp.push_back(x);
            }
            if (!tmp.empty()) {
                if (has_fill && static_cast<std::int64_t>(tmp.size()) < n) {
                    while (static_cast<std::int64_t>(tmp.size()) < n) tmp.push_back(*fill);
                }
                out.push_back(Value::list(std::move(tmp)));
            }
        } else {
            if (n == 0) return make_iter({}, Error{"zero_division", "integer division or modulo by zero", 0});
            std::int64_t len = static_cast<std::int64_t>(items->size());
            std::int64_t per = len / n, extra = len % n;
            if (per < 0 || (len % n != 0 && (len % n < 0) != (n < 0))) {
                per = static_cast<std::int64_t>(std::floor(static_cast<double>(len) / static_cast<double>(n)));
                extra = len - per * n;
            }
            std::int64_t offset = 0;
            for (std::int64_t s = 0; s < n; ++s) {
                std::int64_t start = offset + s * per;
                if (s < extra) ++offset;
                std::int64_t end = offset + (s + 1) * per;
                List tmp;
                for (std::int64_t k = std::max<std::int64_t>(start, 0); k < std::min(end, len); ++k) tmp.push_back((*items)[static_cast<std::size_t>(k)]);
                if (has_fill && s >= extra) tmp.push_back(*fill);
                out.push_back(Value::list(std::move(tmp)));
                if (auto st = tick(); !st) return std::unexpected(st.error());
            }
        }
        return make_iter(std::move(out));
    }
    if (name == "capitalize") {
        auto s = soft_str(value);
        if (!s) return std::unexpected(s.error());
        std::u32string cps = decode(*s);
        if (cps.empty()) return Value::str("");
        std::string out = py_titlecase_cp(cps[0]);
        out += py_lower(encode(std::u32string_view(cps).substr(1)));
        return string_result(std::move(out));
    }
    if (name == "center") {
        auto b = bind("do_center", args, {"width"}, 0);
        if (!b) return std::unexpected(b.error());
        auto s = soft_str(value);
        if (!s) return std::unexpected(s.error());
        Args a;
        a.pos.push_back(b->get(0) ? *b->get(0) : Value::integer(80));
        return call_builtin(CallableData{"str.center", Value::str(*s), nullptr, nullptr}, std::move(a));
    }
    if (name == "count" || name == "length") {
        if (auto b = bind("len", args, {}, 0); !b) return std::unexpected(b.error());
        auto n = length(value);
        if (!n) return std::unexpected(n.error());
        return Value::integer(static_cast<std::int64_t>(*n));
    }
    if (name == "d" || name == "default") {
        auto b = bind("do_default", args, {"default_value", "boolean"}, 0);
        if (!b) return std::unexpected(b.error());
        bool boolean = b->get(1) && truthy(*b->get(1));
        if (value.kind == VK::undefined || (boolean && !truthy(value))) return b->get(0) ? *b->get(0) : Value::str("");
        return value;
    }
    if (name == "dictsort") {
        auto b = bind("do_dictsort", args, {"case_sensitive", "by", "reverse"}, 0);
        if (!b) return std::unexpected(b.error());
        bool cs = b->get(0) && truthy(*b->get(0));
        std::string by = b->get(1) ? (b->get(1)->kind == VK::string ? b->get(1)->sv() : "?") : "key";
        bool rev = b->get(2) && truthy(*b->get(2));
        std::size_t pos = 0;
        if (by == "key") pos = 0;
        else if (by == "value") pos = 1;
        else return err("filter_argument", "You can only sort by either \"key\" or \"value\"");
        if (value.kind != VK::dict) {
            if (value.kind == VK::undefined) return undefined_error(value);
            return err("attribute", std::format("'{}' object has no attribute 'items'", type_name(value)));
        }
        List pairs;
        for (const auto& [k, v] : value.dict()->entries) pairs.push_back(Value::tuple({k, v}));
        std::optional<Error> failure;
        auto key = [&](const Value& p) {
            Value x = p.items()[pos];
            if (!cs && x.kind == VK::string) x = Value::str(py_lower(x.sv()));
            return x;
        };
        std::stable_sort(pairs.begin(), pairs.end(), [&](const Value& x, const Value& y) {
            if (failure) return false;
            auto c = rev ? compare(key(y), key(x), "<") : compare(key(x), key(y), "<");
            if (!c) {
                failure = c.error();
                return false;
            }
            return *c == -1;
        });
        if (failure) return std::unexpected(*failure);
        return Value::list(std::move(pairs));
    }
    if (name == "e" || name == "escape" || name == "forceescape") {
        if (auto b = bind("escape", args, {}, 0); !b) return std::unexpected(b.error());
        if (value.kind == VK::markup && name != "forceescape") return value;
        auto s = soft_str(value);
        if (!s) return std::unexpected(s.error());
        return Value::markup(html_escape(*s));
    }
    if (name == "safe") {
        if (auto b = bind("do_mark_safe", args, {}, 0); !b) return std::unexpected(b.error());
        if (value.kind == VK::markup) return value;
        auto s = soft_str(value);
        if (!s) return std::unexpected(s.error());
        return Value::markup(*s);
    }
    if (name == "filesizeformat") {
        auto b = bind("do_filesizeformat", args, {"binary"}, 0);
        if (!b) return std::unexpected(b.error());
        bool binary = b->get(0) && truthy(*b->get(0));
        double bytes = 0.0;
        if (value.is_num()) bytes = value.as_double();
        else if (value.kind == VK::string) {
            auto d = parse_py_float(value.sv());
            if (!d) return err("value", std::format("could not convert string to float: {}", py_str_repr(value.sv())));
            bytes = *d;
        } else {
            return err("type", std::format("float() argument must be a string or a real number, not '{}'", type_name(value)));
        }
        double base = binary ? 1024 : 1000;
        static constexpr std::string_view dec[] = {"kB", "MB", "GB", "TB", "PB", "EB", "ZB", "YB"};
        static constexpr std::string_view bin[] = {"KiB", "MiB", "GiB", "TiB", "PiB", "EiB", "ZiB", "YiB"};
        if (bytes == 1) return Value::str("1 Byte");
        if (bytes < base) return Value::str(std::format("{} Bytes", static_cast<std::int64_t>(bytes)));
        std::string out;
        for (int i = 0; i < 8; ++i) {
            double unit = std::pow(base, i + 2);
            if (bytes < unit || i == 7) {
                double v = base * bytes / unit;
                out = std::format("{:.1f} {}", v, binary ? bin[i] : dec[i]);
                break;
            }
        }
        return Value::str(std::move(out));
    }
    if (name == "first") {
        if (auto b = bind("do_first", args, {}, 0); !b) return std::unexpected(b.error());
        if (value.kind == VK::iter) {
            IterData* it = value.iter();
            if (it->pos < it->items.size()) return it->items[it->pos++];
            if (it->error) {
                Error e = *it->error;
                it->error.reset();
                return std::unexpected(std::move(e));
            }
            return Value::undefined("", "No first item, sequence was empty.");
        }
        auto items = iterate(value);
        if (!items) return std::unexpected(items.error());
        if (items->empty()) return Value::undefined("", "No first item, sequence was empty.");
        return items->front();
    }
    if (name == "last") {
        if (auto b = bind("do_last", args, {}, 0); !b) return std::unexpected(b.error());
        if (value.kind == VK::iter) return err("type", std::format("'{}' object is not reversible", type_name(value)));
        if (value.kind == VK::view && value.listdata()->type_name == "_GroupTuple") {}
        auto items = iterate(value);
        if (!items) return std::unexpected(items.error());
        if (items->empty()) return Value::undefined("", "No last item, sequence was empty.");
        return items->back();
    }
    if (name == "float") {
        auto b = bind("do_float", args, {"default"}, 0);
        if (!b) return std::unexpected(b.error());
        Value dflt = b->get(0) ? *b->get(0) : Value::real(0.0);
        if (value.kind == VK::real) return value;
        if (value.is_int()) return Value::real(static_cast<double>(value.as_int()));
        if (value.kind == VK::string) {
            auto d = parse_py_float(value.sv());
            if (!d) return dflt;
            return Value::real(*d);
        }
        return dflt;
    }
    if (name == "format") {
        if (!args.pos.empty() && !args.kw.empty())
            return err("filter_argument", "can't handle positional and keyword arguments at the same time");
        auto s = soft_str(value);
        if (!s) return std::unexpected(s.error());
        Value fa;
        if (!args.kw.empty()) {
            std::vector<std::pair<Value, Value>> e;
            for (auto& [k, v] : args.kw) e.emplace_back(Value::str(k), v);
            fa = make_dict(std::move(e));
        } else {
            fa = Value::tuple(args.pos);
        }
        auto r = percent_format(*s, fa);
        if (!r) return std::unexpected(r.error());
        return string_result(std::move(*r));
    }
    if (name == "groupby") {
        auto b = bind("do_groupby", args, {"attribute", "default", "case_sensitive"}, 1);
        if (!b) return std::unexpected(b.error());
        bool cs = b->get(2) && truthy(*b->get(2));
        const Value* dflt = b->get(1);
        auto key_lower = attrgetter(*b->get(0), !cs, dflt);
        auto key_real = attrgetter(*b->get(0), false, dflt);
        auto items = iterate(value);
        if (!items) return std::unexpected(items.error());
        std::vector<std::pair<Value, Value>> keyed;
        for (auto& x : *items) {
            auto k = key_lower(x);
            if (!k) return std::unexpected(k.error());
            keyed.emplace_back(std::move(*k), x);
        }
        std::optional<Error> failure;
        std::stable_sort(keyed.begin(), keyed.end(), [&](const auto& x, const auto& y) {
            if (failure) return false;
            auto c = compare(x.first, y.first, "<");
            if (!c) {
                failure = c.error();
                return false;
            }
            return *c == -1;
        });
        if (failure) return std::unexpected(*failure);
        List groups;
        std::size_t k = 0;
        while (k < keyed.size()) {
            List members{keyed[k].second};
            std::size_t j = k + 1;
            while (j < keyed.size()) {
                auto same = eq(keyed[j].first, keyed[k].first);
                if (!same) return std::unexpected(same.error());
                if (!*same) break;
                members.push_back(keyed[j].second);
                ++j;
            }
            Value grouper = keyed[k].first;
            if (!cs) {
                auto real = key_real(members.front());
                if (!real) return std::unexpected(real.error());
                grouper = std::move(*real);
            }
            Value t = Value::tuple({grouper, Value::list(std::move(members))});
            t.p = std::make_shared<const ListData>(ListData{t.items(), "_GroupTuple"});
            groups.push_back(std::move(t));
            k = j;
        }
        return Value::list(std::move(groups));
    }
    if (name == "indent") {
        auto b = bind("do_indent", args, {"width", "first", "blank"}, 0);
        if (!b) return std::unexpected(b.error());
        if (value.kind != VK::string) {
            if (value.kind == VK::undefined) return undefined_error(value);
            return err("type", std::format("unsupported operand type(s) for +=: '{}' and 'str'", type_name(value)));
        }
        std::string ind;
        const Value* w = b->get(0);
        if (w && w->kind == VK::string) ind = w->sv();
        else {
            std::int64_t n = w ? (w->is_int() ? w->as_int() : -1) : 4;
            if (w && !w->is_int()) return err("type", std::format("can't multiply sequence by non-int of type '{}'", type_name(*w)));
            if (n > 0) {
                if (auto st = check_string(static_cast<std::size_t>(n)); !st) return std::unexpected(st.error());
                ind.assign(static_cast<std::size_t>(n), ' ');
            }
        }
        bool first = b->get(1) && truthy(*b->get(1));
        bool blank = b->get(2) && truthy(*b->get(2));
        std::u32string s = decode(value.sv() + "\n");
        auto lines = splitlines(s, false);
        std::string rv;
        if (blank) {
            for (std::size_t k = 0; k < lines.size(); ++k) {
                if (k) rv += "\n" + ind;
                rv += encode(lines[k]);
            }
        } else {
            if (!lines.empty()) rv = encode(lines[0]);
            for (std::size_t k = 1; k < lines.size(); ++k) {
                rv += "\n";
                if (!lines[k].empty()) rv += ind;
                rv += encode(lines[k]);
                if (auto st = check_string(rv.size()); !st) return std::unexpected(st.error());
            }
        }
        if (first) rv = ind + rv;
        return string_result(std::move(rv));
    }
    if (name == "int") {
        auto b = bind("do_int", args, {"default", "base"}, 0);
        if (!b) return std::unexpected(b.error());
        Value dflt = b->get(0) ? *b->get(0) : Value::integer(0);
        std::int64_t base = int_or(b->get(1), 10);
        if (value.is_int()) return Value::integer(value.as_int());
        if (value.kind == VK::real) {
            if (!std::isfinite(value.d)) return dflt;
            double t = std::trunc(value.d);
            if (t >= 9.2233720368547758e18 || t < -9.2233720368547758e18) return err("unsupported", "integers beyond 64 bits are not supported");
            return Value::integer(static_cast<std::int64_t>(t));
        }
        if (value.kind == VK::string) {
            bool ovf = false;
            if (base != 0 && (base < 2 || base > 36)) return err("value", "int() base must be >= 2 and <= 36, or 0");
            auto r = parse_py_int(value.sv(), static_cast<int>(base), ovf);
            if (r) return Value::integer(*r);
            if (ovf) return err("unsupported", "integers beyond 64 bits are not supported");
            auto d = parse_py_float(value.sv());
            if (!d || !std::isfinite(*d)) return dflt;
            double t = std::trunc(*d);
            if (t >= 9.2233720368547758e18 || t < -9.2233720368547758e18) return err("unsupported", "integers beyond 64 bits are not supported");
            return Value::integer(static_cast<std::int64_t>(t));
        }
        return dflt;
    }
    if (name == "join") {
        auto b = bind("do_join", args, {"d", "attribute"}, 0);
        if (!b) return std::unexpected(b.error());
        auto items = iterate(value);
        if (!items) return std::unexpected(items.error());
        std::string sep;
        if (b->get(0)) {
            auto s = to_str(*b->get(0));
            if (!s) return std::unexpected(s.error());
            sep = *s;
        }
        std::string out;
        bool firstitem = true;
        std::optional<std::function<R<Value>(const Value&)>> getter;
        if (b->get(1) && b->get(1)->kind != VK::none) getter = attrgetter(*b->get(1), false, nullptr);
        for (auto& x : *items) {
            Value item = x;
            if (getter) {
                auto g = (*getter)(x);
                if (!g) return std::unexpected(g.error());
                item = std::move(*g);
            }
            if (item.kind == VK::markup) return err("unsupported", "joining Markup strings is not supported");
            auto s = to_str(item);
            if (!s) return std::unexpected(s.error());
            if (!firstitem) out += sep;
            firstitem = false;
            out += *s;
            if (auto st = check_string(out.size()); !st) return std::unexpected(st.error());
        }
        return string_result(std::move(out));
    }
    if (name == "list") {
        if (auto b = bind("do_list", args, {}, 0); !b) return std::unexpected(b.error());
        auto items = iterate(value);
        if (!items) return std::unexpected(items.error());
        return Value::list(std::move(*items));
    }
    if (name == "lower" || name == "upper") {
        if (auto b = bind(name == "lower" ? "do_lower" : "do_upper", args, {}, 0); !b) return std::unexpected(b.error());
        auto s = soft_str(value);
        if (!s) return std::unexpected(s.error());
        return string_result(name == "lower" ? py_lower(*s) : py_upper(*s));
    }
    if (name == "items") {
        if (auto b = bind("do_items", args, {}, 0); !b) return std::unexpected(b.error());
        if (value.kind == VK::undefined) return make_iter({});
        if (value.kind != VK::dict) return make_iter({}, Error{"type", "Can only get item pairs from a mapping.", 0});
        List pairs;
        for (const auto& [k, v] : value.dict()->entries) pairs.push_back(Value::tuple({k, v}));
        return make_iter(std::move(pairs));
    }
    if (name == "map") {
        if (!truthy(value)) return make_iter({});
        std::function<R<Value>(const Value&)> fn;
        if (args.pos.empty() && args.kwarg("attribute")) {
            Value attribute = *args.kwarg("attribute");
            const Value* d = args.kwarg("default");
            Value dflt = d ? *d : Value::none();
            for (auto& [k, v] : args.kw) {
                if (k != "attribute" && k != "default") return err("filter_argument", std::format("Unexpected keyword argument '{}'", k));
            }
            auto g = attrgetter(attribute, false, nullptr);
            fn = [g, dflt](const Value& item) -> R<Value> {
                auto r = g(item);
                if (r && r->kind == VK::undefined && dflt.kind != VK::none) return dflt;
                return r;
            };
        } else {
            if (args.pos.empty()) return err("filter_argument", "map requires a filter argument");
            Value fname = args.pos.front();
            Args rest;
            rest.pos.assign(args.pos.begin() + 1, args.pos.end());
            rest.kw = args.kw;
            if (fname.kind != VK::string || !filter_exists(fname.sv())) {
                auto r = repr(fname);
                return make_iter({}, Error{"runtime", std::format("No filter named {}.", r ? *r : "?"), 0});
            }
            std::string fn_name = fname.sv();
            fn = [this, fn_name, rest](const Value& item) -> R<Value> { return call_filter(fn_name, item, rest); };
        }
        if (value.kind == VK::iter) {}
        auto items = iterate(value);
        if (!items) return std::unexpected(items.error());
        List out;
        for (auto& x : *items) {
            auto r = fn(x);
            if (!r) return make_iter(std::move(out), r.error());
            out.push_back(std::move(*r));
        }
        return make_iter(std::move(out));
    }
    if (name == "min" || name == "max") {
        auto b = bind(name == "min" ? "do_min" : "do_max", args, {"case_sensitive", "attribute"}, 0);
        if (!b) return std::unexpected(b.error());
        bool cs = b->get(0) && truthy(*b->get(0));
        auto items = iterate(value);
        if (!items) return std::unexpected(items.error());
        if (items->empty()) return Value::undefined("", "No aggregated item, sequence was empty.");
        auto key = attrgetter(b->get(1) ? *b->get(1) : Value::none(), !cs, nullptr);
        std::size_t best = 0;
        auto bestkey = key((*items)[0]);
        if (!bestkey) return std::unexpected(bestkey.error());
        for (std::size_t k = 1; k < items->size(); ++k) {
            auto kk = key((*items)[k]);
            if (!kk) return std::unexpected(kk.error());
            auto c = name == "min" ? compare(*kk, *bestkey, "<") : compare(*bestkey, *kk, "<");
            if (!c) return std::unexpected(c.error());
            if (*c == -1) {
                best = k;
                bestkey = std::move(kk);
            }
        }
        return (*items)[best];
    }
    if (name == "pprint" || name == "random" || name == "striptags" || name == "urlize" || name == "wordwrap" || name == "xmlattr")
        return err("unsupported", std::format("the {} filter is not supported", name));
    if (name == "select" || name == "reject" || name == "selectattr" || name == "rejectattr") {
        bool attr_mode = name == "selectattr" || name == "rejectattr";
        bool reject = name == "reject" || name == "rejectattr";
        if (!truthy(value)) return make_iter({});
        std::size_t off = 0;
        std::optional<std::function<R<Value>(const Value&)>> getter;
        if (attr_mode) {
            if (args.pos.empty()) return err("filter_argument", "Missing parameter for attribute name");
            getter = attrgetter(args.pos[0], false, nullptr);
            off = 1;
        }
        std::optional<std::string> test;
        Args targs;
        if (args.pos.size() > off) {
            const Value& tn = args.pos[off];
            if (tn.kind != VK::string || !test_exists(tn.sv())) {
                auto r = repr(tn);
                return make_iter({}, Error{"runtime", std::format("No test named {}.", r ? *r : "?"), 0});
            }
            test = tn.sv();
            targs.pos.assign(args.pos.begin() + static_cast<std::ptrdiff_t>(off + 1), args.pos.end());
            targs.kw = args.kw;
        }
        auto items = iterate(value);
        if (!items) return std::unexpected(items.error());
        List out;
        for (auto& x : *items) {
            Value probe = x;
            if (getter) {
                auto g = (*getter)(x);
                if (!g) return make_iter(std::move(out), g.error());
                probe = std::move(*g);
            }
            bool ok = false;
            if (test) {
                auto r = call_test(*test, probe, targs);
                if (!r) return make_iter(std::move(out), r.error());
                ok = *r;
            } else {
                ok = truthy(probe);
            }
            if (ok != reject) out.push_back(x);
        }
        return make_iter(std::move(out));
    }
    if (name == "replace") {
        auto b = bind("do_replace", args, {"old", "new", "count"}, 2);
        if (!b) return std::unexpected(b.error());
        auto s = soft_str(value);
        if (!s) return std::unexpected(s.error());
        auto o = soft_str(*b->get(0));
        auto n = soft_str(*b->get(1));
        if (!o || !n) return std::unexpected(!o ? o.error() : n.error());
        Args a;
        a.pos = {Value::str(*o), Value::str(*n)};
        if (b->get(2) && b->get(2)->kind != VK::none) a.pos.push_back(*b->get(2));
        return call_builtin(CallableData{"str.replace", Value::str(*s), nullptr, nullptr}, std::move(a));
    }
    if (name == "reverse") {
        if (auto b = bind("do_reverse", args, {}, 0); !b) return std::unexpected(b.error());
        if (value.kind == VK::string) {
            std::u32string cps = decode(value.sv());
            std::reverse(cps.begin(), cps.end());
            return Value::str(encode(cps));
        }
        if (value.kind == VK::iter) {
            auto items = iterate(value);
            if (!items) return std::unexpected(items.error());
            std::reverse(items->begin(), items->end());
            return Value::list(std::move(*items));
        }
        if (value.kind == VK::list || value.kind == VK::tuple || value.kind == VK::dict || value.kind == VK::range ||
            value.kind == VK::view || value.kind == VK::undefined) {
            auto items = iterate(value);
            if (!items) return std::unexpected(items.error());
            std::reverse(items->begin(), items->end());
            std::string tn = value.kind == VK::list ? "list_reverseiterator"
                             : value.kind == VK::dict ? "dict_reversekeyiterator"
                             : value.kind == VK::range ? "range_iterator"
                                                       : "reversed";
            return make_iter(std::move(*items), std::nullopt, tn);
        }
        return err("filter_argument", "argument must be iterable");
    }
    if (name == "round") {
        auto b = bind("do_round", args, {"precision", "method"}, 0);
        if (!b) return std::unexpected(b.error());
        std::int64_t prec = int_or(b->get(0), 0);
        if (b->get(0) && !b->get(0)->is_int()) return err("type", std::format("'{}' object cannot be interpreted as an integer", type_name(*b->get(0))));
        std::string method = b->get(1) ? (b->get(1)->kind == VK::string ? b->get(1)->sv() : "?") : "common";
        if (method != "common" && method != "ceil" && method != "floor") return err("filter_argument", "method must be common, ceil or floor");
        if (value.kind == VK::undefined) return undefined_error(value);
        if (!value.is_num()) return err("type", std::format("type {} doesn't define __round__ method", type_name(value)));
        if (method == "common") {
            if (value.is_int()) {
                if (prec >= 0) return Value::integer(value.as_int());
                return err("unsupported", "round() of an integer to negative digits is not supported");
            }
            double x = value.d;
            if (!std::isfinite(x)) return Value::real(x);
            if (prec > 300) return Value::real(x);
            if (prec >= 0) {
                std::array<char, 512> buf{};
                auto r = std::to_chars(buf.data(), buf.data() + buf.size(), x, std::chars_format::fixed, static_cast<int>(prec));
                if (r.ec != std::errc()) return err("unsupported", "round() with this precision is not supported");
                double y = 0.0;
                std::from_chars(buf.data(), r.ptr, y);
                return Value::real(y == 0.0 ? std::copysign(0.0, x) : y);
            }
            double p = std::pow(10.0, static_cast<double>(-prec));
            double q = x / p;
            double rq = std::nearbyint(q);
            return Value::real(rq * p);
        }
        double p = std::pow(10.0, static_cast<double>(prec));
        double v = value.as_double() * p;
        v = method == "ceil" ? std::ceil(v) : std::floor(v);
        return Value::real(v / p);
    }
    if (name == "sort") {
        auto b = bind("do_sort", args, {"reverse", "case_sensitive", "attribute"}, 0);
        if (!b) return std::unexpected(b.error());
        bool rev = b->get(0) && truthy(*b->get(0));
        bool cs = b->get(1) && truthy(*b->get(1));
        auto items = iterate(value);
        if (!items) return std::unexpected(items.error());
        // make_multi_attrgetter: comma separated attributes, each a path
        struct Getter { std::function<R<Value>(const Value&)> fn; };
        std::vector<Getter> getters;
        const Value* attr = b->get(2);
        if (attr && attr->kind == VK::string) {
            std::string_view s = attr->sv();
            std::size_t start = 0;
            while (true) {
                std::size_t comma = s.find(',', start);
                getters.push_back(Getter{attrgetter(Value::str(std::string(s.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start))), !cs, nullptr)});
                if (comma == std::string_view::npos) break;
                start = comma + 1;
            }
        } else {
            getters.push_back(Getter{attrgetter(attr ? *attr : Value::none(), !cs, nullptr)});
        }
        std::vector<std::pair<Value, Value>> keyed;
        for (auto& x : *items) {
            List ks;
            for (std::size_t gi = 0; gi < getters.size(); ++gi) {
                auto k = getters[gi].fn(x);
                if (!k) return std::unexpected(k.error());
                ks.push_back(std::move(*k));
            }
            keyed.emplace_back(Value::list(std::move(ks)), x);
        }
        std::optional<Error> failure;
        std::stable_sort(keyed.begin(), keyed.end(), [&](const auto& x, const auto& y) {
            if (failure) return false;
            auto c = rev ? compare(y.first, x.first, "<") : compare(x.first, y.first, "<");
            if (!c) {
                failure = c.error();
                return false;
            }
            return *c == -1;
        });
        if (failure) return std::unexpected(*failure);
        List out;
        for (auto& [k, v] : keyed) out.push_back(std::move(v));
        return Value::list(std::move(out));
    }
    if (name == "string") {
        if (auto b = bind("soft_str", args, {}, 0); !b) return std::unexpected(b.error());
        if (value.kind == VK::markup) return value;
        auto s = soft_str(value);
        if (!s) return std::unexpected(s.error());
        return Value::str(std::move(*s));
    }
    if (name == "sum") {
        auto b = bind("do_sum", args, {"attribute", "start"}, 0);
        if (!b) return std::unexpected(b.error());
        auto items = iterate(value);
        if (!items) return std::unexpected(items.error());
        Value acc = b->get(1) ? *b->get(1) : Value::integer(0);
        if (acc.kind == VK::string) return err("type", "sum() can't sum strings [use ''.join(seq) instead]");
        std::optional<std::function<R<Value>(const Value&)>> g;
        if (b->get(0) && b->get(0)->kind != VK::none) g = attrgetter(*b->get(0), false, nullptr);
        for (auto& x : *items) {
            Value item = x;
            if (g) {
                auto r = (*g)(x);
                if (!r) return r;
                item = std::move(*r);
            }
            auto r = binop("+", acc, item, false);
            if (!r) return r;
            acc = std::move(*r);
        }
        return acc;
    }
    if (name == "title") {
        if (auto b = bind("do_title", args, {}, 0); !b) return std::unexpected(b.error());
        auto s = soft_str(value);
        if (!s) return std::unexpected(s.error());
        // re.split(r"([-\s({\[<]+)") keeping separators; each item: item[0].upper() + item[1:].lower()
        std::u32string cps = decode(*s);
        auto sep = [](char32_t c) { return c == '-' || py_isspace(c) || c == '(' || c == '{' || c == '[' || c == '<'; };
        std::string out;
        std::size_t i = 0;
        while (i < cps.size()) {
            std::size_t j = i;
            bool is_sep = sep(cps[i]);
            while (j < cps.size() && sep(cps[j]) == is_sep) ++j;
            std::u32string_view item(cps.data() + i, j - i);
            if (is_sep) {
                out += encode(item);
            } else {
                std::string first;
                append_cp(first, item[0]);
                out += py_upper(first);
                out += py_lower(encode(item.substr(1)));
            }
            i = j;
        }
        return string_result(std::move(out));
    }
    if (name == "trim") {
        auto b = bind("do_trim", args, {"chars"}, 0);
        if (!b) return std::unexpected(b.error());
        auto s = soft_str(value);
        if (!s) return std::unexpected(s.error());
        Args a;
        if (b->get(0)) a.pos.push_back(*b->get(0));
        return call_builtin(CallableData{"str.strip", Value::str(*s), nullptr, nullptr}, std::move(a));
    }
    if (name == "truncate") {
        auto b = bind("do_truncate", args, {"length", "killwords", "end", "leeway"}, 0);
        if (!b) return std::unexpected(b.error());
        if (value.kind != VK::string) {
            if (value.kind == VK::undefined) return Value::str("");
            return err("type", std::format("object of type '{}' has no len()", type_name(value)));
        }
        std::int64_t len = int_or(b->get(0), 255);
        bool kill = b->get(1) && truthy(*b->get(1));
        std::string end = b->get(2) ? b->get(2)->sv() : "...";
        std::int64_t leeway = int_or(b->get(3), 5);
        std::int64_t endlen = static_cast<std::int64_t>(cp_count(end));
        if (len < endlen) return err("assert", std::format("expected length >= {}, got {}", endlen, len));
        if (leeway < 0) return err("assert", std::format("expected leeway >= 0, got {}", leeway));
        std::u32string cps = decode(value.sv());
        if (static_cast<std::int64_t>(cps.size()) <= len + leeway) return value;
        std::u32string head = cps.substr(0, static_cast<std::size_t>(len - endlen));
        if (kill) return Value::str(encode(head) + end);
        std::size_t sp = head.rfind(U' ');
        if (sp != std::u32string::npos) head = head.substr(0, sp);
        return Value::str(encode(head) + end);
    }
    if (name == "unique") {
        auto b = bind("do_unique", args, {"case_sensitive", "attribute"}, 0);
        if (!b) return std::unexpected(b.error());
        bool cs = b->get(0) && truthy(*b->get(0));
        auto g = attrgetter(b->get(1) ? *b->get(1) : Value::none(), !cs, nullptr);
        auto items = iterate(value);
        if (!items) return std::unexpected(items.error());
        List seen, out;
        for (auto& x : *items) {
            auto k = g(x);
            if (!k) return make_iter(std::move(out), k.error());
            if (k->kind == VK::list || k->kind == VK::dict || k->kind == VK::ns)
                return make_iter(std::move(out), Error{"type", std::format("unhashable type: '{}'", type_name(*k)), 0});
            bool dup = false;
            for (auto& s : seen) {
                auto e = eq(s, *k);
                if (!e) return std::unexpected(e.error());
                if (*e) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                seen.push_back(std::move(*k));
                out.push_back(x);
            }
            if (auto st = tick(); !st) return std::unexpected(st.error());
        }
        return make_iter(std::move(out));
    }
    if (name == "urlencode") {
        if (auto b = bind("do_urlencode", args, {}, 0); !b) return std::unexpected(b.error());
        auto quote = [](std::string_view s, bool for_qs) {
            std::string out;
            for (char ch : s) {
                auto c = static_cast<unsigned char>(ch);
                bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                            c == '.' || c == '-' || c == '~' || (!for_qs && c == '/');
                if (safe) out.push_back(static_cast<char>(c));
                else if (for_qs && c == ' ') out.push_back('+');
                else out += std::format("%{:02X}", static_cast<unsigned>(c));
            }
            return out;
        };
        if (value.kind == VK::string) return Value::str(quote(value.sv(), false));
        List pairs;
        if (value.kind == VK::dict) {
            for (const auto& [k, v] : value.dict()->entries) pairs.push_back(Value::tuple({k, v}));
        } else {
            auto it = iterate(value);
            if (!it) {
                auto s = to_str(value);
                if (!s) return std::unexpected(s.error());
                return Value::str(quote(*s, false));
            }
            pairs = std::move(*it);
        }
        std::string out;
        for (auto& p : pairs) {
            if (p.items().size() != 2) return err("value", "too many values to unpack (expected 2)");
            auto k = to_str(p.items()[0]);
            auto v = to_str(p.items()[1]);
            if (!k || !v) return std::unexpected(!k ? k.error() : v.error());
            if (!out.empty()) out += "&";
            out += quote(*k, true) + "=" + quote(*v, true);
        }
        return Value::str(std::move(out));
    }
    if (name == "wordcount") {
        if (auto b = bind("do_wordcount", args, {}, 0); !b) return std::unexpected(b.error());
        auto s = soft_str(value);
        if (!s) return std::unexpected(s.error());
        std::int64_t n = 0;
        bool in = false;
        for (char32_t c : decode(*s)) {
            bool w = py_isword(c);
            if (w && !in) ++n;
            in = w;
        }
        return Value::integer(n);
    }
    if (name == "tojson") {
        auto b = bind("<lambda>", args, {"ensure_ascii", "indent", "separators", "sort_keys"}, 0);
        if (!b) return std::unexpected(b.error());
        PythonDumpOptions o;
        o.ensure_ascii = b->get(0) && truthy(*b->get(0));
        if (const Value* ind = b->get(1); ind && ind->kind != VK::none) {
            if (!ind->is_int() || ind->as_int() < 0 || ind->as_int() > 1000)
                return err("unsupported", "tojson indent other than a small non-negative integer is not supported");
            o.indent = static_cast<int>(ind->as_int());
        }
        std::string sep1, sep2;
        if (const Value* sp = b->get(2); sp && sp->kind != VK::none) {
            auto parts = iterate(*sp);
            if (!parts) return std::unexpected(parts.error());
            if (parts->size() != 2) return err("value", std::format("not enough values to unpack (expected 2, got {})", parts->size()));
            if ((*parts)[0].kind != VK::string || (*parts)[1].kind != VK::string)
                return err("type", "tojson separators must be strings");
            sep1 = (*parts)[0].sv();
            sep2 = (*parts)[1].sv();
            o.separators = std::pair<std::string_view, std::string_view>(sep1, sep2);
        }
        o.sort_keys = b->get(3) && truthy(*b->get(3));
        if (o.sort_keys) {
            // Python sorts the original keys: non-string keys would sort numerically (or fail); not supported
            std::function<bool(const Value&, int)> has_nonstr = [&](const Value& v, int d) -> bool {
                if (d > 200) return false;
                if (v.kind == VK::dict) {
                    for (const auto& [k, x] : v.dict()->entries) {
                        if (k.kind != VK::string || has_nonstr(x, d + 1)) return true;
                    }
                }
                if (v.kind == VK::list || v.kind == VK::tuple) {
                    for (const auto& x : v.items()) {
                        if (has_nonstr(x, d + 1)) return true;
                    }
                }
                return false;
            };
            if (has_nonstr(value, 0)) return err("unsupported", "tojson(sort_keys=true) with non-string keys is not supported");
        }
        auto j = to_json(value);
        if (!j) return std::unexpected(j.error());
        return string_result(python_json_dumps(*j, o));
    }
    return err("assertion", std::format("No filter named '{}'.", name));
}

// ================================================================================================== tests

R<bool> Interp::call_test(std::string_view name, const Value& value, Args args) {
    if (auto st = tick(); !st) return std::unexpected(st.error());
    auto one = [&]() -> R<Value> {
        auto b = bind(std::string(name), args, {"other"}, 1);
        if (!b) return std::unexpected(b.error());
        return *b->get(0);
    };
    auto none_args = [&]() -> St {
        if (!args.pos.empty() || !args.kw.empty())
            return err("type", std::format("test_{}() takes 1 positional argument but {} were given", name, 1 + args.pos.size()));
        return {};
    };
    if (name == "defined" || name == "undefined") {
        if (auto st = none_args(); !st) return std::unexpected(st.error());
        return (value.kind == VK::undefined) == (name == "undefined");
    }
    if (name == "none") { if (auto st = none_args(); !st) return std::unexpected(st.error()); return value.kind == VK::none; }
    if (name == "boolean") { if (auto st = none_args(); !st) return std::unexpected(st.error()); return value.kind == VK::boolean; }
    if (name == "false") { if (auto st = none_args(); !st) return std::unexpected(st.error()); return value.kind == VK::boolean && !value.b; }
    if (name == "true") { if (auto st = none_args(); !st) return std::unexpected(st.error()); return value.kind == VK::boolean && value.b; }
    if (name == "integer") { if (auto st = none_args(); !st) return std::unexpected(st.error()); return value.kind == VK::integer; }
    if (name == "float") { if (auto st = none_args(); !st) return std::unexpected(st.error()); return value.kind == VK::real; }
    if (name == "number") { if (auto st = none_args(); !st) return std::unexpected(st.error()); return value.is_num(); }
    if (name == "string") { if (auto st = none_args(); !st) return std::unexpected(st.error()); return value.kind == VK::string || value.kind == VK::markup; }
    if (name == "mapping") { if (auto st = none_args(); !st) return std::unexpected(st.error()); return value.kind == VK::dict; }
    if (name == "escaped") { if (auto st = none_args(); !st) return std::unexpected(st.error()); return value.kind == VK::markup; }
    if (name == "callable") {
        if (auto st = none_args(); !st) return std::unexpected(st.error());
        return value.kind == VK::macro || value.kind == VK::callable || value.kind == VK::joiner || value.kind == VK::loop ||
               value.kind == VK::undefined;
    }
    if (name == "sequence") {
        if (auto st = none_args(); !st) return std::unexpected(st.error());
        return value.kind == VK::string || value.kind == VK::markup || value.kind == VK::list || value.kind == VK::tuple ||
               value.kind == VK::dict || value.kind == VK::range || value.kind == VK::undefined;
    }
    if (name == "iterable") {
        if (auto st = none_args(); !st) return std::unexpected(st.error());
        return value.kind == VK::string || value.kind == VK::markup || value.kind == VK::list || value.kind == VK::tuple ||
               value.kind == VK::dict || value.kind == VK::range || value.kind == VK::view || value.kind == VK::iter ||
               value.kind == VK::undefined || value.kind == VK::loop;
    }
    if (name == "lower" || name == "upper") {
        if (auto st = none_args(); !st) return std::unexpected(st.error());
        auto s = to_str(value);
        if (!s) return std::unexpected(s.error());
        bool cased = false, ok = true;
        for (char32_t c : decode(*s)) {
            bool lo = py_islower_cp(c), up = py_isupper_cp(c);
            if (lo || up) cased = true;
            if (name == "lower" ? up : lo) ok = false;
        }
        return cased && ok;
    }
    if (name == "odd" || name == "even") {
        if (auto st = none_args(); !st) return std::unexpected(st.error());
        auto m = binop("%", value, Value::integer(2), false);
        if (!m) return std::unexpected(m.error());
        auto e = eq(*m, Value::integer(name == "odd" ? 1 : 0));
        return e;
    }
    if (name == "divisibleby") {
        auto o = one();
        if (!o) return std::unexpected(o.error());
        auto m = binop("%", value, *o, false);
        if (!m) return std::unexpected(m.error());
        return eq(*m, Value::integer(0));
    }
    if (name == "filter" || name == "test") {
        if (auto st = none_args(); !st) return std::unexpected(st.error());
        if (value.kind != VK::string) return false;
        return name == "filter" ? filter_exists(value.sv()) : test_exists(value.sv());
    }
    if (name == "sameas") {
        auto o = one();
        if (!o) return std::unexpected(o.error());
        const Value& b = *o;
        if (value.kind == VK::none || b.kind == VK::none) return value.kind == b.kind;
        if (value.kind == VK::boolean || b.kind == VK::boolean) return value.kind == b.kind && value.b == b.b;
        if (value.kind == VK::undefined || b.kind == VK::undefined) return false;
        if (value.kind == VK::integer && b.kind == VK::integer && value.i >= -5 && value.i <= 256) return value.i == b.i;
        if (value.kind == VK::integer || value.kind == VK::real || value.kind == VK::string)
            return err("unsupported", "the sameas test on numbers and strings depends on Python object identity; not supported");
        return value.p == b.p;
    }
    if (name == "in") {
        auto o = one();
        if (!o) return std::unexpected(o.error());
        return contains(*o, value);
    }
    if (name == "==" || name == "eq" || name == "equalto" || name == "!=" || name == "ne") {
        auto o = one();
        if (!o) return std::unexpected(o.error());
        auto e = eq(value, *o);
        if (!e) return e;
        return (name == "!=" || name == "ne") ? !*e : *e;
    }
    std::string_view op;
    if (name == ">" || name == "gt" || name == "greaterthan") op = ">";
    else if (name == ">=" || name == "ge") op = ">=";
    else if (name == "<" || name == "lt" || name == "lessthan") op = "<";
    else if (name == "<=" || name == "le") op = "<=";
    if (!op.empty()) {
        auto o = one();
        if (!o) return std::unexpected(o.error());
        auto c = compare(value, *o, op);
        if (!c) return std::unexpected(c.error());
        if (*c == 2) return false;
        if (op == ">") return *c > 0;
        if (op == ">=") return *c >= 0;
        if (op == "<") return *c < 0;
        return *c <= 0;
    }
    return err("runtime", std::format("No test named '{}'.", name));
}

// ================================================================================================== methods

R<std::optional<Value>> Interp::method_of(const Value& obj, std::string_view attr) {
    auto unsafe = [&]() -> R<std::optional<Value>> {
        return std::optional<Value>(Value::undefined(std::string(attr),
                                                     std::format("access to attribute '{}' of '{}' object is unsafe.", attr, type_name(obj)),
                                                     object_type_repr(obj), true, true));
    };
    auto unsupported = [&]() -> R<std::optional<Value>> {
        return err("unsupported", std::format("the {}.{} attribute is not supported", type_name(obj), attr));
    };
    auto bound = [&](std::string prefix) -> R<std::optional<Value>> {
        return std::optional<Value>(callable(prefix + "." + std::string(attr), obj));
    };
    switch (obj.kind) {
        case VK::string: {
            static constexpr std::string_view impl[] = {
                "capitalize", "center", "count", "endswith", "find", "format", "format_map", "index", "isalnum",
                "isalpha", "isascii", "isdecimal", "isdigit", "islower", "isprintable", "isspace", "istitle",
                "isupper", "join", "ljust", "lower", "lstrip", "partition", "removeprefix", "removesuffix", "replace",
                "rfind", "rindex", "rjust", "rpartition", "rsplit", "rstrip", "split", "splitlines", "startswith",
                "strip", "title", "upper", "zfill", "expandtabs", "swapcase", "casefold", "isnumeric", "isidentifier"};
            static constexpr std::string_view other[] = {"encode", "maketrans", "translate"};
            if (std::find(std::begin(impl), std::end(impl), attr) != std::end(impl)) return bound("str");
            if (std::find(std::begin(other), std::end(other), attr) != std::end(other)) return unsupported();
            return std::optional<Value>();
        }
        case VK::markup: {
            static constexpr std::string_view names[] = {
                "capitalize", "center", "count", "endswith", "find", "format", "format_map", "index", "isalnum",
                "isalpha", "isascii", "isdecimal", "isdigit", "islower", "isprintable", "isspace", "istitle",
                "isupper", "join", "ljust", "lower", "lstrip", "partition", "removeprefix", "removesuffix", "replace",
                "rfind", "rindex", "rjust", "rpartition", "rsplit", "rstrip", "split", "splitlines", "startswith",
                "strip", "title", "upper", "zfill", "expandtabs", "swapcase", "casefold", "isnumeric", "isidentifier",
                "encode", "maketrans", "translate", "escape", "unescape", "striptags"};
            if (std::find(std::begin(names), std::end(names), attr) != std::end(names)) return unsupported();
            return std::optional<Value>();
        }
        case VK::list: case VK::tuple: {
            if (attr == "index" || attr == "count") return bound("list");
            if (obj.kind == VK::list) {
                if (attr == "copy") return bound("list");
                static constexpr std::string_view mut[] = {"append", "clear", "pop", "reverse", "insert", "sort", "extend", "remove"};
                if (std::find(std::begin(mut), std::end(mut), attr) != std::end(mut)) return unsafe();
            }
            if (obj.listdata() && obj.listdata()->type_name == "_GroupTuple") {
                if (attr == "grouper") return std::optional<Value>(obj.items()[0]);
                if (attr == "list") return std::optional<Value>(obj.items()[1]);
            }
            return std::optional<Value>();
        }
        case VK::dict: {
            if (attr == "items" || attr == "keys" || attr == "values" || attr == "get" || attr == "copy") return bound("dict");
            static constexpr std::string_view mut[] = {"clear", "pop", "popitem", "setdefault", "update"};
            if (std::find(std::begin(mut), std::end(mut), attr) != std::end(mut)) return unsafe();
            if (attr == "fromkeys") return unsupported();
            return std::optional<Value>();
        }
        case VK::range: {
            const RangeData* r = obj.range();
            if (attr == "start") return std::optional<Value>(Value::integer(r->start));
            if (attr == "stop") return std::optional<Value>(Value::integer(r->stop));
            if (attr == "step") return std::optional<Value>(Value::integer(r->step));
            if (attr == "index" || attr == "count") return bound("list");
            return std::optional<Value>();
        }
        case VK::view: {
            if (attr == "mapping" || attr == "isdisjoint") return unsupported();
            return std::optional<Value>();
        }
        case VK::cycler: {
            if (attr == "next" || attr == "reset") return bound("cycler");
            if (attr == "current") {
                auto* c = obj.fn();
                return std::optional<Value>(c && c->cycler && !c->cycler->items.empty() ? c->cycler->items[c->cycler->pos] : Value::none());
            }
            if (attr == "items") {
                auto* c = obj.fn();
                return std::optional<Value>(Value::list(c && c->cycler ? c->cycler->items : List{}));
            }
            return std::optional<Value>();
        }
        case VK::integer: case VK::boolean: case VK::real: {
            if (attr == "real" || attr == "numerator") return std::optional<Value>(obj.kind == VK::real ? obj : Value::integer(obj.as_int()));
            if (attr == "imag") return std::optional<Value>(obj.kind == VK::real ? Value::real(0.0) : Value::integer(0));
            if (attr == "denominator" && obj.kind != VK::real) return std::optional<Value>(Value::integer(1));
            static constexpr std::string_view names[] = {"real", "imag", "numerator", "denominator", "conjugate", "bit_length",
                                                         "bit_count", "to_bytes", "from_bytes", "as_integer_ratio",
                                                         "is_integer", "hex", "fromhex"};
            if (std::find(std::begin(names), std::end(names), attr) != std::end(names)) return unsupported();
            return std::optional<Value>();
        }
        case VK::macro: {
            static constexpr std::string_view names[] = {"name", "arguments", "catch_kwargs", "catch_varargs", "caller"};
            if (std::find(std::begin(names), std::end(names), attr) != std::end(names)) return unsupported();
            return std::optional<Value>();
        }
        case VK::callable:
            if (!attr.starts_with("_") && obj.fn() && obj.fn()->self.kind == VK::undefined)
                return err("unsupported", std::format("attributes of {} are not supported", obj.fn()->name));
            return std::optional<Value>();
        default: return std::optional<Value>();
    }
}

// ================================================================================================== builtin calls

R<Value> Interp::call_builtin(const CallableData& fn, Args args) {
    if (auto st = tick(); !st) return std::unexpected(st.error());
    const std::string& name = fn.name;
    const Value& self = fn.self;
    auto string_result = [&](std::string s) -> R<Value> {
        if (auto st = check_string(s.size()); !st) return std::unexpected(st.error());
        return Value::str(std::move(s));
    };
    // ---------------------------------------------------------------------------------------- globals
    if (name == "range") {
        if (!args.kw.empty()) return err("type", "range() takes no keyword arguments");
        if (args.pos.empty()) return err("type", "range expected at least 1 argument, got 0");
        if (args.pos.size() > 3) return err("type", std::format("range expected at most 3 arguments, got {}", args.pos.size()));
        for (auto& a : args.pos) {
            if (a.kind == VK::undefined) return err("type", "'Undefined' object cannot be interpreted as an integer");
            if (!a.is_int()) return err("type", std::format("'{}' object cannot be interpreted as an integer", type_name(a)));
        }
        RangeData r;
        if (args.pos.size() == 1) {
            r.stop = args.pos[0].as_int();
        } else {
            r.start = args.pos[0].as_int();
            r.stop = args.pos[1].as_int();
            if (args.pos.size() == 3) r.step = args.pos[2].as_int();
        }
        if (r.step == 0) return err("value", "range() arg 3 must not be zero");
        double n = 0;
        if (r.step > 0 && r.start < r.stop) n = std::ceil((static_cast<double>(r.stop) - static_cast<double>(r.start)) / static_cast<double>(r.step));
        if (r.step < 0 && r.start > r.stop) n = std::ceil((static_cast<double>(r.start) - static_cast<double>(r.stop)) / static_cast<double>(-r.step));
        if (opt.bounded) {
            if (std::getenv("NP05_MUT") != nullptr && (n > static_cast<double>(opt.limits.big_number))) return err("security", "a range in the template is too long");
        } else if (n > static_cast<double>(kSandboxMaxRange)) {
            return err("overflow", "Range too big. The sandbox blocks ranges larger than MAX_RANGE (100000).");
        }
        Value v;
        v.kind = VK::range;
        v.p = std::make_shared<const RangeData>(r);
        return v;
    }
    if (name == "dict" || name == "namespace") {
        std::vector<std::pair<Value, Value>> entries;
        if (args.pos.size() > 1) return err("type", std::format("dict expected at most 1 argument, got {}", args.pos.size()));
        if (args.pos.size() == 1) {
            const Value& src = args.pos[0];
            if (src.kind == VK::dict) {
                entries = src.dict()->entries;
            } else {
                auto items = iterate(src);
                if (!items) return std::unexpected(items.error());
                for (std::size_t k = 0; k < items->size(); ++k) {
                    auto pair = iterate((*items)[k]);
                    if (!pair) return err("type", std::format("cannot convert dictionary update sequence element #{} to a sequence", k));
                    if (pair->size() != 2)
                        return err("value", std::format("dictionary update sequence element #{} has length {}; 2 is required", k, pair->size()));
                    if ((*pair)[0].kind == VK::list || (*pair)[0].kind == VK::dict)
                        return err("type", std::format("unhashable type: '{}'", type_name((*pair)[0])));
                    entries.emplace_back((*pair)[0], (*pair)[1]);
                }
            }
        }
        for (auto& [k, v] : args.kw) entries.emplace_back(Value::str(k), v);
        if (name == "dict") {
            // non-string keys: replace equal keys in place
            std::vector<std::pair<Value, Value>> merged;
            for (auto& [k, v] : entries) {
                bool done = false;
                if (k.kind != VK::string) {
                    for (auto& [k2, v2] : merged) {
                        auto e = eq(k2, k);
                        if (!e) return std::unexpected(e.error());
                        if (*e) {
                            v2 = v;
                            done = true;
                            break;
                        }
                    }
                }
                if (!done) merged.emplace_back(k, v);
            }
            return make_dict(std::move(merged));
        }
        auto ns = std::make_shared<NamespaceData>();
        track(ns);
        for (auto& [k, v] : entries) {
            if (k.kind != VK::string) return err("unsupported", "namespace() with non-string keys is not supported");
            if (v.nest > kMaxValueNesting) return err("limit", "Template error: nested too deeply.");
            if (opt.namespace_refuses_underscore && k.sv().starts_with("_"))
                return err("security", std::format("Chat templates cannot store underscore-prefixed attributes on a namespace, but got {}. Please rename the attribute.",
                                                   py_str_repr(k.sv())));
            if (Value* x = ns->find(k.sv())) *x = v;
            else ns->attrs.emplace_back(k.sv(), v);
        }
        Value v;
        v.kind = VK::ns;
        v.p = std::move(ns);
        return v;
    }
    if (name == "cycler") {
        if (!args.kw.empty()) return err("type", "Cycler.__init__() got an unexpected keyword argument");
        if (args.pos.empty()) return err("runtime_error", "at least one item has to be provided");
        auto c = std::make_shared<CallableData>();
        c->name = "cycler";
        c->cycler = std::make_shared<CyclerData>(CyclerData{args.pos, 0});
        Value v;
        v.kind = VK::cycler;
        v.p = std::move(c);
        return v;
    }
    if (name == "joiner") {
        if (self.kind == VK::joiner) {
            if (!args.pos.empty() || !args.kw.empty()) return err("type", "Joiner.__call__() takes 1 positional argument");
            auto* j = self.fn()->joiner.get();
            if (!j->second) {
                j->second = true;
                return Value::str("");
            }
            return Value::str(j->first);
        }
        auto b = bind("Joiner.__init__", args, {"sep"}, 0);
        if (!b) return std::unexpected(b.error());
        auto c = std::make_shared<CallableData>();
        c->name = "joiner";
        std::string sep = ", ";
        if (b->get(0)) {
            auto s = to_str(*b->get(0));
            if (!s) return std::unexpected(s.error());
            sep = *s;
        }
        c->joiner = std::make_shared<std::pair<std::string, bool>>(sep, false);
        Value v;
        v.kind = VK::joiner;
        v.p = std::move(c);
        return v;
    }
    if (name == "lipsum") return err("unsupported", "lipsum() produces random text; not supported");
    if (name == "raise_exception") {
        auto b = bind("raise_exception", args, {"msg"}, 1);
        if (!b) return std::unexpected(b.error());
        auto s = to_str(*b->get(0));
        if (!s) return std::unexpected(s.error());
        return err("raised", *s);
    }
    if (name == "strftime_now") {
        auto b = bind("<lambda>", args, {"fmt"}, 1);
        if (!b) return std::unexpected(b.error());
        auto s = to_str(*b->get(0));
        if (!s) return std::unexpected(s.error());
        std::u32string cps = decode(*s);
        if (cps.size() > kStrftimeFormatChars) cps.resize(kStrftimeFormatChars);
        std::string fmt = encode(cps);
        if (opt.strftime_now) return string_result(opt.strftime_now(fmt));
        if (fmt.find('\0') != std::string::npos) return err("value", "embedded null character");
#if ASTRALA_WINDOWS
        if (!ucrt_strftime_format_ok(fmt)) return err("value", "Invalid format string");
        std::time_t now = std::time(nullptr);
        std::tm tm{};
        (void)localtime_s(&tm, &now);
#else
        std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_r(&now, &tm);
#endif
        std::string buf(4096, '\0');
        std::size_t n = std::strftime(buf.data(), buf.size(), fmt.c_str(), &tm);
        buf.resize(n);
        return string_result(std::move(buf));
    }
    // ---------------------------------------------------------------------------------------- loop helpers
    if (name == "loop.cycle") {
        LoopData* l = self.loop();
        if (args.pos.empty()) return err("type", "no items for cycling given");
        return args.pos[l->index0 % args.pos.size()];
    }
    if (name == "loop.changed") {
        LoopData* l = self.loop();
        bool changed = !l->has_last_changed;
        if (!changed) {
            if (l->last_changed.size() != args.pos.size()) changed = true;
            for (std::size_t k = 0; !changed && k < args.pos.size(); ++k) {
                auto e = eq(l->last_changed[k], args.pos[k]);
                if (!e) return std::unexpected(e.error());
                changed = !*e;
            }
        }
        if (changed) {
            l->last_changed = args.pos;
            l->has_last_changed = true;
        }
        return Value::boolean(changed);
    }
    if (name == "cycler.next") {
        auto* c = self.fn()->cycler.get();
        Value v = c->items[c->pos];
        c->pos = (c->pos + 1) % c->items.size();
        return v;
    }
    if (name == "cycler.reset") {
        self.fn()->cycler->pos = 0;
        return Value::none();
    }
    // ---------------------------------------------------------------------------------------- dict methods
    if (name.starts_with("dict.")) {
        const DictData* d = self.dict();
        std::string_view m = std::string_view(name).substr(5);
        if (m == "items" || m == "keys" || m == "values") {
            if (!args.pos.empty() || !args.kw.empty()) return err("type", std::format("dict.{}() takes no arguments ({} given)", m, args.pos.size()));
            List out;
            for (const auto& [k, v] : d->entries) {
                if (m == "items") out.push_back(Value::tuple({k, v}));
                else out.push_back(m == "keys" ? k : v);
            }
            return Value::view(std::move(out), std::string("dict_") + std::string(m));
        }
        if (m == "copy") return self;
        if (m == "get") {
            if (!args.kw.empty()) return err("type", "dict.get() takes no keyword arguments");
            if (args.pos.empty() || args.pos.size() > 2) return err("type", std::format("get expected at least 1 argument, got {}", args.pos.size()));
            const Value& key = args.pos[0];
            if (key.kind == VK::list || key.kind == VK::dict || key.kind == VK::ns)
                return err("type", std::format("unhashable type: '{}'", type_name(key)));
            if (key.kind == VK::string) {
                if (const Value* v = d->find_str(key.sv())) return *v;
            } else {
                for (const auto& [k, v] : d->entries) {
                    auto e = eq(k, key);
                    if (!e) return std::unexpected(e.error());
                    if (*e) return v;
                }
            }
            return args.pos.size() > 1 ? args.pos[1] : Value::none();
        }
    }
    // ---------------------------------------------------------------------------------------- list / tuple / range
    if (name == "list.copy") return Value::list(self.items());
    if (name == "list.index" || name == "list.count") {
        if (!args.kw.empty()) return err("type", std::format("{}() takes no keyword arguments", name.substr(5)));
        auto items = iterate(self);
        if (!items) return std::unexpected(items.error());
        if (args.pos.empty()) return err("type", std::format("{} expected at least 1 argument, got 0", name.substr(5)));
        if (name == "list.count") {
            std::int64_t n = 0;
            for (auto& x : *items) {
                auto e = eq(x, args.pos[0]);
                if (!e) return std::unexpected(e.error());
                n += *e ? 1 : 0;
            }
            return Value::integer(n);
        }
        std::int64_t len = static_cast<std::int64_t>(items->size()), a = 0, b = len;
        sub_bounds(len, args.pos.size() > 1 ? &args.pos[1] : nullptr, args.pos.size() > 2 ? &args.pos[2] : nullptr, a, b);
        for (std::int64_t k = a; k < b; ++k) {
            auto e = eq((*items)[static_cast<std::size_t>(k)], args.pos[0]);
            if (!e) return std::unexpected(e.error());
            if (*e) return Value::integer(k);
        }
        if (self.kind == VK::tuple) return err("value", "tuple.index(x): x not in tuple");
        auto r = repr(args.pos[0]);
        return err("value", std::format("{} is not in list", r ? *r : "?"));
    }
    // ---------------------------------------------------------------------------------------- str methods
    if (!name.starts_with("str.")) return err("unsupported", std::format("calling {} is not supported", name));
    std::string_view m = std::string_view(name).substr(4);
    const std::string& s = self.sv();
    std::u32string cps;
    auto u = [&]() -> const std::u32string& {
        if (cps.empty() && !s.empty()) cps = decode(s);
        return cps;
    };
    auto str_arg = [&](const Value* v, std::string_view what) -> R<std::string> {
        if (!v) return err("type", std::format("{} missing argument", what));
        if (v->kind != VK::string) return err("type", std::format("must be str, not {}", type_name(*v)));
        return v->sv();
    };
    auto opt_chars = [&](const Value* v, std::string_view what) -> R<std::optional<std::u32string>> {
        if (!v || v->kind == VK::none) return std::optional<std::u32string>();
        if (v->kind != VK::string) return err("type", std::format("{} arg must be None or str", what));
        return std::optional<std::u32string>(decode(v->sv()));
    };
    if (m == "strip" || m == "lstrip" || m == "rstrip") {
        auto b = bind(std::string(m), args, {"chars"}, 0);
        if (!b) return std::unexpected(b.error());
        auto chars = opt_chars(b->get(0), m);
        if (!chars) return std::unexpected(chars.error());
        return Value::str(encode(strip_set(u(), *chars ? &**chars : nullptr, m != "rstrip", m != "lstrip")));
    }
    if (m == "upper") return string_result(py_upper(s));
    if (m == "lower") return string_result(py_lower(s));
    if (m == "casefold") {
        if (!is_ascii(s)) return err("unsupported", "str.casefold() on non-ASCII text is not supported");
        return Value::str(py_lower(s));
    }
    if (m == "swapcase") {
        std::string out;
        for (char32_t c : u()) {
            std::string one;
            append_cp(one, c);
            out += py_isupper_cp(c) ? py_lower(one) : py_islower_cp(c) ? py_upper(one) : one;
        }
        return string_result(std::move(out));
    }
    if (m == "capitalize") {
        if (u().empty()) return Value::str("");
        return string_result(py_titlecase_cp(u()[0]) + py_lower(encode(std::u32string_view(u()).substr(1))));
    }
    if (m == "title") {
        std::string out;
        bool prev_cased = false;
        const std::u32string& t = u();
        for (std::size_t k = 0; k < t.size(); ++k) {
            char32_t c = t[k];
            bool cased = py_islower_cp(c) || py_isupper_cp(c);
            std::string one;
            append_cp(one, c);
            // Python's final-sigma rule: capital sigma after a cased letter and not before one lowers to U+03C2
            bool final_sigma = c == 0x03A3 && prev_cased && !(k + 1 < t.size() && (py_islower_cp(t[k + 1]) || py_isupper_cp(t[k + 1])));
            if (cased && final_sigma) out += "\u03c2";
            else if (cased) out += prev_cased ? py_lower(one) : py_titlecase_cp(c);
            else out += one;
            prev_cased = cased;
        }
        return string_result(std::move(out));
    }
    if (m == "split" || m == "rsplit") {
        auto b = bind(std::string(m), args, {"sep", "maxsplit"}, 0);
        if (!b) return std::unexpected(b.error());
        const Value* sepv = b->get(0);
        std::int64_t maxsplit = -1;
        if (const Value* ms = b->get(1)) {
            if (!ms->is_int()) return err("type", std::format("'{}' object cannot be interpreted as an integer", type_name(*ms)));
            maxsplit = ms->as_int();
        }
        List out;
        const std::u32string& t = u();
        bool rev = m == "rsplit";
        if (!sepv || sepv->kind == VK::none) {
            std::vector<std::u32string> parts;
            if (!rev) {
                std::size_t i = 0;
                std::int64_t splits = 0;
                while (true) {
                    while (i < t.size() && py_isspace(t[i])) ++i;
                    if (i >= t.size()) break;
                    if (maxsplit >= 0 && splits >= maxsplit) {
                        std::size_t e = t.size();
                        while (e > i && py_isspace(t[e - 1])) --e;
                        parts.push_back(t.substr(i, e - i));
                        break;
                    }
                    std::size_t j = i;
                    while (j < t.size() && !py_isspace(t[j])) ++j;
                    parts.push_back(t.substr(i, j - i));
                    ++splits;
                    i = j;
                }
            } else {
                std::size_t i = t.size();
                std::int64_t splits = 0;
                while (true) {
                    while (i > 0 && py_isspace(t[i - 1])) --i;
                    if (i == 0) break;
                    if (maxsplit >= 0 && splits >= maxsplit) {
                        std::size_t a = 0;
                        while (a < i && py_isspace(t[a])) ++a;
                        parts.push_back(t.substr(a, i - a));
                        break;
                    }
                    std::size_t j = i;
                    while (j > 0 && !py_isspace(t[j - 1])) --j;
                    parts.push_back(t.substr(j, i - j));
                    ++splits;
                    i = j;
                }
                std::reverse(parts.begin(), parts.end());
            }
            for (auto& p : parts) out.push_back(Value::str(encode(p)));
            if (auto st = charge(out.size() * sizeof(Value)); !st) return std::unexpected(st.error());
            return Value::list(std::move(out));
        }
        if (sepv->kind != VK::string) return err("type", std::format("must be str or None, not {}", type_name(*sepv)));
        std::u32string sep = decode(sepv->sv());
        if (sep.empty()) return err("value", "empty separator");
        std::vector<std::u32string> parts;
        if (!rev) {
            std::size_t i = 0;
            std::int64_t splits = 0;
            while (true) {
                std::size_t f = (maxsplit >= 0 && splits >= maxsplit) ? std::u32string::npos : t.find(sep, i);
                if (f == std::u32string::npos) {
                    parts.push_back(t.substr(i));
                    break;
                }
                parts.push_back(t.substr(i, f - i));
                i = f + sep.size();
                ++splits;
                if (auto st = tick(); !st) return std::unexpected(st.error());
            }
        } else {
            std::size_t end = t.size();
            std::int64_t splits = 0;
            while (true) {
                std::size_t f = std::u32string::npos;
                if (!(maxsplit >= 0 && splits >= maxsplit) && end >= sep.size()) f = t.rfind(sep, end - sep.size());
                if (f == std::u32string::npos) {
                    parts.push_back(t.substr(0, end));
                    break;
                }
                parts.push_back(t.substr(f + sep.size(), end - f - sep.size()));
                end = f;
                ++splits;
                if (auto st = tick(); !st) return std::unexpected(st.error());
            }
            std::reverse(parts.begin(), parts.end());
        }
        for (auto& p : parts) out.push_back(Value::str(encode(p)));
        if (auto st = charge(out.size() * sizeof(Value)); !st) return std::unexpected(st.error());
        return Value::list(std::move(out));
    }
    if (m == "splitlines") {
        auto b = bind("splitlines", args, {"keepends"}, 0);
        if (!b) return std::unexpected(b.error());
        bool keep = b->get(0) && truthy(*b->get(0));
        List out;
        for (auto& p : splitlines(u(), keep)) out.push_back(Value::str(encode(p)));
        return Value::list(std::move(out));
    }
    if (m == "startswith" || m == "endswith") {
        if (!args.kw.empty()) return err("type", std::format("{}() takes no keyword arguments", m));
        if (args.pos.empty() || args.pos.size() > 3) return err("type", std::format("{}() takes at least 1 argument", m));
        std::vector<std::u32string> needles;
        const Value& p = args.pos[0];
        if (p.kind == VK::string) {
            needles.push_back(decode(p.sv()));
        } else if (p.kind == VK::tuple) {
            for (auto& x : p.items()) {
                if (x.kind != VK::string) return err("type", std::format("tuple for {} must only contain str, not {}", m, type_name(x)));
                needles.push_back(decode(x.sv()));
            }
        } else {
            return err("type", std::format("{} first arg must be str or a tuple of str, not {}", m, type_name(p)));
        }
        const std::u32string& t = u();
        std::int64_t n = static_cast<std::int64_t>(t.size()), a = 0, b = n;
        sub_bounds(n, args.pos.size() > 1 ? &args.pos[1] : nullptr, args.pos.size() > 2 ? &args.pos[2] : nullptr, a, b);
        for (auto& nd : needles) {
            std::int64_t len = static_cast<std::int64_t>(nd.size());
            if (b - a < len) continue;
            if (a > n) continue;
            std::u32string_view w(t.data() + a, static_cast<std::size_t>(b - a));
            if (m == "startswith" ? w.starts_with(nd) : w.ends_with(nd)) return Value::boolean(true);
        }
        return Value::boolean(false);
    }
    if (m == "replace") {
        auto b = bind("replace", args, {"old", "new", "count"}, 2);
        if (!b) return std::unexpected(b.error());
        auto o = str_arg(b->get(0), "replace");
        auto nw = str_arg(b->get(1), "replace");
        if (!o || !nw) return std::unexpected(!o ? o.error() : nw.error());
        std::int64_t count = int_or(b->get(2), -1);
        std::u32string old = decode(*o);
        std::string out;
        if (old.empty()) {
            std::int64_t done = 0;
            const std::u32string& t = u();
            for (std::size_t k = 0; k <= t.size(); ++k) {
                if (count < 0 || done < count) {
                    out += *nw;
                    ++done;
                }
                if (k < t.size()) append_cp(out, t[k]);
                if (out.size() > 64 * 1024 * 1024) return err("limit", "Template error: it needs too much memory.");
            }
            return string_result(std::move(out));
        }
        std::size_t i = 0;
        std::int64_t done = 0;
        std::string_view hay = s;
        while (true) {
            std::size_t f = (count >= 0 && done >= count) ? std::string_view::npos : hay.find(*o, i);
            if (f == std::string_view::npos) {
                out.append(hay.substr(i));
                break;
            }
            out.append(hay.substr(i, f - i));
            out += *nw;
            i = f + o->size();
            ++done;
            if (out.size() > 64 * 1024 * 1024) return err("limit", "Template error: it needs too much memory.");
        }
        return string_result(std::move(out));
    }
    if (m == "find" || m == "rfind" || m == "index" || m == "rindex" || m == "count") {
        if (!args.kw.empty()) return err("type", std::format("{}() takes no keyword arguments", m));
        if (args.pos.empty() || args.pos.size() > 3) return err("type", std::format("{}() takes at least 1 argument", m));
        if (args.pos[0].kind != VK::string) return err("type", std::format("must be str, not {}", type_name(args.pos[0])));
        std::u32string nd = decode(args.pos[0].sv());
        const std::u32string& t = u();
        std::int64_t n = static_cast<std::int64_t>(t.size()), a = 0, b = n;
        for (std::size_t k = 1; k < args.pos.size(); ++k) {
            if (!(args.pos[k].is_int() || args.pos[k].kind == VK::none))
                return err("type", "slice indices must be integers or None or have an __index__ method");
        }
        // start may exceed len: find returns -1 then (except empty needle at exactly len)
        std::int64_t raw_start = args.pos.size() > 1 && args.pos[1].is_int() ? args.pos[1].as_int() : 0;
        sub_bounds(n, args.pos.size() > 1 ? &args.pos[1] : nullptr, args.pos.size() > 2 ? &args.pos[2] : nullptr, a, b);
        if (raw_start > n) a = n + 1;
        if (m == "count") {
            if (a > b) return Value::integer(0);
            if (nd.empty()) return Value::integer(b - a + 1);
            std::int64_t c = 0;
            std::int64_t i = a;
            while (true) {
                std::int64_t f = u32find(t, nd, i, b, false);
                if (f < 0) break;
                ++c;
                i = f + static_cast<std::int64_t>(nd.size());
            }
            return Value::integer(c);
        }
        std::int64_t r = a > n ? -1 : u32find(t, nd, a, b, m == "rfind" || m == "rindex");
        if (r < 0 && (m == "index" || m == "rindex")) return err("value", "substring not found");
        return Value::integer(r);
    }
    if (m == "join") {
        auto b = bind("join", args, {"iterable"}, 1);
        if (!b) return std::unexpected(b.error());
        auto items = iterate(*b->get(0));
        if (!items) return err("type", "can only join an iterable");
        std::string out;
        for (std::size_t k = 0; k < items->size(); ++k) {
            const Value& x = (*items)[k];
            if (x.kind != VK::string) return err("type", std::format("sequence item {}: expected str instance, {} found", k, type_name(x)));
            if (k) out += s;
            out += x.sv();
            if (auto st = check_string(out.size()); !st) return std::unexpected(st.error());
        }
        return string_result(std::move(out));
    }
    if (m == "center" || m == "ljust" || m == "rjust") {
        if (!args.kw.empty()) return err("type", std::format("{}() takes no keyword arguments", m));
        if (args.pos.empty() || args.pos.size() > 2) return err("type", std::format("{}() takes at least 1 argument", m));
        if (!args.pos[0].is_int()) return err("type", std::format("'{}' object cannot be interpreted as an integer", type_name(args.pos[0])));
        std::int64_t width = args.pos[0].as_int();
        std::u32string fill = U" ";
        if (args.pos.size() > 1) {
            if (args.pos[1].kind != VK::string) return err("type", std::format("{}() argument 2 must be str, not {}", m, type_name(args.pos[1])));
            fill = decode(args.pos[1].sv());
            if (fill.size() != 1) return err("type", "The fill character must be exactly one character long");
        }
        std::int64_t len = static_cast<std::int64_t>(u().size());
        if (width <= len) return self;
        if (width > kMaxFormatWidth) return err("limit", "Template error: it needs too much memory.");
        std::int64_t marg = width - len, left = 0;
        if (m == "center") left = marg / 2 + (marg & width & 1);
        else if (m == "rjust") left = marg;
        std::u32string out(static_cast<std::size_t>(left), fill[0]);
        out += u();
        out.append(static_cast<std::size_t>(marg - left), fill[0]);
        return string_result(encode(out));
    }
    if (m == "zfill") {
        auto b = bind("zfill", args, {"width"}, 1);
        if (!b) return std::unexpected(b.error());
        if (!b->get(0)->is_int()) return err("type", std::format("'{}' object cannot be interpreted as an integer", type_name(*b->get(0))));
        std::int64_t width = b->get(0)->as_int();
        std::int64_t len = static_cast<std::int64_t>(u().size());
        if (width <= len) return self;
        if (width > kMaxFormatWidth) return err("limit", "Template error: it needs too much memory.");
        std::u32string t = u();
        std::u32string pfx;
        if (!t.empty() && (t[0] == '+' || t[0] == '-')) {
            pfx = t.substr(0, 1);
            t = t.substr(1);
        }
        return string_result(encode(pfx + std::u32string(static_cast<std::size_t>(width - len), U'0') + t));
    }
    if (m == "partition" || m == "rpartition") {
        auto b = bind(std::string(m), args, {"sep"}, 1);
        if (!b) return std::unexpected(b.error());
        auto sp = str_arg(b->get(0), m);
        if (!sp) return std::unexpected(sp.error());
        if (sp->empty()) return err("value", "empty separator");
        std::size_t f = m == "partition" ? s.find(*sp) : s.rfind(*sp);
        if (f == std::string::npos) {
            if (m == "partition") return Value::tuple({self, Value::str(""), Value::str("")});
            return Value::tuple({Value::str(""), Value::str(""), self});
        }
        return Value::tuple({Value::str(s.substr(0, f)), Value::str(*sp), Value::str(s.substr(f + sp->size()))});
    }
    if (m == "removeprefix" || m == "removesuffix") {
        auto b = bind(std::string(m), args, {"prefix"}, 1);
        if (!b) return std::unexpected(b.error());
        auto p = str_arg(b->get(0), m);
        if (!p) return std::unexpected(p.error());
        if (m == "removeprefix" && std::string_view(s).starts_with(*p)) return Value::str(s.substr(p->size()));
        if (m == "removesuffix" && !p->empty() && std::string_view(s).ends_with(*p)) return Value::str(s.substr(0, s.size() - p->size()));
        return self;
    }
    if (m == "expandtabs") {
        auto b = bind("expandtabs", args, {"tabsize"}, 0);
        if (!b) return std::unexpected(b.error());
        std::int64_t ts = int_or(b->get(0), 8);
        std::string out;
        std::int64_t col = 0;
        for (char32_t c : u()) {
            if (c == '\t') {
                if (ts > 0) {
                    std::int64_t n = ts - (col % ts);
                    if (n > kMaxFormatWidth) return err("limit", "Template error: it needs too much memory.");
                    out.append(static_cast<std::size_t>(n), ' ');
                    col += n;
                }
            } else {
                append_cp(out, c);
                col = (c == '\n' || c == '\r') ? 0 : col + 1;
            }
            if (out.size() > 64 * 1024 * 1024) return err("limit", "Template error: it needs too much memory.");
        }
        return string_result(std::move(out));
    }
    if (m == "format" || m == "format_map") {
        Args fa;
        if (m == "format_map") {
            if (!args.kw.empty()) return err("type", "format_map() takes no keyword arguments");
            if (args.pos.size() != 1) return err("type", std::format("format_map() takes exactly one argument ({} given)", args.pos.size()));
            if (args.pos[0].kind != VK::dict) return err("unsupported", "format_map() with a non-dict mapping is not supported");
            for (const auto& [k, v] : args.pos[0].dict()->entries) {
                if (k.kind == VK::string) fa.kw.emplace_back(k.sv(), v);
            }
        } else {
            fa = std::move(args);
        }
        auto r = str_format(s, fa);
        if (!r) return std::unexpected(r.error());
        return string_result(std::move(*r));
    }
    // predicates
    auto all_of = [&](auto pred) {
        if (u().empty()) return false;
        for (char32_t c : u()) {
            if (!pred(c)) return false;
        }
        return true;
    };
    if (!args.pos.empty() || !args.kw.empty()) return err("type", std::format("str.{}() takes no arguments ({} given)", m, args.pos.size()));
    if (m == "isalnum") return Value::boolean(all_of(py_isalnum));
    if (m == "isalpha") return Value::boolean(all_of(py_isalpha));
    if (m == "isascii") return Value::boolean(is_ascii(s));
    if (m == "isdecimal") return Value::boolean(all_of(py_isdecimal));
    if (m == "isdigit") return Value::boolean(all_of(py_isdigit));
    if (m == "isnumeric") {
        if (!is_ascii(s)) return err("unsupported", "str.isnumeric() on non-ASCII text is not supported");
        return Value::boolean(all_of(py_isdigit));
    }
    if (m == "isspace") return Value::boolean(all_of(py_isspace));
    if (m == "isprintable") {
        for (char32_t c : u()) {
            if (!py_isprintable(c)) return Value::boolean(false);
        }
        return Value::boolean(true);
    }
    if (m == "isidentifier") {
        if (!is_ascii(s)) return err("unsupported", "str.isidentifier() on non-ASCII text is not supported");
        if (s.empty() || (s[0] >= '0' && s[0] <= '9')) return Value::boolean(false);
        return Value::boolean(std::all_of(s.begin(), s.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        }));
    }
    if (m == "islower" || m == "isupper") {
        bool cased = false;
        for (char32_t c : u()) {
            bool lo = py_islower_cp(c), up = py_isupper_cp(c);
            if (lo || up) cased = true;
            if (m == "islower" ? up : lo) return Value::boolean(false);
        }
        return Value::boolean(cased);
    }
    if (m == "istitle") {
        bool cased = false, prev = false;
        for (char32_t c : u()) {
            bool up = py_isupper_cp(c), lo = py_islower_cp(c);
            if (up) {
                if (prev) return Value::boolean(false);
                prev = cased = true;
            } else if (lo) {
                if (!prev) return Value::boolean(false);
                prev = cased = true;
            } else {
                prev = false;
            }
        }
        return Value::boolean(cased);
    }
    return err("unsupported", std::format("str.{}() is not supported", m));
}

// ================================================================================================== formatting

R<std::string> Interp::format_value(const Value& v, std::string_view spec) {
    if (v.kind == VK::undefined && !spec.empty()) return err("type", "unsupported format string passed to Undefined.__format__");
    if (spec.empty() && !(v.kind == VK::real || v.kind == VK::integer)) return to_str(v);
    switch (v.kind) {
        case VK::string: {
            auto sp = parse_spec(spec, "str");
            if (!sp) return std::unexpected(sp.error());
            if (sp->type != '\0' && sp->type != 's') return err("value", std::format("Unknown format code '{}' for object of type 'str'", sp->type));
            if (sp->sign) return err("value", "Sign not allowed in string format specifier");
            if (sp->alt) return err("value", "Alternate form (#) not allowed in string format specifier");
            if (sp->grouping) return err("value", "Cannot specify ',' with 's'.");
            if (sp->align == '=') return err("value", "'=' alignment not allowed in string format specifier");
            std::u32string t = decode(v.sv());
            if (sp->precision >= 0 && static_cast<std::size_t>(sp->precision) < t.size()) t.resize(static_cast<std::size_t>(sp->precision));
            return pad(*sp, "", encode(t), '<');
        }
        case VK::integer: case VK::boolean: {
            auto sp = parse_spec(spec, "int");
            if (!sp) return std::unexpected(sp.error());
            return format_int(v.as_int(), *sp);
        }
        case VK::real: {
            auto sp = parse_spec(spec, "float");
            if (!sp) return std::unexpected(sp.error());
            if (sp->type && std::string_view("eEfFgGn%").find(sp->type) == std::string_view::npos)
                return err("value", std::format("Unknown format code '{}' for object of type 'float'", sp->type));
            return format_float(v.d, *sp);
        }
        case VK::markup: return err("unsupported", "formatting Markup strings is not supported");
        default:
            return err("type", std::format("unsupported format string passed to {}.__format__", type_name(v)));
    }
}

R<std::string> Interp::str_format(std::string_view fmt, const Args& args) {
    std::string out;
    std::size_t auto_idx = 0;
    int mode = 0;   // 0 unknown, 1 auto, 2 manual
    std::function<R<std::string>(std::string_view, int)> render = [&](std::string_view f, int depth_now) -> R<std::string> {
        if (depth_now > 2) return err("value", "Max string recursion exceeded");
        std::string res;
        std::size_t i = 0;
        while (i < f.size()) {
            char c = f[i];
            if (c == '}') {
                if (i + 1 < f.size() && f[i + 1] == '}') {
                    res.push_back('}');
                    i += 2;
                    continue;
                }
                return err("value", "Single '}' encountered in format string");
            }
            if (c != '{') {
                res.push_back(c);
                ++i;
                continue;
            }
            if (i + 1 < f.size() && f[i + 1] == '{') {
                res.push_back('{');
                i += 2;
                continue;
            }
            // field: find the matching '}'
            std::size_t j = i + 1;
            int nest = 1;
            while (j < f.size()) {
                if (f[j] == '{') ++nest;
                else if (f[j] == '}') {
                    if (--nest == 0) break;
                }
                ++j;
            }
            if (j >= f.size()) return err("value", "expected '}' before end of string");
            std::string_view field = f.substr(i + 1, j - i - 1);
            i = j + 1;
            // split field_name ! conversion : spec (the name part ends at the first '!' or ':' outside brackets)
            std::size_t k = 0;
            bool in_br = false;
            while (k < field.size()) {
                if (field[k] == '[') in_br = true;
                else if (field[k] == ']') in_br = false;
                else if (!in_br && (field[k] == '!' || field[k] == ':')) break;
                ++k;
            }
            std::string_view fname = field.substr(0, k);
            char conv = '\0';
            std::string_view spec;
            if (k < field.size() && field[k] == '!') {
                if (k + 1 >= field.size()) return err("value", "end of string while looking for conversion specifier");
                conv = field[k + 1];
                k += 2;
                if (k < field.size() && field[k] != ':') return err("value", "expected ':' after conversion specifier");
            }
            if (k < field.size() && field[k] == ':') spec = field.substr(k + 1);
            // first part of the name
            std::size_t e = 0;
            while (e < fname.size() && fname[e] != '.' && fname[e] != '[') ++e;
            std::string_view first = fname.substr(0, e);
            Value obj;
            if (first.empty()) {
                if (mode == 2) return err("value", "cannot switch from manual field specification to automatic field numbering");
                mode = 1;
                std::size_t idx = auto_idx++;
                if (idx >= args.pos.size()) return err("index", std::format("Replacement index {} out of range for positional args tuple", idx));
                obj = args.pos[idx];
            } else if (std::all_of(first.begin(), first.end(), [](char ch) { return ch >= '0' && ch <= '9'; })) {
                if (mode == 1) return err("value", "cannot switch from automatic field numbering to manual field specification");
                mode = 2;
                std::size_t idx = 0;
                for (char ch : first) idx = idx * 10 + static_cast<std::size_t>(ch - '0');
                if (first.size() > 9 || idx >= args.pos.size())
                    return err("index", std::format("Replacement index {} out of range for positional args tuple", first));
                obj = args.pos[idx];
            } else {
                const Value* kv = args.kwarg(first);
                if (!kv) return err("key", py_str_repr(first));
                obj = *kv;
            }
            // .attr / [key] chain through the sandbox
            while (e < fname.size()) {
                if (fname[e] == '.') {
                    std::size_t s2 = ++e;
                    while (e < fname.size() && fname[e] != '.' && fname[e] != '[') ++e;
                    if (e == s2) return err("value", "Empty attribute in format string");
                    auto r = getattr(obj, fname.substr(s2, e - s2));
                    if (!r) return std::unexpected(r.error());
                    obj = std::move(*r);
                } else if (fname[e] == '[') {
                    std::size_t close = fname.find(']', e);
                    if (close == std::string_view::npos) return err("value", "Missing ']' in format string");
                    std::string_view key = fname.substr(e + 1, close - e - 1);
                    if (key.empty()) return err("value", "Empty attribute in format string");
                    Value kv;
                    if (std::all_of(key.begin(), key.end(), [](char ch) { return ch >= '0' && ch <= '9'; }) && key.size() < 18) {
                        std::int64_t n = 0;
                        for (char ch : key) n = n * 10 + (ch - '0');
                        kv = Value::integer(n);
                    } else {
                        kv = Value::str(std::string(key));
                    }
                    auto r = getitem(obj, kv);
                    if (!r) return std::unexpected(r.error());
                    obj = std::move(*r);
                    e = close + 1;
                    if (e < fname.size() && fname[e] != '.' && fname[e] != '[')
                        return err("value", "Only '.' or '[' may follow ']' in format field specifier");
                } else {
                    return err("value", "Only '.' or '[' may follow ']' in format field specifier");
                }
            }
            if (conv) {
                if (conv == 'r' || conv == 'a') {
                    auto r = repr(obj);
                    if (!r) return std::unexpected(r.error());
                    obj = Value::str(conv == 'a' ? ascii_of(*r) : *r);
                } else if (conv == 's') {
                    auto r = to_str(obj);
                    if (!r) return std::unexpected(r.error());
                    obj = Value::str(*r);
                } else {
                    return err("value", std::format("Unknown conversion specifier {}", conv));
                }
            }
            std::string spec_s(spec);
            if (spec.find('{') != std::string_view::npos) {
                auto inner = render(spec, depth_now + 1);
                if (!inner) return inner;
                spec_s = *inner;
            }
            auto piece = format_value(obj, spec_s);
            if (!piece) return piece;
            res += *piece;
            if (res.size() > 64 * 1024 * 1024) return err("limit", "Template error: it needs too much memory.");
        }
        return res;
    };
    auto r = render(fmt, 0);
    if (!r) return r;
    out = std::move(*r);
    return out;
}

R<std::string> Interp::percent_format(std::string_view fmt, const Value& args) {
    bool is_tuple = args.kind == VK::tuple;
    // CPython: a mapping-like argument (anything with __getitem__ that is not a tuple or str) is the dict
    bool mapping = !is_tuple && args.kind != VK::string && args.kind != VK::markup &&
                   (args.kind == VK::dict || args.kind == VK::list || args.kind == VK::range || args.kind == VK::undefined);
    std::int64_t arglen = is_tuple ? static_cast<std::int64_t>(args.items().size()) : -1;
    std::int64_t argidx = is_tuple ? 0 : -2;
    auto next_arg = [&]() -> R<Value> {
        if (argidx < arglen) {
            std::int64_t k = argidx++;
            if (arglen < 0) return args;
            return args.items()[static_cast<std::size_t>(k)];
        }
        return err("type", "not enough arguments for format string");
    };
    std::u32string f = decode(fmt);
    std::string out;
    std::size_t i = 0;
    while (i < f.size()) {
        if (f[i] != '%') {
            append_cp(out, f[i++]);
            continue;
        }
        ++i;
        if (i >= f.size()) return err("value", "incomplete format");
        Value arg;
        bool have_arg = false;
        if (f[i] == '(') {
            if (!mapping) return err("type", "format requires a mapping");
            std::size_t depthp = 1, j = i + 1;
            while (j < f.size() && depthp) {
                if (f[j] == '(') ++depthp;
                else if (f[j] == ')') --depthp;
                ++j;
            }
            if (depthp) return err("value", "incomplete format key");
            std::string key = encode(std::u32string_view(f).substr(i + 1, j - i - 2));
            if (args.kind == VK::dict) {
                const Value* v = args.dict()->find_str(key);
                if (!v) return err("key", py_str_repr(key));
                arg = *v;
            } else if (args.kind == VK::undefined) {
                return undefined_error(args);
            } else {
                return err("type", std::format("{} indices must be integers or slices, not str", type_name(args)));
            }
            have_arg = true;
            i = j;
        }
        bool left = false, zero = false, plus = false, space = false, alt = false;
        while (i < f.size() && (f[i] == '-' || f[i] == '0' || f[i] == '+' || f[i] == ' ' || f[i] == '#')) {
            switch (f[i]) {
                case '-': left = true; break;
                case '0': zero = true; break;
                case '+': plus = true; break;
                case ' ': space = true; break;
                default: alt = true; break;
            }
            ++i;
        }
        std::int64_t width = -1, prec = -1;
        auto read_num = [&](std::int64_t& outn) -> St {
            if (i < f.size() && f[i] == '*') {
                ++i;
                auto a = next_arg();
                if (!a) return std::unexpected(a.error());
                if (!a->is_int()) return err("type", "* wants int");
                outn = a->as_int();
                return {};
            }
            if (i < f.size() && f[i] >= '0' && f[i] <= '9') {
                outn = 0;
                while (i < f.size() && f[i] >= '0' && f[i] <= '9') {
                    outn = outn * 10 + static_cast<std::int64_t>(f[i] - '0');
                    if (outn > kMaxFormatWidth) return err("limit", "Template error: it needs too much memory.");
                    ++i;
                }
            }
            return {};
        };
        if (auto st = read_num(width); !st) return std::unexpected(st.error());
        if (width < -1 || (width < 0 && width != -1)) {
            left = true;
            width = -width;
        }
        if (i < f.size() && f[i] == '.') {
            ++i;
            prec = 0;
            if (auto st = read_num(prec); !st) return std::unexpected(st.error());
        }
        while (i < f.size() && (f[i] == 'h' || f[i] == 'l' || f[i] == 'L')) ++i;
        if (i >= f.size()) return err("value", "incomplete format");
        char32_t type = f[i++];
        if (type == '%') {
            out.push_back('%');
            continue;
        }
        if (!have_arg) {
            auto a = next_arg();
            if (!a) return std::unexpected(a.error());
            arg = std::move(*a);
        }
        std::string sign, body;
        bool numeric = false;
        switch (type) {
            case 's': case 'r': case 'a': {
                auto r = type == 's' ? to_str(arg) : repr(arg);
                if (!r) return std::unexpected(r.error());
                body = type == 'a' ? ascii_of(*r) : *r;
                if (prec >= 0) {
                    std::u32string t = decode(body);
                    if (static_cast<std::size_t>(prec) < t.size()) t.resize(static_cast<std::size_t>(prec));
                    body = encode(t);
                }
                break;
            }
            case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': {
                numeric = true;
                std::int64_t n = 0;
                if (arg.is_int()) {
                    n = arg.as_int();
                } else if (arg.kind == VK::real && (type == 'd' || type == 'i' || type == 'u')) {
                    if (!std::isfinite(arg.d)) return err("overflow", "cannot convert float infinity to integer");
                    double t = std::trunc(arg.d);
                    if (t >= 9.2233720368547758e18 || t < -9.2233720368547758e18) return err("unsupported", "integers beyond 64 bits are not supported");
                    n = static_cast<std::int64_t>(t);
                } else if (arg.kind == VK::undefined) {
                    return undefined_error(arg);
                } else {
                    if (type == 'x' || type == 'X' || type == 'o')
                        return err("type", std::format("%{} format: an integer is required, not {}", static_cast<char>(type), type_name(arg)));
                    return err("type", std::format("%{} format: a real number is required, not {}", static_cast<char>(type), type_name(arg)));
                }
                unsigned long long a = n < 0 ? 0ULL - static_cast<unsigned long long>(n) : static_cast<unsigned long long>(n);
                if (type == 'x') body = std::format("{:x}", a);
                else if (type == 'X') body = std::format("{:X}", a);
                else if (type == 'o') body = std::format("{:o}", a);
                else body = std::format("{}", a);
                if (prec >= 0 && static_cast<std::int64_t>(body.size()) < prec) body = std::string(static_cast<std::size_t>(prec) - body.size(), '0') + body;
                if (alt && type == 'x') body = "0x" + body;
                if (alt && type == 'X') body = "0X" + body;
                if (alt && type == 'o') body = "0o" + body;
                sign = n < 0 ? "-" : plus ? "+" : space ? " " : "";
                break;
            }
            case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': {
                numeric = true;
                double d = 0.0;
                if (arg.is_num()) d = arg.as_double();
                else if (arg.kind == VK::undefined) return undefined_error(arg);
                else return err("type", std::format("must be real number, not {}", type_name(arg)));
                std::int64_t p = prec < 0 ? 6 : prec;
                if ((type == 'g' || type == 'G') && p == 0) p = 1;
                body = float_digits(std::fabs(d), static_cast<char>(type), p, alt);
                sign = (std::signbit(d) && !std::isnan(d)) ? "-" : plus ? "+" : space ? " " : "";
                break;
            }
            case 'c': {
                if (arg.is_int()) {
                    std::int64_t n = arg.as_int();
                    if (n < 0 || n > 0x10FFFF) return err("overflow", "%c arg not in range(0x110000)");
                    append_cp(body, static_cast<char32_t>(n));
                } else if (arg.kind == VK::string && cp_count(arg.sv()) == 1) {
                    body = arg.sv();
                } else {
                    return err("type", std::format("%c requires an int or a unicode character, not {}", type_name(arg)));
                }
                break;
            }
            default: {
                std::string ch;
                append_cp(ch, type);
                return err("value", std::format("unsupported format character '{}' (0x{:x}) at index {}", ch, static_cast<unsigned>(type), i - 1));
            }
        }
        std::size_t len = cp_count(sign) + cp_count(body);
        std::size_t w = width < 0 ? 0 : static_cast<std::size_t>(width);
        if (len >= w) {
            out += sign + body;
        } else if (left) {
            out += sign + body + std::string(w - len, ' ');
        } else if (zero && numeric) {
            // zeros go after the sign and after a 0x prefix
            std::string prefix;
            if (alt && (type == 'x' || type == 'X' || type == 'o') && body.size() >= 2 && body[0] == '0') {
                prefix = body.substr(0, 2);
                body = body.substr(2);
            }
            out += sign + prefix + std::string(w - len, '0') + body;
        } else {
            out += std::string(w - len, ' ') + sign + body;
        }
        if (out.size() > 64 * 1024 * 1024) return err("limit", "Template error: it needs too much memory.");
    }
    if (argidx < arglen && !mapping) return err("type", "not all arguments converted during string formatting");
    return out;
}

}   // namespace astrala::jinja::detail
