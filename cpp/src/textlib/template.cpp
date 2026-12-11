// Page templates: the Jinja2 3.1 subset used by astrala/templates/*.html, rendered as astrala/web.py configures
// Jinja (autoescape, StrictUndefined, trim_blocks, lstrip_blocks, no trailing newline). Matches: astrala/web.py,
// jinja2 lexer whitespace rules, markupsafe.escape, jinja2.filters (urlencode, tojson via htmlsafe_json_dumps).
#include "astrala/textlib/template.hpp"

#include <algorithm>
#include <fstream>
#include <format>
#include <map>
#include <optional>
#include <sstream>

#include "astrala/base/encoding.hpp"
#include "astrala/base/text.hpp"

namespace astrala::textlib {

std::string html_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&#34;"; break;
            case '\'': out += "&#39;"; break;
            default: out.push_back(c);
        }
    }
    return out;
}

namespace {

// ------------------------------------------------------------------ syntax tree

struct Expr {
    enum K { name, lit, attr, item, filter, test, not_, and_, or_, cmp, cond } k = lit;
    std::string s;          // name / attribute / filter / test / comparison operator
    Json value;             // literal
    bool negate = false;    // "is not"
    std::vector<Expr> kids;
};

struct Stmt {
    enum K { text, output, if_, for_, block, extends, include } k = text;
    std::string s;                            // text, block name, loop variable
    std::vector<Expr> exprs;                  // output / conditions / iterable / template name
    std::vector<std::vector<Stmt>> bodies;    // if: one per condition (+ else); for: body (+ else)
    bool has_else = false;
    std::size_t line = 0;
};

struct Template {
    std::string name;
    std::vector<Stmt> body;
};

// ------------------------------------------------------------------ lexer

struct Tok {
    enum K { data, var, block, comment } k = data;
    std::string text;
    std::size_t line = 1;
};

bool is_ws(char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

Error syntax(std::string_view name, std::size_t line, std::string msg) {
    return Error{"template_syntax", std::format("{} line {}: {}", name, line, msg), 500};
}

Result<std::vector<Tok>> lex(std::string_view name, std::string src, const TemplateOptions& opt) {
    // newlines normalised to \n (Jinja's newline_sequence) and one trailing newline dropped
    std::string s;
    s.reserve(src.size());
    for (std::size_t i = 0; i < src.size(); ++i) {
        if (src[i] == '\r') {
            s.push_back('\n');
            if (i + 1 < src.size() && src[i + 1] == '\n') ++i;
        } else {
            s.push_back(src[i]);
        }
    }
    if (!opt.keep_trailing_newline && !s.empty() && s.back() == '\n') s.pop_back();
    std::vector<Tok> out;
    std::size_t pos = 0;
    auto line_at = [&](std::size_t p) { return static_cast<std::size_t>(std::count(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(p), '\n')) + 1; };
    while (pos < s.size()) {
        std::size_t t = pos;
        for (;;) {
            t = s.find('{', t);
            if (t == std::string::npos || t + 1 >= s.size()) {
                t = std::string::npos;
                break;
            }
            const char c = s[t + 1];
            if (c == '{' || c == '%' || c == '#') break;
            ++t;
        }
        if (t == std::string::npos) {
            out.push_back({Tok::data, s.substr(pos), line_at(pos)});
            break;
        }
        const Tok::K kind = s[t + 1] == '{' ? Tok::var : s[t + 1] == '%' ? Tok::block : Tok::comment;
        std::size_t inner = t + 2;
        std::string data = s.substr(pos, t - pos);
        const char lmod = inner < s.size() ? s[inner] : '\0';
        if (lmod == '-' || lmod == '+') ++inner;
        if (lmod == '-') {
            while (!data.empty() && is_ws(data.back())) data.pop_back();
        } else if (opt.lstrip_blocks && kind != Tok::var && lmod != '+') {
            std::size_t k = t;
            while (k > pos && (s[k - 1] == ' ' || s[k - 1] == '\t')) --k;
            if (k == 0 || s[k - 1] == '\n') data.resize(k - pos);
        }
        if (!data.empty()) out.push_back({Tok::data, std::move(data), line_at(pos)});
        // find the end of the tag (quotes respected in {{ }} and {% %})
        const std::string_view close = kind == Tok::var ? "}}" : kind == Tok::block ? "%}" : "#}";
        std::size_t e = inner;
        char quote = 0;
        for (; e + 1 < s.size(); ++e) {
            const char c = s[e];
            if (kind != Tok::comment) {
                if (quote) {
                    if (c == '\\') {
                        ++e;
                        continue;
                    }
                    if (c == quote) quote = 0;
                    continue;
                }
                if (c == '\'' || c == '"') {
                    quote = c;
                    continue;
                }
            }
            if (s.compare(e, 2, close) == 0) break;
        }
        if (e + 1 >= s.size()) {
            const char* what = kind == Tok::comment ? "Missing end of comment tag" : "unexpected end of template, expected end of tag";
            return std::unexpected(syntax(name, line_at(t), what));
        }
        std::string content = s.substr(inner, e - inner);
        char rmod = '\0';
        if (!content.empty() && (content.back() == '-' || content.back() == '+')) {
            rmod = content.back();
            content.pop_back();
        }
        out.push_back({kind, std::move(content), line_at(t)});
        pos = e + 2;
        if (rmod == '-') {
            while (pos < s.size() && is_ws(s[pos])) ++pos;
        } else if (opt.trim_blocks && kind != Tok::var && rmod != '+' && pos < s.size() && s[pos] == '\n') {
            ++pos;
        }
    }
    return out;
}

// ------------------------------------------------------------------ expression parser

struct ETok {
    enum K { name, str, integer, real, op, end } k = end;
    std::string s;
};

Result<std::vector<ETok>> tokenize(std::string_view tn, std::size_t line, std::string_view src) {
    std::vector<ETok> out;
    std::size_t i = 0;
    while (i < src.size()) {
        const char c = src[i];
        if (is_ws(c)) {
            ++i;
            continue;
        }
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            std::size_t j = i;
            while (j < src.size() && (std::isalnum(static_cast<unsigned char>(src[j])) || src[j] == '_')) ++j;
            out.push_back({ETok::name, std::string(src.substr(i, j - i))});
            i = j;
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c))) {
            std::size_t j = i;
            while (j < src.size() && std::isdigit(static_cast<unsigned char>(src[j]))) ++j;
            bool real = false;
            if (j + 1 < src.size() && src[j] == '.' && std::isdigit(static_cast<unsigned char>(src[j + 1]))) {
                real = true;
                ++j;
                while (j < src.size() && std::isdigit(static_cast<unsigned char>(src[j]))) ++j;
            }
            out.push_back({real ? ETok::real : ETok::integer, std::string(src.substr(i, j - i))});
            i = j;
            continue;
        }
        if (c == '\'' || c == '"') {
            std::string v;
            std::size_t j = i + 1;
            for (; j < src.size() && src[j] != c; ++j) {
                if (src[j] == '\\' && j + 1 < src.size()) {
                    const char n = src[++j];
                    switch (n) {
                        case 'n': v.push_back('\n'); break;
                        case 't': v.push_back('\t'); break;
                        case 'r': v.push_back('\r'); break;
                        case '\\': v.push_back('\\'); break;
                        case '\'': v.push_back('\''); break;
                        case '"': v.push_back('"'); break;
                        default: v.push_back('\\'), v.push_back(n);
                    }
                    continue;
                }
                v.push_back(src[j]);
            }
            if (j >= src.size()) return std::unexpected(syntax(tn, line, "unexpected end of string"));
            out.push_back({ETok::str, std::move(v)});
            i = j + 1;
            continue;
        }
        static constexpr std::string_view two[] = {"==", "!=", "<=", ">="};
        bool done = false;
        for (const auto op : two) {
            if (src.substr(i, 2) == op) {
                out.push_back({ETok::op, std::string(op)});
                i += 2;
                done = true;
                break;
            }
        }
        if (done) continue;
        if (std::string_view("|.()[],<>=").find(c) != std::string_view::npos) {
            out.push_back({ETok::op, std::string(1, c)});
            ++i;
            continue;
        }
        return std::unexpected(syntax(tn, line, std::format("unexpected '{}'", c)));
    }
    out.push_back({ETok::end, ""});
    return out;
}

