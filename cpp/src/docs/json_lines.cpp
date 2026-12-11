// JSON / JSONL flattened into `path: value` lines for knowledge bases, ported from astrala/extract.py (_flatten,
// _json_lines). A small JSON reader of its own (this library keeps astrala::Json out) that accepts what CPython's
// json.loads accepts (including NaN / Infinity) and prints scalars as Python's str() does.
#include <charconv>
#include <cmath>
#include <format>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "astrala/docs/extract.hpp"
#include "text_util.hpp"

namespace astrala::docs {

namespace {

constexpr std::size_t kJsonMaxDepth = 256;         // deeper documents stay raw text (CPython: about 990)
constexpr std::size_t kJsonMaxIntDigits = 4300;     // CPython's int max_str_digits
constexpr std::size_t kJsonMaxDictItems = 5000;     // _flatten: list(v.items())[:5000]
constexpr std::size_t kJsonMaxListItems = 20000;    // _flatten: v[:20000]

struct JValue;
using JObject = std::vector<std::pair<std::string, std::unique_ptr<JValue>>>;
using JArray = std::vector<std::unique_ptr<JValue>>;
struct JValue {
    // scalar: the text str(v) gives; object / array: children
    std::variant<std::string, JObject, JArray> v;
};

// Python repr(float).
std::string py_float(double d) {
    if (std::isnan(d)) return "nan";
    if (std::isinf(d)) return d < 0 ? "-inf" : "inf";
    std::array<char, 64> buf{};
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), d, std::chars_format::scientific);
    const std::string_view sci(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
    const bool neg = sci.starts_with('-');
    const std::size_t e = sci.find('e');
    std::string digits;
    for (const char c : sci.substr(neg ? 1 : 0, e - (neg ? 1 : 0)))
        if (c != '.') digits.push_back(c);
    int exp = 0;
    std::from_chars(sci.data() + e + 1 + (sci[e + 1] == '+' ? 1 : 0), sci.data() + sci.size(), exp);
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
    std::string out = neg ? "-" : "";
    if (exp < -4 || exp >= 16) {
        out += digits.substr(0, 1);
        if (digits.size() > 1) out += "." + digits.substr(1);
        out += std::format("e{}{:02}", exp < 0 ? '-' : '+', exp < 0 ? -exp : exp);
        return out;
    }
    if (exp < 0) {
        out += "0." + std::string(static_cast<std::size_t>(-exp - 1), '0') + digits;
    } else {
        const auto ip = static_cast<std::size_t>(exp) + 1;
        if (digits.size() <= ip) out += digits + std::string(ip - digits.size(), '0') + ".0";
        else out += digits.substr(0, ip) + "." + digits.substr(ip);
    }
    return out;
}

class Parser {
public:
    explicit Parser(std::string_view s) : s_(s) {}

