// astrala_jinja parser. Python reference: jinja2 3.1.6 parser.py (Parser) plus the loopcontrols extension (break,
// continue) and template.py's `{% generation %}` tag (a Scope around its body).
#include <format>

#include "internal.hpp"

namespace astrala::jinja::detail {

namespace {

ExprP mk(EK k, std::size_t line) {
    auto e = std::make_unique<Expr>();
    e->kind = k;
    e->line = line;
    return e;
}

StmtP mks(SK k, std::size_t line) {
    auto s = std::make_unique<Stmt>();
    s->kind = k;
    s->line = line;
    return s;
}

std::string_view op_type(std::string_view op) {
    static constexpr std::pair<std::string_view, std::string_view> table[] = {
        {"+", "add"}, {"-", "sub"}, {"/", "div"}, {"//", "floordiv"}, {"*", "mul"}, {"%", "mod"}, {"**", "pow"},
        {"~", "tilde"}, {"[", "lbracket"}, {"]", "rbracket"}, {"(", "lparen"}, {")", "rparen"}, {"{", "lbrace"},
        {"}", "rbrace"}, {"==", "eq"}, {"!=", "ne"}, {">", "gt"}, {">=", "gteq"}, {"<", "lt"}, {"<=", "lteq"},
        {"=", "assign"}, {".", "dot"}, {":", "colon"}, {"|", "pipe"}, {",", "comma"}, {";", "semicolon"}};
    for (auto& [k, v] : table) {
        if (k == op) return v;
    }
    return op;
}

std::string describe(const Token& t) {
    switch (t.type) {
        case TT::name: return t.value;
        case TT::op: return t.value;
        case TT::string: return "string";
        case TT::integer: return "integer";
        case TT::real: return "float";
        case TT::block_begin: return "begin of statement block";
        case TT::block_end: return "end of statement block";
        case TT::variable_begin: return "begin of print statement";
        case TT::variable_end: return "end of print statement";
        case TT::data: return "template data / text";
        case TT::eof: return "end of template";
    }
    return "token";
}

class Parser {
public:
    Parser(std::vector<Token> toks, const Options& o) : t_(std::move(toks)), opt_(o) {}

    R<std::unique_ptr<Template>> run() {
        auto tpl = std::make_unique<Template>();
        auto body = subparse({});
        if (!body) return std::unexpected(body.error());
        tpl->body = std::move(*body);
        return tpl;
    }

private:
    std::vector<Token> t_;
    const Options& opt_;
    std::size_t i_ = 0;
    std::size_t depth_ = 0;
    std::vector<std::vector<std::string>> end_stack_;
    std::vector<std::string> tag_stack_;

    const Token& cur() const { return t_[std::min(i_, t_.size() - 1)]; }
    const Token& look() const { return t_[std::min(i_ + 1, t_.size() - 1)]; }
    void next() {
        if (i_ + 1 < t_.size()) ++i_;
    }
    bool is_op(std::string_view op) const { return cur().type == TT::op && cur().value == op; }
    bool is_name(std::string_view n) const { return cur().type == TT::name && cur().value == n; }
    static bool tok_test(const Token& t, std::string_view spec) {
        // "name:endfor" or a token type name
        if (spec.starts_with("name:")) return t.type == TT::name && t.value == spec.substr(5);
        if (spec == "block_end") return t.type == TT::block_end;
        if (spec == "variable_end") return t.type == TT::variable_end;
        return t.type == TT::op && op_type(t.value) == spec;
    }
    bool skip_name(std::string_view n) {
        if (is_name(n)) {
            next();
            return true;
        }
        return false;
    }
    bool skip_op(std::string_view op) {
        if (is_op(op)) {
            next();
            return true;
        }
        return false;
    }

    std::unexpected<Error> fail(std::string msg, std::size_t line = 0) const {
        (void)line;   // str(TemplateSyntaxError) carries no line number
        return err("syntax", std::move(msg));
    }

    St expect_op(std::string_view op) {
        if (is_op(op)) {
            next();
            return {};
        }
        if (cur().type == TT::eof)
            return fail(std::format("unexpected end of template, expected '{}'.", op_type(op)));
        return fail(std::format("expected token '{}', got '{}'", op, describe(cur())));
    }
    St expect_type(TT type, std::string_view what) {
        if (cur().type == type) {
            next();
            return {};
        }
        if (cur().type == TT::eof) return fail(std::format("unexpected end of template, expected '{}'.", what));
        return fail(std::format("expected token '{}', got '{}'", what, describe(cur())));
    }
    R<std::string> expect_name() {
        if (cur().type == TT::name) {
            std::string v = cur().value;
            next();
            return v;
        }
        if (cur().type == TT::eof) return fail("unexpected end of template, expected 'name'.");
        return fail(std::format("expected token 'name', got '{}'", describe(cur())));
    }

    struct DepthGuard {
        std::size_t& d;
        explicit DepthGuard(std::size_t& x) : d(x) { ++d; }
        ~DepthGuard() { --d; }
        DepthGuard(const DepthGuard&) = delete;
        DepthGuard& operator=(const DepthGuard&) = delete;
    };
    // Left-deep chains (a + b + c, x.a.b, x|f|g) build trees as tall as the chain: each link counts as a nesting level.
    struct ChainGuard {
        std::size_t& d;
        std::size_t n = 0;
        explicit ChainGuard(std::size_t& x) : d(x) {}
        ~ChainGuard() { d -= n; }
        ChainGuard(const ChainGuard&) = delete;
        ChainGuard& operator=(const ChainGuard&) = delete;
        void step() { ++d; ++n; }
    };
    St check_depth() const {
        if (depth_ > opt_.limits.max_nesting) return err("recursion", "Template error: nested too deeply.");
        return {};
    }