struct ExprParser {
    std::string_view tn;
    std::size_t line;
    std::vector<ETok> t;
    std::size_t i = 0;
    std::size_t depth = 0;
    std::optional<Error> err;

    const ETok& peek() const { return t[i]; }
    bool is_op(std::string_view s) const { return t[i].k == ETok::op && t[i].s == s; }
    bool is_name(std::string_view s) const { return t[i].k == ETok::name && t[i].s == s; }
    bool fail(std::string msg) {
        if (!err) err = syntax(tn, line, std::move(msg));
        return false;
    }
    bool expect_op(std::string_view s) {
        if (!is_op(s)) return fail(std::format("expected '{}'", s));
        ++i;
        return true;
    }

    bool parse(Expr& out) {
        if (++depth > kTemplateMaxNesting) return fail("expression nested too deeply");
        Expr a;
        if (!parse_or(a)) return false;
        if (is_name("if")) {
            ++i;
            Expr cond, other;
            if (!parse_or(cond)) return false;
            bool has_else = false;
            if (is_name("else")) {
                ++i;
                has_else = true;
                if (!parse(other)) return false;
            }
            Expr c;
            c.k = Expr::cond;
            c.kids.push_back(std::move(a));
            c.kids.push_back(std::move(cond));
            if (has_else) c.kids.push_back(std::move(other));
            a = std::move(c);
        }
        --depth;
        out = std::move(a);
        return true;
    }
    bool parse_or(Expr& out) {
        if (!parse_and(out)) return false;
        while (is_name("or")) {
            ++i;
            Expr b;
            if (!parse_and(b)) return false;
            Expr n;
            n.k = Expr::or_;
            n.kids.push_back(std::move(out));
            n.kids.push_back(std::move(b));
            out = std::move(n);
        }
        return true;
    }
    bool parse_and(Expr& out) {
        if (!parse_not(out)) return false;
        while (is_name("and")) {
            ++i;
            Expr b;
            if (!parse_not(b)) return false;
            Expr n;
            n.k = Expr::and_;
            n.kids.push_back(std::move(out));
            n.kids.push_back(std::move(b));
            out = std::move(n);
        }
        return true;
    }
    bool parse_not(Expr& out) {
        if (is_name("not")) {
            ++i;
            if (++depth > kTemplateMaxNesting) return fail("expression nested too deeply");
            Expr a;
            if (!parse_not(a)) return false;
            --depth;
            out = Expr{};
            out.k = Expr::not_;
            out.kids.push_back(std::move(a));
            return true;
        }
        return parse_compare(out);
    }
    bool parse_compare(Expr& out) {
        if (!parse_unary(out)) return false;
        for (;;) {
            std::string op;
            if (is_op("==") || is_op("!=") || is_op("<") || is_op("<=") || is_op(">") || is_op(">=")) op = t[i++].s;
            else if (is_name("in")) op = "in", ++i;
            else if (is_name("not") && t[i + 1].k == ETok::name && t[i + 1].s == "in") op = "not in", i += 2;
            else break;
            Expr b;
            if (!parse_unary(b)) return false;
            Expr n;
            n.k = Expr::cmp;
            n.s = op;
            n.kids.push_back(std::move(out));
            n.kids.push_back(std::move(b));
            out = std::move(n);
        }
        return true;
    }
    bool parse_unary(Expr& out) {
        if (!parse_primary(out)) return false;
        for (;;) {   // postfix
            if (is_op(".")) {
                ++i;
                if (peek().k != ETok::name && peek().k != ETok::integer) return fail("expected name after '.'");
                Expr n;
                n.kids.push_back(std::move(out));
                if (peek().k == ETok::name) {
                    n.k = Expr::attr;
                    n.s = peek().s;
                } else {
                    Expr idx;
                    if (!parse_primary(idx)) return false;
                    --i;
                    n.k = Expr::item;
                    n.kids.push_back(std::move(idx));
                }
                ++i;
                out = std::move(n);
            } else if (is_op("[")) {
                ++i;
                Expr key;
                if (!parse(key)) return false;
                if (!expect_op("]")) return false;
                Expr n;
                n.k = Expr::item;
                n.kids.push_back(std::move(out));
                n.kids.push_back(std::move(key));
                out = std::move(n);
            } else {
                break;
            }
        }
        for (;;) {   // filters and tests
            if (is_op("|")) {
                ++i;
                if (peek().k != ETok::name) return fail("expected a filter name after '|'");
                Expr f;
                f.k = Expr::filter;
                f.s = t[i++].s;
                static constexpr std::string_view known[] = {"urlencode", "tojson", "e", "escape", "safe", "length", "count", "default", "d"};
                if (std::ranges::find(known, f.s) == std::end(known)) return fail(std::format("No filter named '{}'.", f.s));
                f.kids.push_back(std::move(out));
                if (is_op("(")) {
                    ++i;
                    while (!is_op(")")) {
                        Expr a;
                        if (!parse(a)) return false;
                        f.kids.push_back(std::move(a));
                        if (is_op(",")) ++i;
                        else if (!is_op(")")) return fail("expected ',' or ')'");
                    }
                    ++i;
                }
                out = std::move(f);
            } else if (is_name("is")) {
                ++i;
                Expr tst;
                tst.k = Expr::test;
                if (is_name("not")) tst.negate = true, ++i;
                if (peek().k != ETok::name) return fail("expected a test name after 'is'");
                tst.s = t[i++].s;
                if (tst.s != "defined" && tst.s != "undefined" && tst.s != "none") return fail(std::format("No test named '{}'.", tst.s));
                tst.kids.push_back(std::move(out));
                out = std::move(tst);
            } else {
                return true;
            }
        }
    }
    bool parse_primary(Expr& out) {
        const ETok& tk = peek();
        out = Expr{};
        switch (tk.k) {
            case ETok::name:
                if (tk.s == "true" || tk.s == "True") out.value = Json(true);
                else if (tk.s == "false" || tk.s == "False") out.value = Json(false);
                else if (tk.s == "none" || tk.s == "None") out.value = Json();
                else {
                    out.k = Expr::name;
                    out.s = tk.s;
                }
                ++i;
                return true;
            case ETok::str: out.value = Json(tk.s); ++i; return true;
            case ETok::integer: {
                long long v = 0;
                for (const char c : tk.s) {
                    if (__builtin_mul_overflow(v, 10, &v) || __builtin_add_overflow(v, c - '0', &v)) return fail("integer literal too large");
                }
                out.value = Json(v);
                ++i;
                return true;
            }
            case ETok::real: out.value = Json(std::stod(tk.s)); ++i; return true;
            case ETok::op:
                if (tk.s == "(") {
                    ++i;
                    if (!parse(out)) return false;
                    return expect_op(")");
                }
                return fail(std::format("unexpected '{}'", tk.s));
            case ETok::end: return fail("unexpected end of expression");
        }
        return fail("unexpected token");
    }
};

