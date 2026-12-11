// The safe expression language of topic flows. Python reference: astrala/flows.py (_tokens, _Parser, parse_expr,
// expr_vars, _as_num, _cap_num, to_text, _truthy, _eq, _order, _contains, evaluate, eval_expr). A hand-written
// parser over a fixed token set: names only ever read variables; there is no attribute access, indexing or call
// of anything but the 13 listed functions.
#include <algorithm>
#include <charconv>
#include <climits>
#include <cmath>
#include <format>

#include "astrala/feat_flows/flows.hpp"
#include "astrala/base/text.hpp"
#include "pytext.hpp"

namespace astrala::feat_flows {

namespace {

Error expr_error(std::string message) { return Error{"expr", std::move(message), 400}; }

const std::vector<std::string>& keywords() {
    static const std::vector<std::string> k{"and", "or", "not", "true", "false", "null", "contains", "in"};
    return k;
}
bool is_keyword(std::string_view s) { return std::ranges::find(keywords(), s) != keywords().end(); }

// _TOK with ASCII digits for numbers (see the status file: other decimal digits are refused here).
constexpr std::string_view kTok =
    R"re(\s*(?:(?P<num>[0-9]+(?:\.[0-9]+)?)|(?P<str>'(?:[^'\\]|\\.)*'|"(?:[^"\\]|\\.)*")|(?P<name>[A-Za-z_]\w*(?:\.[A-Za-z_]\w*)?)|(?P<op>==|!=|<=|>=|[<>+\-*/%(),\[\]])))re";

struct Tok {
    enum class K : std::uint8_t { num, str, kw, name, op };
    K k = K::op;
    Json v;   // num: int/real; others: string
    [[nodiscard]] std::string text() const { return v.is_string() ? v.str() : std::string(); }
    [[nodiscard]] std::string repr() const { return py::repr(v); }
};

std::string unescape(std::string_view raw) {
    // re.sub(r"\\(.)", lambda e: _ESC.get(e.group(1), e.group(1)), raw): "." does not match a newline.
    std::string out;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] != '\n') {
            const char c = raw[i + 1];
            switch (c) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            default: {
                // the escaped character (a whole code point)
                auto cp = text::decode_utf8(raw, i + 1);
                const std::size_t n = cp ? std::max<std::size_t>(cp->length, 1) : 1;
                out.append(raw.substr(i + 1, n));
                i += n - 1;
            }
            }
            ++i;
            continue;
        }
        out += raw[i];
    }
    return out;
}

Result<std::vector<Tok>> tokens(std::string_view src) {
    if (py::len(src) > kMaxExprChars)
        return std::unexpected(expr_error(std::format("The expression is longer than {} characters.", kMaxExprChars)));
    const textlib::Regex re = py::rx(kTok);
    std::vector<Tok> out;
    std::size_t pos = 0;
    while (pos < src.size()) {
        if (py::strip(src.substr(pos)).empty()) break;
        auto m = re.match(src, pos);
        if (!m || !*m || (*m)->end(0) == pos) {
            const std::string_view rest = py::lstrip(src.substr(pos));
            const std::string bad(py::head(rest, 1));
            const std::size_t at = py::len(src) - py::len(rest) + 1;
            return std::unexpected(expr_error(std::format("Unexpected character {} at position {}.", py::repr_str(bad), at)));
        }
        const textlib::Match& mm = **m;
        pos = mm.end(0);
        Tok t;
        if (auto g = mm.group("num"); g) {
            t.k = Tok::K::num;
            if (g->find('.') != std::string_view::npos) {
                double d = 0;
                (void)std::from_chars(g->data(), g->data() + g->size(), d);
                t.v = Json(d);
            } else {
                std::int64_t i = 0;
                auto r = std::from_chars(g->data(), g->data() + g->size(), i);
                if (r.ec != std::errc()) return std::unexpected(expr_error("The number is too large."));
                t.v = Json(i);
            }
        } else if (auto s = mm.group("str"); s) {
            t.k = Tok::K::str;
            t.v = Json(unescape(s->substr(1, s->size() - 2)));
        } else if (auto n = mm.group("name"); n) {
            t.k = is_keyword(*n) ? Tok::K::kw : Tok::K::name;
            t.v = Json(std::string(*n));
        } else {
            t.k = Tok::K::op;
            t.v = Json(std::string(mm.group("op").value_or("")));
        }
        out.push_back(std::move(t));
    }
    return out;
}

