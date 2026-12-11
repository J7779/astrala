// Strict JSON for licensing documents. Canonical form matches Python's
// json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=False) (Lib/json/encoder.py,
// py_encode_basestring) - the form licensing/reference_verify.py and the Python app produce and check.
#include "astrala/license/cjson.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <format>
#include <utility>

#include "astrala/license/codec.hpp"

namespace astrala::license::cjson {

const Value* Value::find(std::string_view key) const noexcept {
    if (kind != Kind::object) return nullptr;
    for (const auto& m : members) {
        if (m.key == key) return &m.value;
    }
    return nullptr;
}

Value null() noexcept { return Value{}; }
Value boolean(bool v) noexcept {
    Value out;
    out.kind = Value::Kind::boolean;
    out.boolean = v;
    return out;
}
Value integer(std::int64_t v) noexcept {
    Value out;
    out.kind = Value::Kind::integer;
    out.integer = v;
    return out;
}
Value string(std::string v) noexcept {
    Value out;
    out.kind = Value::Kind::string;
    out.string = std::move(v);
    return out;
}
Value array(std::vector<Value> items) noexcept {
    Value out;
    out.kind = Value::Kind::array;
    out.items = std::move(items);
    return out;
}
Value object(std::vector<Member> members) noexcept {
    Value out;
    out.kind = Value::Kind::object;
    out.members = std::move(members);
    return out;
}

namespace {

class Parser {
public:
    Parser(std::string_view text, const Limits& limits) noexcept : in_(text), limits_(limits) {}

    Result<Value> run() {
        skip_ws();
        auto v = value(0);
        if (!v) return v;
        skip_ws();
        if (pos_ != in_.size()) return err("unexpected data after the JSON value");
        return v;
    }

private:
    std::string_view in_;
    Limits limits_;
    std::size_t pos_ = 0;

    std::unexpected<Error> err(std::string_view what) const {
        return fail("parse", std::format("JSON: {} at byte {}", what, pos_));
    }
    bool at_end() const noexcept { return pos_ >= in_.size(); }
    char peek() const noexcept { return at_end() ? '\0' : in_[pos_]; }
    void skip_ws() noexcept {
        while (!at_end() && (in_[pos_] == ' ' || in_[pos_] == '\t' || in_[pos_] == '\n' || in_[pos_] == '\r')) ++pos_;
    }
    bool literal(std::string_view word) noexcept {
        if (in_.substr(pos_).starts_with(word)) {
            pos_ += word.size();
            return true;
        }
        return false;
    }

    Result<Value> value(std::size_t depth) {
        if (at_end()) return err("unexpected end");
        const char c = peek();
        if (c == '{' || c == '[') {
            if (depth + 1 > limits_.max_depth) return err("nesting too deep");
            return c == '{' ? object_value(depth + 1) : array_value(depth + 1);
        }
        if (c == '"') {
            auto s = string_value();
            if (!s) return std::unexpected(s.error());
            return string(std::move(*s));
        }
        if (c == '-' || (c >= '0' && c <= '9')) return number();
        if (literal("true")) return boolean(true);
        if (literal("false")) return boolean(false);
        if (literal("null")) return null();
        return err("unexpected character");
    }

    Result<Value> object_value(std::size_t depth) {
        ++pos_;   // '{'
        Value out = object({});
        skip_ws();
        if (peek() == '}') {
            ++pos_;
            return out;
        }
        while (true) {
            skip_ws();
            if (peek() != '"') return err("expected a key");
            auto key = string_value();
            if (!key) return std::unexpected(key.error());
            if (out.find(*key) != nullptr) return err("duplicate key");
            skip_ws();
            if (peek() != ':') return err("expected ':'");
            ++pos_;
            skip_ws();
            auto v = value(depth);
            if (!v) return v;
            out.members.push_back(Member{std::move(*key), std::move(*v)});
            skip_ws();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == '}') {
                ++pos_;
                return out;
            }
            return err("expected ',' or '}'");
        }
    }

    Result<Value> array_value(std::size_t depth) {
        ++pos_;   // '['
        Value out = array({});
        skip_ws();
        if (peek() == ']') {
            ++pos_;
            return out;
        }
        while (true) {
            skip_ws();
            auto v = value(depth);
            if (!v) return v;
            out.items.push_back(std::move(*v));
            skip_ws();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == ']') {
                ++pos_;
                return out;
            }
            return err("expected ',' or ']'");
        }
    }