Result<Expr> parse_expr(std::string_view tn, std::size_t line, std::string_view src) {
    auto toks = tokenize(tn, line, src);
    if (!toks) return std::unexpected(toks.error());
    ExprParser p{tn, line, std::move(*toks), 0, 0, std::nullopt};
    Expr e;
    if (!p.parse(e)) return std::unexpected(*p.err);
    if (p.peek().k != ETok::end) return std::unexpected(syntax(tn, line, std::format("unexpected '{}'", p.peek().s)));
    return e;
}

// ------------------------------------------------------------------ statement parser

struct StmtParser {
    std::string_view tn;
    std::vector<Tok> toks;
    std::size_t i = 0;
    std::size_t depth = 0;

    static std::pair<std::string, std::string> split_tag(std::string_view content) {
        std::size_t a = 0;
        while (a < content.size() && is_ws(content[a])) ++a;
        std::size_t b = a;
        while (b < content.size() && (std::isalnum(static_cast<unsigned char>(content[b])) || content[b] == '_')) ++b;
        return {std::string(content.substr(a, b - a)), std::string(content.substr(b))};
    }

    // Parses statements until one of the `ends` block tags (returned in `ended`, its rest in `rest`).
    Status parse_body(std::vector<Stmt>& out, std::initializer_list<std::string_view> ends, std::string& ended, std::string& rest,
                      std::string_view innermost) {
        if (++depth > kTemplateMaxNesting) return std::unexpected(syntax(tn, i < toks.size() ? toks[i].line : 0, "statements nested too deeply"));
        while (i < toks.size()) {
            Tok& tk = toks[i++];
            if (tk.k == Tok::comment) continue;
            if (tk.k == Tok::data) {
                Stmt st;
                st.k = Stmt::text;
                st.s = std::move(tk.text);
                out.push_back(std::move(st));
                continue;
            }
            if (tk.k == Tok::var) {
                auto e = parse_expr(tn, tk.line, tk.text);
                if (!e) return std::unexpected(e.error());
                Stmt st;
                st.k = Stmt::output;
                st.line = tk.line;
                st.exprs.push_back(std::move(*e));
                out.push_back(std::move(st));
                continue;
            }
            auto [word, args] = split_tag(tk.text);
            if (std::ranges::find(ends, word) != ends.end()) {
                ended = word;
                rest = args;
                --depth;
                return {};
            }
            Stmt st;
            st.line = tk.line;
            if (word == "if") {
                st.k = Stmt::if_;
                std::string cond = args;
                for (;;) {
                    auto e = parse_expr(tn, tk.line, cond);
                    if (!e) return std::unexpected(e.error());
                    st.exprs.push_back(std::move(*e));
                    st.bodies.emplace_back();
                    std::string end, r;
                    if (auto s = parse_body(st.bodies.back(), {"elif", "else", "endif"}, end, r, "if"); !s) return s;
                    if (end == "elif") {
                        cond = r;
                        continue;
                    }
                    if (end == "else") {
                        st.has_else = true;
                        st.bodies.emplace_back();
                        if (auto s = parse_body(st.bodies.back(), {"endif"}, end, r, "if"); !s) return s;
                    }
                    break;
                }
            } else if (word == "for") {
                st.k = Stmt::for_;
                auto [var, tail] = split_tag(args);
                auto [in_kw, iter] = split_tag(tail);
                if (var.empty() || in_kw != "in") return std::unexpected(syntax(tn, tk.line, "expected 'for <name> in <expression>' (tuple unpacking is not supported)"));
                st.s = var;
                auto e = parse_expr(tn, tk.line, iter);
                if (!e) return std::unexpected(e.error());
                st.exprs.push_back(std::move(*e));
                st.bodies.emplace_back();
                std::string end, r;
                if (auto s = parse_body(st.bodies.back(), {"else", "endfor"}, end, r, "for"); !s) return s;
                if (end == "else") {
                    st.has_else = true;
                    st.bodies.emplace_back();
                    if (auto s = parse_body(st.bodies.back(), {"endfor"}, end, r, "for"); !s) return s;
                }
            } else if (word == "block") {
                st.k = Stmt::block;
                auto [bname, tail] = split_tag(args);
                if (bname.empty() || !text::trim(tail).empty()) return std::unexpected(syntax(tn, tk.line, "expected a block name"));
                st.s = bname;
                st.bodies.emplace_back();
                std::string end, r;
                if (auto s = parse_body(st.bodies.back(), {"endblock"}, end, r, "block"); !s) return s;
                const auto trailing = text::trim(r);
                if (!trailing.empty() && trailing != bname)
                    return std::unexpected(syntax(tn, tk.line, std::format("mismatching name of block: '{}' vs '{}'", bname, trailing)));
            } else if (word == "extends" || word == "include") {
                st.k = word == "extends" ? Stmt::extends : Stmt::include;
                auto e = parse_expr(tn, tk.line, args);
                if (!e) return std::unexpected(e.error());
                st.exprs.push_back(std::move(*e));
            } else {
                if (word == "elif" || word == "else" || word == "endif" || word == "endfor" || word == "endblock")
                    return std::unexpected(syntax(tn, tk.line, std::format("Encountered unknown tag '{}'.{}", word,
                        innermost.empty() ? "" : std::format(" The innermost block that needs to be closed is '{}'.", innermost))));
                return std::unexpected(syntax(tn, tk.line, std::format("Encountered unknown tag '{}'.", word)));
            }
            out.push_back(std::move(st));
        }
        if (ends.size() > 0) {
            std::string want;
            for (const auto e : ends) want += std::format("{}'{}'", want.empty() ? "" : " or ", e);
            return std::unexpected(syntax(tn, toks.empty() ? 1 : toks.back().line,
                std::format("Unexpected end of template. Jinja was looking for the following tags: {}. The innermost block that needs to be closed is '{}'.", want, innermost)));
        }
        --depth;
        return {};
    }
};