class Parser {
public:
    explicit Parser(std::vector<Tok> toks) : toks_(std::move(toks)) {}

    Result<Expr> parse() {
        if (toks_.empty()) return std::unexpected(expr_error("The expression is empty."));
        auto node = or_();
        if (!node) return node;
        if (i_ != toks_.size())
            return std::unexpected(expr_error(std::format("Unexpected {} after the end of the expression.", toks_[i_].repr())));
        return node;
    }

private:
    [[nodiscard]] const Tok* peek(std::optional<Tok::K> kind = std::nullopt, std::string_view value = {}) const {
        if (i_ >= toks_.size()) return nullptr;
        const Tok& t = toks_[i_];
        if ((!kind || t.k == *kind) && (value.empty() || (t.v.is_string() && t.v.str() == value))) return &t;
        return nullptr;
    }
    Status take(Tok::K kind, std::string_view value) {
        if (peek(kind, value) == nullptr) {
            const std::string got = i_ < toks_.size() ? toks_[i_].repr() : py::repr_str("the end");
            return fail("expr", std::format("Expected {} but found {}.", value, got), 400);
        }
        ++i_;
        return {};
    }
    Status nest() {
        if (++depth_ > kMaxExprDepth) return fail("expr", "The expression is nested too deeply.", 400);
        return {};
    }
    static Expr bin(Expr::Kind k, std::string op, Expr a, Expr b) {
        Expr e;
        e.kind = k;
        e.name = std::move(op);
        e.kids.push_back(std::move(a));
        e.kids.push_back(std::move(b));
        return e;
    }
    static Expr unary(Expr::Kind k, Expr a) {
        Expr e;
        e.kind = k;
        e.kids.push_back(std::move(a));
        return e;
    }