    std::unexpected<Error> fail_unknown(const std::string* name, std::size_t line) const {
        std::vector<std::string> expected;
        for (auto& ends : end_stack_) {
            for (auto& e : ends) expected.push_back(e.starts_with("name:") ? e.substr(5) : e);
        }
        std::string looking;
        if (!end_stack_.empty()) {
            for (auto& e : end_stack_.back()) {
                if (!looking.empty()) looking += " or ";
                looking += "'" + (e.starts_with("name:") ? e.substr(5) : e) + "'";
            }
        }
        std::string msg = name ? std::format("Encountered unknown tag '{}'.", *name) : std::string("Unexpected end of template.");
        if (!looking.empty()) {
            bool known = false;
            if (name) {
                for (auto& e : expected) known = known || e == *name;
            }
            if (known) {
                msg += std::format(" You probably made a nesting mistake. Jinja is expecting this tag, but currently looking for {}.", looking);
            } else {
                msg += std::format(" Jinja was looking for the following tags: {}.", looking);
            }
        }
        if (!tag_stack_.empty()) msg += std::format(" The innermost block that needs to be closed is '{}'.", tag_stack_.back());
        return fail(msg, line);
    }

    // ---------------------------------------------------------------------------------------- statements
    R<Body> subparse(const std::vector<std::string>& end_tokens) {
        Body body;
        bool pushed = !end_tokens.empty();
        if (pushed) end_stack_.push_back(end_tokens);
        auto pop = [&] {
            if (pushed) end_stack_.pop_back();
        };
        StmtP out;   // current Output node collecting data + expressions
        auto flush = [&] {
            if (out) body.push_back(std::move(out));
        };
        while (cur().type != TT::eof) {
            const Token& tok = cur();
            if (tok.type == TT::data) {
                if (!out) out = mks(SK::output, tok.line);
                auto e = mk(EK::constant, tok.line);
                e->constant = Value::str(tok.value);
                e->name = "data";
                out->exprs.push_back(std::move(e));
                next();
            } else if (tok.type == TT::variable_begin) {
                next();
                if (!out) out = mks(SK::output, tok.line);
                auto e = parse_tuple(false, true, {}, false);
                if (!e) {
                    pop();
                    return std::unexpected(e.error());
                }
                out->exprs.push_back(std::move(*e));
                if (auto st = expect_type(TT::variable_end, "end of print statement"); !st) {
                    pop();
                    return std::unexpected(st.error());
                }
            } else if (tok.type == TT::block_begin) {
                flush();
                next();
                if (!end_tokens.empty()) {
                    for (auto& e : end_tokens) {
                        if (tok_test(cur(), e)) {
                            pop();
                            return body;
                        }
                    }
                }
                auto st = parse_statement();
                if (!st) {
                    pop();
                    return std::unexpected(st.error());
                }
                body.push_back(std::move(*st));
                if (auto ex = expect_type(TT::block_end, "end of statement block"); !ex) {
                    pop();
                    return std::unexpected(ex.error());
                }
            } else {
                pop();
                return fail("internal parsing error");
            }
        }
        flush();
        pop();
        return body;
    }

    R<Body> parse_statements(const std::vector<std::string>& end_tokens, bool drop_needle) {
        skip_op(":");
        if (auto st = expect_type(TT::block_end, "end of statement block"); !st) return std::unexpected(st.error());
        auto body = subparse(end_tokens);
        if (!body) return body;
        if (cur().type == TT::eof) {
            end_stack_.push_back(end_tokens);
            auto e = fail_unknown(nullptr, 0);
            end_stack_.pop_back();
            return e;
        }
        if (drop_needle) next();
        return body;
    }

    R<StmtP> parse_statement() {
        DepthGuard g(depth_);
        if (auto st = check_depth(); !st) return std::unexpected(st.error());
        const Token& tok = cur();
        if (tok.type != TT::name) return fail("tag name expected", tok.line);
        std::string name = tok.value;
        static constexpr std::string_view known[] = {"for", "if", "block", "extends", "print", "macro", "include",
                                                     "from", "import", "set", "with", "autoescape", "call", "filter",
                                                     "break", "continue", "generation"};
        bool is_known = false;
        for (auto k : known) is_known = is_known || k == name;
        if (!is_known) return fail_unknown(&name, tok.line);
        tag_stack_.push_back(name);
        auto r = dispatch(name);
        tag_stack_.pop_back();
        return r;
    }