// ------------------------------------------------------------------ values

struct Value {
    enum K { json, undef, markup } k = json;
    Json j;
    std::string s;   // markup text, or the undefined error message
    static Value undefined(std::string why) { return Value{undef, Json(), std::move(why)}; }
    static Value safe(std::string text) { return Value{markup, Json(), std::move(text)}; }
};

std::string type_name(const Json& j) {
    switch (j.kind()) {
        case Json::Kind::null: return "None";
        case Json::Kind::boolean: return "bool";
        case Json::Kind::integer: return "int";
        case Json::Kind::real: return "float";
        case Json::Kind::string: return "str";
        case Json::Kind::array: return "list";
        case Json::Kind::object: return "dict";
    }
    return "object";
}

std::string py_str_repr(std::string_view s) {
    const bool dq = s.find('\'') != std::string_view::npos && s.find('"') == std::string_view::npos;
    const char q = dq ? '"' : '\'';
    std::string out(1, q);
    for (const char c : s) {
        if (c == q || c == '\\') out.push_back('\\'), out.push_back(c);
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) out += std::format("\\x{:02x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
        else out.push_back(c);
    }
    out.push_back(q);
    return out;
}

std::string py_str(const Json& j, bool nested = false) {
    switch (j.kind()) {
        case Json::Kind::null: return "None";
        case Json::Kind::boolean: return j.bool_or(false) ? "True" : "False";
        case Json::Kind::integer: return std::to_string(j.int_or(0));
        case Json::Kind::real: return python_float_repr(j.double_or(0), false);
        case Json::Kind::string: return nested ? py_str_repr(j.str()) : j.str();
        case Json::Kind::array: {
            std::string out = "[";
            for (std::size_t i = 0; i < j.items().size(); ++i) out += (i ? ", " : "") + py_str(j.items()[i], true);
            return out + "]";
        }
        case Json::Kind::object: {
            std::string out = "{";
            bool first = true;
            for (const auto& [k, v] : j.members()) {
                out += (first ? "" : ", ") + py_str_repr(k) + ": " + py_str(v, true);
                first = false;
            }
            return out + "}";
        }
    }
    return "";
}

}   // namespace