    Result<Value> number() {
        const std::size_t start = pos_;
        bool negative = false;
        if (peek() == '-') {
            negative = true;
            ++pos_;
        }
        if (at_end() || peek() < '0' || peek() > '9') return err("invalid number");
        if (peek() == '0') {
            ++pos_;
            if (!at_end() && peek() >= '0' && peek() <= '9') return err("leading zero");
        } else {
            while (!at_end() && peek() >= '0' && peek() <= '9') ++pos_;
        }
        if (!at_end() && (peek() == '.' || peek() == 'e' || peek() == 'E')) return err("floats are not allowed");
        std::uint64_t magnitude = 0;
        const std::string_view digits = in_.substr(start + (negative ? 1 : 0), pos_ - start - (negative ? 1 : 0));
        const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), magnitude);
        if (ec != std::errc{} || ptr != digits.data() + digits.size()) return err("integer out of range");
        constexpr std::uint64_t kMaxPos = static_cast<std::uint64_t>(INT64_MAX);
        if (!negative && magnitude > kMaxPos) return err("integer out of range");
        if (negative && magnitude > kMaxPos + 1) return err("integer out of range");
        std::int64_t v = 0;
        if (negative) {
            v = magnitude == kMaxPos + 1 ? INT64_MIN : -static_cast<std::int64_t>(magnitude);
        } else {
            v = static_cast<std::int64_t>(magnitude);
        }
        return integer(v);
    }

    static void put_utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0U | (cp >> 6)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0U | (cp >> 12)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        } else {
            out.push_back(static_cast<char>(0xF0U | (cp >> 18)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        }
    }

    std::optional<std::uint32_t> hex4() noexcept {
        if (in_.size() - pos_ < 4) return std::nullopt;
        std::uint32_t v = 0;
        for (std::size_t k = 0; k < 4; ++k) {
            const char c = in_[pos_ + k];
            std::uint32_t d = 0;
            if (c >= '0' && c <= '9') d = static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') d = static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = static_cast<std::uint32_t>(c - 'A' + 10);
            else return std::nullopt;
            v = (v << 4) | d;
        }
        pos_ += 4;
        return v;
    }

    Result<std::string> string_value() {
        ++pos_;   // '"'
        std::string out;
        while (true) {
            if (at_end()) return err("unterminated string");
            const char c = in_[pos_];
            if (c == '"') {
                ++pos_;
                return out;
            }
            if (static_cast<unsigned char>(c) < 0x20) return err("control character in string");
            if (c != '\\') {
                out.push_back(c);
                ++pos_;
                continue;
            }
            ++pos_;
            if (at_end()) return err("unterminated escape");
            const char e = in_[pos_++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    auto cp = hex4();
                    if (!cp) return err("invalid \\u escape");
                    std::uint32_t code = *cp;
                    if (code >= 0xDC00 && code <= 0xDFFF) return err("lone surrogate");
                    if (code >= 0xD800 && code <= 0xDBFF) {
                        if (!in_.substr(pos_).starts_with("\\u")) return err("lone surrogate");
                        pos_ += 2;
                        auto lo = hex4();
                        if (!lo || *lo < 0xDC00 || *lo > 0xDFFF) return err("lone surrogate");
                        code = 0x10000 + ((code - 0xD800) << 10) + (*lo - 0xDC00);
                    }
                    put_utf8(out, code);
                    break;
                }
                default: return err("invalid escape");
            }
        }
    }
};

void dump_string(std::string& out, std::string_view s) {
    out.push_back('"');
    for (const char c : s) {
        switch (c) {
            case '"': out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    out.append(std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(c))));
                } else {
                    out.push_back(c);
                }
        }
    }
    out.push_back('"');
}

void dump(std::string& out, const Value& v) {
    switch (v.kind) {
        case Value::Kind::null: out.append("null"); break;
        case Value::Kind::boolean: out.append(v.boolean ? "true" : "false"); break;
        case Value::Kind::integer: out.append(std::format("{}", v.integer)); break;
        case Value::Kind::string: dump_string(out, v.string); break;
        case Value::Kind::array: {
            out.push_back('[');
            bool first = true;
            for (const auto& item : v.items) {
                if (!first) out.push_back(',');
                first = false;
                dump(out, item);
            }
            out.push_back(']');
            break;
        }
        case Value::Kind::object: {
            std::vector<const Member*> sorted;
            sorted.reserve(v.members.size());
            for (const auto& m : v.members) sorted.push_back(&m);
            std::ranges::sort(sorted, [](const Member* a, const Member* b) { return a->key < b->key; });
            out.push_back('{');
            bool first = true;
            for (const Member* m : sorted) {
                if (!first) out.push_back(',');
                first = false;
                dump_string(out, m->key);
                out.push_back(':');
                dump(out, m->value);
            }
            out.push_back('}');
            break;
        }
    }
}

}   // namespace

Result<Value> parse(std::string_view text, const Limits& limits) {
    if (text.size() > limits.max_bytes) return fail("limit", "JSON: input too large");
    if (!utf8_length(text)) return fail("parse", "JSON: invalid UTF-8");
    return Parser(text, limits).run();
}

std::string dump_canonical(const Value& value) {
    std::string out;
    dump(out, value);
    return out;
}

Result<Value> parse_canonical(std::string_view text, const Limits& limits) {
    auto v = parse(text, limits);
    if (!v) return v;
    if (dump_canonical(*v) != text) return fail("parse", "JSON: not in canonical form");
    return v;
}

}   // namespace astrala::license::cjson
