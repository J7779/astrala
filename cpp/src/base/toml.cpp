// TOML 1.0 parser. Python reference: tomllib (astrala/config.py reads astrala.toml with tomllib.load); the
// redefinition rules for tables, dotted keys, inline tables and arrays of tables follow tomllib's decisions.
#include "astrala/base/toml.hpp"

#include <charconv>
#include <cmath>
#include <format>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "astrala/base/text.hpp"
#include "utf8_internal.hpp"

namespace astrala::toml {

namespace {

struct Node;
using NodePtr = std::unique_ptr<Node>;

// A table, an array of tables, or a finished value (inline tables and value arrays are finished values: frozen).
struct Node {
    enum class Type { table, aot, value };
    Type type = Type::table;
    std::vector<std::pair<std::string, NodePtr>> children;   // table: members in order
    std::unordered_map<std::string, std::size_t> index;      // table: key -> position in children
    bool explicit_header = false;                            // table: defined by a [header]
    bool dotted = false;                                     // table: defined by dotted keys
    std::vector<NodePtr> tables;                             // aot: its tables
    Json value;                                              // value

    Node* child(std::string_view key) {
        const auto it = index.find(std::string(key));
        return it == index.end() ? nullptr : children[it->second].second.get();
    }
    Node* add(std::string key, NodePtr n) {
        index.emplace(key, children.size());
        children.emplace_back(std::move(key), std::move(n));
        return children.back().second.get();
    }
};

NodePtr make_node(Node::Type t) {
    auto n = std::make_unique<Node>();
    n->type = t;
    return n;
}

Json to_json(const Node& n) {
    switch (n.type) {
        case Node::Type::value: return n.value;
        case Node::Type::aot: {
            Json::Array a;
            a.reserve(n.tables.size());
            for (const auto& t : n.tables) a.push_back(to_json(*t));
            return Json(std::move(a));
        }
        case Node::Type::table: break;
    }
    Json::Object o;
    o.reserve(n.children.size());
    for (const auto& [k, c] : n.children) o.emplace_back(k, to_json(*c));
    return Json(std::move(o));
}

bool is_bare_key_char(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}
bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

int days_in_month(int y, int m) noexcept {
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
    return kDays[m - 1];
}

int two(std::string_view s, std::size_t at) noexcept {
    if (at + 2 > s.size() || !is_digit(s[at]) || !is_digit(s[at + 1])) return -1;
    return (s[at] - '0') * 10 + (s[at + 1] - '0');
}

bool valid_date(std::string_view s) noexcept {   // YYYY-MM-DD
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
    for (const std::size_t i : {0u, 1u, 2u, 3u}) {
        if (!is_digit(s[i])) return false;
    }
    const int y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
    const int m = two(s, 5);
    const int d = two(s, 8);
    return m >= 1 && m <= 12 && d >= 1 && d <= days_in_month(y, m);
}

bool valid_time(std::string_view s) noexcept {   // HH:MM:SS[.frac]
    if (s.size() < 8 || s[2] != ':' || s[5] != ':') return false;
    const int h = two(s, 0);
    const int m = two(s, 3);
    const int sec = two(s, 6);
    if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 59) return false;
    if (s.size() == 8) return true;
    if (s[8] != '.' || s.size() == 9) return false;
    for (std::size_t i = 9; i < s.size(); ++i) {
        if (!is_digit(s[i])) return false;
    }
    return true;
}

bool valid_offset(std::string_view s) noexcept {
    if (s == "Z" || s == "z") return true;
    if (s.size() != 6 || (s[0] != '+' && s[0] != '-') || s[3] != ':') return false;
    const int h = two(s, 1);
    const int m = two(s, 4);
    return h >= 0 && h <= 23 && m >= 0 && m <= 59;
}

// Digits of `base` with single underscores between digits; returns them without underscores, or "" if invalid.
std::string strip_underscores(std::string_view s, int base) {
    std::string out;
    bool prev_digit = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '_') {
            if (!prev_digit || i + 1 >= s.size()) return {};
            prev_digit = false;
            continue;
        }
        bool ok = false;
        if (base == 16) ok = is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        else if (base == 8) ok = c >= '0' && c <= '7';
        else if (base == 2) ok = c == '0' || c == '1';
        else ok = is_digit(c);
        if (!ok) return {};
        out.push_back(c);
        prev_digit = true;
    }
    return out;
}

