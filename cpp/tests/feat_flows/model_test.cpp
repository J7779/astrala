// Port of tests/unit/test_flows_model.py: the expression language (including hostile input), entity extraction,
// normalization, validation and intent parsing; plus data-only template checks.
#include <chrono>
#include <map>

#include "astrala/feat_flows/flows.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_flows;

namespace {

Json vars_json() {
    return Json::object({{"age", 20}, {"name", "Sam"}, {"global.tier", "gold"}, {"items", Json(Json::Array{"a", "b"})},
                         {"n", "42"}, {"flag", true}, {"empty", ""}});
}
Result<Json> ev(std::string_view src, const Json& vars = vars_json()) {
    return eval_expr(src, [&](std::string_view k) { return vars[k]; });
}
bool refused(std::string_view src) { return !parse_expr(src).has_value(); }
std::string msg_of(std::string_view src, const Json& vars = vars_json()) {
    auto r = ev(src, vars);
    return r ? std::string("<ok>") : r.error().message;
}

}   // namespace

TEST(flows_expressions_as_python) {
    const std::vector<std::pair<std::string, Json>> cases = {
        {"1 + 2 * 3", 7}, {"(1 + 2) * 3", 9}, {"10 / 4", 2.5}, {"10 % 3", 1}, {"-age + 1", -19},
        {"age >= 18 and name == 'sam'", true}, {"age < 18 or global.tier == \"GOLD\"", true}, {"not flag", false},
        {"n == 42", true}, {"n > 40", true}, {"'b' in items", true}, {"items contains 'z'", false},
        {"name contains 'am'", true}, {"lower(name) + '!'", "sam!"}, {"len(items) == 2", true}, {"empty(empty)", true},
        {"startswith(name, 's')", true}, {"round(2.567, 2)", 2.57}, {"max(1, 5, 3)", 5}, {"min([4, 2])", 2},
        {"number('1,200') + 1", 1201}, {"missing == null", true}, {"'2027-03-01' < '2027-12-01'", true},
        {"text(flag)", "yes"}, {"'a' + 1", "a1"},
    };
    for (const auto& [src, want] : cases) {
        auto got = ev(src);
        REQUIRE(got.has_value());
        if (!(*got == want)) std::fprintf(stderr, "expr %s -> %s\n", src.c_str(), got->dump().c_str());
        CHECK(*got == want);
    }
}

TEST(flows_bad_expressions_are_refused) {
    for (const char* src : {"", "1 +", "(1", "foo()", "__import__('os')", "a.b", "sys.nope", "1 ** 2", "x[0]", "'unterminated",
                            "lambda: 1", "a; b", "a = 1", "`id`", "open('x')", "().__class__", "@"}) {
        if (!refused(src)) std::fprintf(stderr, "accepted: %s\n", src);
        CHECK(refused(src));
    }
    // Python's texts
    CHECK_EQ(parse_expr("").error().message, std::string("The expression is empty."));
    CHECK_EQ(parse_expr("foo()").error().message,
             std::string("Unknown function foo(). Available: lower, upper, trim, len, number, text, empty, startswith, endswith, round, abs, min, max."));
    CHECK_EQ(parse_expr("a.b").error().message, std::string("'a.b': only sys.* and global.* names may contain a dot."));
    CHECK_EQ(parse_expr("@").error().message, std::string("Unexpected character '@' at position 1."));
    CHECK_EQ(parse_expr("  'x").error().message, std::string("Unexpected character \"'\" at position 3."));
    CHECK_EQ(parse_expr("(1").error().message, std::string("Expected ) but found 'the end'."));
    CHECK_EQ(parse_expr("1 2").error().message, std::string("Unexpected 2 after the end of the expression."));
    CHECK_EQ(parse_expr("1 +").error().message, std::string("The expression ends too early."));
    CHECK_EQ(parse_expr(")").error().message, std::string("Unexpected ')'."));
    CHECK(parse_expr("sys.nope").error().message.starts_with("Unknown system variable sys.nope. Available: sys.user_message, sys.channel"));
}

