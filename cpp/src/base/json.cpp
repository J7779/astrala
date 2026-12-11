// astrala::Json — value, strict RFC 8259 parser, writer.
// Matches Python's json module as the reference app uses it (json.loads / json.dumps with ensure_ascii=False and
// separators=(",", ":"), float repr, indent and sort_keys layout). Differences, intentional: NaN/Infinity are
// rejected, integers outside int64 become doubles, lone surrogate escapes become U+FFFD, a leading BOM is rejected.
#include "astrala/base/json.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <limits>
#include <unordered_map>

#include "utf8_internal.hpp"

namespace astrala {

namespace {

const Json& null_json() noexcept {
    static const Json value;
    return value;
}
const Json::Array& empty_array() noexcept {
    static const Json::Array value;
    return value;
}
const Json::Object& empty_object() noexcept {
    static const Json::Object value;
    return value;
}
const std::string& empty_string() noexcept {
    static const std::string value;
    return value;
}

constexpr double kTwoTo63 = 9223372036854775808.0;

// True and sets out if d is integral and inside the int64 range.
bool double_to_int64(double d, std::int64_t& out) noexcept {
    if (!std::isfinite(d) || d != std::trunc(d)) return false;
    if (d < -kTwoTo63 || d >= kTwoTo63) return false;
    out = static_cast<std::int64_t>(d);
    return true;
}

}   // namespace

// ---------------------------------------------------------------------------------------------------- construction

Json::Json() noexcept : value_(nullptr) {}
Json::Json(std::nullptr_t) noexcept : value_(nullptr) {}
Json::Json(bool v) noexcept : value_(v) {}
Json::Json(int v) noexcept : value_(static_cast<std::int64_t>(v)) {}
Json::Json(long v) noexcept : value_(static_cast<std::int64_t>(v)) {}
Json::Json(long long v) noexcept : value_(static_cast<std::int64_t>(v)) {}
Json::Json(unsigned v) noexcept : value_(static_cast<std::int64_t>(v)) {}
Json::Json(unsigned long v) noexcept {
    if (std::in_range<std::int64_t>(v)) {
        value_ = static_cast<std::int64_t>(v);
    } else {
        value_ = static_cast<double>(v);
    }
}
Json::Json(unsigned long long v) noexcept {
    if (std::in_range<std::int64_t>(v)) {
        value_ = static_cast<std::int64_t>(v);
    } else {
        value_ = static_cast<double>(v);
    }
}
Json::Json(double v) noexcept {
    if (std::isfinite(v)) {
        value_ = v;
    } else {
        value_ = nullptr;
    }
}
Json::Json(const char* v) {
    if (v == nullptr) {
        value_ = nullptr;
    } else {
        value_ = std::string(std::string_view(v));
    }
}
Json::Json(std::string_view v) : value_(std::string(v)) {}
Json::Json(std::string v) noexcept : value_(std::move(v)) {}
Json::Json(Array v) noexcept : value_(std::move(v)) {}
Json::Json(Object v) noexcept : value_(std::move(v)) {}

Json Json::array() { return Json(Array{}); }
Json Json::object() { return Json(Object{}); }
Json Json::object(std::initializer_list<Member> members) {
    Json j = object();
    for (const auto& m : members) j.set(m.first, m.second);
    return j;
}

// ---------------------------------------------------------------------------------------------------- inspection

Json::Kind Json::kind() const noexcept { return static_cast<Kind>(value_.index()); }
bool Json::is_null() const noexcept { return std::holds_alternative<std::nullptr_t>(value_); }
bool Json::is_bool() const noexcept { return std::holds_alternative<bool>(value_); }
bool Json::is_int() const noexcept { return std::holds_alternative<std::int64_t>(value_); }
bool Json::is_number() const noexcept {
    return std::holds_alternative<std::int64_t>(value_) || std::holds_alternative<double>(value_);
}
bool Json::is_string() const noexcept { return std::holds_alternative<std::string>(value_); }
bool Json::is_array() const noexcept { return std::holds_alternative<Array>(value_); }
bool Json::is_object() const noexcept { return std::holds_alternative<Object>(value_); }

bool Json::truthy() const noexcept {
    switch (kind()) {
        case Kind::null: return false;
        case Kind::boolean: return std::get<bool>(value_);
        case Kind::integer: return std::get<std::int64_t>(value_) != 0;
        case Kind::real: return std::get<double>(value_) != 0.0;
        case Kind::string: return !std::get<std::string>(value_).empty();
        case Kind::array: return !std::get<Array>(value_).empty();
        case Kind::object: return !std::get<Object>(value_).empty();
    }
    return false;
}

bool Json::bool_or(bool fallback) const noexcept {
    const bool* b = std::get_if<bool>(&value_);
    return b != nullptr ? *b : fallback;
}

std::int64_t Json::int_or(std::int64_t fallback) const noexcept {
    if (const auto* i = std::get_if<std::int64_t>(&value_)) return *i;
    if (const auto* d = std::get_if<double>(&value_)) {
        std::int64_t out = 0;
        if (double_to_int64(*d, out)) return out;
    }
    return fallback;
}

double Json::double_or(double fallback) const noexcept {
    if (const auto* d = std::get_if<double>(&value_)) return *d;
    if (const auto* i = std::get_if<std::int64_t>(&value_)) return static_cast<double>(*i);
    return fallback;
}

std::string_view Json::string_or(std::string_view fallback) const noexcept {
    if (const auto* s = std::get_if<std::string>(&value_)) return *s;
    return fallback;
}

const std::string& Json::str() const noexcept {
    if (const auto* s = std::get_if<std::string>(&value_)) return *s;
    return empty_string();
}
const Json::Array& Json::items() const noexcept {
    if (const auto* a = std::get_if<Array>(&value_)) return *a;
    return empty_array();
}
const Json::Object& Json::members() const noexcept {
    if (const auto* o = std::get_if<Object>(&value_)) return *o;
    return empty_object();
}
std::size_t Json::size() const noexcept {
    if (const auto* s = std::get_if<std::string>(&value_)) return s->size();
    if (const auto* a = std::get_if<Array>(&value_)) return a->size();
    if (const auto* o = std::get_if<Object>(&value_)) return o->size();
    return 0;
}

// ---------------------------------------------------------------------------------------------------- lookup

const Json* Json::find(std::string_view key) const noexcept {
    if (const auto* o = std::get_if<Object>(&value_)) {
        for (const auto& m : *o) {
            if (m.first == key) return &m.second;
        }
    }
    return nullptr;
}
bool Json::contains(std::string_view key) const noexcept { return find(key) != nullptr; }
const Json& Json::operator[](std::string_view key) const noexcept {
    const Json* j = find(key);
    return j != nullptr ? *j : null_json();
}
const Json& Json::operator[](std::size_t index) const noexcept {
    if (const auto* a = std::get_if<Array>(&value_)) {
        if (index < a->size()) return (*a)[index];
    }
    return null_json();
}
const Json& Json::at_path(std::initializer_list<std::string_view> keys) const noexcept {
    const Json* cur = this;
    for (const auto key : keys) {
        cur = cur->find(key);
        if (cur == nullptr) return null_json();
    }
    return *cur;
}

// ---------------------------------------------------------------------------------------------------- mutation

Json& Json::set(std::string_view key, Json value) {
    if (!is_object()) value_ = Object{};
    auto& o = std::get<Object>(value_);
    for (auto& m : o) {
        if (m.first == key) {
            m.second = std::move(value);
            return m.second;
        }
    }
    o.emplace_back(std::string(key), std::move(value));
    return o.back().second;
}

bool Json::erase(std::string_view key) {
    auto* o = std::get_if<Object>(&value_);
    if (o == nullptr) return false;
    const auto it = std::find_if(o->begin(), o->end(), [&](const Member& m) { return m.first == key; });
    if (it == o->end()) return false;
    o->erase(it);
    return true;
}

Json& Json::push_back(Json value) {
    if (!is_array()) value_ = Array{};
    auto& a = std::get<Array>(value_);
    a.push_back(std::move(value));
    return a.back();
}

Json::Array* Json::mutable_items() noexcept { return std::get_if<Array>(&value_); }
Json::Object* Json::mutable_members() noexcept { return std::get_if<Object>(&value_); }
Json* Json::find_mutable(std::string_view key) noexcept {
    if (auto* o = std::get_if<Object>(&value_)) {
        for (auto& m : *o) {
            if (m.first == key) return &m.second;
        }
    }
    return nullptr;
}

bool operator==(const Json& a, const Json& b) noexcept {
    using K = Json::Kind;
    const K ka = a.kind();
    const K kb = b.kind();
    if (ka == K::integer && kb == K::real) {
        std::int64_t i = 0;
        return double_to_int64(std::get<double>(b.value_), i) && i == std::get<std::int64_t>(a.value_);
    }
    if (ka == K::real && kb == K::integer) return b == a;
    if (ka != kb) return false;
    switch (ka) {
        case K::null: return true;
        case K::boolean: return std::get<bool>(a.value_) == std::get<bool>(b.value_);
        case K::integer: return std::get<std::int64_t>(a.value_) == std::get<std::int64_t>(b.value_);
        case K::real: return std::get<double>(a.value_) == std::get<double>(b.value_);
        case K::string: return std::get<std::string>(a.value_) == std::get<std::string>(b.value_);
        case K::array: return std::get<Json::Array>(a.value_) == std::get<Json::Array>(b.value_);
        case K::object: {
            const auto& oa = std::get<Json::Object>(a.value_);
            const auto& ob = std::get<Json::Object>(b.value_);
            if (oa.size() != ob.size()) return false;
            for (const auto& m : oa) {
                const Json* other = b.find(m.first);
                if (other == nullptr || !(m.second == *other)) return false;
            }
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------------------------------- parser

namespace {

constexpr std::size_t kSmallObjectDedupe = 8;   // objects up to this size are de-duplicated by a quadratic scan

class Parser {
public:
    Parser(std::string_view text, std::size_t max_depth) : s_(text), max_depth_(max_depth) {}

    Result<Json> run(bool trailing_whitespace_only) {
        skip_ws();
        auto v = parse_document();
        if (!v) return v;
        if (trailing_whitespace_only) {
            skip_ws();
            if (pos_ != s_.size()) return error("unexpected data after the value");
        }
        return v;
    }

    [[nodiscard]] std::size_t position() const noexcept { return pos_; }

private:
    struct Frame {
        bool is_object = false;
        Json::Array array;
        Json::Object object;
        std::string key;
    };

    std::string_view s_;
    std::size_t pos_ = 0;
    std::size_t max_depth_;

    std::unexpected<Error> error(std::string_view what) const {
        return fail("parse", std::format("invalid JSON at byte {}: {}", pos_, what), 400);
    }

    [[nodiscard]] bool at_end() const noexcept { return pos_ >= s_.size(); }
    [[nodiscard]] char peek() const noexcept { return pos_ < s_.size() ? s_[pos_] : '\0'; }

    void skip_ws() noexcept {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
            ++pos_;
        }
    }

    static void finish_object(Json::Object& obj) {
        if (obj.size() < 2) return;
        if (obj.size() <= kSmallObjectDedupe) {
            bool dup = false;
            for (std::size_t i = 1; i < obj.size() && !dup; ++i) {
                for (std::size_t j = 0; j < i; ++j) {
                    if (obj[i].first == obj[j].first) {
                        dup = true;
                        break;
                    }
                }
            }
            if (!dup) return;
        }
        // Python dict semantics: the key keeps the position of its first occurrence, the value of its last.
        Json::Object out;
        out.reserve(obj.size());
        std::unordered_map<std::string_view, std::size_t> index;
        index.reserve(obj.size());
        for (auto& m : obj) {
            const auto it = index.find(m.first);
            if (it != index.end()) {
                out[it->second].second = std::move(m.second);
            } else {
                out.push_back(std::move(m));
                index.emplace(out.back().first, out.size() - 1);   // out never reallocates (reserved)
            }
        }
        obj = std::move(out);
    }

    Result<Json> parse_document() {
        std::vector<Frame> stack;
        for (;;) {
            // Expecting a value.
            Json value;
            bool have = false;
            const char c = peek();
            if (at_end()) return error("unexpected end of input, expected a value");
            if (c == '[' || c == '{') {
                if (stack.size() >= max_depth_) return error("nesting too deep");
                ++pos_;
                stack.push_back(Frame{});
                stack.back().is_object = (c == '{');
                skip_ws();
                if (c == '[' && peek() == ']') {
                    ++pos_;
                    value = Json(std::move(stack.back().array));
                    stack.pop_back();
                    have = true;
                } else if (c == '{' && peek() == '}') {
                    ++pos_;
                    value = Json(std::move(stack.back().object));
                    stack.pop_back();
                    have = true;
                } else if (c == '{') {
                    if (auto st = parse_key(stack.back().key); !st) return std::unexpected(st.error());
                }
            } else {
                auto scalar = parse_scalar();
                if (!scalar) return scalar;
                value = std::move(*scalar);
                have = true;
            }
            while (have) {
                if (stack.empty()) return value;
                Frame& top = stack.back();
                if (top.is_object) {
                    top.object.emplace_back(std::move(top.key), std::move(value));
                    top.key.clear();
                } else {
                    top.array.push_back(std::move(value));
                }
                skip_ws();
                const char d = peek();
                if (at_end()) return error("unexpected end of input inside a container");
                if (d == ',') {
                    ++pos_;
                    skip_ws();
                    if (top.is_object) {
                        if (auto st = parse_key(top.key); !st) return std::unexpected(st.error());
                    }
                    have = false;
                } else if (d == ']' && !top.is_object) {
                    ++pos_;
                    value = Json(std::move(top.array));
                    stack.pop_back();
                } else if (d == '}' && top.is_object) {
                    ++pos_;
                    finish_object(top.object);
                    value = Json(std::move(top.object));
                    stack.pop_back();
                } else {
                    return error(top.is_object ? "expected ',' or '}'" : "expected ',' or ']'");
                }
            }
        }
    }

    // At a key: parses "string" ws ':' ws.
    Status parse_key(std::string& key) {
        if (peek() != '"') return error("expected a string key");
        auto k = parse_string();
        if (!k) return std::unexpected(k.error());
        key = std::move(*k);
        skip_ws();
        if (peek() != ':') return error("expected ':' after an object key");
        ++pos_;
        skip_ws();
        return {};
    }

    Result<Json> parse_scalar() {
        const char c = peek();
        if (c == '"') {
            auto str = parse_string();
            if (!str) return std::unexpected(str.error());
            return Json(std::move(*str));
        }
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number();
        if (s_.substr(pos_).starts_with("true")) {
            pos_ += 4;
            return Json(true);
        }
        if (s_.substr(pos_).starts_with("false")) {
            pos_ += 5;
            return Json(false);
        }
        if (s_.substr(pos_).starts_with("null")) {
            pos_ += 4;
            return Json(nullptr);
        }
        if (c == '\xEF') return error("unexpected byte order mark");
        return error("unexpected character, expected a value");
    }

    static bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

    Result<Json> parse_number() {
        const std::size_t start = pos_;
        bool integral = true;
        if (peek() == '-') ++pos_;
        if (peek() == '0') {
            ++pos_;
            if (is_digit(peek())) return error("leading zeros are not allowed");
        } else if (is_digit(peek())) {
            while (is_digit(peek())) ++pos_;
        } else {
            return error("expected a digit");
        }
        if (peek() == '.') {
            integral = false;
            ++pos_;
            if (!is_digit(peek())) return error("expected a digit after '.'");
            while (is_digit(peek())) ++pos_;
        }
        if (peek() == 'e' || peek() == 'E') {
            integral = false;
            ++pos_;
            if (peek() == '+' || peek() == '-') ++pos_;
            if (!is_digit(peek())) return error("expected a digit in the exponent");
            while (is_digit(peek())) ++pos_;
        }
        const std::string_view text = s_.substr(start, pos_ - start);
        const char* first = text.data();
        const char* last = text.data() + text.size();
        if (integral) {
            std::int64_t i = 0;
            const auto r = std::from_chars(first, last, i);
            if (r.ec == std::errc{} && r.ptr == last) return Json(i);
            // Out of int64 range: a double (Python would keep an exact big integer).
        }
        double d = 0.0;
        const auto r = std::from_chars(first, last, d);
        if (r.ptr != last) return error("malformed number");
        if (r.ec == std::errc::result_out_of_range) {
            if (std::isinf(d) || std::isnan(d)) return error("number out of range");
            // Underflow: the nearest value (zero), as Python does.
        } else if (r.ec != std::errc{}) {
            return error("malformed number");
        }
        if (!std::isfinite(d)) return error("number out of range");
        return Json(d);
    }

    static int hex_value(char c) noexcept {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    // At "\u": reads the four hex digits after it. Returns -1 if malformed.
    long read_u_escape() noexcept {
        if (s_.size() - pos_ < 6) return -1;
        long v = 0;
        for (std::size_t k = 2; k < 6; ++k) {
            const int h = hex_value(s_[pos_ + k]);
            if (h < 0) return -1;
            v = v * 16 + h;
        }
        return v;
    }

    Result<std::string> parse_string() {
        ++pos_;   // opening quote
        std::string out;
        for (;;) {
            // Copy a run of plain bytes in one go.
            const std::size_t run_start = pos_;
            while (pos_ < s_.size()) {
                const auto u = static_cast<unsigned char>(s_[pos_]);
                if (u == '"' || u == '\\' || u < 0x20 || u >= 0x80) break;
                ++pos_;
            }
            out.append(s_.substr(run_start, pos_ - run_start));
            if (at_end()) return error("unterminated string");
            const auto u = static_cast<unsigned char>(s_[pos_]);
            if (u == '"') {
                ++pos_;
                return out;
            }
            if (u < 0x20) return error("control character in string");
            if (u >= 0x80) {
                std::uint32_t cp = 0;
                const std::size_t n = detail::decode_utf8(s_, pos_, cp);
                if (n == 0) return error("invalid UTF-8");
                out.append(s_.substr(pos_, n));
                pos_ += n;
                continue;
            }
            // Backslash escape.
            if (pos_ + 1 >= s_.size()) return error("unterminated escape");
            const char e = s_[pos_ + 1];
            char simple = '\0';
            switch (e) {
                case '"': simple = '"'; break;
                case '\\': simple = '\\'; break;
                case '/': simple = '/'; break;
                case 'b': simple = '\b'; break;
                case 'f': simple = '\f'; break;
                case 'n': simple = '\n'; break;
                case 'r': simple = '\r'; break;
                case 't': simple = '\t'; break;
                case 'u': break;
                default: return error("invalid escape");
            }
            if (e != 'u') {
                out.push_back(simple);
                pos_ += 2;
                continue;
            }
            const long hi = read_u_escape();
            if (hi < 0) return error("invalid \\u escape");
            pos_ += 6;
            auto cp = static_cast<std::uint32_t>(hi);
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (s_.substr(pos_).starts_with("\\u")) {
                    const long lo = read_u_escape();
                    if (lo < 0) return error("invalid \\u escape");
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000U + ((cp - 0xD800U) << 10) + (static_cast<std::uint32_t>(lo) - 0xDC00U);
                        pos_ += 6;
                    } else {
                        cp = 0xFFFD;   // lone high surrogate; the next escape is read on its own
                    }
                } else {
                    cp = 0xFFFD;
                }
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                cp = 0xFFFD;   // lone low surrogate
            }
            detail::append_utf8(out, cp);
        }
    }
};

}   // namespace

Result<Json> Json::parse(std::string_view text) { return parse(text, ParseOptions{}); }

Result<Json> Json::parse(std::string_view text, const ParseOptions& options) {
    if (text.size() > options.max_bytes) {
        return fail("parse", std::format("invalid JSON at byte 0: input of {} bytes exceeds the limit of {} bytes",
                                         text.size(), options.max_bytes),
                    400);
    }
    const std::size_t depth = std::min(options.max_depth, kMaxDepthCeiling);
    Parser p(text, depth);
    return p.run(options.allow_trailing_whitespace_only);
}

// ---------------------------------------------------------------------------------------------------- writer

namespace {

constexpr std::array<char, 16> kHex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                       '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};

void append_u_escape(std::string& out, std::uint32_t unit) {
    out += "\\u";
    out.push_back(kHex[(unit >> 12) & 0xFU]);
    out.push_back(kHex[(unit >> 8) & 0xFU]);
    out.push_back(kHex[(unit >> 4) & 0xFU]);
    out.push_back(kHex[unit & 0xFU]);
}

// Python json.dumps string encoding (py_encode_basestring / py_encode_basestring_ascii). Invalid UTF-8 in a value
// built by code (the parser never produces it) is written as U+FFFD.
void write_string(std::string& out, std::string_view s, bool ascii) {
    out.push_back('"');
    std::size_t i = 0;
    while (i < s.size()) {
        const auto u = static_cast<unsigned char>(s[i]);
        if (u < 0x80) {
            switch (u) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                default:
                    if (u < 0x20 || (ascii && u == 0x7F)) {
                        append_u_escape(out, u);
                    } else {
                        out.push_back(static_cast<char>(u));
                    }
            }
            ++i;
            continue;
        }
        std::uint32_t cp = 0;
        std::size_t n = detail::decode_utf8(s, i, cp);
        if (n == 0) {
            cp = 0xFFFD;
            n = 1;
            if (!ascii) {
                detail::append_utf8(out, cp);
                i += n;
                continue;
            }
        }
        if (ascii) {
            if (cp >= 0x10000) {
                const std::uint32_t v = cp - 0x10000U;
                append_u_escape(out, 0xD800U | (v >> 10));
                append_u_escape(out, 0xDC00U | (v & 0x3FFU));
            } else {
                append_u_escape(out, cp);
            }
        } else {
            out.append(s.substr(i, n));
        }
        i += n;
    }
    out.push_back('"');
}

void write_newline_indent(std::string& out, int indent, std::size_t level) {
    out.push_back('\n');
    out.append(static_cast<std::size_t>(indent) * level, ' ');
}

}   // namespace

namespace {

// Python float.__repr__ layout of the shortest round-trip digits.
void format_double(std::string& out, double d) {
    if (d == 0.0) {
        out += std::signbit(d) ? "-0.0" : "0.0";
        return;
    }
    std::array<char, 64> buf{};
    const auto r = std::to_chars(buf.data(), buf.data() + buf.size(), d, std::chars_format::scientific);
    const std::string_view sci(buf.data(), static_cast<std::size_t>(r.ptr - buf.data()));
    std::size_t i = 0;
    if (sci[0] == '-') {
        out.push_back('-');
        i = 1;
    }
    const std::size_t epos = sci.find('e');
    std::string digits;
    for (std::size_t k = i; k < epos; ++k) {
        if (sci[k] != '.') digits.push_back(sci[k]);
    }
    int exp = 0;
    std::string_view es = sci.substr(epos + 1);
    if (!es.empty() && es[0] == '+') es.remove_prefix(1);
    (void)std::from_chars(es.data(), es.data() + es.size(), exp);
    const auto n = static_cast<int>(digits.size());
    if (exp < -4 || exp >= 16) {
        out.push_back(digits[0]);
        if (n > 1) {
            out.push_back('.');
            out.append(digits, 1);
        }
        out += std::format("e{}{:02}", exp < 0 ? '-' : '+', exp < 0 ? -exp : exp);
    } else if (exp >= 0) {
        const auto int_len = static_cast<std::size_t>(exp + 1);
        if (digits.size() <= int_len) {
            out += digits;
            out.append(int_len - digits.size(), '0');
            out += ".0";
        } else {
            out.append(digits, 0, int_len);
            out.push_back('.');
            out.append(digits, int_len);
        }
    } else {
        out += "0.";
        out.append(static_cast<std::size_t>(-exp - 1), '0');
        out += digits;
    }
}

// Writer layout (Python json.dumps parameters).
struct Layout {
    bool pretty = false;              // indent is not None: newline + indent before each item
    int indent = 0;
    bool sort_keys = false;
    bool ensure_ascii = false;
    std::string_view item_sep = ",";
    std::string_view key_sep = ":";
};

void write_value(std::string& out, const Json& j, const Layout& o, std::size_t level) {
    switch (j.kind()) {
        case Json::Kind::null: out += "null"; return;
        case Json::Kind::boolean: out += j.bool_or(false) ? "true" : "false"; return;
        case Json::Kind::integer: {
            std::array<char, 24> buf{};
            const auto r = std::to_chars(buf.data(), buf.data() + buf.size(), j.int_or(0));
            out.append(buf.data(), static_cast<std::size_t>(r.ptr - buf.data()));
            return;
        }
        case Json::Kind::real: format_double(out, j.double_or(0.0)); return;
        case Json::Kind::string: write_string(out, j.str(), o.ensure_ascii); return;
        case Json::Kind::array: {
            const auto& a = j.items();
            if (a.empty()) {
                out += "[]";
                return;
            }
            out.push_back('[');
            bool first = true;
            for (const auto& v : a) {
                if (!first) out += o.item_sep;
                first = false;
                if (o.pretty) write_newline_indent(out, o.indent, level + 1);
                write_value(out, v, o, level + 1);
            }
            if (o.pretty) write_newline_indent(out, o.indent, level);
            out.push_back(']');
            return;
        }
        case Json::Kind::object: {
            const auto& obj = j.members();
            if (obj.empty()) {
                out += "{}";
                return;
            }
            std::vector<const Json::Member*> order;
            order.reserve(obj.size());
            for (const auto& m : obj) order.push_back(&m);
            if (o.sort_keys) {
                std::stable_sort(order.begin(), order.end(),
                                 [](const Json::Member* a, const Json::Member* b) { return a->first < b->first; });
            }
            out.push_back('{');
            bool first = true;
            for (const auto* m : order) {
                if (!first) out += o.item_sep;
                first = false;
                if (o.pretty) write_newline_indent(out, o.indent, level + 1);
                write_string(out, m->first, o.ensure_ascii);
                out += o.key_sep;
                write_value(out, m->second, o, level + 1);
            }
            if (o.pretty) write_newline_indent(out, o.indent, level);
            out.push_back('}');
            return;
        }
    }
}

}   // namespace

std::string Json::dump() const { return dump(DumpOptions{}); }

std::string Json::dump(const DumpOptions& options) const {
    std::string out;
    const bool pretty = options.indent > 0;
    write_value(out, *this,
                Layout{pretty, options.indent, options.sort_keys, options.ensure_ascii, ",", pretty ? ": " : ":"}, 0);
    return out;
}

std::string python_float_repr(double d, bool json_names) {
    if (std::isnan(d)) return json_names ? "NaN" : "nan";
    if (std::isinf(d)) {
        if (json_names) return d > 0 ? "Infinity" : "-Infinity";
        return d > 0 ? "inf" : "-inf";
    }
    std::string out;
    format_double(out, d);
    return out;
}

std::string python_json_dumps(const Json& value, const PythonDumpOptions& options) {
    const bool pretty = options.indent >= 0;
    std::string_view item_sep = pretty ? "," : ", ";
    std::string_view key_sep = ": ";
    if (options.separators) {
        item_sep = options.separators->first;
        key_sep = options.separators->second;
    }
    std::string out;
    write_value(out, value,
                Layout{pretty, std::max(options.indent, 0), options.sort_keys, options.ensure_ascii, item_sep, key_sep}, 0);
    return out;
}

std::string Json::canonical() const { return dump(DumpOptions{.indent = 0, .sort_keys = true, .ensure_ascii = false}); }

}   // namespace astrala