    R<StmtP> dispatch(const std::string& name) {
        if (name == "for") return parse_for();
        if (name == "if") return parse_if();
        if (name == "set") return parse_set();
        if (name == "macro") return parse_macro();
        if (name == "call") return parse_call_block();
        if (name == "filter") return parse_filter_block();
        if (name == "with") return parse_with();
        if (name == "print") return parse_print();
        if (name == "block") return parse_block();
        if (name == "break" || name == "continue") {
            std::size_t line = cur().line;
            next();
            // loopcontrols: only valid inside a loop (checked by jinja's compiler; we check at parse time)
            bool in_loop = false;
            for (auto& t : tag_stack_) in_loop = in_loop || t == "for";
            if (!in_loop || loop_barrier_) {
                // jinja2 leaves this to Python's compile(), which raises SyntaxError
                return std::unexpected(err("python_syntax", name == "break" ? std::format("'break' outside loop (line {})", line)
                                                                         : std::format("'continue' not properly in loop (line {})", line)));
            }
            return mks(name == "break" ? SK::break_ : SK::continue_, line);
        }
        if (name == "generation") {
            std::size_t line = cur().line;
            next();
            auto body = parse_statements({"name:endgeneration"}, true);
            if (!body) return std::unexpected(body.error());
            auto s = mks(SK::scope, line);
            s->body = std::move(*body);
            return s;
        }
        if (name == "autoescape") {
            std::size_t line = cur().line;
            next();
            auto e = parse_expression(true);
            if (!e) return std::unexpected(e.error());
            auto body = parse_statements({"name:endautoescape"}, true);
            if (!body) return std::unexpected(body.error());
            auto s = mks(SK::unsupported, line);
            s->data = "the autoescape tag";
            return s;
        }
        // extends / include / import / from: parsed; there is no loader, so running them is jinja's TypeError
        std::size_t line = cur().line;
        next();
        auto tpl = parse_expression(true);
        if (!tpl) return std::unexpected(tpl.error());
        if (name == "include") {
            if (is_name("ignore") && look().type == TT::name && look().value == "missing") {
                next();
                next();
            }
            if ((is_name("with") || is_name("without")) && look().type == TT::name && look().value == "context") {
                next();
                next();
            }
        } else if (name == "import") {
            if (!skip_name("as")) return fail(std::format("expected token 'as', got '{}'", describe(cur())));
            auto n = expect_name();
            if (!n) return std::unexpected(n.error());
            if ((is_name("with") || is_name("without")) && look().type == TT::name && look().value == "context") {
                next();
                next();
            }
        } else if (name == "from") {
            if (!skip_name("import")) return fail(std::format("expected token 'import', got '{}'", describe(cur())));
            bool first = true;
            while (true) {
                if (!first) {
                    if (auto st = expect_op(","); !st) return std::unexpected(st.error());
                }
                first = false;
                if (cur().type != TT::name) return fail(std::format("expected token 'name', got '{}'", describe(cur())));
                if ((is_name("with") || is_name("without")) && look().type == TT::name && look().value == "context") {
                    next();
                    next();
                    break;
                }
                auto n = expect_name();
                if (!n) return std::unexpected(n.error());
                if (n->starts_with("_")) return err("assertion", "names starting with an underline can not be imported");
                if (skip_name("as")) {
                    auto a = expect_name();
                    if (!a) return std::unexpected(a.error());
                }
                if ((is_name("with") || is_name("without")) && look().type == TT::name && look().value == "context") {
                    next();
                    next();
                    break;
                }
                if (!is_op(",")) break;
            }
        }
        auto s = mks(SK::include, line);
        s->expr = std::move(*tpl);
        s->data = name;
        return s;
    }

    bool loop_barrier_ = false;   // inside a macro body, break/continue of an outer loop are invalid

    R<StmtP> parse_for() {
        std::size_t line = cur().line;
        next();
        auto target = parse_assign_target(true, false, {"name:in"}, false);
        if (!target) return std::unexpected(target.error());
        if (!skip_name("in")) {
            if (cur().type == TT::eof) return fail("unexpected end of template, expected 'in'.");
            return fail(std::format("expected token 'in', got '{}'", describe(cur())));
        }
        auto iter = parse_tuple(false, false, {"name:recursive"}, false);
        if (!iter) return std::unexpected(iter.error());
        auto s = mks(SK::for_, line);
        s->target = std::move(*target);
        s->expr = std::move(*iter);
        if (skip_name("if")) {
            auto test = parse_expression(true);
            if (!test) return std::unexpected(test.error());
            s->test = std::move(*test);
        }
        s->recursive = skip_name("recursive");
        bool saved = loop_barrier_;
        loop_barrier_ = false;
        auto body = parse_statements({"name:endfor", "name:else"}, false);
        if (!body) return std::unexpected(body.error());
        s->body = std::move(*body);
        bool is_end = is_name("endfor");
        next();
        if (!is_end) {
            // else block: break/continue there belong to an outer loop (jinja: loop controls refer to the for)
            auto eb = parse_statements({"name:endfor"}, true);
            if (!eb) return std::unexpected(eb.error());
            s->else_body = std::move(*eb);
        }
        loop_barrier_ = saved;
        return s;
    }

    R<StmtP> parse_if() {
        std::size_t line = cur().line;
        next();
        auto s = mks(SK::if_, line);
        auto test = parse_tuple(false, false, {}, false);
        if (!test) return std::unexpected(test.error());
        s->expr = std::move(*test);
        auto body = parse_statements({"name:elif", "name:else", "name:endif"}, false);
        if (!body) return std::unexpected(body.error());
        s->body = std::move(*body);
        while (true) {
            std::string tag = cur().value;
            next();
            if (tag == "elif") {
                auto t2 = parse_tuple(false, false, {}, false);
                if (!t2) return std::unexpected(t2.error());
                auto b2 = parse_statements({"name:elif", "name:else", "name:endif"}, false);
                if (!b2) return std::unexpected(b2.error());
                s->elifs.emplace_back(std::move(*t2), std::move(*b2));
                continue;
            }
            if (tag == "else") {
                auto eb = parse_statements({"name:endif"}, true);
                if (!eb) return std::unexpected(eb.error());
                s->else_body = std::move(*eb);
            }
            break;
        }
        return s;
    }