class Parser {
public:
    explicit Parser(std::string_view text) : s_(text) {}

    Result<Json> run() {
        for (std::size_t i = 0; i < s_.size();) {
            std::uint32_t cp = 0;
            const std::size_t n = detail::decode_utf8(s_, i, cp);
            if (n == 0) {
                pos_ = i;
                return err("invalid UTF-8");
            }
            i += n;
        }
        Node* current = &root_;
        while (pos_ < s_.size()) {
            skip_ws();
            if (at_end()) break;
            const char c = peek();
            if (c == '#' || c == '\n' || c == '\r') {
                if (auto st = end_of_line(); !st) return std::unexpected(st.error());
                continue;
            }
            if (c == '[') {
                auto t = header();
                if (!t) return std::unexpected(t.error());
                current = *t;
            } else {
                if (auto st = keyval(*current, 0); !st) return std::unexpected(st.error());
            }
            if (auto st = end_of_line(); !st) return std::unexpected(st.error());
        }
        return to_json(root_);
    }

private:
    std::string_view s_;
    std::size_t pos_ = 0;
    Node root_;

    [[nodiscard]] bool at_end() const noexcept { return pos_ >= s_.size(); }
    [[nodiscard]] char peek(std::size_t ahead = 0) const noexcept {
        return pos_ + ahead < s_.size() ? s_[pos_ + ahead] : '\0';
    }

    std::unexpected<Error> err(std::string_view what) const {
        std::size_t line = 1;
        std::size_t col = 1;
        for (std::size_t i = 0; i < pos_ && i < s_.size(); ++i) {
            if (s_[i] == '\n') {
                ++line;
                col = 1;
            } else {
                ++col;
            }
        }
        return fail("parse", std::format("line {}, column {}: {}", line, col, what), 400);
    }

    void skip_ws() noexcept {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t')) ++pos_;
    }

    // At '#': skips the comment (control characters other than tab are errors).
    Status comment() {
        ++pos_;
        while (pos_ < s_.size() && s_[pos_] != '\n') {
            const auto u = static_cast<unsigned char>(s_[pos_]);
            if (u == '\r' && peek(1) == '\n') break;
            if ((u < 0x20 && u != '\t') || u == 0x7F) return err("control character in a comment");
            ++pos_;
        }
        return {};
    }

    // Optional whitespace and comment, then a newline or the end of the document.
    Status end_of_line() {
        skip_ws();
        if (peek() == '#') {
            if (auto st = comment(); !st) return st;
        }
        if (at_end()) return {};
        if (peek() == '\n') {
            ++pos_;
            return {};
        }
        if (peek() == '\r' && peek(1) == '\n') {
            pos_ += 2;
            return {};
        }
        return err("expected the end of the line");
    }

    // Whitespace, newlines and comments (inside arrays).
    Status skip_ws_nl_comments() {
        for (;;) {
            skip_ws();
            if (peek() == '#') {
                if (auto st = comment(); !st) return st;
            } else if (peek() == '\n') {
                ++pos_;
            } else if (peek() == '\r' && peek(1) == '\n') {
                pos_ += 2;
            } else {
                return {};
            }
        }
    }

    Result<std::vector<std::string>> key() {
        std::vector<std::string> parts;
        for (;;) {
            skip_ws();
            if (parts.size() >= kMaxKeyParts) return err("key has too many parts");
            const char c = peek();
            if (c == '"') {
                if (s_.substr(pos_).starts_with("\"\"\"")) return err("multi-line strings cannot be keys");
                auto s = basic_string();
                if (!s) return std::unexpected(s.error());
                parts.push_back(std::move(*s));
            } else if (c == '\'') {
                if (s_.substr(pos_).starts_with("'''")) return err("multi-line strings cannot be keys");
                auto s = literal_string();
                if (!s) return std::unexpected(s.error());
                parts.push_back(std::move(*s));
            } else if (is_bare_key_char(c)) {
                const std::size_t start = pos_;
                while (pos_ < s_.size() && is_bare_key_char(s_[pos_])) ++pos_;
                parts.emplace_back(s_.substr(start, pos_ - start));
            } else {
                return err("expected a key");
            }
            skip_ws();
            if (peek() != '.') return parts;
            ++pos_;
        }
    }