    Result<Expr> or_() {
        if (auto s = nest(); !s) return std::unexpected(s.error());
        auto node = and_();
        if (!node) return node;
        while (peek(Tok::K::kw, "or") != nullptr) {
            ++i_;
            auto rhs = and_();
            if (!rhs) return rhs;
            node = bin(Expr::Kind::or_, "or", std::move(*node), std::move(*rhs));
        }
        --depth_;
        return node;
    }
    Result<Expr> and_() {
        auto node = not_();
        if (!node) return node;
        while (peek(Tok::K::kw, "and") != nullptr) {
            ++i_;
            auto rhs = not_();
            if (!rhs) return rhs;
            node = bin(Expr::Kind::and_, "and", std::move(*node), std::move(*rhs));
        }
        return node;
    }
    Result<Expr> not_() {
        if (peek(Tok::K::kw, "not") != nullptr) {
            ++i_;
            if (auto s = nest(); !s) return std::unexpected(s.error());
            auto inner = not_();
            if (!inner) return inner;
            --depth_;
            return unary(Expr::Kind::not_, std::move(*inner));
        }
        return cmp();
    }
    Result<Expr> cmp() {
        auto node = sum();
        if (!node) return node;
        for (std::string_view op : {"==", "!=", "<=", ">=", "<", ">"}) {
            if (peek(Tok::K::op, op) != nullptr) {
                ++i_;
                auto rhs = sum();
                if (!rhs) return rhs;
                return bin(Expr::Kind::bin, std::string(op), std::move(*node), std::move(*rhs));
            }
        }
        for (std::string_view kw : {"contains", "in"}) {
            if (peek(Tok::K::kw, kw) != nullptr) {
                ++i_;
                auto rhs = sum();
                if (!rhs) return rhs;
                return bin(Expr::Kind::bin, std::string(kw), std::move(*node), std::move(*rhs));
            }
        }
        return node;
    }
    Result<Expr> sum() {
        auto node = prod();
        if (!node) return node;
        while (peek(Tok::K::op, "+") != nullptr || peek(Tok::K::op, "-") != nullptr) {
            std::string op = toks_[i_].text();
            ++i_;
            auto rhs = prod();
            if (!rhs) return rhs;
            node = bin(Expr::Kind::bin, std::move(op), std::move(*node), std::move(*rhs));
        }
        return node;
    }
    Result<Expr> prod() {
        auto node = unary_();
        if (!node) return node;
        while (peek(Tok::K::op, "*") != nullptr || peek(Tok::K::op, "/") != nullptr || peek(Tok::K::op, "%") != nullptr) {
            std::string op = toks_[i_].text();
            ++i_;
            auto rhs = unary_();
            if (!rhs) return rhs;
            node = bin(Expr::Kind::bin, std::move(op), std::move(*node), std::move(*rhs));
        }
        return node;
    }
    Result<Expr> unary_() {
        if (peek(Tok::K::op, "-") != nullptr) {
            ++i_;
            if (auto s = nest(); !s) return std::unexpected(s.error());
            auto inner = unary_();
            if (!inner) return inner;
            --depth_;
            return unary(Expr::Kind::neg, std::move(*inner));
        }
        return atom();
    }
    Result<std::vector<Expr>> items(std::string_view close) {
        std::vector<Expr> out;
        if (peek(Tok::K::op, close) == nullptr) {
            auto first = or_();
            if (!first) return std::unexpected(first.error());
            out.push_back(std::move(*first));
            while (peek(Tok::K::op, ",") != nullptr) {
                ++i_;
                auto next = or_();
                if (!next) return std::unexpected(next.error());
                out.push_back(std::move(*next));
            }
        }
        if (auto s = take(Tok::K::op, close); !s) return std::unexpected(s.error());
        return out;
    }
    Result<Expr> atom() {
        const Tok* t = peek();
        if (t == nullptr) return std::unexpected(expr_error("The expression ends too early."));
        const Tok tok = *t;
        if (tok.k == Tok::K::num || tok.k == Tok::K::str) {
            ++i_;
            Expr e;
            e.value = tok.v;
            return e;
        }
        const std::string v = tok.text();
        if (tok.k == Tok::K::kw && (v == "true" || v == "false" || v == "null")) {
            ++i_;
            Expr e;
            e.value = v == "null" ? Json() : Json(v == "true");
            return e;
        }
        if (tok.k == Tok::K::name) {
            ++i_;
            if (peek(Tok::K::op, "(") != nullptr) {
                if (std::ranges::find(functions(), v) == functions().end()) {
                    std::string avail;
                    for (const auto& f : functions()) avail += (avail.empty() ? "" : ", ") + f;
                    return std::unexpected(expr_error(std::format("Unknown function {}(). Available: {}.", v, avail)));
                }
                ++i_;
                auto args = items(")");
                if (!args) return std::unexpected(args.error());
                if (args->size() > kMaxFuncArgs)
                    return std::unexpected(expr_error(std::format("{}() takes at most {} arguments.", v, kMaxFuncArgs)));
                Expr e;
                e.kind = Expr::Kind::call;
                e.name = v;
                e.kids = std::move(*args);
                return e;
            }
            if (v.starts_with("sys.") &&
                std::ranges::find(system_vars(), std::string_view(v).substr(4)) == system_vars().end()) {
                std::string avail;
                for (const auto& s : system_vars()) avail += (avail.empty() ? "sys." : ", sys.") + s;
                return std::unexpected(expr_error(std::format("Unknown system variable {}. Available: {}.", v, avail)));
            }
            if (v.find('.') != std::string::npos && !v.starts_with("sys.") && !v.starts_with("global."))
                return std::unexpected(expr_error(std::format("{}: only sys.* and global.* names may contain a dot.", py::repr_str(v))));
            Expr e;
            e.kind = Expr::Kind::var;
            e.name = v;
            return e;
        }
        if (tok.k == Tok::K::op && v == "(") {
            ++i_;
            auto node = or_();
            if (!node) return node;
            if (auto s = take(Tok::K::op, ")"); !s) return std::unexpected(s.error());
            return node;
        }
        if (tok.k == Tok::K::op && v == "[") {
            ++i_;
            auto its = items("]");
            if (!its) return std::unexpected(its.error());
            if (its->size() > kMaxListItems) return std::unexpected(expr_error("A list may hold at most 50 items."));
            Expr e;
            e.kind = Expr::Kind::list;
            e.kids = std::move(*its);
            return e;
        }
        return std::unexpected(expr_error(std::format("Unexpected {}.", tok.repr())));
    }