    R<StmtP> parse_set() {
        std::size_t line = cur().line;
        next();
        auto target = parse_assign_target(true, false, {}, true);
        if (!target) return std::unexpected(target.error());
        if (skip_op("=")) {
            auto value = parse_tuple(false, true, {}, false);
            if (!value) return std::unexpected(value.error());
            auto s = mks(SK::set, line);
            s->target = std::move(*target);
            s->expr = std::move(*value);
            return s;
        }
        auto s = mks(SK::set_block, line);
        s->target = std::move(*target);
        if (is_op("|")) {
            auto f = parse_filter(nullptr, false);
            if (!f) return std::unexpected(f.error());
            s->filter = std::move(*f);
        }
        auto body = parse_statements({"name:endset"}, true);
        if (!body) return std::unexpected(body.error());
        s->body = std::move(*body);
        return s;
    }

    St parse_signature(MacroSig& sig) {
        if (auto st = expect_op("("); !st) return st;
        while (!is_op(")")) {
            if (!sig.args.empty()) {
                if (auto st = expect_op(","); !st) return st;
            }
            auto n = expect_name();
            if (!n) return std::unexpected(n.error());
            if (*n == "true" || *n == "false" || *n == "none" || *n == "True" || *n == "False" || *n == "None")
                return fail("can't assign to 'const'");
            if (skip_op("=")) {
                auto d = parse_expression(true);
                if (!d) return std::unexpected(d.error());
                sig.defaults.push_back(std::move(*d));
            } else if (!sig.defaults.empty()) {
                return fail("non-default argument follows default argument");
            }
            sig.args.push_back(std::move(*n));
        }
        return expect_op(")");
    }

    R<StmtP> parse_macro() {
        std::size_t line = cur().line;
        next();
        auto name = expect_name();
        if (!name) return std::unexpected(name.error());
        auto s = mks(SK::macro, line);
        s->name = *name;
        s->sig = std::make_shared<MacroSig>();
        if (auto st = parse_signature(*s->sig); !st) return std::unexpected(st.error());
        bool saved = loop_barrier_;
        loop_barrier_ = true;
        std::vector<std::string> saved_tags;
        saved_tags.swap(tag_stack_);
        tag_stack_.push_back("macro");
        auto body = parse_statements({"name:endmacro"}, true);
        tag_stack_.swap(saved_tags);
        loop_barrier_ = saved;
        if (!body) return std::unexpected(body.error());
        s->shared_body = std::make_shared<Body>(std::move(*body));
        return s;
    }

    R<StmtP> parse_call_block() {
        std::size_t line = cur().line;
        next();
        auto s = mks(SK::call_block, line);
        s->sig = std::make_shared<MacroSig>();
        if (is_op("(")) {
            if (auto st = parse_signature(*s->sig); !st) return std::unexpected(st.error());
        }
        auto call = parse_expression(true);
        if (!call) return std::unexpected(call.error());
        if ((*call)->kind != EK::call) return fail("expected call", line);
        s->expr = std::move(*call);
        bool saved = loop_barrier_;
        loop_barrier_ = true;
        std::vector<std::string> saved_tags;
        saved_tags.swap(tag_stack_);
        tag_stack_.push_back("call");
        auto body = parse_statements({"name:endcall"}, true);
        tag_stack_.swap(saved_tags);
        loop_barrier_ = saved;
        if (!body) return std::unexpected(body.error());
        s->shared_body = std::make_shared<Body>(std::move(*body));
        return s;
    }

    R<StmtP> parse_filter_block() {
        std::size_t line = cur().line;
        next();
        auto f = parse_filter(nullptr, true);
        if (!f) return std::unexpected(f.error());
        auto body = parse_statements({"name:endfilter"}, true);
        if (!body) return std::unexpected(body.error());
        auto s = mks(SK::filter_block, line);
        s->filter = std::move(*f);
        s->body = std::move(*body);
        return s;
    }

    R<StmtP> parse_with() {
        std::size_t line = cur().line;
        next();
        auto s = mks(SK::with, line);
        while (cur().type != TT::block_end) {
            if (cur().type == TT::eof) return fail("unexpected end of template, expected 'end of statement block'.");
            if (!s->targets.empty()) {
                if (auto st = expect_op(","); !st) return std::unexpected(st.error());
            }
            auto target = parse_assign_target(true, false, {}, false);
            if (!target) return std::unexpected(target.error());
            if (auto st = expect_op("="); !st) return std::unexpected(st.error());
            auto value = parse_expression(true);
            if (!value) return std::unexpected(value.error());
            s->targets.push_back(std::move(*target));
            s->exprs.push_back(std::move(*value));
        }
        auto body = parse_statements({"name:endwith"}, true);
        if (!body) return std::unexpected(body.error());
        s->body = std::move(*body);
        return s;
    }

    R<StmtP> parse_print() {
        std::size_t line = cur().line;
        next();
        auto s = mks(SK::output, line);
        while (cur().type != TT::block_end) {
            if (cur().type == TT::eof) return fail("unexpected end of template, expected 'end of statement block'.");
            if (!s->exprs.empty()) {
                if (auto st = expect_op(","); !st) return std::unexpected(st.error());
            }
            auto e = parse_expression(true);
            if (!e) return std::unexpected(e.error());
            s->exprs.push_back(std::move(*e));
        }
        return s;
    }