    Result<Node*> header() {
        const bool aot = peek(1) == '[';
        pos_ += aot ? 2 : 1;
        auto parts = key();
        if (!parts) return std::unexpected(parts.error());
        skip_ws();
        if (aot ? !s_.substr(pos_).starts_with("]]") : peek() != ']') return err(aot ? "expected ']]'" : "expected ']'");
        pos_ += aot ? 2 : 1;
        Node* t = &root_;
        for (std::size_t i = 0; i + 1 < parts->size(); ++i) {
            Node* c = t->child((*parts)[i]);
            if (c == nullptr) {
                c = t->add((*parts)[i], make_node(Node::Type::table));
            } else if (c->type == Node::Type::aot) {
                c = c->tables.back().get();
            } else if (c->type == Node::Type::value) {
                return err("cannot extend a value with a table");
            }
            t = c;
        }
        const std::string& last = parts->back();
        Node* c = t->child(last);
        if (aot) {
            if (c == nullptr) c = t->add(last, make_node(Node::Type::aot));
            if (c->type != Node::Type::aot) return err("cannot redefine a table or value as an array of tables");
            c->tables.push_back(make_node(Node::Type::table));
            return c->tables.back().get();
        }
        if (c == nullptr) {
            c = t->add(last, make_node(Node::Type::table));
        } else if (c->type != Node::Type::table || c->explicit_header || c->dotted) {
            return err("table defined twice");
        }
        c->explicit_header = true;
        return c;
    }

    Status keyval(Node& table, std::size_t depth) {
        auto parts = key();
        if (!parts) return std::unexpected(parts.error());
        skip_ws();
        if (peek() != '=') return err("expected '=' after a key");
        ++pos_;
        skip_ws();
        auto v = value(depth);
        if (!v) return std::unexpected(v.error());
        Node* t = &table;
        for (std::size_t i = 0; i + 1 < parts->size(); ++i) {
            Node* c = t->child((*parts)[i]);
            if (c == nullptr) {
                c = t->add((*parts)[i], make_node(Node::Type::table));
            } else if (c->type != Node::Type::table || c->explicit_header) {
                return err("cannot add keys to this table with dotted keys");
            }
            c->dotted = true;
            t = c;
        }
        if (t->child(parts->back()) != nullptr) return err(std::format("duplicate key '{}'", text::clean_line(parts->back(), 100)));
        auto n = make_node(Node::Type::value);
        n->value = std::move(*v);
        t->add(parts->back(), std::move(n));
        return {};
    }

    Result<Json> value(std::size_t depth) {
        if (at_end()) return err("expected a value");
        const char c = peek();
        if (c == '"') {
            auto s = s_.substr(pos_).starts_with("\"\"\"") ? ml_basic_string() : basic_string();
            if (!s) return std::unexpected(s.error());
            return Json(std::move(*s));
        }
        if (c == '\'') {
            auto s = s_.substr(pos_).starts_with("'''") ? ml_literal_string() : literal_string();
            if (!s) return std::unexpected(s.error());
            return Json(std::move(*s));
        }
        if (c == '[') return array(depth);
        if (c == '{') return inline_table(depth);
        if (s_.substr(pos_).starts_with("true")) {
            pos_ += 4;
            return Json(true);
        }
        if (s_.substr(pos_).starts_with("false")) {
            pos_ += 5;
            return Json(false);
        }
        return number_or_datetime();
    }