    std::vector<Tok> toks_;
    std::size_t i_ = 0;
    int depth_ = 0;
};

// ---------------------------------------------------------------------------------------------- numbers
struct Num {
    bool is_int = true;
    std::int64_t i = 0;
    double d = 0;
    [[nodiscard]] double as_double() const noexcept { return is_int ? static_cast<double>(i) : d; }
    [[nodiscard]] Json json() const { return is_int ? Json(i) : Json(d); }
};

bool plain_number_text(std::string_view s) {
    // ^-?\d+(?:\.\d+)?$ over ASCII digits (after strip)
    std::size_t i = 0;
    if (i < s.size() && s[i] == '-') ++i;
    const std::size_t a = i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    if (i == a) return false;
    if (i == s.size()) return true;
    if (s[i] != '.') return false;
    ++i;
    const std::size_t b = i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    return i > b && i == s.size();
}

std::optional<Num> as_num(const Json& v) {
    if (v.is_bool()) return std::nullopt;
    if (v.is_int()) return Num{true, v.int_or(0), 0};
    if (v.is_number()) return Num{false, 0, v.double_or(0)};
    if (v.is_string()) {
        const std::string_view s = py::strip(v.str());
        if (!plain_number_text(s)) return std::nullopt;
        if (s.find('.') != std::string_view::npos) {
            double d = 0;
            (void)std::from_chars(s.data(), s.data() + s.size(), d);
            return Num{false, 0, d};
        }
        std::int64_t i = 0;
        auto r = std::from_chars(s.data(), s.data() + s.size(), i);
        if (r.ec == std::errc()) return Num{true, i, 0};
        double d = 0;
        (void)std::from_chars(s.data(), s.data() + s.size(), d);
        return Num{false, 0, d};   // beyond int64: kept as a float (Python keeps the exact integer)
    }
    return std::nullopt;
}

Result<Num> cap(Num v) {
    if (!v.is_int && std::isnan(v.d)) return std::unexpected(expr_error("The result is not a number."));
    constexpr std::int64_t kMaxInt = 1'000'000'000'000'000;
    if (v.is_int ? (v.i > kMaxInt || v.i < -kMaxInt) : std::fabs(v.d) > kMaxNumber)
        return std::unexpected(expr_error("The number is too large."));
    return v;
}

int num_cmp(const Num& a, const Num& b) noexcept {
    if (a.is_int && b.is_int) return a.i < b.i ? -1 : (a.i > b.i ? 1 : 0);
    const double x = a.as_double(), y = b.as_double();
    return x < y ? -1 : (x > y ? 1 : 0);
}

bool eq(const Json& a, const Json& b);

bool py_equal(const Json& a, const Json& b) {
    // Python == on the values json.loads would give (bool == int as numbers).
    auto na = a.is_bool() ? std::optional<Num>(Num{true, a.bool_or(false) ? 1 : 0, 0}) : (a.is_number() ? as_num(a) : std::nullopt);
    auto nb = b.is_bool() ? std::optional<Num>(Num{true, b.bool_or(false) ? 1 : 0, 0}) : (b.is_number() ? as_num(b) : std::nullopt);
    if (na && nb) return num_cmp(*na, *nb) == 0;
    if (na || nb) return false;
    if (a.kind() != b.kind()) return false;
    if (a.is_array()) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (!py_equal(a[i], b[i])) return false;
        return true;
    }
    return a == b;
}

bool eq(const Json& a, const Json& b) {
    auto na = as_num(a), nb = as_num(b);
    if (na && nb) return num_cmp(*na, *nb) == 0;
    if (a.is_bool() || b.is_bool()) return !a.is_null() && !b.is_null() ? truthy(a) == truthy(b) : false;
    if (a.is_string() && b.is_string()) return py::casefold(py::strip(a.str())) == py::casefold(py::strip(b.str()));
    if (a.is_null() || b.is_null()) {
        auto blank = [](const Json& x) { return x.is_null() || (x.is_string() && x.str().empty()); };
        return blank(a) && blank(b);
    }
    return py_equal(a, b);
}

