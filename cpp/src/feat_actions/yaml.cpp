// YAML subset parser. Python reference: astrala/actions.py load_spec (yaml.load with _NoAliasLoader, a SafeLoader
// subclass refusing aliases) and the PyYAML 6 pure-Python scanner/resolver/constructor rules it relies on
// (scan_plain, scan_plain_spaces, scan_flow_scalar*, scan_block_scalar*, Resolver implicit patterns,
// SafeConstructor construct_yaml_int/float/bool/null/timestamp, flatten_mapping for "<<").
#include "astrala/feat_actions/yaml.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "astrala/base/text.hpp"

namespace astrala::feat_actions {

namespace {

constexpr bool is_break_or_end(char c) noexcept { return c == '\n' || c == '\0'; }
constexpr bool is_blank_or_end(char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\0'; }
constexpr bool is_flow_indicator(char c) noexcept { return c == ',' || c == '[' || c == ']' || c == '{' || c == '}'; }
constexpr bool digit(char c) noexcept { return c >= '0' && c <= '9'; }
constexpr std::size_t kMaxSimpleKey = 1024;   // PyYAML: a simple key is at most 1024 characters

struct Fail {
    std::string code, message;
};

// The scalar text plus whether it was plain (subject to implicit resolution).
struct Scalar {
    std::string text;
    bool plain = false;
};

class Parser {
public:
    explicit Parser(std::string text) : s_(std::move(text)) {}

    Result<Json> run() {
        if (auto f = document(); f) return std::unexpected(Error{f->code, f->message, 400});
        return std::move(result_);
    }

private:
    std::string s_;
    std::size_t pos_ = 0;
    std::size_t line_start_ = 0;
    std::size_t line_no_ = 1;
    std::size_t depth_ = 0;
    std::size_t nodes_ = 0;
    Json result_;
    std::optional<Fail> fail_;

    // ------------------------------------------------------------------ low level
    [[nodiscard]] char at(std::size_t i) const noexcept { return i < s_.size() ? s_[i] : '\0'; }
    [[nodiscard]] char ch() const noexcept { return at(pos_); }
    [[nodiscard]] char peek(std::size_t k) const noexcept { return at(pos_ + k); }
    [[nodiscard]] bool eof() const noexcept { return pos_ >= s_.size(); }
    [[nodiscard]] long column() const noexcept { return static_cast<long>(pos_ - line_start_); }
    void forward(std::size_t n = 1) {
        for (std::size_t i = 0; i < n && pos_ < s_.size(); ++i) {
            if (s_[pos_] == '\n') {
                ++line_no_;
                line_start_ = pos_ + 1;
            }
            ++pos_;
        }
    }
    Fail err(std::string code, std::string what) const {
        return Fail{std::move(code), std::format("{} (line {}, column {})", what, line_no_, column() + 1)};
    }
    // A document marker "---" / "..." at the start of a line, followed by a blank or the end.
    [[nodiscard]] bool at_doc_marker() const noexcept {
        if (column() != 0) return false;
        const std::string_view m = std::string_view(s_).substr(pos_, 3);
        return (m == "---" || m == "...") && is_blank_or_end(peek(3));
    }
    // scan_to_next_token: spaces, comments, line breaks. A tab where a token starts is an error, as PyYAML.
    std::optional<Fail> skip_to_token() {
        while (true) {
            while (ch() == ' ') forward();
            if (ch() == '#') {
                while (!is_break_or_end(ch())) forward();
            }
            if (ch() == '\n') {
                forward();
                continue;
            }
            if (ch() == '\t') return err("ScannerError", "while scanning for the next token: found character '\\t' that cannot start any token");
            return std::nullopt;
        }
    }
    // Spaces (and a comment) up to the end of the current line; false when something else follows.
    std::optional<Fail> expect_line_end() {
        while (ch() == ' ') forward();
        if (ch() == '\t') return err("ScannerError", "while scanning for the next token: found character '\\t' that cannot start any token");
        if (ch() == '#') {
            while (!is_break_or_end(ch())) forward();
        }
        if (!is_break_or_end(ch())) return err("ParserError", "while parsing a block mapping: expected <block end>");
        return std::nullopt;
    }
    std::optional<Fail> enter() {
        if (++depth_ > kMaxYamlDepth) return Fail{"RecursionError", "The document is nested too deeply."};
        if (++nodes_ > kMaxYamlNodes) return Fail{"RecursionError", "The document has too many nodes."};
        return std::nullopt;
    }
    void leave() noexcept { --depth_; }

    // ------------------------------------------------------------------ document
    std::optional<Fail> document() {
        if (std::string_view(s_).starts_with("\xEF\xBB\xBF")) {
            s_.erase(0, 3);
        }
        if (auto f = skip_to_token()) return f;
        while (ch() == '%' && column() == 0) {
            if (std::string_view(s_).substr(pos_, 6) != "%YAML ") return err("ParserError", "directives other than %YAML are not supported");
            while (!is_break_or_end(ch())) forward();
            if (auto f = skip_to_token()) return f;
            if (!(at_doc_marker() && peek(0) == '-')) return err("ParserError", "expected '<document start>'");
        }
        if (at_doc_marker() && ch() == '-') {
            forward(3);
        }
        Json value;
        if (auto f = skip_to_token()) return f;
        if (!eof() && !at_doc_marker()) {
            if (auto f = node_at(column(), -1, value)) return f;
        }
        if (auto f = skip_to_token()) return f;
        if (at_doc_marker() && ch() == '.') {
            forward(3);
            if (auto f = skip_to_token()) return f;
        }
        if (at_doc_marker() && ch() == '-') return err("ComposerError", "expected a single document in the stream");
        if (!eof()) return err("ParserError", "expected '<document start>', but found another token");
        result_ = std::move(value);
        return std::nullopt;
    }

    // ------------------------------------------------------------------ properties
    // Anchors are accepted (and dropped); aliases and tags are refused.
    std::optional<Fail> properties(bool& had_anchor) {
        while (true) {
            if (ch() == '*') return Fail{"YAMLError", "YAML aliases are not allowed."};
            if (ch() == '!') return err("ConstructorError", "could not determine a constructor for the tag");
            if (ch() != '&') return std::nullopt;
            forward();
            std::size_t n = 0;
            while (!is_blank_or_end(ch()) && !is_flow_indicator(ch())) {
                forward();
                ++n;
            }
            if (n == 0) return err("ScannerError", "while scanning an anchor: expected alphabetic or numeric character");
            had_anchor = true;
            while (ch() == ' ') forward();
            if (ch() == '\t') return err("ScannerError", "while scanning for the next token: found character '\\t' that cannot start any token");
        }
    }

    // ------------------------------------------------------------------ block nodes
    // A node whose first token is at the current position (column `col`), inside a block collection with indent
    // `parent` (-1 at the document level).
    std::optional<Fail> node_at(long col, long parent, Json& out) {
        if (auto f = enter()) return f;
        auto r = node_at_inner(col, parent, out);
        leave();
        return r;
    }

    std::optional<Fail> node_at_inner(long col, long parent, Json& out) {
        bool anchor = false;
        if (auto f = properties(anchor)) return f;
        if (anchor && (ch() == '#' || is_break_or_end(ch()))) {   // "&a" then the node on the next lines
            if (auto f = skip_to_token()) return f;
            if (eof() || at_doc_marker() || column() <= parent) {
                out = Json();
                return std::nullopt;
            }
            if (ch() == '-' && is_blank_or_end(peek(1)) && column() <= parent) {
                out = Json();
                return std::nullopt;
            }
            return node_at_inner(column(), parent, out);
        }
        col = column();
        const char c = ch();
        if (c == '-' && is_blank_or_end(peek(1))) return block_sequence(col, out);
        if (c == '?' && is_blank_or_end(peek(1))) return err("ParserError", "explicit mapping keys ('?') are not supported");
        if (c == '|' || c == '>') return block_scalar(parent, out);
        if (c == '[' || c == '{') {
            if (auto f = flow_node(out)) return f;
            while (ch() == ' ') forward();
            if (ch() == ':' && is_blank_or_end(peek(1))) return err("ConstructorError", "while constructing a mapping: found unhashable key");
            return line_end_after_value();
        }
        if (c == '"' || c == '\'') {
            const std::size_t line = line_no_;
            Scalar sc;
            if (auto f = quoted(sc)) return f;
            while (ch() == ' ') forward();
            if (ch() == ':' && is_blank_or_end(peek(1))) {
                if (line != line_no_) return err("ScannerError", "while scanning a simple key: could not find expected ':'");
                return block_mapping(col, std::move(sc), out);
            }
            if (auto f = line_end_after_value()) return f;
            out = Json(std::move(sc.text));
            return std::nullopt;
        }
        if (c == '%' || c == '@' || c == '`' || c == '}' || c == ']' || c == ',' || c == '#' || (c == ':' && is_blank_or_end(peek(1))))
            return err("ScannerError", std::format("found character '{}' that cannot start any token", c));
        // Plain scalar: a key when its first line ends with ':'.
        Scalar sc;
        bool colon = false, multiline = false;
        if (auto f = plain(parent, false, sc, colon, multiline)) return f;
        if (colon) {
            if (multiline) return err("ScannerError", "mapping values are not allowed here");
            return block_mapping(col, std::move(sc), out);
        }
        return resolve(sc, out);
    }

    std::optional<Fail> line_end_after_value() {
        while (ch() == ' ') forward();
        if (ch() == ':' && is_blank_or_end(peek(1))) return err("ScannerError", "mapping values are not allowed here");
        if (ch() == '\t') return err("ScannerError", "while scanning for the next token: found character '\\t' that cannot start any token");
        if (ch() == '#' || is_break_or_end(ch())) {
            while (!is_break_or_end(ch())) forward();
            return std::nullopt;
        }
        return err("ParserError", "while parsing a block mapping: expected <block end>, but found another token");
    }

    // The column of the next token (after blank and comment lines); -1 at the end or at a document marker.
    std::optional<Fail> next_token_column(long& col) {
        if (auto f = skip_to_token()) return f;
        col = (eof() || at_doc_marker()) ? -1 : column();
        return std::nullopt;
    }

    std::optional<Fail> key_of(Scalar& sc, std::string& key) {
        if (sc.text.size() > kMaxSimpleKey) return err("ScannerError", "while scanning a simple key: could not find expected ':'");
        Json k;
        if (sc.plain) {
            if (sc.text == "<<") {
                key = "<<";
                return std::nullopt;
            }
            if (auto f = resolve(sc, k)) return f;
        } else {
            k = Json(std::move(sc.text));
        }
        key = json_key(k);
        return std::nullopt;
    }

    std::optional<Fail> block_mapping(long col, Scalar first_key, Json& out) {
        Json map = Json::object();
        std::vector<Json> merges;
        Scalar key_sc = std::move(first_key);
        while (true) {
            // At the ':' after the key.
            forward();   // ':'
            std::string key;
            if (auto f = key_of(key_sc, key)) return f;
            Json value;
            while (ch() == ' ') forward();
            if (ch() == '\t') return err("ScannerError", "while scanning for the next token: found character '\\t' that cannot start any token");
            if (ch() == '#' || is_break_or_end(ch())) {
                long c2 = 0;
                if (auto f = next_token_column(c2)) return f;
                if (c2 > col) {
                    if (auto f = node_at(c2, col, value)) return f;
                } else if (c2 == col && ch() == '-' && is_blank_or_end(peek(1))) {
                    if (auto f = enter()) return f;
                    auto r = block_sequence(col, value);
                    leave();
                    if (r) return r;
                }
            } else {
                const char c = ch();
                if (c == '-' && is_blank_or_end(peek(1))) return err("ScannerError", "block sequence entries are not allowed here");
                if (c == '?' && is_blank_or_end(peek(1))) return err("ParserError", "explicit mapping keys ('?') are not supported");
                if (auto f = value_inline(col, value)) return f;
            }
            if (key == "<<") {
                if (value.is_object()) merges.push_back(std::move(value));
                else if (value.is_array()) {
                    for (const auto& m : value.items()) {
                        if (!m.is_object()) return err("ConstructorError", "while constructing a mapping: expected a mapping for merging");
                    }
                    for (const auto& m : value.items()) merges.push_back(m);
                } else {
                    return err("ConstructorError", "while constructing a mapping: expected a mapping or list of mappings for merging");
                }
            } else {
                map.set(key, std::move(value));
            }
            long c2 = 0;
            if (auto f = next_token_column(c2)) return f;
            if (c2 < col) break;
            if (c2 > col) return err("ParserError", "while parsing a block mapping: expected <block end>, but found another token");
            // Next key at this column.
            if (ch() == '-' && is_blank_or_end(peek(1))) return err("ParserError", "while parsing a block mapping: expected <block end>, but found '-'");
            if (ch() == '?' && is_blank_or_end(peek(1))) return err("ParserError", "explicit mapping keys ('?') are not supported");
            bool anchor = false;
            if (auto f = properties(anchor)) return f;
            key_sc = Scalar{};
            const std::size_t line = line_no_;
            if (ch() == '"' || ch() == '\'') {
                if (auto f = quoted(key_sc)) return f;
                while (ch() == ' ') forward();
                if (!(ch() == ':' && is_blank_or_end(peek(1))) || line != line_no_)
                    return err("ScannerError", "while scanning a simple key: could not find expected ':'");
            } else if (ch() == '[' || ch() == '{') {
                return err("ConstructorError", "while constructing a mapping: found unhashable key");
            } else {
                bool colon = false, multiline = false;
                if (auto f = plain(col, false, key_sc, colon, multiline)) return f;
                if (!colon || multiline) return err("ScannerError", "while scanning a simple key: could not find expected ':'");
            }
        }
        // flatten_mapping: merged keys first (later merges do not override earlier ones), own keys win.
        if (!merges.empty()) {
            Json merged = Json::object();
            for (const auto& m : merges) {
                for (const auto& [k, v] : m.members()) {
                    if (!merged.contains(k)) merged.set(k, v);
                }
            }
            for (auto& [k, v] : *map.mutable_members()) merged.set(k, std::move(v));
            map = std::move(merged);
        }
        out = std::move(map);
        return std::nullopt;
    }

    // A value that starts on the same line as its key (after "key: "). `col` is the mapping's indent.
    std::optional<Fail> value_inline(long col, Json& out) {
        bool anchor = false;
        if (auto f = properties(anchor)) return f;
        if (anchor && (ch() == '#' || is_break_or_end(ch()))) {
            long c2 = 0;
            if (auto f = next_token_column(c2)) return f;
            if (c2 > col) return node_at(c2, col, out);
            if (c2 == col && ch() == '-' && is_blank_or_end(peek(1))) {
                if (auto f = enter()) return f;
                auto r = block_sequence(col, out);
                leave();
                return r;
            }
            out = Json();
            return std::nullopt;
        }
        const char c = ch();
        if (c == '-' && is_blank_or_end(peek(1))) return err("ScannerError", "block sequence entries are not allowed here");
        if (c == '|' || c == '>') {
            if (auto f = enter()) return f;
            auto r = block_scalar(col, out);
            leave();
            return r;
        }
        if (c == '[' || c == '{') {
            if (auto f = flow_node(out)) return f;
            return line_end_after_value();
        }
        if (c == '"' || c == '\'') {
            Scalar sc;
            if (auto f = quoted(sc)) return f;
            if (auto f = line_end_after_value()) return f;
            out = Json(std::move(sc.text));
            return std::nullopt;
        }
        if (c == '%' || c == '@' || c == '`' || c == '}' || c == ']' || c == ',' || (c == '?' && is_blank_or_end(peek(1))))
            return err("ScannerError", std::format("found character '{}' that cannot start any token", c));
        Scalar sc;
        bool colon = false, multiline = false;
        if (auto f = plain(col, false, sc, colon, multiline)) return f;
        if (colon) return err("ScannerError", "mapping values are not allowed here");
        return resolve(sc, out);
    }

    std::optional<Fail> block_sequence(long col, Json& out) {
        Json seq = Json::array();
        while (true) {
            forward();   // '-'
            Json item;
            while (ch() == ' ') forward();
            if (ch() == '\t') return err("ScannerError", "while scanning for the next token: found character '\\t' that cannot start any token");
            if (ch() == '#' || is_break_or_end(ch())) {
                long c2 = 0;
                if (auto f = next_token_column(c2)) return f;
                if (c2 > col) {
                    if (auto f = node_at(c2, col, item)) return f;
                }
            } else {
                if (auto f = node_at(column(), col, item)) return f;
            }
            seq.push_back(std::move(item));
            long c2 = 0;
            if (auto f = next_token_column(c2)) return f;
            if (c2 != col || !(ch() == '-' && is_blank_or_end(peek(1)))) {
                if (c2 > col) return err("ParserError", "while parsing a block collection: expected <block end>, but found another token");
                break;
            }
        }
        out = std::move(seq);
        return std::nullopt;
    }

    // ------------------------------------------------------------------ plain scalars (scan_plain)
    // Reads a plain scalar starting here. `indent_parent`: continuation lines need a column above it (block
    // context). `colon`: the scalar ended at a ':' followed by a blank (it is a key); `multiline` when it spans lines.
    std::optional<Fail> plain(long indent_parent, bool flow, Scalar& out, bool& colon, bool& multiline) {
        std::string chunks, spaces;
        const long indent = indent_parent + 1;
        const std::size_t first_line = line_no_;
        colon = false;
        // A plain scalar cannot start with an indicator (except '-', '?', ':' followed by a non-blank).
        {
            const char c = ch();
            const bool ind = c == '-' || c == '?' || c == ':';
            if ((ind && is_blank_or_end(peek(1))) || (ind && flow && is_flow_indicator(peek(1))) || c == '#' || c == '&' ||
                c == '*' || c == '!' || c == '|' || c == '>' || c == '\'' || c == '"' || c == '%' || c == '@' || c == '`' ||
                is_flow_indicator(c))
                return err("ScannerError", std::format("found character '{}' that cannot start any token", c));
        }
        while (true) {
            if (ch() == '#') break;
            std::size_t length = 0;
            while (true) {
                const char c = peek(length);
                if (is_blank_or_end(c)) break;
                if (c == ':' && (is_blank_or_end(peek(length + 1)) || (flow && is_flow_indicator(peek(length + 1))))) break;
                if (flow && (is_flow_indicator(c) || c == '?')) break;
                ++length;
            }
            if (length == 0) break;
            chunks += spaces;
            chunks.append(s_, pos_, length);
            forward(length);
            if (ch() == ':' && (is_blank_or_end(peek(1)) || (flow && is_flow_indicator(peek(1))))) {
                colon = true;
                break;
            }
            // scan_plain_spaces
            std::size_t n = 0;
            while (peek(n) == ' ') ++n;
            std::string ws(n, ' ');
            forward(n);
            spaces.clear();
            if (ch() == '\n') {
                forward();
                if (at_doc_marker()) break;
                std::string breaks;
                while (ch() == ' ' || ch() == '\n') {
                    if (ch() == ' ') forward();
                    else {
                        forward();
                        breaks += '\n';
                        if (at_doc_marker()) break;
                    }
                    if (at_doc_marker()) break;
                }
                if (at_doc_marker()) break;
                spaces = breaks.empty() ? std::string(" ") : breaks;
            } else if (!ws.empty()) {
                spaces = ws;
            }
            if (spaces.empty() || ch() == '#' || (!flow && column() < indent)) break;
            if (ch() == '\t') break;
        }
        multiline = colon && line_no_ != first_line;
        out.text = std::move(chunks);
        out.plain = true;
        return std::nullopt;
    }

    // ------------------------------------------------------------------ quoted scalars (scan_flow_scalar)
    std::optional<Fail> quoted(Scalar& out) {
        const bool dbl = ch() == '"';
        forward();
        std::string text;
        while (true) {
            // non-spaces
            while (true) {
                const char c = ch();
                if (c == '\0' && eof()) return err("ScannerError", "while scanning a quoted scalar: found unexpected end of stream");
                if (!dbl && c == '\'' && peek(1) == '\'') {
                    text += '\'';
                    forward(2);
                } else if ((dbl && c == '\'') || (!dbl && (c == '"' || c == '\\'))) {
                    text += c;
                    forward();
                } else if (dbl && c == '\\') {
                    const char e = peek(1);
                    if (e == '\n') {
                        forward(2);
                        if (auto f = quoted_breaks(text, true)) return f;
                        continue;
                    }
                    forward(2);
                    if (auto f = escape(e, text)) return f;
                } else if (c == ' ' || c == '\t' || c == '\n' || c == (dbl ? '"' : '\'')) {
                    break;
                } else {
                    text += c;
                    forward();
                }
            }
            if (ch() == (dbl ? '"' : '\'')) {
                forward();
                break;
            }
            // spaces
            std::string ws;
            while (ch() == ' ' || ch() == '\t') {
                ws += ch();
                forward();
            }
            if (eof()) return err("ScannerError", "while scanning a quoted scalar: found unexpected end of stream");
            if (ch() == '\n') {
                forward();
                std::string breaks;
                if (auto f = quoted_breaks(breaks, false)) return f;
                text += breaks.empty() ? std::string(" ") : breaks;
            } else {
                text += ws;
            }
        }
        out.text = std::move(text);
        out.plain = false;
        return std::nullopt;
    }
    // scan_flow_scalar_breaks: blank lines inside a quoted scalar; `escaped` = after "\\\n" (nothing is added for
    // that break itself).
    std::optional<Fail> quoted_breaks(std::string& out, bool escaped) {
        (void)escaped;
        while (true) {
            if (at_doc_marker()) return err("ScannerError", "while scanning a quoted scalar: found unexpected document separator");
            while (ch() == ' ' || ch() == '\t') forward();
            if (ch() == '\n') {
                forward();
                out += '\n';
            } else {
                return std::nullopt;
            }
        }
    }
    std::optional<Fail> escape(char e, std::string& text) {
        switch (e) {
            case '0': text += '\0'; return std::nullopt;
            case 'a': text += '\x07'; return std::nullopt;
            case 'b': text += '\x08'; return std::nullopt;
            case 't': case '\t': text += '\t'; return std::nullopt;
            case 'n': text += '\n'; return std::nullopt;
            case 'v': text += '\x0B'; return std::nullopt;
            case 'f': text += '\x0C'; return std::nullopt;
            case 'r': text += '\r'; return std::nullopt;
            case 'e': text += '\x1B'; return std::nullopt;
            case ' ': text += ' '; return std::nullopt;
            case '"': text += '"'; return std::nullopt;
            case '/': text += '/'; return std::nullopt;
            case '\\': text += '\\'; return std::nullopt;
            case 'N': text += "\xC2\x85"; return std::nullopt;
            case '_': text += "\xC2\xA0"; return std::nullopt;
            case 'L': text += "\xE2\x80\xA8"; return std::nullopt;
            case 'P': text += "\xE2\x80\xA9"; return std::nullopt;
            case 'x': case 'u': case 'U': {
                const std::size_t len = e == 'x' ? 2 : (e == 'u' ? 4 : 8);
                std::uint32_t cp = 0;
                for (std::size_t i = 0; i < len; ++i) {
                    const char h = peek(i);
                    int v = -1;
                    if (h >= '0' && h <= '9') v = h - '0';
                    else if (h >= 'a' && h <= 'f') v = h - 'a' + 10;
                    else if (h >= 'A' && h <= 'F') v = h - 'A' + 10;
                    if (v < 0) return err("ScannerError", "while scanning a double-quoted scalar: expected escape sequence of hexadecimal numbers");
                    cp = cp * 16 + static_cast<std::uint32_t>(v);
                }
                forward(len);
                if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return err("ValueError", "invalid code point in escape");
                text += text::encode_utf8(static_cast<char32_t>(cp));
                return std::nullopt;
            }
            default:
                return err("ScannerError", "while scanning a double-quoted scalar: found unknown escape character");
        }
    }

    // ------------------------------------------------------------------ block scalars (scan_block_scalar)
    std::optional<Fail> block_scalar(long parent, Json& out) {
        const bool folded = ch() == '>';
        forward();
        int chomping = 0;   // 0 clip, -1 strip, +1 keep
        long increment = 0;
        for (int i = 0; i < 2; ++i) {
            if ((ch() == '+' || ch() == '-') && chomping == 0) {
                chomping = ch() == '+' ? 1 : -1;
                forward();
            } else if (digit(ch()) && increment == 0) {
                if (ch() == '0') return err("ScannerError", "while scanning a block scalar: expected indentation indicator in the range 1-9, but found 0");
                increment = ch() - '0';
                forward();
            }
        }
        while (ch() == ' ') forward();
        if (ch() == '#') {
            while (!is_break_or_end(ch())) forward();
        }
        if (!is_break_or_end(ch())) return err("ScannerError", "while scanning a block scalar: expected a comment or a line break");
        long min_indent = parent + 1;
        if (min_indent < 1) min_indent = 1;
        std::string chunks, breaks, line_break;
        long indent = 0;
        if (ch() == '\n') forward();
        if (increment == 0) {
            long max_indent = 0;
            // scan_block_scalar_indentation
            while (ch() == ' ' || ch() == '\n') {
                if (ch() != ' ') {
                    breaks += '\n';
                    forward();
                } else {
                    forward();
                    if (column() > max_indent) max_indent = column();
                }
            }
            indent = std::max(min_indent, max_indent);
        } else {
            indent = min_indent + increment - 1;
            block_breaks(indent, breaks);
        }
        while (column() == indent && !eof()) {
            chunks += breaks;
            const bool leading_non_space = ch() != ' ' && ch() != '\t';
            const std::size_t start = pos_;
            while (!is_break_or_end(ch())) forward();
            chunks.append(s_, start, pos_ - start);
            line_break.clear();
            if (ch() == '\n') {
                line_break = "\n";
                forward();
            }
            breaks.clear();
            block_breaks(indent, breaks);
            if (column() == indent && !eof()) {
                if (folded && line_break == "\n" && leading_non_space && ch() != ' ' && ch() != '\t') {
                    if (breaks.empty()) chunks += ' ';
                } else {
                    chunks += line_break;
                }
            } else {
                break;
            }
        }
        if (chomping != -1) chunks += line_break;
        if (chomping == 1) chunks += breaks;
        // The scalar ended: the next token decides what follows (the caller re-scans from here).
        if (!eof() && column() > 0) {
            // We stopped inside the indentation of a less-indented line: rewind to its start so columns stay right.
            pos_ = line_start_;
        }
        out = Json(std::move(chunks));
        return std::nullopt;
    }
    // scan_block_scalar_breaks
    void block_breaks(long indent, std::string& breaks) {
        while (column() < indent && ch() == ' ') forward();
        while (ch() == '\n') {
            breaks += '\n';
            forward();
            while (column() < indent && ch() == ' ') forward();
        }
    }

    // ------------------------------------------------------------------ flow collections
    std::optional<Fail> flow_skip() {
        while (true) {
            while (ch() == ' ' || ch() == '\n') forward();
            if (ch() == '#') {
                while (!is_break_or_end(ch())) forward();
                continue;
            }
            if (ch() == '\t') return err("ScannerError", "while scanning for the next token: found character '\\t' that cannot start any token");
            if (at_doc_marker()) return err("ScannerError", "while scanning a flow collection: found unexpected document separator");
            return std::nullopt;
        }
    }

    std::optional<Fail> flow_node(Json& out) {
        if (auto f = enter()) return f;
        auto r = flow_node_inner(out);
        leave();
        return r;
    }

    // One node inside (or starting) a flow collection. `key_like`: set when the node is a scalar (may be a key).
    std::optional<Fail> flow_scalar_or_collection(Json& out, bool& was_collection, std::string& as_key) {
        bool anchor = false;
        if (auto f = properties(anchor)) return f;
        if (auto f = flow_skip()) return f;
        was_collection = false;
        const char c = ch();
        if (c == '[' || c == '{') {
            was_collection = true;
            return flow_node(out);
        }
        if (c == '"' || c == '\'') {
            Scalar sc;
            if (auto f = quoted(sc)) return f;
            as_key = sc.text;
            out = Json(std::move(sc.text));
            return std::nullopt;
        }
        if (c == ',' || c == ']' || c == '}' || (c == ':' && (is_blank_or_end(peek(1)) || is_flow_indicator(peek(1))))) {
            out = Json();   // empty node
            as_key = "null";
            return std::nullopt;
        }
        Scalar sc;
        bool colon = false, multiline = false;
        if (auto f = plain(-1, true, sc, colon, multiline)) return f;
        Json v;
        if (auto f = resolve(sc, v)) return f;
        as_key = json_key(v);
        out = std::move(v);
        return std::nullopt;
    }

    std::optional<Fail> flow_node_inner(Json& out) {
        const bool is_map = ch() == '{';
        const char close = is_map ? '}' : ']';
        forward();
        Json coll = is_map ? Json::object() : Json::array();
        while (true) {
            if (auto f = flow_skip()) return f;
            if (ch() == close) {
                forward();
                break;
            }
            if (eof()) return err("ParserError", "while parsing a flow collection: expected ',' or the end of the collection");
            if (ch() == '?' && is_blank_or_end(peek(1))) return err("ParserError", "explicit mapping keys ('?') are not supported");
            Json first;
            bool coll_key = false;
            std::string key;
            if (auto f = flow_scalar_or_collection(first, coll_key, key)) return f;
            if (auto f = flow_skip()) return f;
            const bool has_value = ch() == ':';
            Json value;
            if (has_value) {
                forward();
                if (auto f = flow_skip()) return f;
                if (ch() != ',' && ch() != close) {
                    bool vc = false;
                    std::string vk;
                    if (auto f = flow_scalar_or_collection(value, vc, vk)) return f;
                }
            }
            if (has_value && coll_key) return err("ConstructorError", "while constructing a mapping: found unhashable key");
            if (is_map) {
                if (coll_key) return err("ConstructorError", "while constructing a mapping: found unhashable key");
                if (key == "<<") return err("ConstructorError", "merge keys in flow mappings are not supported");
                coll.set(key, std::move(value));
            } else if (has_value) {
                Json pair = Json::object();
                pair.set(key, std::move(value));
                coll.push_back(std::move(pair));
            } else {
                coll.push_back(std::move(first));
            }
            if (auto f = flow_skip()) return f;
            if (ch() == ',') {
                forward();
                continue;
            }
            if (ch() == close) {
                forward();
                break;
            }
            return err("ParserError", "while parsing a flow collection: expected ',' or the end of the collection");
        }
        out = std::move(coll);
        return std::nullopt;
    }

    // ------------------------------------------------------------------ resolution (YAML 1.1, PyYAML Resolver)
    static std::string json_key(const Json& k) {
        if (k.is_string()) return k.str();
        if (k.is_null()) return "null";
        if (k.is_bool()) return k.bool_or(false) ? "true" : "false";
        return python_json_dumps(k);
    }

    std::optional<Fail> resolve(const Scalar& sc, Json& out) {
        if (!sc.plain) {
            out = Json(sc.text);
            return std::nullopt;
        }
        const std::string& t = sc.text;
        if (t.empty() || t == "~" || t == "null" || t == "Null" || t == "NULL") {
            out = Json();
            return std::nullopt;
        }
        static constexpr std::string_view kTrue[] = {"yes", "Yes", "YES", "true", "True", "TRUE", "on", "On", "ON"};
        static constexpr std::string_view kFalse[] = {"no", "No", "NO", "false", "False", "FALSE", "off", "Off", "OFF"};
        for (auto w : kTrue) {
            if (t == w) {
                out = Json(true);
                return std::nullopt;
            }
        }
        for (auto w : kFalse) {
            if (t == w) {
                out = Json(false);
                return std::nullopt;
            }
        }
        if (t == "=") return err("ConstructorError", "could not determine a constructor for the tag 'tag:yaml.org,2002:value'");
        if (t == "<<") return err("ConstructorError", "could not determine a constructor for the tag 'tag:yaml.org,2002:merge'");
        if (auto v = as_int(t)) {
            out = std::move(*v);
            return std::nullopt;
        }
        if (auto v = as_float(t)) {
            out = std::move(*v);
            return std::nullopt;
        }
        if (auto f = as_timestamp(t, out)) return f;
        if (!out.is_null()) return std::nullopt;
        out = Json(t);
        return std::nullopt;
    }

    static std::optional<Json> big_or_int(bool neg, std::string_view digits, int base) {
        // Values beyond int64 become a double (Python keeps an int; documented difference).
        std::uint64_t v = 0;
        double d = 0;
        bool overflow = false;
        for (char c : digits) {
            const int x = digit(c) ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : c - 'A' + 10;
            d = d * base + x;
            if (!overflow) {
                std::uint64_t nv = 0;
                if (__builtin_mul_overflow(v, static_cast<std::uint64_t>(base), &nv) || __builtin_add_overflow(nv, static_cast<std::uint64_t>(x), &v))
                    overflow = true;
            }
        }
        if (!overflow && v <= static_cast<std::uint64_t>(INT64_MAX)) {
            const auto iv = static_cast<std::int64_t>(v);
            return Json(static_cast<long long>(neg ? -iv : iv));
        }
        return Json(neg ? -d : d);
    }

    static std::optional<Json> as_int(std::string_view t) {
        // [-+]?0b[0-1_]+ | [-+]?0[0-7_]+ | [-+]?(?:0|[1-9][0-9_]*) | [-+]?0x[0-9a-fA-F_]+ | [-+]?[1-9][0-9_]*(?::[0-5]?[0-9])+
        std::string_view b = t;
        bool neg = false;
        if (!b.empty() && (b[0] == '-' || b[0] == '+')) {
            neg = b[0] == '-';
            b.remove_prefix(1);
        }
        if (b.empty()) return std::nullopt;
        auto strip_us = [](std::string_view x) {
            std::string o;
            for (char c : x)
                if (c != '_') o += c;
            return o;
        };
        auto all = [](std::string_view x, auto pred) {
            for (char c : x)
                if (!pred(c)) return false;
            return true;
        };
        if (b.starts_with("0b")) {
            const std::string_view r = b.substr(2);
            if (r.empty() || !all(r, [](char c) { return c == '0' || c == '1' || c == '_'; })) return std::nullopt;
            const std::string d = strip_us(r);
            if (d.empty()) return std::nullopt;
            return big_or_int(neg, d, 2);
        }
        if (b.starts_with("0x")) {
            const std::string_view r = b.substr(2);
            if (r.empty() || !all(r, [](char c) { return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == '_'; }))
                return std::nullopt;
            const std::string d = strip_us(r);
            if (d.empty()) return std::nullopt;
            return big_or_int(neg, d, 16);
        }
        if (b == "0") return Json(0);
        if (b[0] == '0') {
            const std::string_view r = b.substr(1);
            if (!all(r, [](char c) { return (c >= '0' && c <= '7') || c == '_'; })) return std::nullopt;
            const std::string d = strip_us(r);
            if (d.empty()) return Json(0);
            return big_or_int(neg, d, 8);
        }
        if (b[0] < '1' || b[0] > '9') return std::nullopt;
        if (b.find(':') != std::string_view::npos) {
            // sexagesimal: [1-9][0-9_]*(:[0-5]?[0-9])+
            std::vector<std::string_view> parts;
            std::size_t i = 0;
            while (true) {
                const std::size_t j = b.find(':', i);
                parts.push_back(b.substr(i, j == std::string_view::npos ? std::string_view::npos : j - i));
                if (j == std::string_view::npos) break;
                i = j + 1;
            }
            if (!all(parts[0], [](char c) { return digit(c) || c == '_'; })) return std::nullopt;
            for (std::size_t k = 1; k < parts.size(); ++k) {
                const auto p = parts[k];
                if (p.empty() || p.size() > 2 || !all(p, digit) || (p.size() == 2 && p[0] > '5')) return std::nullopt;
            }
            double value = 0;
            std::int64_t ivalue = 0;
            bool big = false;
            for (std::size_t k = 0; k < parts.size(); ++k) {
                const std::string d = strip_us(parts[k]);
                std::int64_t x = 0;
                for (char c : d) {
                    if (__builtin_mul_overflow(x, 10, &x) || __builtin_add_overflow(x, c - '0', &x)) big = true;
                }
                value = value * 60 + static_cast<double>(x);
                if (__builtin_mul_overflow(ivalue, std::int64_t{60}, &ivalue) || __builtin_add_overflow(ivalue, x, &ivalue)) big = true;
            }
            if (big) return Json(neg ? -value : value);
            return Json(static_cast<long long>(neg ? -ivalue : ivalue));
        }
        if (!all(b, [](char c) { return digit(c) || c == '_'; })) return std::nullopt;
        return big_or_int(neg, strip_us(b), 10);
    }

    static std::optional<Json> as_float(std::string_view t) {
        std::string_view b = t;
        bool neg = false, sign = false;
        if (!b.empty() && (b[0] == '-' || b[0] == '+')) {
            neg = b[0] == '-';
            sign = true;
            b.remove_prefix(1);
        }
        if (b == ".inf" || b == ".Inf" || b == ".INF") return Json();   // inf: a Json cannot hold it (documented)
        if (!sign && (b == ".nan" || b == ".NaN" || b == ".NAN")) return Json();
        auto exp_ok = [](std::string_view e) {
            // [eE][-+][0-9]+
            if (e.size() < 3 || (e[0] != 'e' && e[0] != 'E') || (e[1] != '-' && e[1] != '+')) return false;
            for (char c : e.substr(2))
                if (!digit(c)) return false;
            return true;
        };
        std::string_view mant = b, ex;
        if (const auto e = b.find_first_of("eE"); e != std::string_view::npos) {
            mant = b.substr(0, e);
            ex = b.substr(e);
            if (!exp_ok(ex)) return std::nullopt;
        }
        const std::size_t dot = mant.find('.');
        if (dot == std::string_view::npos) return std::nullopt;
        std::string_view ip = mant.substr(0, dot), fp = mant.substr(dot + 1);
        for (char c : fp)
            if (!digit(c) && c != '_') return std::nullopt;
        if (ip.find(':') != std::string_view::npos) {
            // [-+]?[0-9][0-9_]*(?::[0-5]?[0-9])+\.[0-9_]*  (no exponent)
            if (!ex.empty() || ip.empty() || !digit(ip[0])) return std::nullopt;
            double value = 0;
            std::size_t i = 0;
            bool firstp = true;
            while (true) {
                const std::size_t j = ip.find(':', i);
                const std::string_view p = ip.substr(i, j == std::string_view::npos ? std::string_view::npos : j - i);
                if (firstp) {
                    for (char c : p)
                        if (!digit(c) && c != '_') return std::nullopt;
                } else if (p.empty() || p.size() > 2 || !digit(p[0]) || !digit(p.back()) || (p.size() == 2 && p[0] > '5')) {
                    return std::nullopt;
                }
                double x = 0;
                for (char c : p)
                    if (c != '_') x = x * 10 + (c - '0');
                value = value * 60 + x;
                firstp = false;
                if (j == std::string_view::npos) break;
                i = j + 1;
            }
            std::string frac = "0.";
            for (char c : fp)
                if (c != '_') frac += c;
            double f = 0;
            (void)std::from_chars(frac.data(), frac.data() + frac.size(), f);
            value += f;
            return Json(neg ? -value : value);
        }
        if (ip.empty()) {
            // \.[0-9_]+(?:[eE][-+][0-9]+)?  — no sign allowed, at least one digit/underscore
            if (sign || fp.empty()) return std::nullopt;
        } else {
            if (!digit(ip[0])) return std::nullopt;
            for (char c : ip)
                if (!digit(c) && c != '_') return std::nullopt;
        }
        std::string clean;
        for (char c : mant)
            if (c != '_') clean += c;
        clean += ex;
        if (clean == ".") return std::nullopt;
        std::string num = clean;
        if (num.starts_with('.')) num.insert(0, "0");
        if (num.ends_with('.')) num += '0';
        if (const auto e = num.find_first_of("eE"); e != std::string::npos && e > 0 && num[e - 1] == '.') num.insert(e, "0");
        double v = 0;
        const auto res = std::from_chars(num.data(), num.data() + num.size(), v);
        if (res.ec == std::errc::result_out_of_range) return Json();   // inf (documented)
        if (res.ec != std::errc() || res.ptr != num.data() + num.size()) return std::nullopt;
        if (!std::isfinite(v)) return Json();
        return Json(neg ? -v : v);
    }

    // Timestamps: kept as the text Python's str(date / datetime) gives. A date that does not exist is an error.
    std::optional<Fail> as_timestamp(std::string_view t, Json& out) {
        out = Json();
        auto num = [](std::string_view x, std::size_t minlen, std::size_t maxlen) -> std::optional<int> {
            if (x.size() < minlen || x.size() > maxlen) return std::nullopt;
            int v = 0;
            for (char c : x) {
                if (!digit(c)) return std::nullopt;
                v = v * 10 + (c - '0');
            }
            return v;
        };
        if (t.size() < 8 || !digit(t[0])) return std::nullopt;
        const auto d1 = t.find('-');
        if (d1 != 4) return std::nullopt;
        const auto d2 = t.find('-', 5);
        if (d2 == std::string_view::npos) return std::nullopt;
        const auto year = num(t.substr(0, 4), 4, 4);
        std::size_t i = d2 + 1;
        std::size_t j = i;
        while (j < t.size() && digit(t[j])) ++j;
        const auto month = num(t.substr(5, d2 - 5), 1, 2);
        const auto day = num(t.substr(i, j - i), 1, 2);
        if (!year || !month || !day) return std::nullopt;
        const bool date_only = j == t.size();
        if (date_only && (d2 != 7 || j - i != 2)) return std::nullopt;   // the date-only form needs 2-digit fields
        auto check_date = [&]() -> std::optional<Fail> {
            static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
            if (*month < 1 || *month > 12) return err("ValueError", std::format("month must be in 1..12, not {}", *month));
            const bool leap = (*year % 4 == 0 && *year % 100 != 0) || *year % 400 == 0;
            const int dim = kDays[*month - 1] + ((*month == 2 && leap) ? 1 : 0);
            if (*day < 1 || *day > dim) return err("ValueError", "day is out of range for month");
            if (*year < 1) return err("ValueError", "year 0 is out of range");
            return std::nullopt;
        };
        if (date_only) {
            if (auto f = check_date()) return f;
            out = Json(std::string(t));
            return std::nullopt;
        }
        // (?:[Tt]|[ \t]+)hh?:mm:ss(\.f*)?(?:[ \t]*(Z|[-+]hh?(:mm)?))?
        if (t[j] == 'T' || t[j] == 't') {
            ++j;
        } else {
            const std::size_t k = j;
            while (j < t.size() && (t[j] == ' ' || t[j] == '\t')) ++j;
            if (j == k) return std::nullopt;
        }
        std::size_t h0 = j;
        while (j < t.size() && digit(t[j])) ++j;
        const auto hour = num(t.substr(h0, j - h0), 1, 2);
        if (!hour || j >= t.size() || t[j] != ':') return std::nullopt;
        const auto minute = num(t.substr(j + 1, 2), 2, 2);
        if (!minute || j + 3 >= t.size() || t[j + 3] != ':') return std::nullopt;
        const auto second = num(t.substr(j + 4, 2), 2, 2);
        if (!second) return std::nullopt;
        j += 6;
        std::string fraction;
        if (j < t.size() && t[j] == '.') {
            ++j;
            while (j < t.size() && digit(t[j])) fraction += t[j++];
        }
        std::string tz;
        std::size_t k = j;
        while (k < t.size() && (t[k] == ' ' || t[k] == '\t')) ++k;
        if (k < t.size()) {
            if (t[k] == 'Z' && k + 1 == t.size()) {
                tz = "+00:00";
            } else if (t[k] == '-' || t[k] == '+') {
                std::size_t m = k + 1;
                while (m < t.size() && digit(t[m])) ++m;
                const auto th = num(t.substr(k + 1, m - k - 1), 1, 2);
                if (!th) return std::nullopt;
                int tm = 0;
                if (m < t.size()) {
                    if (t[m] != ':') return std::nullopt;
                    const auto mm = num(t.substr(m + 1), 2, 2);
                    if (!mm) return std::nullopt;
                    tm = *mm;
                }
                tz = std::format("{}{:02}:{:02}", t[k], *th, tm);
                if (*th == 0 && tm == 0) tz = "+00:00";
            } else {
                return std::nullopt;
            }
        } else if (k != j) {
            return std::nullopt;
        }
        if (auto f = check_date()) return f;
        if (*hour > 23 || *minute > 59 || *second > 59) return err("ValueError", "time component out of range");
        std::string micro = fraction.substr(0, 6);
        while (micro.size() < 6) micro += '0';
        std::string text = std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", *year, *month, *day, *hour, *minute, *second);
        if (micro != "000000") text += "." + micro;
        text += tz;
        out = Json(std::move(text));
        return std::nullopt;
    }
};

// ReaderError for characters PyYAML's Reader refuses; line breaks normalised to "\n".
Result<std::string> prepare(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        auto cp = text::decode_utf8(text, i);
        if (!cp) return std::unexpected(Error{"ReaderError", "'utf-8' codec can't decode the document", 400});
        const char32_t c = cp->value;
        const bool printable = c == 0x9 || c == 0xA || c == 0xD || (c >= 0x20 && c <= 0x7E) || c == 0x85 ||
                               (c >= 0xA0 && c <= 0xD7FF) || (c >= 0xE000 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0x10FFFF);
        if (!printable)
            return std::unexpected(Error{"ReaderError", std::format("unacceptable character #x{:04x}: special characters are not allowed",
                                                                    static_cast<std::uint32_t>(c)), 400});
        if (c == 0xD) {
            out += '\n';
            if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
            ++i;
            continue;
        }
        out.append(text.substr(i, cp->length));
        i += cp->length;
    }
    return out;
}

}   // namespace

Result<Json> parse_yaml(std::string_view text) {
    if (text.size() > kMaxYamlBytes) return std::unexpected(Error{"ValueError", "The document is too large.", 400});
    auto prepared = prepare(text);
    if (!prepared) return std::unexpected(prepared.error());
    Parser p(std::move(*prepared));
    return p.run();
}

}   // namespace astrala::feat_actions