    R<StmtP> parse_block() {
        std::size_t line = cur().line;
        next();
        auto name = expect_name();
        if (!name) return std::unexpected(name.error());
        skip_name("scoped");
        bool required = skip_name("required");
        if (is_op("-"))
            return fail("Block names in Jinja have to be valid Python identifiers and may not contain hyphens, use an underscore instead.");
        auto body = parse_statements({"name:endblock"}, true);
        if (!body) return std::unexpected(body.error());
        if (required) {
            for (auto& st : *body) {
                bool ok = st->kind == SK::output;
                if (ok) {
                    for (auto& e : st->exprs) {
                        bool space = e->kind == EK::constant && e->name == "data";
                        if (space) {
                            for (char32_t c : decode(e->constant.sv())) space = space && py_isspace(c);
                        }
                        ok = ok && space;
                    }
                }
                if (!ok) return fail("Required blocks can only contain comments or whitespace");
            }
        }
        skip_name(*name);
        auto s = mks(SK::block, line);
        s->name = *name;
        s->body = std::move(*body);
        s->recursive = required;
        return s;
    }

    // ---------------------------------------------------------------------------------------- targets
    static bool can_assign(const Expr& e) {
        if (e.kind == EK::name) {
            return !(e.name == "true" || e.name == "false" || e.name == "none" || e.name == "True" ||
                     e.name == "False" || e.name == "None");
        }
        if (e.kind == EK::nsref) return true;
        if (e.kind == EK::tuple) {
            for (auto& x : e.items) {
                if (!can_assign(*x)) return false;
            }
            return true;
        }
        return false;
    }
    static std::string node_name(const Expr& e) {
        switch (e.kind) {
            case EK::constant: return "const";
            case EK::name: return "name";
            case EK::tuple: return "tuple";
            case EK::list: return "list";
            case EK::dict: return "dict";
            case EK::getattr: return "getattr";
            case EK::getitem: return "getitem";
            case EK::call: return "call";
            case EK::filter: return "filter";
            case EK::test: return "test";
            default: return "expr";
        }
    }

    R<ExprP> parse_assign_target(bool with_tuple, bool name_only, const std::vector<std::string>& extra_end,
                                 bool with_namespace) {
        ExprP target;
        if (name_only) {
            auto n = expect_name();
            if (!n) return std::unexpected(n.error());
            target = mk(EK::name, cur().line);
            target->name = *n;
        } else if (with_tuple) {
            auto t = parse_tuple(true, true, extra_end, false, with_namespace);
            if (!t) return t;
            target = std::move(*t);
        } else {
            auto t = parse_primary(with_namespace);
            if (!t) return t;
            target = std::move(*t);
        }
        if (!can_assign(*target)) return fail(std::format("can't assign to '{}'", node_name(*target)), target->line);
        return target;
    }

    // ---------------------------------------------------------------------------------------- expressions
    R<ExprP> parse_expression(bool with_condexpr) {
        DepthGuard g(depth_);
        if (auto st = check_depth(); !st) return std::unexpected(st.error());
        if (with_condexpr) return parse_condexpr();
        return parse_or();
    }

    R<ExprP> parse_condexpr() {
        std::size_t line = cur().line;
        auto expr1 = parse_or();
        if (!expr1) return expr1;
        while (skip_name("if")) {
            auto expr2 = parse_or();
            if (!expr2) return expr2;
            ExprP expr3;
            if (skip_name("else")) {
                DepthGuard g(depth_);
                if (auto st = check_depth(); !st) return std::unexpected(st.error());
                auto e3 = parse_condexpr();
                if (!e3) return e3;
                expr3 = std::move(*e3);
            }
            auto c = mk(EK::condexpr, line);
            c->a = std::move(*expr2);
            c->b = std::move(*expr1);
            c->c = std::move(expr3);
            expr1 = std::move(c);
            line = cur().line;
        }
        return expr1;
    }

    R<ExprP> parse_or() {
        std::size_t line = cur().line;
        auto left = parse_and();
        if (!left) return left;
        while (skip_name("or")) {
            auto right = parse_and();
            if (!right) return right;
            auto n = mk(EK::or_, line);
            n->a = std::move(*left);
            n->b = std::move(*right);
            left = std::move(n);
            line = cur().line;
        }
        return left;
    }

    R<ExprP> parse_and() {
        std::size_t line = cur().line;
        auto left = parse_not();
        if (!left) return left;
        while (skip_name("and")) {
            auto right = parse_not();
            if (!right) return right;
            auto n = mk(EK::and_, line);
            n->a = std::move(*left);
            n->b = std::move(*right);
            left = std::move(n);
            line = cur().line;
        }
        return left;
    }

    R<ExprP> parse_not() {
        if (is_name("not")) {
            std::size_t line = cur().line;
            next();
            DepthGuard g(depth_);
            if (auto st = check_depth(); !st) return std::unexpected(st.error());
            auto inner = parse_not();
            if (!inner) return inner;
            auto n = mk(EK::unary_not, line);
            n->a = std::move(*inner);
            return n;
        }
        return parse_compare();
    }