Result<bool> order(std::string_view op, const Json& a, const Json& b) {
    auto na = as_num(a), nb = as_num(b);
    int c = 0;
    if (na && nb) {
        c = num_cmp(*na, *nb);
    } else if (a.is_string() && b.is_string()) {
        const std::string x = py::casefold(a.str()), y = py::casefold(b.str());
        c = x < y ? -1 : (x > y ? 1 : 0);   // UTF-8 byte order = code point order
    } else {
        return std::unexpected(expr_error(std::format("Cannot compare {} with {}.", py::repr_str(to_text(a)), py::repr_str(to_text(b)))));
    }
    if (op == "<") return c < 0;
    if (op == "<=") return c <= 0;
    if (op == ">") return c > 0;
    return c >= 0;
}

bool contains(const Json& hay, const Json& needle) {
    if (hay.is_array()) {
        for (const auto& x : hay.items())
            if (eq(x, needle)) return true;
        return false;
    }
    return py::casefold(to_text(hay)).find(py::casefold(to_text(needle))) != std::string::npos;
}

class Evaluator {
public:
    explicit Evaluator(const Lookup& lookup) : lookup_(lookup) {}

    Result<Json> ev(const Expr& n) {
        if (--budget_ < 0) return std::unexpected(expr_error("The expression is too expensive."));
        switch (n.kind) {
        case Expr::Kind::lit: return n.value;
        case Expr::Kind::var: return lookup_ ? lookup_(n.name) : Json();
        case Expr::Kind::list: {
            Json out = Json::array();
            for (const auto& k : n.kids) {
                auto v = ev(k);
                if (!v) return v;
                out.push_back(std::move(*v));
            }
            return out;
        }
        case Expr::Kind::not_: {
            auto v = ev(n.kids[0]);
            if (!v) return v;
            return Json(!truthy(*v));
        }
        case Expr::Kind::neg: {
            auto v = ev(n.kids[0]);
            if (!v) return v;
            auto x = as_num(*v);
            if (!x) return std::unexpected(expr_error("Only numbers can be negated."));
            if (x->is_int) {
                if (x->i == INT64_MIN) return Json(-static_cast<double>(x->i));
                return Json(-x->i);
            }
            return Json(-x->d);
        }
        case Expr::Kind::and_:
        case Expr::Kind::or_: {
            auto a = ev(n.kids[0]);
            if (!a) return a;
            const bool ta = truthy(*a);
            if (n.kind == Expr::Kind::and_ ? !ta : ta) return Json(ta);
            auto b = ev(n.kids[1]);
            if (!b) return b;
            return Json(truthy(*b));
        }
        case Expr::Kind::call: {
            std::vector<Json> args;
            for (const auto& k : n.kids) {
                auto v = ev(k);
                if (!v) return v;
                args.push_back(std::move(*v));
            }
            return call(n.name, args);
        }
        case Expr::Kind::bin: break;
        }
        auto a = ev(n.kids[0]);
        if (!a) return a;
        auto b = ev(n.kids[1]);
        if (!b) return b;
        const std::string& op = n.name;
        if (op == "==") return Json(eq(*a, *b));
        if (op == "!=") return Json(!eq(*a, *b));
        if (op == "<" || op == "<=" || op == ">" || op == ">=") {
            auto r = order(op, *a, *b);
            if (!r) return std::unexpected(r.error());
            return Json(*r);
        }
        if (op == "contains") return Json(contains(*a, *b));
        if (op == "in") return Json(contains(*b, *a));
        auto na = as_num(*a), nb = as_num(*b);
        if (op == "+") {
            if (na && nb) {
                if (na->is_int && nb->is_int) {
                    std::int64_t r = 0;
                    if (__builtin_add_overflow(na->i, nb->i, &r)) return std::unexpected(expr_error("The number is too large."));
                    return wrap(cap(Num{true, r, 0}));
                }
                return wrap(cap(Num{false, 0, na->as_double() + nb->as_double()}));
            }
            if (a->is_array() && b->is_array()) {
                if (a->size() + b->size() > kMaxListConcat) return std::unexpected(expr_error("The list is too long."));
                Json out = *a;
                for (const auto& x : b->items()) out.push_back(x);
                return out;
            }
            std::string s = to_text(*a) + to_text(*b);
            if (py::len(s) > kMaxText) return std::unexpected(expr_error(std::format("Text longer than {} characters.", kMaxText)));
            return Json(std::move(s));
        }
        if (!na || !nb) return std::unexpected(expr_error(std::format("'{}' needs two numbers.", op)));
        if (op == "-") {
            if (na->is_int && nb->is_int) {
                std::int64_t r = 0;
                if (__builtin_sub_overflow(na->i, nb->i, &r)) return std::unexpected(expr_error("The number is too large."));
                return wrap(cap(Num{true, r, 0}));
            }
            return wrap(cap(Num{false, 0, na->as_double() - nb->as_double()}));
        }
        if (op == "*") {
            if (na->is_int && nb->is_int) {
                std::int64_t r = 0;
                if (__builtin_mul_overflow(na->i, nb->i, &r)) return std::unexpected(expr_error("The number is too large."));
                return wrap(cap(Num{true, r, 0}));
            }
            return wrap(cap(Num{false, 0, na->as_double() * nb->as_double()}));
        }
        if (nb->as_double() == 0.0) return std::unexpected(expr_error("Division by zero."));
        if (op == "/") return wrap(cap(Num{false, 0, na->as_double() / nb->as_double()}));
        // %: Python's floor modulo
        if (na->is_int && nb->is_int) {
            if (nb->i == -1) return wrap(cap(Num{true, 0, 0}));
            std::int64_t r = na->i % nb->i;
            if (r != 0 && ((r < 0) != (nb->i < 0))) r += nb->i;
            return wrap(cap(Num{true, r, 0}));
        }
        const double x = na->as_double(), y = nb->as_double();
        double r = std::fmod(x, y);
        if (r != 0.0) {
            if ((y < 0) != (r < 0)) r += y;
        } else {
            r = std::copysign(0.0, y);
        }
        return wrap(cap(Num{false, 0, r}));
    }

private:
    static Result<Json> wrap(Result<Num> n) {
        if (!n) return std::unexpected(n.error());
        return n->json();
    }