    Result<Json> array(std::size_t depth) {
        if (depth >= kMaxValueDepth) return err("arrays nested too deeply");
        ++pos_;
        Json::Array out;
        for (;;) {
            if (auto st = skip_ws_nl_comments(); !st) return std::unexpected(st.error());
            if (peek() == ']') {
                ++pos_;
                return Json(std::move(out));
            }
            auto v = value(depth + 1);
            if (!v) return v;
            out.push_back(std::move(*v));
            if (auto st = skip_ws_nl_comments(); !st) return std::unexpected(st.error());
            if (peek() == ',') {
                ++pos_;
            } else if (peek() == ']') {
                ++pos_;
                return Json(std::move(out));
            } else {
                return err("expected ',' or ']' in an array");
            }
        }
    }

    Result<Json> inline_table(std::size_t depth) {
        if (depth >= kMaxValueDepth) return err("inline tables nested too deeply");
        ++pos_;
        Node table;
        skip_ws();
        if (peek() == '}') {
            ++pos_;
            return to_json(table);
        }
        for (;;) {
            if (auto st = keyval(table, depth + 1); !st) return std::unexpected(st.error());
            skip_ws();
            if (peek() == ',') {
                ++pos_;
                skip_ws();
                if (peek() == '}') return err("trailing comma in an inline table");
            } else if (peek() == '}') {
                ++pos_;
                return to_json(table);
            } else {
                return err("expected ',' or '}' in an inline table");
            }
        }
    }

    // ---- strings

    Status check_char(unsigned char u, bool multiline) {
        if (u == '\t') return {};
        if (multiline && u == '\n') return {};
        if (u < 0x20 || u == 0x7F) return err("control character in a string");
        return {};
    }

    Status escape(std::string& out) {
        const char e = peek(1);
        pos_ += 2;
        switch (e) {
            case 'b': out.push_back('\b'); return {};
            case 't': out.push_back('\t'); return {};
            case 'n': out.push_back('\n'); return {};
            case 'f': out.push_back('\f'); return {};
            case 'r': out.push_back('\r'); return {};
            case '"': out.push_back('"'); return {};
            case '\\': out.push_back('\\'); return {};
            case 'u':
            case 'U': {
                const std::size_t n = e == 'u' ? 4 : 8;
                if (pos_ + n > s_.size()) return err("truncated unicode escape");
                std::uint32_t cp = 0;
                for (std::size_t i = 0; i < n; ++i) {
                    const char h = s_[pos_ + i];
                    std::uint32_t d = 0;
                    if (is_digit(h)) d = static_cast<std::uint32_t>(h - '0');
                    else if (h >= 'a' && h <= 'f') d = static_cast<std::uint32_t>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') d = static_cast<std::uint32_t>(h - 'A' + 10);
                    else return err("invalid unicode escape");
                    cp = (cp << 4) | d;
                }
                if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return err("unicode escape is not a scalar value");
                pos_ += n;
                detail::append_utf8(out, cp);
                return {};
            }
            default: pos_ -= 2; return err("invalid escape sequence");
        }
    }

    Result<std::string> basic_string() {
        ++pos_;
        std::string out;
        for (;;) {
            if (at_end()) return err("unterminated string");
            const auto u = static_cast<unsigned char>(s_[pos_]);
            if (u == '"') {
                ++pos_;
                return out;
            }
            if (u == '\\') {
                if (auto st = escape(out); !st) return std::unexpected(st.error());
                continue;
            }
            if (auto st = check_char(u, false); !st) return std::unexpected(st.error());
            out.push_back(static_cast<char>(u));
            ++pos_;
        }
    }

    Result<std::string> literal_string() {
        ++pos_;
        std::string out;
        for (;;) {
            if (at_end()) return err("unterminated string");
            const auto u = static_cast<unsigned char>(s_[pos_]);
            if (u == '\'') {
                ++pos_;
                return out;
            }
            if (auto st = check_char(u, false); !st) return std::unexpected(st.error());
            out.push_back(static_cast<char>(u));
            ++pos_;
        }
    }

    // A newline right after the opening delimiter is dropped.
    void skip_first_newline() noexcept {
        if (peek() == '\n') {
            ++pos_;
        } else if (peek() == '\r' && peek(1) == '\n') {
            pos_ += 2;
        }
    }