TEST(flows_hostile_expressions_are_bounded) {
    CHECK_EQ(parse_expr(std::string(40, '(') + "1" + std::string(40, ')')).error().message, std::string("The expression is nested too deeply."));
    std::string nots;
    for (int i = 0; i < 60; ++i) nots += "not ";
    CHECK(refused(nots + "1"));
    std::string plus;
    for (int i = 0; i < 300; ++i) plus += "1+";
    CHECK_EQ(parse_expr(plus + "1").error().message, std::string("The expression is longer than 500 characters."));
    CHECK_EQ(msg_of("99999999 * 99999999 * 99999999"), std::string("The number is too large."));
    CHECK_EQ(msg_of("1 / 0"), std::string("Division by zero."));
    CHECK_EQ(msg_of("big + big + big", Json::object({{"big", std::string(5000, 'x')}})), std::string("Text longer than 8000 characters."));
    CHECK_EQ(msg_of("'a' * 3"), std::string("'*' needs two numbers."));
    CHECK_EQ(msg_of("name < 3"), std::string("Cannot compare 'Sam' with '3'."));
    std::string many;
    for (int i = 0; i < 120; ++i) many += (i ? " + " : "") + std::string("len(items)");
    const auto t0 = std::chrono::steady_clock::now();
    auto r = eval_expr(many, [](std::string_view) { return Json(Json::Array{"x", "x", "x", "x", "x", "x", "x", "x", "x", "x"}); });
    CHECK(!r.has_value());
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
    // evaluation budget: a 500-character expression of nested lists stays under MAX_EVAL_OPS or is refused
    std::string wide = "[";
    for (int i = 0; i < 49; ++i) wide += "[1,1,1,1],";
    wide += "1]";
    auto w = ev(wide);
    CHECK(w.has_value() || w.error().message == "The expression is too expensive.");
    // integer overflow never traps: every combination is an error or a value
    for (const char* s : {"9223372036854775807 + 1", "9223372036854775807 * 2", "0 - 9223372036854775807 - 2", "-9223372036854775807 % -1",
                          "abs(0 - 9223372036854775807 - 1)", "99999999999999999999"}) {
        (void)ev(s);
    }
    CHECK_EQ(msg_of("99999999999999999999"), std::string("The number is too large."));
}

TEST(flows_no_attribute_walks_or_code) {
    // names only read variables: these all fail to parse or read a plain variable
    for (const char* src : {"__class__", "global.__dict__", "sys.__globals__", "x.y.z", "getattr(x, 'y')", "eval('1')",
                            "exec('1')", "import os", "os.system", "open"}) {
        auto t = parse_expr(src);
        if (t) {
            CHECK(t->kind == Expr::Kind::var);   // a plain (unset) variable, nothing else
            auto v = evaluate(*t, [](std::string_view) { return Json(); });
            CHECK(v.has_value() && v->is_null());
        }
    }
}

TEST(flows_variables_and_templates) {
    auto t = parse_expr("a + global.b > sys.date and len(c) > 0");
    REQUIRE(t.has_value());
    CHECK(expr_vars(*t) == (std::set<std::string>{"a", "global.b", "sys.date", "c"}));
    const Json look = Json::object({{"who", "Sam"}, {"global.n", 3}, {"sys.date", "2027-01-01"}, {"ok", false}});
    const Lookup L = [&](std::string_view k) { return look[k]; };
    CHECK_EQ(render("Hi {who}, {global.n} on {sys.date}; {ok}; {missing}; {not a var}", L),
             std::string("Hi Sam, 3 on 2027-01-01; no; ; {not a var}"));
    const Json rv = render_value(Json::object({{"id", "{global.n}"}, {"q", "n={global.n}"}, {"l", Json(Json::Array{"{who}"})}}), L);
    CHECK(rv == Json::object({{"id", 3}, {"q", "n=3"}, {"l", Json(Json::Array{"Sam"})}}));
}

TEST(flows_templates_are_data_only) {
    // a value that looks like a template is inserted as text and never expanded again (one pass)
    const Json look = Json::object({{"a", "{b}"}, {"b", "SECRET"}, {"global.x", "{sys.user_id}"}});
    const Lookup L = [&](std::string_view k) { return look[k]; };
    CHECK_EQ(render("<{a}>", L), std::string("<{b}>"));
    CHECK_EQ(render("{global.x}", L), std::string("{sys.user_id}"));
    CHECK(render_value(Json("{a}"), L) == Json("{b}"));
    // an enormous template is capped at 2 * MAX_TEXT code points
    const Json big = Json::object({{"v", std::string(kMaxText, 'z')}});
    std::string tmpl;
    for (int i = 0; i < 5; ++i) tmpl += "{v}";
    CHECK_EQ(render(tmpl, [&](std::string_view k) { return big[k]; }).size(), kMaxText * 2);
    // a value from one step cannot become an expression of the next: expressions only read variables
    auto r = eval_expr("x", [](std::string_view) { return Json("1 + 1"); });
    CHECK(r.has_value() && *r == Json("1 + 1"));
}

