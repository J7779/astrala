// astrala_jinja lexer. Python reference: jinja2 3.1.6 lexer.py (Lexer.tokeniter / wrap) with the default delimiters,
// trim_blocks / lstrip_blocks / keep_trailing_newline from Options, no line statements, no line comments.
#include <format>

#include "internal.hpp"

namespace astrala::jinja::detail {

namespace {

bool ascii_digit(char c) noexcept { return c >= '0' && c <= '9'; }
bool name_start(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool name_char(char c) noexcept { return name_start(c) || ascii_digit(c); }

// Length in bytes of the Python-whitespace code point at s[i], or 0.
std::size_t space_at(std::string_view s, std::size_t i) noexcept {
    if (i >= s.size()) return 0;
    auto c = static_cast<unsigned char>(s[i]);
    if (c < 0x80U) return py_isspace(c) ? 1 : 0;
    std::size_t n = (c & 0xE0U) == 0xC0U ? 2 : (c & 0xF0U) == 0xE0U ? 3 : 4;
    if (i + n > s.size()) return 0;
    std::u32string cp = decode(s.substr(i, n));
    return (!cp.empty() && py_isspace(cp[0])) ? n : 0;
}

std::size_t skip_spaces(std::string_view s, std::size_t i) noexcept {
    while (std::size_t n = space_at(s, i)) i += n;
    return i;
}

// text.rstrip() with Python whitespace.
std::string_view rstrip_py(std::string_view text) {
    std::u32string cps = decode(text);
    std::size_t keep = cps.size();
    while (keep > 0 && py_isspace(cps[keep - 1])) --keep;
    std::size_t bytes = 0;
    for (std::size_t k = 0; k < keep; ++k) {
        char32_t c = cps[k];
        bytes += c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    }
    return text.substr(0, bytes);
}

bool all_space(std::string_view s) noexcept {
    if (s.empty()) return false;   // whitespace_re.fullmatch needs at least one character
    std::size_t i = 0;
    while (i < s.size()) {
        std::size_t n = space_at(s, i);
        if (n == 0) return false;
        i += n;
    }
    return true;
}

class Lexer {
public:
    Lexer(std::string_view src, const Options& o) : src_(src), opt_(o) {}

    R<std::vector<Token>> run() {
        while (pos_ < src_.size()) {
            if (auto st = root(); !st) return std::unexpected(st.error());
        }
        push(TT::eof, "");
        return std::move(out_);
    }

private:
    std::string_view src_;
    const Options& opt_;
    std::size_t pos_ = 0;
    std::size_t line_ = 1;
    bool line_starting_ = true;
    std::vector<Token> out_;
    std::vector<char> balance_;

    void push(TT t, std::string v) {
        Token tok;
        tok.type = t;
        tok.value = std::move(v);
        tok.line = line_;
        out_.push_back(std::move(tok));
    }
    void count_lines(std::string_view s) {
        for (char c : s) {
            if (c == '\n') ++line_;
        }
    }
    std::unexpected<Error> syntax(std::string msg) const {
        return err("syntax", std::string(msg));   // str(TemplateSyntaxError) carries no line number
    }

    // Applies the "-" / lstrip_blocks rules to the text in front of a tag (OptionalLStrip).
    std::string_view strip_text(std::string_view text, char sign, bool is_variable) const {
        if (sign == '-') return rstrip_py(text);
        if (sign != '+' && opt_.lstrip_blocks && !is_variable) {
            std::size_t nl = text.rfind('\n');
            std::size_t l_pos = nl == std::string_view::npos ? 0 : nl + 1;
            if ((l_pos > 0 || line_starting_) && all_space(text.substr(l_pos))) return text.substr(0, l_pos);
        }
        return text;
    }

    void emit_data(std::string_view text) {
        if (!text.empty()) push(TT::data, std::string(text));
    }

    // Matches `{%(-|+|)\s*raw\s*(-%}\s*|%})` at p; returns the end of the match.
    std::optional<std::size_t> raw_begin(std::size_t p) const {
        std::size_t i = p + 2;
        if (i < src_.size() && (src_[i] == '-' || src_[i] == '+')) ++i;
        i = skip_spaces(src_, i);
        if (src_.substr(i, 3) != "raw") return std::nullopt;
        i = skip_spaces(src_, i + 3);
        if (src_.substr(i, 3) == "-%}") return skip_spaces(src_, i + 3);
        if (src_.substr(i, 2) == "%}") return i + 2;
        return std::nullopt;
    }

    St root() {
        std::size_t best = std::string_view::npos;
        for (std::string_view t : {"{%", "{{", "{#"}) {
            std::size_t f = src_.find(t, pos_);
            if (f < best) best = f;
        }
        if (best == std::string_view::npos) {
            std::string_view rest = src_.substr(pos_);
            emit_data(rest);
            count_lines(rest);
            line_starting_ = !rest.empty() && rest.back() == '\n';
            pos_ = src_.size();
            return {};
        }
        std::string_view text = src_.substr(pos_, best - pos_);
        char kind = src_[best + 1];
        char sign = best + 2 < src_.size() && (src_[best + 2] == '-' || src_[best + 2] == '+') ? src_[best + 2] : '\0';
        if (kind == '%') {
            if (auto r = raw_begin(best)) {
                std::string_view kept = strip_text(text, sign, false);
                emit_data(kept);
                count_lines(src_.substr(pos_, *r - pos_));
                line_starting_ = src_[*r - 1] == '\n';
                pos_ = *r;
                return raw_body();
            }
        }
        std::string_view kept = strip_text(text, sign, kind == '{');
        emit_data(kept);
        count_lines(text);
        std::size_t after = best + 2 + (sign != '\0' ? 1 : 0);
        line_starting_ = false;
        pos_ = after;
        if (kind == '#') return comment();
        push(kind == '%' ? TT::block_begin : TT::variable_begin, "");
        return inside(kind == '%');
    }

    St raw_body() {
        // (.*?)((?:{%(-|+|))\s*endraw\s*(?:+%}|-%}\s*|%}\n?))
        std::size_t p = pos_;
        while (true) {
            std::size_t f = src_.find("{%", p);
            if (f == std::string_view::npos) return syntax("Missing end of raw directive");
            std::size_t i = f + 2;
            char sign = '\0';
            if (i < src_.size() && (src_[i] == '-' || src_[i] == '+')) sign = src_[i++];
            i = skip_spaces(src_, i);
            if (src_.substr(i, 6) == "endraw") {
                i = skip_spaces(src_, i + 6);
                std::optional<std::size_t> end;
                if (src_.substr(i, 3) == "+%}") end = i + 3;
                else if (src_.substr(i, 3) == "-%}") end = skip_spaces(src_, i + 3);
                else if (src_.substr(i, 2) == "%}") end = i + 2 + (opt_.trim_blocks && i + 2 < src_.size() && src_[i + 2] == '\n' ? 1 : 0);
                if (end) {
                    std::string_view text = src_.substr(pos_, f - pos_);
                    emit_data(strip_text(text, sign, false));
                    count_lines(src_.substr(pos_, *end - pos_));
                    line_starting_ = src_[*end - 1] == '\n';
                    pos_ = *end;
                    return {};
                }
            }
            p = f + 1;
        }
    }

    St comment() {
        for (std::size_t i = pos_; i < src_.size(); ++i) {
            std::optional<std::size_t> end;
            if (src_.substr(i, 3) == "+#}") end = i + 3;
            else if (src_.substr(i, 3) == "-#}") end = skip_spaces(src_, i + 3);
            else if (src_.substr(i, 2) == "#}") end = i + 2 + (opt_.trim_blocks && i + 2 < src_.size() && src_[i + 2] == '\n' ? 1 : 0);
            if (end) {
                count_lines(src_.substr(pos_, *end - pos_));
                line_starting_ = src_[*end - 1] == '\n';
                pos_ = *end;
                return {};
            }
        }
        return syntax("Missing end of comment tag");
    }

    // Tokens inside {% %} or {{ }} until the end tag (or the end of the source, which the parser reports).
    St inside(bool block) {
        while (true) {
            if (pos_ >= src_.size()) return {};
            if (balance_.empty()) {
                std::optional<std::size_t> end;
                if (block) {
                    if (src_.substr(pos_, 3) == "+%}") end = pos_ + 3;
                    else if (src_.substr(pos_, 3) == "-%}") end = skip_spaces(src_, pos_ + 3);
                    else if (src_.substr(pos_, 2) == "%}")
                        end = pos_ + 2 + (opt_.trim_blocks && pos_ + 2 < src_.size() && src_[pos_ + 2] == '\n' ? 1 : 0);
                } else {
                    if (src_.substr(pos_, 3) == "-}}") end = skip_spaces(src_, pos_ + 3);
                    else if (src_.substr(pos_, 2) == "}}") end = pos_ + 2;
                }
                if (end) {
                    push(block ? TT::block_end : TT::variable_end, "");
                    count_lines(src_.substr(pos_, *end - pos_));
                    line_starting_ = src_[*end - 1] == '\n';
                    pos_ = *end;
                    return {};
                }
            }
            if (std::size_t sp = skip_spaces(src_, pos_); sp != pos_) {
                count_lines(src_.substr(pos_, sp - pos_));
                line_starting_ = src_[sp - 1] == '\n';
                pos_ = sp;
                continue;
            }
            line_starting_ = false;
            if (auto st = token(); !st) return st;
        }
    }

    // (\d+_)*\d+ at i: end or npos.
    std::size_t digits_us(std::size_t i) const {
        if (i >= src_.size() || !ascii_digit(src_[i])) return std::string_view::npos;
        while (true) {
            while (i < src_.size() && ascii_digit(src_[i])) ++i;
            if (i + 1 < src_.size() && src_[i] == '_' && ascii_digit(src_[i + 1])) {
                ++i;
                continue;
            }
            return i;
        }
    }

    std::size_t float_end(std::size_t p) const {
        if (p > 0 && src_[p - 1] == '.') return std::string_view::npos;
        std::size_t i = digits_us(p);
        if (i == std::string_view::npos) return i;
        auto exponent = [&](std::size_t j) -> std::size_t {
            if (j < src_.size() && (src_[j] == 'e' || src_[j] == 'E')) {
                std::size_t k = j + 1;
                if (k < src_.size() && (src_[k] == '+' || src_[k] == '-')) ++k;
                return digits_us(k);
            }
            return std::string_view::npos;
        };
        if (i < src_.size() && src_[i] == '.') {
            std::size_t f = digits_us(i + 1);
            if (f != std::string_view::npos) {
                std::size_t e = exponent(f);
                return e != std::string_view::npos ? e : f;
            }
        }
        return exponent(i);
    }

    St number_token(std::size_t p) {
        std::size_t fe = float_end(p);
        if (fe != std::string_view::npos) {
            std::string t;
            for (char c : src_.substr(p, fe - p)) {
                if (c != '_') t.push_back(c);
            }
            Token tok;
            tok.type = TT::real;
            tok.line = line_;
            tok.dval = std::strtod(t.c_str(), nullptr);
            tok.value = t;
            out_.push_back(std::move(tok));
            pos_ = fe;
            return {};
        }
        // integer_re
        std::size_t i = p;
        int base = 10;
        if (src_[p] == '0' && p + 1 < src_.size() && (src_[p + 1] == 'x' || src_[p + 1] == 'X' || src_[p + 1] == 'o' ||
                                                     src_[p + 1] == 'O' || src_[p + 1] == 'b' || src_[p + 1] == 'B')) {
            char k = static_cast<char>(src_[p + 1] | 0x20);
            base = k == 'x' ? 16 : k == 'o' ? 8 : 2;
            auto ok = [&](char c) {
                if (base == 16) return ascii_digit(c) || ((c | 0x20) >= 'a' && (c | 0x20) <= 'f');
                if (base == 8) return c >= '0' && c <= '7';
                return c == '0' || c == '1';
            };
            std::size_t j = p + 2;
            std::size_t start = j;
            while (true) {
                if (j < src_.size() && ok(src_[j])) {
                    ++j;
                } else if (j + 1 < src_.size() && src_[j] == '_' && ok(src_[j + 1])) {
                    j += 2;
                } else {
                    break;
                }
            }
            if (j == start) {
                base = 10;   // "0" alone, then a name token "x..."
            } else {
                i = j;
            }
        }
        if (base == 10) {
            if (src_[p] == '0') {
                i = p + 1;
                while (true) {
                    if (i < src_.size() && src_[i] == '0') ++i;
                    else if (i + 1 < src_.size() && src_[i] == '_' && src_[i + 1] == '0') i += 2;
                    else break;
                }
            } else {
                i = p + 1;
                while (true) {
                    if (i < src_.size() && ascii_digit(src_[i])) ++i;
                    else if (i + 1 < src_.size() && src_[i] == '_' && ascii_digit(src_[i + 1])) i += 2;
                    else break;
                }
            }
        }
        std::string digits;
        for (char c : src_.substr(base == 10 ? p : p + 2, i - (base == 10 ? p : p + 2))) {
            if (c != '_') digits.push_back(c);
        }
        std::uint64_t v = 0;
        for (char c : digits) {
            unsigned d = ascii_digit(c) ? static_cast<unsigned>(c - '0') : static_cast<unsigned>((c | 0x20) - 'a' + 10);
            if (v > (std::uint64_t{1} << 63) / static_cast<std::uint64_t>(base))
                return err("unsupported", std::format("integers beyond 64 bits are not supported (line {})", line_));
            v = v * static_cast<std::uint64_t>(base) + d;
        }
        if (v > static_cast<std::uint64_t>(INT64_MAX))
            return err("unsupported", std::format("integers beyond 64 bits are not supported (line {})", line_));
        Token tok;
        tok.type = TT::integer;
        tok.line = line_;
        tok.ival = static_cast<std::int64_t>(v);
        tok.value = std::string(src_.substr(p, i - p));
        out_.push_back(std::move(tok));
        pos_ = i;
        return {};
    }

    St string_token(char q) {
        // '([^'\\]*(?:\\.[^'\\]*)*)'  (re.S)
        std::size_t i = pos_ + 1;
        while (i < src_.size() && src_[i] != q) {
            if (src_[i] == '\\') {
                if (i + 1 >= src_.size()) return syntax(std::format("unexpected char {} at {}", py_str_repr(std::string(1, q)), pos_));
                i += 2;
                continue;
            }
            ++i;
        }
        if (i >= src_.size()) return syntax(std::format("unexpected char {} at {}", py_str_repr(std::string(1, q)), pos_));
        std::string_view raw = src_.substr(pos_ + 1, i - pos_ - 1);
        std::string val;
        if (auto st = unescape(raw, val); !st) return st;
        Token tok;
        tok.type = TT::string;
        tok.line = line_;
        tok.value = std::move(val);
        out_.push_back(std::move(tok));
        count_lines(src_.substr(pos_, i + 1 - pos_));
        pos_ = i + 1;
        return {};
    }

    // .encode("ascii", "backslashreplace").decode("unicode-escape")
    St unescape(std::string_view raw, std::string& out) const {
        std::u32string cps = decode(raw);
        // backslashreplace: every non-ASCII code point becomes \xhh / \uhhhh / \Uhhhhhhhh text first
        std::string ascii;
        for (char32_t c : cps) {
            if (c < 0x80) ascii.push_back(static_cast<char>(c));
            else if (c < 0x100) ascii += std::format("\\x{:02x}", static_cast<unsigned>(c));
            else if (c < 0x10000) ascii += std::format("\\u{:04x}", static_cast<unsigned>(c));
            else ascii += std::format("\\U{:08x}", static_cast<unsigned>(c));
        }
        auto hexval = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            c = static_cast<char>(c | 0x20);
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            return -1;
        };
        for (std::size_t i = 0; i < ascii.size(); ++i) {
            char c = ascii[i];
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (i + 1 >= ascii.size()) return syntax("\\ at end of string");
            char e = ascii[++i];
            switch (e) {
                case '\n': break;
                case '\\': out.push_back('\\'); break;
                case '\'': out.push_back('\''); break;
                case '"': out.push_back('"'); break;
                case 'a': out.push_back('\a'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'v': out.push_back('\v'); break;
                case 'x': case 'u': case 'U': {
                    std::size_t n = e == 'x' ? 2 : e == 'u' ? 4 : 8;
                    std::uint32_t v = 0;
                    for (std::size_t k = 0; k < n; ++k) {
                        int h = i + 1 + k < ascii.size() ? hexval(ascii[i + 1 + k]) : -1;
                        if (h < 0) {
                            return syntax(e == 'x' ? "truncated \\xXX escape"
                                                   : e == 'u' ? "truncated \\uXXXX escape" : "truncated \\UXXXXXXXX escape");
                        }
                        v = v * 16 + static_cast<std::uint32_t>(h);
                    }
                    i += n;
                    if (v > 0x10FFFF) return syntax("illegal Unicode character");
                    if (v >= 0xD800 && v <= 0xDFFF)
                        return err("unsupported", "a string escape for a lone surrogate is not supported");
                    append_cp(out, static_cast<char32_t>(v));
                    break;
                }
                case 'N':
                    return err("unsupported", "\\N{...} escapes in template strings are not supported");
                default:
                    if (e >= '0' && e <= '7') {
                        std::uint32_t v = static_cast<std::uint32_t>(e - '0');
                        for (int k = 0; k < 2 && i + 1 < ascii.size() && ascii[i + 1] >= '0' && ascii[i + 1] <= '7'; ++k) {
                            v = v * 8 + static_cast<std::uint32_t>(ascii[++i] - '0');
                        }
                        append_cp(out, static_cast<char32_t>(v));
                    } else {
                        out.push_back('\\');
                        out.push_back(e);
                    }
            }
        }
        return {};
    }

    St token() {
        char c = src_[pos_];
        if (ascii_digit(c)) return number_token(pos_);
        if (name_start(c)) {
            std::size_t i = pos_;
            while (i < src_.size() && name_char(src_[i])) ++i;
            if (i < src_.size() && static_cast<unsigned char>(src_[i]) >= 0x80U)
                return err("unsupported", std::format("non-ASCII identifiers are not supported (line {})", line_));
            push(TT::name, std::string(src_.substr(pos_, i - pos_)));
            pos_ = i;
            return {};
        }
        if (c == '\'' || c == '"') return string_token(c);
        static constexpr std::string_view two[] = {"//", "**", "==", "!=", ">=", "<="};
        for (std::string_view op : two) {
            if (src_.substr(pos_, 2) == op) {
                push(TT::op, std::string(op));
                pos_ += 2;
                return {};
            }
        }
        if (std::string_view("+-/*%~[](){}=.:|,;<>").find(c) != std::string_view::npos) {
            if (c == '(' || c == '[' || c == '{') {
                if (balance_.size() >= opt_.limits.max_nesting) return err("recursion", "the template is nested too deeply");
                balance_.push_back(c == '(' ? ')' : c == '[' ? ']' : '}');
            } else if (c == ')' || c == ']' || c == '}') {
                if (balance_.empty()) return syntax(std::format("unexpected '{}'", c));
                char want = balance_.back();
                balance_.pop_back();
                if (want != c) return syntax(std::format("unexpected '{}', expected '{}'", c, want));
            }
            push(TT::op, std::string(1, c));
            ++pos_;
            return {};
        }
        if (static_cast<unsigned char>(c) >= 0x80U) {
            std::u32string cp = decode(src_.substr(pos_, 4));
            if (!cp.empty() && py_isalpha(cp[0]))
                return err("unsupported", std::format("non-ASCII identifiers are not supported (line {})", line_));
            std::string one;
            if (!cp.empty()) append_cp(one, cp[0]);
            return syntax(std::format("unexpected char {} at {}", py_str_repr(one), cp_count(src_.substr(0, pos_))));
        }
        return syntax(std::format("unexpected char {} at {}", py_str_repr(std::string(1, c)), cp_count(src_.substr(0, pos_))));
    }
};

}   // namespace

R<std::vector<Token>> tokenize(std::string_view source, const Options& options) {
    // lines = newline_re.split(source)[::2]; drop one trailing "" unless keep_trailing_newline; join with "\n"
    std::string norm;
    norm.reserve(source.size());
    for (std::size_t i = 0; i < source.size(); ++i) {
        if (source[i] == '\r') {
            norm.push_back('\n');
            if (i + 1 < source.size() && source[i + 1] == '\n') ++i;
        } else {
            norm.push_back(source[i]);
        }
    }
    if (!options.keep_trailing_newline && !norm.empty() && norm.back() == '\n') norm.pop_back();
    Lexer lx(norm, options);
    return lx.run();
}

}   // namespace astrala::jinja::detail