struct Templates::Impl {
    TemplateOptions options;
    std::map<std::string, Template, std::less<>> templates;
};

namespace {

// ------------------------------------------------------------------ renderer

struct Renderer {
    const Templates::Impl& impl;
    std::vector<Json> frames;   // frames[0] = the context; then loop scopes (objects)
    std::map<std::string, const std::vector<Stmt>*, std::less<>> blocks;
    std::string out;
    std::size_t include_depth = 0;

    Error undefined_error(const Value& v) const { return Error{"template_undefined", v.s, 500}; }
    Error type_error(std::string m) const { return Error{"template_error", std::move(m), 500}; }

    Result<bool> truth(const Value& v) const {
        if (v.k == Value::undef) {
            if (impl.options.strict_undefined) return std::unexpected(undefined_error(v));
            return false;
        }
        if (v.k == Value::markup) return !v.s.empty();
        return v.j.truthy();
    }
    Result<std::string> str(const Value& v) const {   // str(value), not escaped
        if (v.k == Value::undef) {
            if (impl.options.strict_undefined) return std::unexpected(undefined_error(v));
            return std::string();
        }
        if (v.k == Value::markup) return v.s;
        return py_str(v.j);
    }
    Result<std::string> output(const Value& v) const {
        if (v.k == Value::markup) return v.s;
        auto s = str(v);
        if (!s) return s;
        return impl.options.autoescape ? html_escape(*s) : std::move(*s);
    }
    Status need_defined(const Value& v) const {
        if (v.k == Value::undef && impl.options.strict_undefined) return std::unexpected(undefined_error(v));
        return {};
    }

    Value lookup(std::string_view name) const {
        for (auto it = frames.rbegin(); it != frames.rend(); ++it)
            if (const Json* v = it->find(name)) return Value{Value::json, *v, {}};
        return Value::undefined(std::format("'{}' is undefined", name));
    }
    static Value get_attr(const Value& obj, std::string_view key) {
        if (obj.k == Value::undef) return obj;
        if (obj.k == Value::json && obj.j.is_object())
            if (const Json* v = obj.j.find(key)) return Value{Value::json, *v, {}};
        const std::string tn = obj.k == Value::markup ? "Markup" : type_name(obj.j);
        if (tn == "None") return Value::undefined(std::format("'None' has no attribute '{}'", key));
        return Value::undefined(std::format("'{} object' has no attribute '{}'", tn, key));
    }
    static Value get_item(const Value& obj, const Json& key) {
        if (obj.k == Value::undef) return obj;
        if (key.is_string()) return get_attr(obj, key.str());
        if (obj.k == Value::json && obj.j.is_array() && key.is_int()) {
            std::int64_t i = key.int_or(0);
            const auto n = static_cast<std::int64_t>(obj.j.items().size());
            if (i < 0) i += n;
            if (i >= 0 && i < n) return Value{Value::json, obj.j.items()[static_cast<std::size_t>(i)], {}};
        }
        return Value::undefined(std::format("'{} object' has no element {}", type_name(obj.j), py_str(key, true)));
    }