    R<ExprP> parse_compare() {
        std::size_t line = cur().line;
        auto expr = parse_math1();
        if (!expr) return expr;
        ExprP cmp;
        while (true) {
            std::string op;
            if (cur().type == TT::op && (cur().value == "==" || cur().value == "!=" || cur().value == "<" ||
                                         cur().value == "<=" || cur().value == ">" || cur().value == ">=")) {
                op = cur().value;
                next();
            } else if (skip_name("in")) {
                op = "in";
            } else if (is_name("not") && look().type == TT::name && look().value == "in") {
                next();
                next();
                op = "notin";
            } else {
                break;
            }
            auto rhs = parse_math1();
            if (!rhs) return rhs;
            if (!cmp) {
                cmp = mk(EK::compare, line);
                cmp->a = std::move(*expr);
            }
            cmp->ops.push_back(op);
            cmp->items.push_back(std::move(*rhs));
        }
        if (cmp) return cmp;
        return expr;
    }

    R<ExprP> binary_chain(R<ExprP> (Parser::*sub)(), std::initializer_list<std::string_view> ops) {
        std::size_t line = cur().line;
        ChainGuard chain(depth_);
        auto left = (this->*sub)();
        if (!left) return left;
        while (true) {
            bool hit = false;
            for (auto op : ops) hit = hit || is_op(op);
            if (!hit) break;
            chain.step();
            if (auto st = check_depth(); !st) return std::unexpected(st.error());
            std::string op = cur().value;
            next();
            auto right = (this->*sub)();
            if (!right) return right;
            auto n = mk(EK::binop, line);
            n->name = op;
            n->a = std::move(*left);
            n->b = std::move(*right);
            left = std::move(n);
            line = cur().line;
        }
        return left;
    }

    R<ExprP> parse_math1() { return binary_chain(&Parser::parse_concat, {"+", "-"}); }
    R<ExprP> parse_math2() { return binary_chain(&Parser::parse_pow, {"*", "/", "//", "%"}); }
    R<ExprP> parse_pow() { return binary_chain(&Parser::parse_unary_f, {"**"}); }
    R<ExprP> parse_unary_f() { return parse_unary(true); }

    R<ExprP> parse_concat() {
        std::size_t line = cur().line;
        auto first = parse_math2();
        if (!first) return first;
        if (!is_op("~")) return first;
        auto n = mk(EK::concat, line);
        n->items.push_back(std::move(*first));
        while (skip_op("~")) {
            auto more = parse_math2();
            if (!more) return more;
            n->items.push_back(std::move(*more));
        }
        return n;
    }

    R<ExprP> parse_unary(bool with_filter) {
        DepthGuard g(depth_);
        if (auto st = check_depth(); !st) return std::unexpected(st.error());
        std::size_t line = cur().line;
        ExprP node;
        if (is_op("-") || is_op("+")) {
            bool neg = is_op("-");
            next();
            auto inner = parse_unary(false);
            if (!inner) return inner;
            node = mk(neg ? EK::neg : EK::pos, line);
            node->a = std::move(*inner);
        } else {
            auto p = parse_primary(false);
            if (!p) return p;
            node = std::move(*p);
        }
        auto post = parse_postfix(std::move(node));
        if (!post) return post;
        if (with_filter) return parse_filter_expr(std::move(*post));
        return post;
    }

    R<ExprP> parse_primary(bool with_namespace) {
        const Token& tok = cur();
        std::size_t line = tok.line;
        if (tok.type == TT::name) {
            std::string v = tok.value;
            next();
            if (v == "true" || v == "false" || v == "True" || v == "False") {
                auto c = mk(EK::constant, line);
                c->constant = Value::boolean(v == "true" || v == "True");
                return c;
            }
            if (v == "none" || v == "None") {
                auto c = mk(EK::constant, line);
                c->constant = Value::none();
                return c;
            }
            if (with_namespace && is_op(".")) {
                next();
                auto attr = expect_name();
                if (!attr) return std::unexpected(attr.error());
                auto n = mk(EK::nsref, line);
                n->name2 = v;
                n->name = *attr;
                return n;
            }
            auto n = mk(EK::name, line);
            n->name = v;
            return n;
        }
        if (tok.type == TT::string) {
            std::string buf;
            while (cur().type == TT::string) {
                buf += cur().value;
                next();
            }
            auto c = mk(EK::constant, line);
            c->constant = Value::str(std::move(buf));
            return c;
        }
        if (tok.type == TT::integer || tok.type == TT::real) {
            auto c = mk(EK::constant, line);
            c->constant = tok.type == TT::integer ? Value::integer(tok.ival) : Value::real(tok.dval);
            next();
            return c;
        }
        if (is_op("(")) {
            next();
            auto t = parse_tuple(false, true, {}, true);
            if (!t) return t;
            if (auto st = expect_op(")"); !st) return std::unexpected(st.error());
            return t;
        }
        if (is_op("[")) return parse_list();
        if (is_op("{")) return parse_dict();
        if (tok.type == TT::eof || tok.type == TT::block_end || tok.type == TT::variable_end)
            return fail(std::format("unexpected '{}'", describe(tok)), line);
        return fail(std::format("unexpected '{}'", describe(tok)), line);
    }

    bool is_tuple_end(const std::vector<std::string>& extra) const {
        if (cur().type == TT::variable_end || cur().type == TT::block_end || is_op(")")) return true;
        for (auto& e : extra) {
            if (tok_test(cur(), e)) return true;
        }
        return false;
    }