    Result<Json> call(const std::string& name, const std::vector<Json>& args) {
        auto need = [&](std::size_t k) -> Status {
            if (args.size() != k)
                return fail("expr", std::format("{}() takes {} argument{}.", name, k, k > 1 ? "s" : ""), 400);
            return {};
        };
        if (name == "lower" || name == "upper" || name == "trim" || name == "len" || name == "number" || name == "text" ||
            name == "empty" || name == "abs") {
            if (auto s = need(1); !s) return std::unexpected(s.error());
            const Json& x = args[0];
            if (name == "lower") return Json(py::lower(to_text(x)));
            if (name == "upper") return Json(py::upper(to_text(x)));
            if (name == "trim") return Json(std::string(py::strip(to_text(x))));
            if (name == "len") {
                if (x.is_array()) return Json(static_cast<std::int64_t>(x.size()));
                return Json(static_cast<std::int64_t>(py::len(to_text(x))));
            }
            if (name == "number") {
                if (x.is_string()) {
                    std::string s;
                    for (char c : x.str())
                        if (c != ',') s += c;
                    auto v = as_num(Json(s));
                    return v ? v->json() : Json();
                }
                auto v = as_num(x);
                return v ? v->json() : Json();
            }
            if (name == "text") return Json(to_text(x));
            if (name == "empty") {
                if (x.is_null()) return Json(true);
                if (x.is_string()) return Json(py::strip(x.str()).empty());
                if (x.is_array()) return Json(x.size() == 0);
                return Json(false);
            }
            auto v = as_num(x);
            if (!v) return std::unexpected(expr_error("abs() needs a number."));
            if (v->is_int) return v->i == INT64_MIN ? Json(-static_cast<double>(v->i)) : Json(v->i < 0 ? -v->i : v->i);
            return Json(std::fabs(v->d));
        }
        if (name == "startswith" || name == "endswith") {
            if (auto s = need(2); !s) return std::unexpected(s.error());
            const std::string s = py::casefold(to_text(args[0])), p = py::casefold(to_text(args[1]));
            return Json(name == "startswith" ? s.starts_with(p) : s.ends_with(p));
        }
        if (name == "round") {
            if (args.size() != 1 && args.size() != 2) return std::unexpected(expr_error("round() takes 1 or 2 arguments."));
            auto v = as_num(args[0]);
            std::optional<Num> d = args.size() == 2 ? as_num(args[1]) : std::optional<Num>(Num{true, 0, 0});
            if (!v || !d || !d->is_int || d->i < 0 || d->i > 10)
                return std::unexpected(expr_error("round() needs a number and 0-10 decimals."));
            if (v->is_int) return Json(v->i);
            if (d->i != 0) return Json(py::round_digits(v->d, static_cast<int>(d->i)));
            const double r = py::round_half_even(v->d);
            if (std::fabs(r) < 9.2e18) return Json(static_cast<std::int64_t>(r));
            return Json(r);
        }
        if (name == "min" || name == "max") {
            const std::vector<Json> vals = args.size() == 1 && args[0].is_array() ? args[0].items() : args;
            std::vector<Num> nums;
            for (const auto& v : vals) {
                auto x = as_num(v);
                if (!x) return std::unexpected(expr_error(std::format("{}() needs numbers.", name)));
                nums.push_back(*x);
            }
            if (nums.empty()) return std::unexpected(expr_error(std::format("{}() needs numbers.", name)));
            Num best = nums[0];
            for (std::size_t i = 1; i < nums.size(); ++i) {
                const int c = num_cmp(nums[i], best);
                if (name == "min" ? c < 0 : c > 0) best = nums[i];
            }
            return best.json();
        }
        return std::unexpected(expr_error(std::format("Unknown function {}().", name)));
    }