    Result<Value> eval(const Expr& e) {
        switch (e.k) {
            case Expr::lit: return Value{Value::json, e.value, {}};
            case Expr::name: return lookup(e.s);
            case Expr::attr: {
                auto o = eval(e.kids[0]);
                if (!o) return o;
                if (o->k == Value::undef && impl.options.strict_undefined) return std::unexpected(undefined_error(*o));
                return get_attr(*o, e.s);
            }
            case Expr::item: {
                auto o = eval(e.kids[0]);
                if (!o) return o;
                auto k = eval(e.kids[1]);
                if (!k) return k;
                if (o->k == Value::undef && impl.options.strict_undefined) return std::unexpected(undefined_error(*o));
                if (auto s = need_defined(*k); !s) return std::unexpected(s.error());
                return get_item(*o, k->j);
            }
            case Expr::not_: {
                auto v = eval(e.kids[0]);
                if (!v) return v;
                auto t = truth(*v);
                if (!t) return std::unexpected(t.error());
                return Value{Value::json, Json(!*t), {}};
            }
            case Expr::and_:
            case Expr::or_: {
                auto a = eval(e.kids[0]);
                if (!a) return a;
                auto t = truth(*a);
                if (!t) return std::unexpected(t.error());
                if ((e.k == Expr::or_) == *t) return a;
                return eval(e.kids[1]);
            }
            case Expr::cond: {
                auto c = eval(e.kids[1]);
                if (!c) return c;
                auto t = truth(*c);
                if (!t) return std::unexpected(t.error());
                if (*t) return eval(e.kids[0]);
                if (e.kids.size() > 2) return eval(e.kids[2]);
                return Value::undefined("the inline if-expression on line evaluated to false and no else section was defined.");
            }
            case Expr::test: {
                auto v = eval(e.kids[0]);
                if (!v) return v;
                bool r = false;
                if (e.s == "defined") r = v->k != Value::undef;
                else if (e.s == "undefined") r = v->k == Value::undef;
                else r = v->k == Value::json && v->j.is_null();
                return Value{Value::json, Json(r != e.negate), {}};
            }
            case Expr::cmp: return compare(e);
            case Expr::filter: return filter(e);
        }
        return std::unexpected(type_error("unknown expression"));
    }

    Result<Value> compare(const Expr& e) {
        auto a = eval(e.kids[0]);
        if (!a) return a;
        auto b = eval(e.kids[1]);
        if (!b) return b;
        if (auto s = need_defined(*a); !s) return std::unexpected(s.error());
        if (auto s = need_defined(*b); !s) return std::unexpected(s.error());
        const Json x = a->k == Value::markup ? Json(a->s) : a->j;
        const Json y = b->k == Value::markup ? Json(b->s) : b->j;
        const std::string& op = e.s;
        bool r = false;
        if (op == "==") r = x == y;
        else if (op == "!=") r = !(x == y);
        else if (op == "in" || op == "not in") {
            if (y.is_string() && x.is_string()) r = y.str().find(x.str()) != std::string::npos;
            else if (y.is_array()) r = std::ranges::any_of(y.items(), [&](const Json& v) { return v == x; });
            else if (y.is_object()) r = x.is_string() && y.contains(x.str());
            else return std::unexpected(type_error(std::format("argument of type '{}' is not iterable", type_name(y))));
            if (op == "not in") r = !r;
        } else {
            int c = 0;
            if (x.is_number() && y.is_number()) c = x.double_or(0) < y.double_or(0) ? -1 : x.double_or(0) > y.double_or(0) ? 1 : 0;
            else if (x.is_string() && y.is_string()) c = x.str() < y.str() ? -1 : x.str() > y.str() ? 1 : 0;
            else return std::unexpected(type_error(std::format("'{}' not supported between instances of '{}' and '{}'", op, type_name(x), type_name(y))));
            r = op == "<" ? c < 0 : op == "<=" ? c <= 0 : op == ">" ? c > 0 : c >= 0;
        }
        return Value{Value::json, Json(r), {}};
    }

    static std::string url_quote(std::string_view s, bool for_qs) {
        std::string q = encoding::percent_encode(s, for_qs ? "" : "/");
        if (!for_qs) return q;
        std::string out;
        for (std::size_t i = 0; i < q.size(); ++i) {
            if (q.compare(i, 3, "%20") == 0) out.push_back('+'), i += 2;
            else out.push_back(q[i]);
        }
        return out;
    }