TEST(flows_entities_as_python) {
    const Date today{2027, 3, 10};
    struct Case {
        const char* entity;
        const char* text;
        Json options;
        const char* pattern;
        bool ok;
        Json want;
    };
    const Json rb = Json(Json::Array{"Red", "Blue"});
    const std::vector<Case> cases = {
        {"text", "  hello ", Json(), "", true, "hello"}, {"text", "   ", Json(), "", false, Json()},
        {"number", "about 1,250 euros", Json(), "", true, 1250}, {"number", "-3.5", Json(), "", true, -3.5},
        {"number", "three", Json(), "", true, 3}, {"number", "many", Json(), "", false, Json()},
        {"yesno", "Yes please", Json(), "", true, true}, {"yesno", "nope", Json(), "", true, false},
        {"yesno", "maybe", Json(), "", false, Json()},
        {"choice", "blue", rb, "", true, "Blue"}, {"choice", "2", rb, "", true, "Blue"},
        {"choice", "I'd like the red one", rb, "", true, "Red"}, {"choice", "red or blue", rb, "", false, Json()},
        {"choice", "green", rb, "", false, Json()},
        {"date", "tomorrow", Json(), "", true, "2027-03-11"}, {"date", "on 2027-12-24", Json(), "", true, "2027-12-24"},
        {"date", "12 March 2027", Json(), "", true, "2027-03-12"}, {"date", "March 3rd, 2028", Json(), "", true, "2028-03-03"},
        {"date", "31/12/2027", Json(), "", true, "2027-12-31"}, {"date", "2027-02-30", Json(), "", false, Json()},
        {"date", "soon", Json(), "", false, Json()},
        {"email", "mail me at sam.k+x@example.co.uk thanks", Json(), "", true, "sam.k+x@example.co.uk"},
        {"email", "sam at example", Json(), "", false, Json()},
        {"regex", "my order is ORD-1234", Json(), R"(ORD-\d{4})", true, "ORD-1234"},
        {"regex", "nothing", Json(), R"(ORD-\d{4})", false, Json()},
        {"regex", "aaaa", Json(), R"((a+)+$)", false, Json()},
    };
    for (const auto& c : cases) {
        auto [ok, v] = extract(c.entity, c.text, c.options, c.pattern, today);
        if (ok != c.ok || !(v == c.want)) std::fprintf(stderr, "extract %s %s -> %d %s\n", c.entity, c.text, ok, v.dump().c_str());
        CHECK_EQ(ok, c.ok);
        CHECK(v == c.want);
    }
}

namespace {
Json node(std::initializer_list<Json::Member> m) { return Json::object(m); }
Json flow_of(Json nodes, std::string id = "f1", Json trigger = Json::object({{"phrases", Json(Json::Array{"order status"})}}),
             std::initializer_list<Json::Member> extra = {}) {
    Json f = Json::object({{"id", id}, {"name", "Order"}, {"trigger", trigger},
                           {"start", nodes.size() > 0 ? nodes[0]["id"] : Json("")}, {"nodes", nodes}});
    for (const auto& [k, v] : extra) f.set(k, v);
    return *clean_flow(f);
}
Json good_nodes() {
    return Json(Json::Array{
        node({{"id", "q"}, {"type", "question"}, {"text", "Order number?"}, {"var", "order"}, {"entity", "regex"}, {"pattern", R"(\d{4})"}, {"next", "c"}}),
        node({{"id", "c"}, {"type", "condition"}, {"branches", Json(Json::Array{node({{"expr", "number(order) > 5000"}, {"next", "big"}})})}, {"else_next", "small"}}),
        node({{"id", "big"}, {"type", "message"}, {"text", "Order {order} is large."}, {"next", "e"}}),
        node({{"id", "small"}, {"type", "set"}, {"var", "global.last"}, {"expr", "order"}, {"next", "e"}}),
        node({{"id", "e"}, {"type", "end"}})});
}
std::size_t count_errors(const Json& errs) {
    std::size_t n = 0;
    for (const auto& e : errs.items())
        if (e["level"] == Json("error")) ++n;
    return n;
}
}   // namespace

