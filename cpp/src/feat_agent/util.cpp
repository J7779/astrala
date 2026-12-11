// Small Python-compatibility helpers of feat_agent (str.strip, len, int(), str()).
#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>

#include "astrala/base/clock.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/base/ids.hpp"
#include "internal.hpp"

namespace astrala::feat_agent::detail {

using text::decode_utf8;
using text::trim;

std::size_t cp_len(std::string_view s) noexcept {
    std::size_t n = 0;
    for (std::size_t i = 0; i < s.size();) {
        auto cp = decode_utf8(s, i);
        i += cp ? cp->length : 1;
        ++n;
    }
    return n;
}

std::size_t cp_offset(std::string_view s, std::size_t n) noexcept {
    std::size_t i = 0;
    for (std::size_t k = 0; k < n && i < s.size(); ++k) {
        auto cp = decode_utf8(s, i);
        i += cp ? cp->length : 1;
    }
    return i;
}

std::string_view cp_head(std::string_view s, std::size_t n) noexcept { return s.substr(0, cp_offset(s, n)); }

std::string_view cp_tail(std::string_view s, std::size_t n) noexcept {
    const std::size_t total = cp_len(s);
    if (n >= total) return s;
    return s.substr(cp_offset(s, total - n));
}

namespace {
// Length of a Unicode whitespace character (str.isspace) starting at i, or 0.
std::size_t space_at(std::string_view s, std::size_t i) noexcept {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c == ' ' || (c >= 0x09 && c <= 0x0d) || (c >= 0x1c && c <= 0x1f)) return 1;
    auto cp = decode_utf8(s, i);
    if (!cp) return 0;
    const char32_t v = cp->value;
    if (v == 0x85 || v == 0xa0 || v == 0x1680 || (v >= 0x2000 && v <= 0x200a) || v == 0x2028 || v == 0x2029 ||
        v == 0x202f || v == 0x205f || v == 0x3000)
        return cp->length;
    return 0;
}
}   // namespace

std::string_view py_lstrip(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t n = space_at(s, i);
        if (n == 0) break;
        i += n;
    }
    return s.substr(i);
}

std::string_view py_rstrip(std::string_view s) noexcept {
    // Walk forward remembering the end of the last non-space character.
    std::size_t i = 0, end = 0;
    while (i < s.size()) {
        const std::size_t n = space_at(s, i);
        if (n != 0) {
            i += n;
            continue;
        }
        auto cp = decode_utf8(s, i);
        i += cp ? cp->length : 1;
        end = i;
    }
    return s.substr(0, end);
}

std::string_view py_strip(std::string_view s) noexcept { return py_rstrip(py_lstrip(s)); }

std::string py_str(const Json& v) {
    switch (v.kind()) {
    case Json::Kind::null: return "None";
    case Json::Kind::boolean: return v.bool_or(false) ? "True" : "False";
    case Json::Kind::integer: return std::to_string(v.int_or(0));
    case Json::Kind::real: return python_float_repr(v.double_or(0), false);
    case Json::Kind::string: return v.str();
    default: return python_json_dumps(v, {.ensure_ascii = false});
    }
}

Result<std::int64_t> py_int(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_int()) return v.int_or(0);
    if (v.kind() == Json::Kind::real) {
        const double d = v.double_or(0);
        if (!std::isfinite(d)) return fail("invalid", "cannot convert float infinity or NaN to integer");
        const double t = std::trunc(d);
        if (t < -9.2e18 || t > 9.2e18) return fail("invalid", "integer out of range");
        return static_cast<std::int64_t>(t);
    }
    if (v.is_string()) {
        std::string t;
        for (char c : trim(v.str())) {
            if (c != '_') t.push_back(c);
        }
        std::string_view sv = t;
        if (!sv.empty() && sv.front() == '+') sv.remove_prefix(1);
        std::int64_t out = 0;
        auto [p, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
        if (ec == std::errc() && p == sv.data() + sv.size() && !sv.empty())
            return out;
        return fail("invalid", "invalid literal for int() with base 10: '" + v.str().substr(0, 64) + "'");
    }
    return fail("invalid", "int() argument must be a string, a bytes-like object or a real number");
}

std::string sorted_dump(const Json& v) {
    return python_json_dumps(v, {.ensure_ascii = true, .sort_keys = true});
}

std::string sha1_hex(std::string_view bytes) {
    const auto d = crypto::sha1(bytes);
    return encoding::hex_encode(std::string_view(reinterpret_cast<const char*>(d.data()), d.size()));   // C API boundary: bytes view
}

double now() { return clock::now_unix(); }

Json parse_arguments(const Json& raw) {
    if (raw.is_object()) return raw;
    if (!raw.truthy()) return Json::object();
    if (!raw.is_string()) return Json::object({{"_raw", raw.dump()}});
    auto obj = Json::parse(raw.str());
    if (!obj) return Json::object({{"_raw", raw.str()}});
    if (obj->is_string()) {
        auto inner = Json::parse(obj->str());
        if (!inner) return Json::object({{"input", *obj}});
        obj = std::move(inner);
    }
    if (obj->is_object()) return *obj;
    return Json::object({{"value", *obj}});
}

std::string new_call_id() { return "call_" + ids::uuid4_hex().substr(0, 12); }

Json stats_json(const app::GenerationStats& s) {
    auto oi = [](const std::optional<std::int64_t>& v) { return v ? Json(static_cast<long long>(*v)) : Json(); };
    auto od = [](const std::optional<double>& v) { return v ? Json(*v) : Json(); };
    return Json::object({{"prompt_tokens", oi(s.prompt_tokens)}, {"cached_tokens", oi(s.cached_tokens)},
                         {"output_tokens", oi(s.output_tokens)}, {"tps", od(s.tps)}, {"prompt_tps", od(s.prompt_tps)},
                         {"ttft", od(s.ttft)}, {"elapsed", od(s.elapsed)},
                         {"finish_reason", s.finish_reason.empty() ? Json() : Json(s.finish_reason)}, {"cancelled", s.cancelled}});
}

std::string provider_of(std::string_view model_id) {
    const auto pos = model_id.find("::");
    return std::string(pos == std::string_view::npos ? model_id : model_id.substr(0, pos));
}

}   // namespace astrala::feat_agent::detail