    Result<Value> filter(const Expr& e) {
        auto v = eval(e.kids[0]);
        if (!v) return v;
        std::vector<Value> args;
        for (std::size_t k = 1; k < e.kids.size(); ++k) {
            auto a = eval(e.kids[k]);
            if (!a) return a;
            args.push_back(std::move(*a));
        }
        const std::string& f = e.s;
        if (f == "default" || f == "d") {
            const bool boolean = args.size() > 1 && args[1].k == Value::json && args[1].j.truthy();
            bool use_default = v->k == Value::undef;
            if (!use_default && boolean) {
                auto t = truth(*v);
                if (!t) return std::unexpected(t.error());
                use_default = !*t;
            }
            if (use_default) return args.empty() ? Value{Value::json, Json(""), {}} : args[0];
            return v;
        }
        if (auto s = need_defined(*v); !s) return std::unexpected(s.error());
        if (v->k == Value::undef) v = Value{Value::json, Json(""), {}};   // non-strict: behaves as ""
        if (f == "safe") return Value::safe(*str(*v));
        if (f == "e" || f == "escape") {
            if (v->k == Value::markup) return v;
            return Value::safe(html_escape(*str(*v)));
        }
        if (f == "length" || f == "count") {
            if (v->k == Value::markup) return Value{Value::json, Json(static_cast<long long>(text::utf8_length(v->s))), {}};
            const Json& j = v->j;
            if (j.is_string()) return Value{Value::json, Json(static_cast<long long>(text::utf8_length(j.str()))), {}};
            if (j.is_array() || j.is_object()) return Value{Value::json, Json(static_cast<long long>(j.size())), {}};
            return std::unexpected(type_error(std::format("object of type '{}' has no len()", type_name(j))));
        }
        if (f == "tojson") {
            if (v->k == Value::markup) v = Value{Value::json, Json(v->s), {}};
            PythonDumpOptions o;
            o.sort_keys = true;
            std::string s = python_json_dumps(v->j, o);
            std::string safe;
            for (const char c : s) {
                switch (c) {
                    case '<': safe += "\\u003c"; break;
                    case '>': safe += "\\u003e"; break;
                    case '&': safe += "\\u0026"; break;
                    case '\'': safe += "\\u0027"; break;
                    default: safe.push_back(c);
                }
            }
            return Value::safe(std::move(safe));
        }
        if (f == "urlencode") {
            if (v->k == Value::json && (v->j.is_object() || v->j.is_array())) {
                std::string qs;
                auto pair = [&](const Json& k, const Json& val) {
                    if (!qs.empty()) qs.push_back('&');
                    qs += url_quote(py_str(k), true) + "=" + url_quote(py_str(val), true);
                };
                if (v->j.is_object()) {
                    for (const auto& [k, val] : v->j.members()) pair(Json(k), val);
                } else {
                    for (const auto& item : v->j.items()) {
                        if (!item.is_array() || item.items().size() != 2) return std::unexpected(type_error("urlencode expects (key, value) pairs"));
                        pair(item.items()[0], item.items()[1]);
                    }
                }
                return Value{Value::json, Json(std::move(qs)), {}};
            }
            auto s = str(*v);
            if (!s) return std::unexpected(s.error());
            return Value{Value::json, Json(url_quote(*s, false)), {}};
        }
        return std::unexpected(type_error(std::format("No filter named '{}'.", f)));
    }

    Status emit(std::string_view s) {
        if (out.size() + s.size() > kTemplateMaxOutputBytes) return fail("limit", "the rendered page is too large", 500);
        out.append(s);
        return {};
    }

    Status run(const std::vector<Stmt>& body, bool top_level_of_child = false) {
        bool extended = false;
        for (const auto& st : body) {
            if (extended) continue;   // after {% extends %} the child's blocks come through the parent
            switch (st.k) {
                case Stmt::text:
                    if (auto s = emit(st.s); !s) return s;
                    break;
                case Stmt::output: {
                    auto v = eval(st.exprs[0]);
                    if (!v) return std::unexpected(v.error());
                    auto o = output(*v);
                    if (!o) return std::unexpected(o.error());
                    if (auto s = emit(*o); !s) return s;
                    break;
                }
                case Stmt::if_: {
                    std::size_t chosen = st.bodies.size();
                    for (std::size_t b = 0; b < st.exprs.size(); ++b) {
                        auto v = eval(st.exprs[b]);
                        if (!v) return std::unexpected(v.error());
                        auto t = truth(*v);
                        if (!t) return std::unexpected(t.error());
                        if (*t) {
                            chosen = b;
                            break;
                        }
                    }
                    if (chosen == st.bodies.size() && st.has_else) chosen = st.bodies.size() - 1;
                    if (chosen < st.bodies.size())
                        if (auto s = run(st.bodies[chosen]); !s) return s;
                    break;
                }
                case Stmt::for_:
                    if (auto s = run_for(st); !s) return s;
                    break;
                case Stmt::block: {
                    const auto it = blocks.find(st.s);
                    if (auto s = run(it != blocks.end() ? *it->second : st.bodies[0]); !s) return s;
                    break;
                }
                case Stmt::extends:
                    if (!top_level_of_child) return fail("template_error", "extends is only allowed at the top level of a template", 500);
                    extended = true;
                    break;
                case Stmt::include: {
                    auto n = eval(st.exprs[0]);
                    if (!n) return std::unexpected(n.error());
                    auto name = str(*n);
                    if (!name) return std::unexpected(name.error());
                    auto saved = std::move(blocks);
                    blocks.clear();
                    auto s = render_named(*name);
                    blocks = std::move(saved);
                    if (!s) return s;
                    break;
                }
            }
        }
        return {};
    }

