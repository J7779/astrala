// Python text semantics the chats package needs (str.strip, slicing by code point, str()/repr() of decoded JSON,
// json.dumps forms, datetime.fromtimestamp formatting). Python reference: CPython 3.14 str methods, json, datetime.
#include <algorithm>
#include <cmath>
#include <format>

#include "astrala/base/clock.hpp"
#include "astrala/base/text.hpp"
#include "chats_internal.hpp"

namespace astrala::feat_chats {

namespace {

// One code point at pos; invalid bytes are one "character" of length 1.
text::CodePoint cp_at(std::string_view s, std::size_t pos) noexcept {
    if (auto c = text::decode_utf8(s, pos)) return *c;
    return text::CodePoint{0xFFFD, 1};
}

void repr_into(std::string& out, const Json& v);

}   // namespace

bool py_isspace(char32_t c) noexcept {
    if (c == ' ' || (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x1F)) return true;
    switch (c) {
        case 0x85: case 0xA0: case 0x1680: case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000: return true;
        default: return c >= 0x2000 && c <= 0x200A;
    }
}

std::string_view py_rstrip(std::string_view s) noexcept {
    // Walk forward, remembering the end of the last non-space code point.
    std::size_t end = 0;
    for (std::size_t i = 0; i < s.size();) {
        const auto c = cp_at(s, i);
        i += c.length;
        if (!py_isspace(c.value)) end = i;
    }
    return s.substr(0, end);
}

std::string_view py_strip(std::string_view s) noexcept {
    std::size_t start = 0;
    while (start < s.size()) {
        const auto c = cp_at(s, start);
        if (!py_isspace(c.value)) break;
        start += c.length;
    }
    return py_rstrip(s.substr(start));
}

std::string_view cp_prefix(std::string_view s, std::size_t n) noexcept {
    std::size_t i = 0;
    for (std::size_t k = 0; k < n && i < s.size(); ++k) i += cp_at(s, i).length;
    return s.substr(0, i);
}

std::size_t cp_len(std::string_view s) noexcept {
    std::size_t n = 0;
    for (std::size_t i = 0; i < s.size(); ++n) i += cp_at(s, i).length;
    return n;
}

std::string ascii_lower(std::string_view s) { return text::to_lower_ascii(s); }

std::string collapse_space(std::string_view s, std::string_view repl) {
    std::string out;
    out.reserve(s.size());
    bool in_space = false;
    for (std::size_t i = 0; i < s.size();) {
        const auto c = cp_at(s, i);
        if (py_isspace(c.value)) {
            if (!in_space) out.append(repl);
            in_space = true;
        } else {
            out.append(s.substr(i, c.length));
            in_space = false;
        }
        i += c.length;
    }
    return out;
}

std::string py_repr_str(std::string_view s) {
    const bool has_single = s.find('\'') != std::string_view::npos;
    const bool has_double = s.find('"') != std::string_view::npos;
    const char quote = (has_single && !has_double) ? '"' : '\'';
    std::string out(1, quote);
    for (std::size_t i = 0; i < s.size();) {
        const auto c = cp_at(s, i);
        const char32_t v = c.value;
        if (v == '\\') out += "\\\\";
        else if (v == static_cast<char32_t>(quote)) { out += '\\'; out += quote; }
        else if (v == '\n') out += "\\n";
        else if (v == '\r') out += "\\r";
        else if (v == '\t') out += "\\t";
        else if (v < 0x20 || v == 0x7F) out += std::format("\\x{:02x}", static_cast<unsigned>(v));
        else out.append(s.substr(i, c.length));
        i += c.length;
    }
    out += quote;
    return out;
}

namespace {

void repr_into(std::string& out, const Json& v) {
    switch (v.kind()) {
        case Json::Kind::string: out += py_repr_str(v.str()); return;
        case Json::Kind::array: {
            out += '[';
            bool first = true;
            for (const auto& x : v.items()) {
                if (!first) out += ", ";
                first = false;
                repr_into(out, x);
            }
            out += ']';
            return;
        }
        case Json::Kind::object: {
            out += '{';
            bool first = true;
            for (const auto& [k, x] : v.members()) {
                if (!first) out += ", ";
                first = false;
                out += py_repr_str(k);
                out += ": ";
                repr_into(out, x);
            }
            out += '}';
            return;
        }
        default: out += py_str(v); return;
    }
}

}   // namespace

std::string py_str(const Json& v) {
    switch (v.kind()) {
        case Json::Kind::null: return "None";
        case Json::Kind::boolean: return v.bool_or(false) ? "True" : "False";
        case Json::Kind::integer: return std::to_string(v.int_or(0));
        case Json::Kind::real: return python_float_repr(v.double_or(0.0), false);
        case Json::Kind::string: return v.str();
        default: {
            std::string out;
            repr_into(out, v);
            return out;
        }
    }
}

std::string dumps(const Json& value) { return python_json_dumps(value, PythonDumpOptions{.ensure_ascii = false}); }
std::string dumps_ascii(const Json& value) { return python_json_dumps(value, PythonDumpOptions{}); }
std::string dumps_indent(const Json& value, int indent, bool ensure_ascii) {
    return python_json_dumps(value, PythonDumpOptions{.ensure_ascii = ensure_ascii, .indent = indent});
}

namespace {
std::int64_t to_micros(double ts) noexcept {
    // datetime.fromtimestamp rounds to microseconds (ROUND_HALF_EVEN); values outside the year range are clamped.
    constexpr double kMax = 253'402'300'799.0;    // 9999-12-31T23:59:59
    if (!(ts > -62'135'596'800.0)) ts = 0;
    if (ts > kMax) ts = kMax;
    return static_cast<std::int64_t>(std::nearbyint(ts * 1e6));
}
}   // namespace

std::string local_stamp(double ts, bool minutes) {
    const clock::Civil c = clock::to_local(to_micros(ts));
    if (!minutes) return std::format("{:04}-{:02}-{:02}", c.year, c.month, c.day);
    return std::format("{:04}-{:02}-{:02} {:02}:{:02}", c.year, c.month, c.day, c.hour, c.minute);
}

std::string local_iso_seconds(double ts) { return clock::format_iso_local(to_micros(ts), clock::Timespec::seconds); }

double now_unix() noexcept { return clock::now_unix(); }

const Json& get_or(const Json& obj, std::string_view key, const Json& fallback) noexcept {
    const Json* v = obj.find(key);
    return (v != nullptr && v->truthy()) ? *v : fallback;
}

}   // namespace astrala::feat_chats