    std::unique_ptr<JValue> document() {
        ws();
        auto v = value(0);
        if (!v) return nullptr;
        ws();
        return i_ == s_.size() ? std::move(v) : nullptr;
    }

private:
    void ws() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) ++i_;
    }
    bool lit(std::string_view w) {
        if (s_.substr(i_).starts_with(w)) {
            i_ += w.size();
            return true;
        }
        return false;
    }
    static std::unique_ptr<JValue> scalar(std::string t) {
        auto v = std::make_unique<JValue>();
        v->v = std::move(t);
        return v;
    }
    std::unique_ptr<JValue> value(std::size_t depth) {
        if (depth > kJsonMaxDepth || i_ >= s_.size()) return nullptr;
        const char c = s_[i_];
        if (c == '{') return object(depth);
        if (c == '[') return array(depth);
        if (c == '"') {
            auto str = string();
            return str ? scalar(std::move(*str)) : nullptr;
        }
        if (lit("true")) return scalar("True");
        if (lit("false")) return scalar("False");
        if (lit("null")) return scalar("None");
        if (lit("NaN")) return scalar("nan");
        if (lit("Infinity")) return scalar("inf");
        if (lit("-Infinity")) return scalar("-inf");
        return number();
    }
    std::unique_ptr<JValue> number() {
        const std::size_t start = i_;
        if (i_ < s_.size() && s_[i_] == '-') ++i_;
        const std::size_t int_start = i_;
        if (i_ < s_.size() && s_[i_] == '0') ++i_;
        else if (i_ < s_.size() && s_[i_] >= '1' && s_[i_] <= '9') while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
        else return nullptr;
        const std::size_t int_end = i_;
        bool is_float = false;
        if (i_ + 1 < s_.size() && s_[i_] == '.' && s_[i_ + 1] >= '0' && s_[i_ + 1] <= '9') {
            is_float = true;
            ++i_;
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
        }
        if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
            std::size_t k = i_ + 1;
            if (k < s_.size() && (s_[k] == '+' || s_[k] == '-')) ++k;
            if (k < s_.size() && s_[k] >= '0' && s_[k] <= '9') {
                while (k < s_.size() && s_[k] >= '0' && s_[k] <= '9') ++k;
                i_ = k;
                is_float = true;
            }
        }
        const std::string_view text = s_.substr(start, i_ - start);
        if (!is_float) {
            if (int_end - int_start > kJsonMaxIntDigits) return nullptr;
            if (text == "-0") return scalar("0");
            return scalar(std::string(text));
        }
        double d = 0;
        const auto r = std::from_chars(text.data(), text.data() + text.size(), d);
        if (r.ec == std::errc::result_out_of_range) {
            // Overflow: +-inf; underflow: +-0.0 (as float() does).
            const bool neg = text.starts_with('-');
            const std::size_t e = text.find_first_of("eE");
            const bool tiny = e != std::string_view::npos && text.substr(e + 1).starts_with('-');
            return scalar(tiny ? (neg ? "-0.0" : "0.0") : (neg ? "-inf" : "inf"));
        }
        if (r.ec != std::errc()) return nullptr;
        return scalar(py_float(d));
    }
    static int hex4(std::string_view h) {
        int v = 0;
        for (const char c : h) {
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else return -1;
        }
        return v;
    }
    std::optional<std::string> string() {
        ++i_;   // opening quote
        std::string out;
        while (i_ < s_.size()) {
            const char c = s_[i_];
            if (c == '"') {
                ++i_;
                return out;
            }
            if (static_cast<unsigned char>(c) < 0x20) return std::nullopt;   // strict: no control characters
            if (c != '\\') {
                out.push_back(c);
                ++i_;
                continue;
            }
            if (i_ + 1 >= s_.size()) return std::nullopt;
            const char e = s_[i_ + 1];
            i_ += 2;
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
                if (i_ + 4 > s_.size()) return std::nullopt;
                int u = hex4(s_.substr(i_, 4));
                if (u < 0) return std::nullopt;
                i_ += 4;
                if (u >= 0xD800 && u <= 0xDBFF && i_ + 6 <= s_.size() && s_[i_] == '\\' && s_[i_ + 1] == 'u') {
                    const int lo = hex4(s_.substr(i_ + 2, 4));
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                        i_ += 6;
                    }
                }
                text::append_utf8(out, static_cast<char32_t>(u));   // a lone surrogate becomes U+FFFD
                break;
            }
            default:
                return std::nullopt;
            }
        }
        return std::nullopt;
    }
    std::unique_ptr<JValue> object(std::size_t depth) {
        ++i_;
        auto v = std::make_unique<JValue>();
        JObject obj;
        ws();
        if (i_ < s_.size() && s_[i_] == '}') {
            ++i_;
            v->v = std::move(obj);
            return v;
        }
        while (true) {
            ws();
            if (i_ >= s_.size() || s_[i_] != '"') return nullptr;
            auto key = string();
            if (!key) return nullptr;
            ws();
            if (i_ >= s_.size() || s_[i_] != ':') return nullptr;
            ++i_;
            ws();
            auto item = value(depth + 1);
            if (!item) return nullptr;
            // dict semantics: a repeated key keeps its first position and takes the last value
            bool replaced = false;
            for (auto& [k, x] : obj)
                if (k == *key) {
                    x = std::move(item);
                    replaced = true;
                    break;
                }
            if (!replaced) obj.emplace_back(std::move(*key), std::move(item));
            ws();
            if (i_ < s_.size() && s_[i_] == ',') {
                ++i_;
                continue;
            }
            if (i_ < s_.size() && s_[i_] == '}') {
                ++i_;
                break;
            }
            return nullptr;
        }
        v->v = std::move(obj);
        return v;
    }
    std::unique_ptr<JValue> array(std::size_t depth) {
        ++i_;
        auto v = std::make_unique<JValue>();
        JArray arr;
        ws();
        if (i_ < s_.size() && s_[i_] == ']') {
            ++i_;
            v->v = std::move(arr);
            return v;
        }
        while (true) {
            ws();
            auto item = value(depth + 1);
            if (!item) return nullptr;
            arr.push_back(std::move(item));
            ws();
            if (i_ < s_.size() && s_[i_] == ',') {
                ++i_;
                continue;
            }
            if (i_ < s_.size() && s_[i_] == ']') {
                ++i_;
                break;
            }
            return nullptr;
        }
        v->v = std::move(arr);
        return v;
    }

    std::string_view s_;
    std::size_t i_ = 0;
};