    // At a run of `q` quotes inside a multi-line string: true (and the trailing quotes appended) if it closes it.
    Result<bool> closing(char q, std::string& out) {
        std::size_t n = 0;
        while (peek(n) == q) ++n;
        if (n < 3) {
            out.append(n, q);
            pos_ += n;
            return false;
        }
        if (n > 5) return err("too many quotes at the end of a multi-line string");
        out.append(n - 3, q);
        pos_ += n;
        return true;
    }

    Result<std::string> ml_basic_string() {
        pos_ += 3;
        skip_first_newline();
        std::string out;
        for (;;) {
            if (at_end()) return err("unterminated multi-line string");
            const auto u = static_cast<unsigned char>(s_[pos_]);
            if (u == '"') {
                auto done = closing('"', out);
                if (!done) return std::unexpected(done.error());
                if (*done) return out;
                continue;
            }
            if (u == '\\') {
                // Line-ending backslash: trims whitespace up to and including the newlines after it.
                std::size_t k = pos_ + 1;
                while (k < s_.size() && (s_[k] == ' ' || s_[k] == '\t')) ++k;
                if (k < s_.size() && (s_[k] == '\n' || (s_[k] == '\r' && k + 1 < s_.size() && s_[k + 1] == '\n'))) {
                    pos_ = k;
                    while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' ||
                                                (s_[pos_] == '\r' && peek(1) == '\n'))) {
                        ++pos_;
                    }
                    continue;
                }
                if (auto st = escape(out); !st) return std::unexpected(st.error());
                continue;
            }
            if (u == '\r' && peek(1) == '\n') {
                out.push_back('\n');
                pos_ += 2;
                continue;
            }
            if (auto st = check_char(u, true); !st) return std::unexpected(st.error());
            out.push_back(static_cast<char>(u));
            ++pos_;
        }
    }

    Result<std::string> ml_literal_string() {
        pos_ += 3;
        skip_first_newline();
        std::string out;
        for (;;) {
            if (at_end()) return err("unterminated multi-line string");
            const auto u = static_cast<unsigned char>(s_[pos_]);
            if (u == '\'') {
                auto done = closing('\'', out);
                if (!done) return std::unexpected(done.error());
                if (*done) return out;
                continue;
            }
            if (u == '\r' && peek(1) == '\n') {
                out.push_back('\n');
                pos_ += 2;
                continue;
            }
            if (auto st = check_char(u, true); !st) return std::unexpected(st.error());
            out.push_back(static_cast<char>(u));
            ++pos_;
        }
    }

    // ---- numbers and dates

    static bool token_char(char c) noexcept {
        return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '+' || c == '-' ||
               c == '.' || c == ':';
    }

    Result<Json> number_or_datetime() {
        const std::size_t start = pos_;
        while (pos_ < s_.size() && token_char(s_[pos_])) ++pos_;
        // "1979-05-27 07:32:00": a date, one space, and a time.
        if (pos_ - start == 10 && valid_date(s_.substr(start, 10)) && peek() == ' ' && is_digit(peek(1)) &&
            is_digit(peek(2)) && peek(3) == ':') {
            ++pos_;
            while (pos_ < s_.size() && token_char(s_[pos_])) ++pos_;
        }
        const std::string_view tok = s_.substr(start, pos_ - start);
        if (tok.empty()) {
            pos_ = start;
            return err("expected a value");
        }
        if (tok.size() >= 10 && tok[4] == '-' && is_digit(tok[0])) return datetime(tok, start);
        if (tok.size() >= 8 && tok[2] == ':') {
            if (!valid_time(tok)) {
                pos_ = start;
                return err("invalid local time");
            }
            return Json(std::string(tok));
        }
        return number(tok, start);
    }

    Result<Json> datetime(std::string_view tok, std::size_t start) {
        const auto bad = [&] {
            pos_ = start;
            return err("invalid date or date-time");
        };
        if (!valid_date(tok.substr(0, 10))) return bad();
        if (tok.size() == 10) return Json(std::string(tok));
        const char sep = tok[10];
        if (sep != 'T' && sep != 't' && sep != ' ') return bad();
        std::string_view rest = tok.substr(11);
        std::size_t tz = rest.find_first_of("Zz+-");
        const std::string_view time = rest.substr(0, tz == std::string_view::npos ? rest.size() : tz);
        if (!valid_time(time)) return bad();
        if (tz != std::string_view::npos && !valid_offset(rest.substr(tz))) return bad();
        return Json(std::string(tok));
    }

    Result<Json> number(std::string_view tok, std::size_t start) {
        const auto bad = [&](std::string_view what) {
            pos_ = start;
            return err(what);
        };
        std::string_view body = tok;
        bool negative = false;
        if (body[0] == '+' || body[0] == '-') {
            negative = body[0] == '-';
            body.remove_prefix(1);
        }
        if (body == "inf") return Json(negative ? "-inf" : "inf");
        if (body == "nan") return Json("nan");
        if (body.size() > 2 && body[0] == '0' && (body[1] == 'x' || body[1] == 'o' || body[1] == 'b')) {
            if (tok[0] == '+' || tok[0] == '-') return bad("a sign is not allowed on hex, octal or binary integers");
            const int base = body[1] == 'x' ? 16 : body[1] == 'o' ? 8 : 2;
            const std::string digits = strip_underscores(body.substr(2), base);
            if (digits.empty()) return bad("invalid integer");
            std::int64_t v = 0;
            const auto r = std::from_chars(digits.data(), digits.data() + digits.size(), v, base);
            if (r.ec == std::errc::result_out_of_range) return bad("integer out of range");
            if (r.ec != std::errc{} || r.ptr != digits.data() + digits.size()) return bad("invalid integer");
            return Json(v);
        }
        const bool is_float = body.find_first_of(".eE") != std::string_view::npos;
        // Integer part (up to '.', 'e' or 'E').
        const std::size_t int_end = std::min(body.find_first_of(".eE"), body.size());
        const std::string_view int_part = body.substr(0, int_end);
        const std::string int_digits = strip_underscores(int_part, 10);
        if (int_digits.empty()) return bad("invalid number");
        if (int_digits.size() > 1 && int_digits[0] == '0') return bad("leading zeros are not allowed");
        if (!is_float) {
            const std::string full = (negative ? "-" : "") + int_digits;
            std::int64_t v = 0;
            const auto r = std::from_chars(full.data(), full.data() + full.size(), v);
            if (r.ec == std::errc::result_out_of_range) return bad("integer out of range");
            if (r.ec != std::errc{} || r.ptr != full.data() + full.size()) return bad("invalid integer");
            return Json(v);
        }
        std::string norm = (negative ? "-" : "") + int_digits;
        std::string_view rest = body.substr(int_end);
        if (!rest.empty() && rest[0] == '.') {
            const std::size_t frac_end = std::min(rest.find_first_of("eE"), rest.size());
            const std::string frac = strip_underscores(rest.substr(1, frac_end - 1), 10);
            if (frac.empty()) return bad("invalid float");
            norm += '.';
            norm += frac;
            rest = rest.substr(frac_end);
        }
        if (!rest.empty()) {
            // rest starts with e/E
            std::string_view exp = rest.substr(1);
            norm += 'e';
            if (!exp.empty() && (exp[0] == '+' || exp[0] == '-')) {
                norm += exp[0];
                exp.remove_prefix(1);
            }
            const std::string ed = strip_underscores(exp, 10);
            if (ed.empty()) return bad("invalid float exponent");
            norm += ed;
        }
        double d = 0.0;
        const auto r = std::from_chars(norm.data(), norm.data() + norm.size(), d);
        if (r.ptr != norm.data() + norm.size()) return bad("invalid float");
        if (r.ec == std::errc::result_out_of_range && std::isinf(d)) return bad("float out of range");
        if (r.ec != std::errc{} && r.ec != std::errc::result_out_of_range) return bad("invalid float");
        return Json(d);
    }
};

}   // namespace

Result<Json> parse(std::string_view text) {
    if (text.size() > kMaxBytes) return fail("parse", "TOML document too large", 413);
    Parser p(text);
    return p.run();
}

}   // namespace astrala::toml