    Status run_for(const Stmt& st) {
        auto it = eval(st.exprs[0]);
        if (!it) return std::unexpected(it.error());
        if (auto s = need_defined(*it); !s) return s;
        std::vector<Json> items;
        if (it->k == Value::json) {
            const Json& j = it->j;
            if (j.is_array()) items = j.items();
            else if (j.is_object()) for (const auto& [k, v] : j.members()) items.emplace_back(k);
            else if (j.is_string()) {
                for (std::size_t p = 0; p < j.str().size();) {
                    const auto cp = text::decode_utf8(j.str(), p);
                    const std::size_t len = cp ? cp->length : 1;
                    items.emplace_back(j.str().substr(p, len));
                    p += len;
                }
            } else if (!j.is_null() || impl.options.strict_undefined) {
                return fail("template_error", std::format("'{}' object is not iterable", type_name(j)), 500);
            }
        }
        if (items.empty()) return st.has_else ? run(st.bodies[1]) : Status{};
        const auto n = static_cast<long long>(items.size());
        for (long long i = 0; i < n; ++i) {
            Json frame = Json::object();
            frame.set(st.s, items[static_cast<std::size_t>(i)]);
            frame.set("loop", Json::object({{"index", Json(i + 1)}, {"index0", Json(i)}, {"revindex", Json(n - i)},
                                            {"revindex0", Json(n - i - 1)}, {"first", Json(i == 0)},
                                            {"last", Json(i == n - 1)}, {"length", Json(n)}}));
            frames.push_back(std::move(frame));
            auto s = run(st.bodies[0]);
            frames.pop_back();
            if (!s) return s;
        }
        return {};
    }

    static void collect_blocks(const std::vector<Stmt>& body, std::map<std::string, const std::vector<Stmt>*, std::less<>>& into) {
        for (const auto& st : body) {
            if (st.k == Stmt::block) {
                into.try_emplace(st.s, &st.bodies[0]);   // the most derived definition wins (children first)
            }
            for (const auto& b : st.bodies) collect_blocks(b, into);
        }
    }

    Status render_named(std::string_view name) {
        if (++include_depth > kTemplateMaxIncludeDepth) return fail("limit", "templates include or extend each other too deeply", 500);
        const auto found = impl.templates.find(name);
        if (found == impl.templates.end()) return fail("not_found", std::format("TemplateNotFound: {}", name), 500);
        const Template* t = &found->second;
        // walk the extends chain: render each child's top level up to its {% extends %}, collect its blocks
        for (std::size_t level = 0;; ++level) {
            if (level > kTemplateMaxIncludeDepth) return fail("limit", "templates extend each other too deeply", 500);
            collect_blocks(t->body, blocks);
            const Stmt* ext = nullptr;
            for (const auto& st : t->body)
                if (st.k == Stmt::extends) {
                    ext = &st;
                    break;
                }
            if (auto s = run(t->body, true); !s) return s;
            if (!ext) break;
            auto n = eval(ext->exprs[0]);
            if (!n) return std::unexpected(n.error());
            auto pname = str(*n);
            if (!pname) return std::unexpected(pname.error());
            const auto p = impl.templates.find(*pname);
            if (p == impl.templates.end()) return fail("not_found", std::format("TemplateNotFound: {}", *pname), 500);
            t = &p->second;
        }
        --include_depth;
        return {};
    }
};

}   // namespace

Result<Templates> Templates::from_sources(const std::vector<std::pair<std::string, std::string>>& sources, const TemplateOptions& options) {
    if (sources.size() > kTemplateMaxCount) return fail("limit", "too many templates", 500);
    auto impl = std::make_shared<Impl>();
    impl->options = options;
    for (const auto& [name, src] : sources) {
        if (src.size() > kTemplateMaxBytes) return fail("limit", std::format("{}: template too large", name), 500);
        auto toks = lex(name, src, options);
        if (!toks) return std::unexpected(toks.error());
        StmtParser p{name, std::move(*toks)};
        Template t;
        t.name = name;
        std::string ended, rest;
        if (auto s = p.parse_body(t.body, {}, ended, rest, ""); !s) return std::unexpected(s.error());
        impl->templates.insert_or_assign(name, std::move(t));
    }
    return Templates(std::move(impl));
}

Result<Templates> Templates::load_directory(const std::filesystem::path& dir, const TemplateOptions& options) {
    std::error_code ec;
    std::vector<std::pair<std::string, std::string>> sources;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec) || entry.path().extension() != ".html") continue;
        const auto size = entry.file_size(ec);
        if (ec) return fail("io", std::format("cannot read template {}", entry.path().filename().string()), 500);
        if (size > kTemplateMaxBytes) return fail("limit", std::format("{}: template too large", entry.path().filename().string()), 500);
        std::ifstream in(entry.path(), std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        if (!in.good() && !in.eof()) return fail("io", std::format("cannot read template {}", entry.path().filename().string()), 500);
        sources.emplace_back(entry.path().filename().string(), ss.str());
        if (sources.size() > kTemplateMaxCount) return fail("limit", "too many templates", 500);
    }
    if (ec) return fail("io", "cannot list the template folder", 500);
    return from_sources(sources, options);
}

Result<std::string> Templates::render(std::string_view name, const Json& context) const {
    Renderer r{*impl_, {context.is_object() ? context : Json::object()}, {}, {}, 0};
    if (auto s = r.render_named(name); !s) return std::unexpected(s.error());
    return std::move(r.out);
}

bool Templates::contains(std::string_view name) const noexcept { return impl_->templates.find(name) != impl_->templates.end(); }

}   // namespace astrala::textlib