    const Lookup& lookup_;
    int budget_ = kMaxEvalOps;
};

void walk_vars(const Expr& n, std::set<std::string>& out) {
    if (n.kind == Expr::Kind::var) out.insert(n.name);
    for (const auto& k : n.kids) walk_vars(k, out);
}

}   // namespace

const std::vector<std::string>& node_types() {
    static const std::vector<std::string> v{"message", "question", "condition", "set", "tool", "generate", "goto_flow", "goto_agent", "end"};
    return v;
}
const std::vector<std::string>& entities() {
    static const std::vector<std::string> v{"text", "number", "yesno", "choice", "date", "email", "regex"};
    return v;
}
const std::vector<std::string>& system_kinds() {
    static const std::vector<std::string> v{"greeting", "fallback", "escalate", "error"};
    return v;
}
const std::vector<std::string>& system_vars() {
    static const std::vector<std::string> v{"user_message", "channel", "date", "time", "user_id", "agent", "conversation_id"};
    return v;
}
const std::vector<std::string>& functions() {
    static const std::vector<std::string> v{"lower", "upper", "trim", "len", "number", "text", "empty", "startswith",
                                            "endswith", "round", "abs", "min", "max"};
    return v;
}

Result<Expr> parse_expr(std::string_view src) {
    auto toks = tokens(src);
    if (!toks) return std::unexpected(toks.error());
    return Parser(std::move(*toks)).parse();
}

Result<Json> evaluate(const Expr& tree, const Lookup& lookup) { return Evaluator(lookup).ev(tree); }

Result<Json> eval_expr(std::string_view src, const Lookup& lookup) {
    auto tree = parse_expr(src);
    if (!tree) return std::unexpected(tree.error());
    return evaluate(*tree, lookup);
}

std::set<std::string> expr_vars(const Expr& tree) {
    std::set<std::string> out;
    walk_vars(tree, out);
    return out;
}

std::string to_text(const Json& v) {
    switch (v.kind()) {
    case Json::Kind::null: return {};
    case Json::Kind::boolean: return v.bool_or(false) ? "yes" : "no";
    case Json::Kind::integer: return std::to_string(v.int_or(0));
    case Json::Kind::real: {
        const double d = v.double_or(0);
        if (std::isfinite(d) && d == std::trunc(d) && std::fabs(d) < kMaxNumber)
            return std::to_string(static_cast<std::int64_t>(d));
        return python_float_repr(d, false);
    }
    case Json::Kind::string: return v.str();
    case Json::Kind::array: {
        std::string out;
        bool first = true;
        for (const auto& x : v.items()) {
            if (!first) out += ", ";
            first = false;
            out += to_text(x);
        }
        return out;
    }
    case Json::Kind::object: return py::repr(v);
    }
    return {};
}

bool truthy(const Json& v) {
    if (v.is_string()) {
        const std::string s = py::lower(py::strip(v.str()));
        return !(s.empty() || s == "no" || s == "false" || s == "0");
    }
    return v.truthy();
}

}   // namespace astrala::feat_flows