    R<ExprP> parse_tuple(bool simplified, bool with_condexpr, const std::vector<std::string>& extra_end,
                         bool explicit_parens, bool with_namespace = false) {
        std::size_t line = cur().line;
        std::vector<ExprP> args;
        bool is_tuple = false;
        while (true) {
            if (!args.empty()) {
                if (auto st = expect_op(","); !st) return std::unexpected(st.error());
            }
            if (is_tuple_end(extra_end)) break;
            R<ExprP> e = simplified ? parse_primary(with_namespace) : parse_expression(with_condexpr);
            if (!e) return e;
            args.push_back(std::move(*e));
            if (is_op(",")) {
                is_tuple = true;
            } else {
                break;
            }
            line = cur().line;
        }
        if (!is_tuple) {
            if (!args.empty()) return std::move(args[0]);
            if (!explicit_parens) {
                if (cur().type == TT::eof) return fail("Expected an expression, got 'end of template'");
                return fail(std::format("Expected an expression, got '{}'", describe(cur())));
            }
        }
        auto t = mk(EK::tuple, line);
        t->items = std::move(args);
        return t;
    }

    R<ExprP> parse_list() {
        std::size_t line = cur().line;
        next();
        auto n = mk(EK::list, line);
        while (!is_op("]")) {
            if (cur().type == TT::eof) return fail("unexpected end of template, expected ']'.");
            if (!n->items.empty()) {
                if (auto st = expect_op(","); !st) return std::unexpected(st.error());
            }
            if (is_op("]")) break;
            auto e = parse_expression(true);
            if (!e) return e;
            n->items.push_back(std::move(*e));
        }
        if (auto st = expect_op("]"); !st) return std::unexpected(st.error());
        return n;
    }

    R<ExprP> parse_dict() {
        std::size_t line = cur().line;
        next();
        auto n = mk(EK::dict, line);
        while (!is_op("}")) {
            if (cur().type == TT::eof) return fail("unexpected end of template, expected '}'.");
            if (!n->items.empty()) {
                if (auto st = expect_op(","); !st) return std::unexpected(st.error());
            }
            if (is_op("}")) break;
            auto k = parse_expression(true);
            if (!k) return k;
            if (auto st = expect_op(":"); !st) return std::unexpected(st.error());
            auto v = parse_expression(true);
            if (!v) return v;
            n->items.push_back(std::move(*k));
            n->items.push_back(std::move(*v));
        }
        if (auto st = expect_op("}"); !st) return std::unexpected(st.error());
        return n;
    }

    R<ExprP> parse_postfix(ExprP node) {
        ChainGuard chain(depth_);
        while (true) {
            chain.step();
            if (auto st = check_depth(); !st) return std::unexpected(st.error());
            if (is_op(".") || is_op("[")) {
                auto s = parse_subscript(std::move(node));
                if (!s) return s;
                node = std::move(*s);
            } else if (is_op("(")) {
                auto c = parse_call(std::move(node));
                if (!c) return c;
                node = std::move(*c);
            } else {
                break;
            }
        }
        return node;
    }

    R<ExprP> parse_filter_expr(ExprP node) {
        ChainGuard chain(depth_);
        while (true) {
            chain.step();
            if (auto st = check_depth(); !st) return std::unexpected(st.error());
            if (is_op("|")) {
                auto f = parse_filter(std::move(node), false);
                if (!f) return f;
                node = std::move(*f);
            } else if (is_name("is")) {
                auto t = parse_test(std::move(node));
                if (!t) return t;
                node = std::move(*t);
            } else if (is_op("(")) {
                auto c = parse_call(std::move(node));
                if (!c) return c;
                node = std::move(*c);
            } else {
                break;
            }
        }
        return node;
    }

    R<ExprP> parse_subscript(ExprP node) {
        DepthGuard g(depth_);
        if (auto st = check_depth(); !st) return std::unexpected(st.error());
        const Token tok = cur();
        next();
        if (tok.type == TT::op && tok.value == ".") {
            const Token attr = cur();
            next();
            if (attr.type == TT::name) {
                auto n = mk(EK::getattr, tok.line);
                n->a = std::move(node);
                n->name = attr.value;
                return n;
            }
            if (attr.type != TT::integer) return fail("expected name or number", attr.line);
            auto n = mk(EK::getitem, tok.line);
            n->a = std::move(node);
            n->b = mk(EK::constant, attr.line);
            n->b->constant = Value::integer(attr.ival);
            return n;
        }
        // '['
        std::vector<ExprP> args;
        while (!is_op("]")) {
            if (cur().type == TT::eof) return fail("unexpected end of template, expected ']'.");
            if (!args.empty()) {
                if (auto st = expect_op(","); !st) return std::unexpected(st.error());
            }
            auto a = parse_subscribed();
            if (!a) return a;
            args.push_back(std::move(*a));
        }
        if (auto st = expect_op("]"); !st) return std::unexpected(st.error());
        auto n = mk(EK::getitem, tok.line);
        n->a = std::move(node);
        if (args.size() == 1) {
            n->b = std::move(args[0]);
        } else {
            n->b = mk(EK::tuple, tok.line);
            n->b->items = std::move(args);
        }
        return n;
    }