TEST(flows_clean_keeps_shape_and_drops_junk) {
    std::string bname;
    for (int i = 0; i < 50; ++i) bname += "<b>";
    const Json raw = Json::object(
        {{"id", "../x"}, {"name", bname},
         {"trigger", Json::object({{"regex", "(a+)+"}, {"threshold", 7}, {"phrases", Json(Json::Array{"  hi ", ""})}})},
         {"nodes", Json(Json::Array{node({{"id", "a"}, {"type", "message"}, {"text", std::string(20000, 'x')}}),
                                    node({{"id", "a"}, {"type", "message"}}), node({{"type", "exec"}}),
                                    node({{"id", "t"}, {"type", "tool"}, {"args", "{\"q\": \"{x}\"}"}}), "junk"})},
         {"system", "root"}});
    auto f = clean_flow(raw);
    REQUIRE(f.has_value());
    CHECK((*f)["id"].str().starts_with("f"));
    CHECK_EQ((*f)["name"].str().size(), std::size_t{80});
    CHECK((*f)["system"] == Json(""));
    CHECK((*f)["trigger"] == Json::object({{"phrases", Json(Json::Array{"hi"})}, {"regex", ""}, {"intent", false}, {"threshold", 0.95}}));
    CHECK_EQ((*f)["nodes"].size(), std::size_t{2});
    CHECK((*f)["nodes"][0]["id"] == Json("a") && (*f)["nodes"][1]["id"] == Json("t"));
    CHECK_EQ((*f)["nodes"][0]["text"].str().size(), kMaxText);
    CHECK((*f)["nodes"][1]["args"] == Json::object({{"q", "{x}"}}));
    CHECK((*f)["start"] == Json("a"));
    CHECK(clean_flows(Json("nope"))->size() == 0);
    Json eighty = Json::array();
    for (int i = 0; i < 80; ++i) eighty.push_back(Json::object({{"nodes", Json::array()}}));
    CHECK_EQ(clean_flows(eighty)->size(), kMaxFlows);
    // Python raises TypeError for these shapes (the route answers 500)
    CHECK(!clean_flow(Json::object({{"nodes", Json::object({{"a", 1}})}})).has_value());
    CHECK(!clean_flow(Json::object({{"nodes", 5}})).has_value());
    CHECK(!clean_flow(Json::object({{"nodes", Json(Json::Array{node({{"type", "condition"}, {"branches", 3}})})}})).has_value());
    CHECK(clean_flow(Json::object({{"nodes", "abc"}}))->is_object());
}

TEST(flows_validation_accepts_a_good_flow) {
    auto errs = validate_flow(flow_of(good_nodes()), Json());
    REQUIRE(errs.has_value());
    CHECK_EQ(count_errors(*errs), std::size_t{0});
}

TEST(flows_validation_finds_problems) {
    const Json bad = Json(Json::Array{
        node({{"id", "a"}, {"type", "message"}, {"text", "Hi {who}"}, {"next", "ghost"}}),
        node({{"id", "b"}, {"type", "condition"}, {"branches", Json(Json::Array{node({{"expr", "x >"}, {"next", "a"}})})}, {"else_next", "a"}}),
        node({{"id", "l1"}, {"type", "set"}, {"var", "n"}, {"expr", "n + 1"}, {"next", "l2"}}),
        node({{"id", "l2"}, {"type", "message"}, {"text", "again"}, {"next", "l1"}}),
        node({{"id", "q"}, {"type", "question"}, {"text", ""}, {"var", ""}, {"entity", "choice"}, {"options", Json(Json::Array{"one"})}}),
        node({{"id", "g"}, {"type", "goto_flow"}, {"flow", "nowhere"}})});
    auto errs = validate_flow(flow_of(bad), Json());
    REQUIRE(errs.has_value());
    std::string text;
    for (const auto& e : errs->items())
        if (e["level"] == Json("error")) text += std::string(e["node"].string_or("")) + ": " + e["message"].str() + "\n";
    for (const char* want : {"a: The 'next' connection points to a node that does not exist (ghost)",
                             "a: The text uses the variable 'who', which nothing sets", "b: Branch 1:", "loop without waiting",
                             "l1 \xE2\x86\x92 l2 \xE2\x86\x92 l1", "q: The text is empty", "q: A choice question needs at least two options",
                             "q: Name the variable", "g: Choose the flow to hand off to", "b: Nothing leads to this node (unreachable)"}) {
        if (text.find(want) == std::string::npos) std::fprintf(stderr, "missing: %s\n%s", want, text.c_str());
        CHECK(text.find(want) != std::string::npos);
    }
}