void flatten(const JValue& v, const std::string& path, std::vector<std::string>& out, std::ptrdiff_t& budget) {
    if (budget <= 0) return;
    if (const auto* o = std::get_if<JObject>(&v.v)) {
        std::size_t n = 0;
        for (const auto& [k, x] : *o) {
            if (n++ >= kJsonMaxDictItems) break;
            flatten(*x, path.empty() ? k : path + "." + k, out, budget);
        }
    } else if (const auto* a = std::get_if<JArray>(&v.v)) {
        for (std::size_t i = 0; i < a->size() && i < kJsonMaxListItems; ++i) flatten(*(*a)[i], std::format("{}[{}]", path, i), out, budget);
    } else {
        const auto& s = std::get<std::string>(v.v);
        std::string line = path.empty() ? s : path + ": " + s;
        budget -= static_cast<std::ptrdiff_t>(text::code_points(line) + 1);
        out.push_back(std::move(line));
    }
}

std::string join_lines(const std::vector<std::string>& v) {
    std::string o;
    for (std::size_t i = 0; i < v.size(); ++i) o += (i ? "\n" : "") + v[i];
    return o;
}

// str.splitlines() boundaries: \n \r \r\n \v \f \x1c \x1d \x1e \x85
std::vector<std::string_view> split_lines(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t at = i;
        const char32_t cp = text::next_code_point(s, i);
        const bool br = cp == U'\n' || cp == U'\r' || cp == U'\v' || cp == U'\f' || cp == 0x1c || cp == 0x1d ||
                        cp == 0x1e || cp == 0x85 || cp == 0x2028 || cp == 0x2029;
        if (!br) continue;
        out.push_back(s.substr(start, at - start));
        if (cp == U'\r' && i < s.size() && s[i] == '\n') ++i;
        start = i;
    }
    if (start < s.size()) out.push_back(s.substr(start));
    return out;
}

}   // namespace

std::string json_lines_text(std::string_view text_utf8, bool lines_mode, std::size_t max_chars) {
    auto budget = static_cast<std::ptrdiff_t>(std::min<std::size_t>(max_chars, PTRDIFF_MAX));
    if (lines_mode) {
        std::string blocks;
        std::size_t n = 0;
        for (const std::string_view line : split_lines(text_utf8)) {
            ++n;
            if (text::py_strip(line).empty()) continue;
            std::vector<std::string> out;
            auto doc = Parser(line).document();
            if (doc) flatten(*doc, "", out, budget);
            else out = {std::string(line)};
            blocks += std::format("{}[record {}]\n{}", blocks.empty() ? "" : "\n\n", n, join_lines(out));
            if (budget <= 0) break;
        }
        return blocks;
    }
    auto doc = Parser(text_utf8).document();
    if (!doc) return std::string(text_utf8);
    std::vector<std::string> out;
    flatten(*doc, "", out, budget);
    return join_lines(out);
}

}   // namespace astrala::docs