    R<ExprP> parse_subscribed() {
        std::size_t line = cur().line;
        ExprP parts[3];
        bool present[3] = {false, false, false};
        if (is_op(":")) {
            next();
        } else {
            auto e = parse_expression(true);
            if (!e) return e;
            if (!is_op(":")) return e;
            next();
            parts[0] = std::move(*e);
            present[0] = true;
        }
        if (is_op(":")) {
            // stop is None
        } else if (!(is_op("]") || is_op(","))) {
            auto e = parse_expression(true);
            if (!e) return e;
            parts[1] = std::move(*e);
            present[1] = true;
        }
        if (is_op(":")) {
            next();
            if (!(is_op("]") || is_op(","))) {
                auto e = parse_expression(true);
                if (!e) return e;
                parts[2] = std::move(*e);
                present[2] = true;
            }
        }
        auto n = mk(EK::slice, line);
        n->slice_start = std::move(parts[0]);
        n->slice_stop = std::move(parts[1]);
        n->slice_step = std::move(parts[2]);
        for (int k = 0; k < 3; ++k) n->has_slice[k] = present[k];
        return n;
    }

    St parse_call_args(Expr& into) {
        std::size_t line = cur().line;
        if (auto st = expect_op("("); !st) return st;
        bool require_comma = false;
        auto ensure = [&](bool ok) -> St {
            if (!ok) return fail("invalid syntax for function call expression", line);
            return {};
        };
        while (!is_op(")")) {
            if (cur().type == TT::eof) return fail("unexpected end of template, expected ')'.");
            if (require_comma) {
                if (auto st = expect_op(","); !st) return st;
                if (is_op(")")) break;
            }
            if (is_op("*")) {
                if (auto st = ensure(!into.dyn_args && !into.dyn_kwargs); !st) return st;
                next();
                auto e = parse_expression(true);
                if (!e) return std::unexpected(e.error());
                into.dyn_args = std::move(*e);
            } else if (is_op("**")) {
                if (auto st = ensure(!into.dyn_kwargs); !st) return st;
                next();
                auto e = parse_expression(true);
                if (!e) return std::unexpected(e.error());
                into.dyn_kwargs = std::move(*e);
            } else if (cur().type == TT::name && look().type == TT::op && look().value == "=") {
                if (auto st = ensure(!into.dyn_kwargs); !st) return st;
                std::string key = cur().value;
                next();
                next();
                auto e = parse_expression(true);
                if (!e) return std::unexpected(e.error());
                into.kwargs.push_back(Keyword{key, std::move(*e)});
            } else {
                if (auto st = ensure(!into.dyn_args && !into.dyn_kwargs && into.kwargs.empty()); !st) return st;
                auto e = parse_expression(true);
                if (!e) return std::unexpected(e.error());
                into.items.push_back(std::move(*e));
            }
            require_comma = true;
        }
        return expect_op(")");
    }

    R<ExprP> parse_call(ExprP node) {
        DepthGuard g(depth_);
        if (auto st = check_depth(); !st) return std::unexpected(st.error());
        auto c = mk(EK::call, cur().line);
        c->a = std::move(node);
        if (auto st = parse_call_args(*c); !st) return std::unexpected(st.error());
        return c;
    }

    R<ExprP> parse_filter(ExprP node, bool start_inline) {
        ChainGuard chain(depth_);
        while (is_op("|") || start_inline) {
            chain.step();
            if (auto st = check_depth(); !st) return std::unexpected(st.error());
            if (!start_inline) next();
            std::size_t line = cur().line;
            auto name = expect_name();
            if (!name) return std::unexpected(name.error());
            std::string full = *name;
            while (is_op(".")) {
                next();
                auto more = expect_name();
                if (!more) return std::unexpected(more.error());
                full += "." + *more;
            }
            auto f = mk(EK::filter, line);
            f->name = full;
            f->a = std::move(node);
            if (is_op("(")) {
                if (auto st = parse_call_args(*f); !st) return std::unexpected(st.error());
            }
            node = std::move(f);
            start_inline = false;
        }
        return node;
    }

    R<ExprP> parse_test(ExprP node) {
        std::size_t line = cur().line;
        next();   // 'is'
        bool negated = skip_name("not");
        auto name = expect_name();
        if (!name) return std::unexpected(name.error());
        std::string full = *name;
        while (is_op(".")) {
            next();
            auto more = expect_name();
            if (!more) return std::unexpected(more.error());
            full += "." + *more;
        }
        auto t = mk(EK::test, line);
        t->name = full;
        t->a = std::move(node);
        if (is_op("(")) {
            if (auto st = parse_call_args(*t); !st) return std::unexpected(st.error());
        } else if ((cur().type == TT::name || cur().type == TT::string || cur().type == TT::integer ||
                    cur().type == TT::real || is_op("(") || is_op("[") || is_op("{")) &&
                   !(is_name("else") || is_name("or") || is_name("and"))) {
            if (is_name("is")) return fail("You cannot chain multiple tests with is");
            auto arg = parse_primary(false);
            if (!arg) return arg;
            auto post = parse_postfix(std::move(*arg));
            if (!post) return post;
            t->items.push_back(std::move(*post));
        }
        if (negated) {
            auto n = mk(EK::unary_not, line);
            n->a = std::move(t);
            return n;
        }
        return t;
    }
};

}   // namespace

R<std::unique_ptr<Template>> parse(std::string_view source, const Options& options) {
    auto toks = tokenize(source, options);
    if (!toks) return std::unexpected(toks.error());
    Parser p(std::move(*toks), options);
    return p.run();
}

}   // namespace astrala::jinja::detail