TEST(flows_loop_through_a_question_and_globals_need_prefix) {
    const Json nodes = Json(Json::Array{
        node({{"id", "q"}, {"type", "question"}, {"text", "Again?"}, {"var", "again"}, {"entity", "yesno"}, {"next", "c"}}),
        node({{"id", "c"}, {"type", "condition"}, {"branches", Json(Json::Array{node({{"expr", "again"}, {"next", "q"}})})}, {"else_next", "e"}}),
        node({{"id", "e"}, {"type", "end"}, {"text", "Bye {tier}"}})});
    const Json other = *clean_flow(Json::object({{"id", "f2"}, {"name", "Set"}, {"trigger", Json::object({{"phrases", Json(Json::Array{"x"})}})},
                                                 {"start", "s"},
                                                 {"nodes", Json(Json::Array{node({{"id", "s"}, {"type", "set"}, {"var", "global.tier"}, {"expr", "'gold'"}})})}}));
    Json f = flow_of(nodes);
    auto errs = validate_flows(Json(Json::Array{f, other}));
    bool loop = false, hint = false;
    for (const auto& e : errs->items()) {
        if (e["message"].str().find("loop") != std::string::npos) loop = true;
        if (e["message"].str().find("'tier', which nothing sets (globals are written global.name)") != std::string::npos) hint = true;
    }
    CHECK(!loop);
    CHECK(hint);
    Json ns = f["nodes"];
    Json n2 = ns[2];
    n2.set("text", "Bye {global.tier}");
    ns.mutable_items()->at(2) = n2;
    f.set("nodes", ns);
    CHECK_EQ(count_errors(*validate_flows(Json(Json::Array{f, other}))), std::size_t{0});
    const Json run = runnable(Json(Json::Array{f, other}));
    CHECK(run.contains("f1") && run.contains("f2") && run.size() == 2);
}

TEST(flows_two_system_flows_of_one_kind_and_intent_needs_description) {
    const Json a = flow_of(good_nodes(), "a", Json::object({{"phrases", Json(Json::Array{"order status"})}}), {{"system", "fallback"}});
    const Json b = flow_of(good_nodes(), "b", Json::object({{"phrases", Json(Json::Array{"order status"})}}), {{"system", "fallback"}});
    const Json c = flow_of(good_nodes(), "c", Json::object({{"intent", true}}));
    auto errs = validate_flows(Json(Json::Array{a, b, c}));
    bool two = false, desc = false;
    for (const auto& e : errs->items()) {
        if (e["message"].str().find("2 enabled flows are the fallback flow") != std::string::npos) two = true;
        if (e["flow"] == Json("c") && e["message"].str().find("needs a description") != std::string::npos) desc = true;
    }
    CHECK(two && desc);
    CHECK(!runnable(Json(Json::Array{a, b, c})).contains("c"));
}

TEST(flows_parse_intent) {
    CHECK((parse_intent(R"({"flow": 2, "confidence": 0.82})", 3) == std::pair<std::int64_t, double>{2, 0.82}));
    CHECK((parse_intent(R"(<think>hmm {"flow": 1}</think> Sure: {"flow": 3, "confidence": 2})", 3) == std::pair<std::int64_t, double>{3, 1.0}));
    CHECK((parse_intent(R"({"flow": 9, "confidence": 1})", 3) == std::pair<std::int64_t, double>{0, 0.0}));
    CHECK((parse_intent("I think flow two", 3) == std::pair<std::int64_t, double>{0, 0.0}));
    CHECK((parse_intent(R"({"flow": "2"})", 3) == std::pair<std::int64_t, double>{2, 0.5}));
    CHECK((parse_intent(R"({"flow": [1]})", 3) == std::pair<std::int64_t, double>{0, 0.0}));
}

TEST(flows_state_is_checked_against_existing_flows) {
    const Json flows = Json::object({{"f1", flow_of(good_nodes())}});
    const Json st = clean_state(Json::object({{"flow", "f1"}, {"awaiting", "q"},
                                              {"vars", Json::object({{"ok", 1}, {"bad key", 2}, {"x", Json::object({{"o", 1}})}})},
                                              {"retries", 99}, {"globals", Json::object({{"g", std::string(20000, 'y')}})}}),
                                flows);
    CHECK(st["awaiting"] == Json("q"));
    CHECK(st["vars"] == Json::object({{"ok", 1}, {"x", "{'o': 1}"}}));
    CHECK(st["retries"] == Json(5));
    CHECK_EQ(st["globals"]["g"].str().size(), kMaxText);
    CHECK(clean_state(Json::object({{"flow", "f1"}, {"awaiting", "c"}}), flows)["flow"].is_null());
    CHECK(clean_state(Json::object({{"flow", "gone"}, {"awaiting", "q"}}), flows)["flow"].is_null());
    CHECK(clean_state(Json("junk"), flows) == new_state());
}

TEST(flows_stricter_mode) {
    CHECK_EQ(stricter_mode("auto", "plan"), std::string("plan"));
    CHECK_EQ(stricter_mode("auto", "ask"), std::string("ask"));
    CHECK_EQ(stricter_mode("auto", "auto"), std::string("auto"));
    CHECK_EQ(stricter_mode("auto", "bogus"), std::string("ask"));
    CHECK_EQ(stricter_mode("", "auto"), std::string("ask"));
}
