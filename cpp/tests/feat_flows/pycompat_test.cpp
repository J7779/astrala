// Comparison with the Python reference on generated inputs (fixtures/fixtures.json from gen_fixtures.py, fixed
// seed): clean_flows + validate_flows (byte-identical json.dumps, or the same refusal), runnable, expressions (parse
// errors, variables, values, evaluation errors), entity extraction, templates, intent parsing, system defaults.
#include <algorithm>
#include <format>
#include <fstream>
#include <sstream>

#include "astrala/feat_flows/flows.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_flows;

namespace {

const Json& fixtures() {
    static const Json f = [] {
        std::ifstream in(std::string(ASTRALA_FLOWS_FIXTURES) + "/fixtures.json", std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        auto j = Json::parse(ss.str());
        return j ? *j : Json();
    }();
    return f;
}

int report(std::string_view what, int bad, std::size_t total, const std::string& first) {
    std::fprintf(stderr, "  [pycompat] %.*s: %zu cases, %d differ%s%s\n", static_cast<int>(what.size()), what.data(), total, bad,
                 bad ? "; first: " : "", first.c_str());
    return bad;
}

}   // namespace

TEST(flows_pycompat_clean_and_validate) {
    const Json& cases = fixtures()["flows"];
    REQUIRE(cases.size() > 200);
    int bad = 0;
    std::string first;
    for (const auto& c : cases.items()) {
        auto cleaned = clean_flows(c["input"]);
        std::string why;
        if (c["exc"].truthy()) {
            if (cleaned && validate_flows(*cleaned)) why = "expected " + c["exc"].str();
        } else if (!cleaned) {
            why = "unexpected error " + cleaned.error().message;
        } else {
            const std::string got = python_json_dumps(*cleaned);
            auto errs = validate_flows(*cleaned);
            if (got != c["flows"].str()) {
                const std::string& want = c["flows"].str();
                std::size_t at = 0;
                while (at < got.size() && at < want.size() && got[at] == want[at]) ++at;
                const std::size_t from = at > 80 ? at - 80 : 0;
                why = "clean: ..." + got.substr(from, 160) + " VS ..." + want.substr(from, 160);
            } else if (!errs || python_json_dumps(*errs) != c["errors"].str()) {
                why = "errors: " + (errs ? python_json_dumps(*errs) : errs.error().message) + " VS " + c["errors"].str();
            } else {
                Json keys = Json::array();
                std::vector<std::string> ks;
                for (const auto& [k, _] : runnable(*cleaned).members()) ks.push_back(k);
                std::ranges::sort(ks);
                for (const auto& k : ks) keys.push_back(k);
                if (!(keys == c["runnable"])) why = "runnable differs";
            }
        }
        if (!why.empty()) {
            if (bad++ == 0) first = why;
        }
    }
    CHECK_EQ(report("clean_flows/validate_flows", bad, cases.size(), first), 0);
}

TEST(flows_pycompat_expressions) {
    const Json& cases = fixtures()["exprs"];
    REQUIRE(cases.size() > 300);
    const Json vals = Json::object({{"age", 20}, {"name", "Sam"}, {"global.tier", "gold"}, {"items", Json(Json::Array{"a", "b"})},
                                    {"n", "42"}, {"flag", true}, {"empty", ""}, {"x", Json()}, {"f", 2.5}, {"neg", -4},
                                    {"big", std::string(20, '9')}, {"uni", "\xC3\x9Cn\xC3\xAF \xE2\x9C\x93"}, {"sys.date", "2027-03-10"}});
    const Lookup look = [&](std::string_view k) { return vals[k]; };
    int bad = 0;
    std::string first;
    for (const auto& c : cases.items()) {
        const std::string src = c["src"].str();
        auto tree = parse_expr(src);
        std::string why;
        if (c.contains("parse_error")) {
            if (tree) {
                why = "parsed: " + src;
            } else if (tree.error().message != c["parse_error"].str()) {
                why = src + " -> " + tree.error().message + " VS " + c["parse_error"].str();
            }
        } else if (!tree) {
            why = src + " -> parse error " + tree.error().message;
        } else {
            Json vars = Json::array();
            for (const auto& v : expr_vars(*tree)) vars.push_back(v);
            auto v = evaluate(*tree, look);
            if (!(vars == c["vars"])) {
                why = src + " vars differ";
            } else if (c.contains("value")) {
                if (!v || python_json_dumps(*v) != c["value"].str())
                    why = src + " -> " + (v ? python_json_dumps(*v) : v.error().message) + " VS " + c["value"].str();
            } else if (c.contains("eval_error")) {
                if (v || v.error().message != c["eval_error"].str())
                    why = src + " -> " + (v ? python_json_dumps(*v) : v.error().message) + " VS " + c["eval_error"].str();
            } else if (v) {
                why = src + " -> value, Python raised " + c["eval_exc"].str();
            }
        }
        if (!why.empty() && bad++ == 0) first = why;
    }
    CHECK_EQ(report("expressions", bad, cases.size(), first), 0);
}

TEST(flows_pycompat_entities_templates_intents) {
    const Date today{2027, 3, 10};
    int bad = 0;
    std::string first;
    for (const auto& c : fixtures()["entities"].items()) {
        auto [ok, v] = extract(c["entity"].str(), c["text"].str(), c["options"], c["pattern"].str(), today);
        if (ok != c["ok"].bool_or(false) || python_json_dumps(v) != c["value"].str()) {
            if (bad++ == 0) first = c["entity"].str() + " '" + c["text"].str() + "' -> " + python_json_dumps(v) + " VS " + c["value"].str();
        }
    }
    CHECK_EQ(report("entities", bad, fixtures()["entities"].size(), first), 0);

    const Json tv = Json::object({{"who", "Sam"}, {"global.n", 3}, {"sys.date", "2027-01-01"}, {"ok", false}, {"f", 2.0},
                                  {"l", Json(Json::Array{1, "a", true})}, {"d", Json::object({{"o", 1}})}, {"inj", "{who}"}});
    const Lookup look = [&](std::string_view k) { return tv[k]; };
    bad = 0;
    first.clear();
    for (const auto& c : fixtures()["templates"].items()) {
        Json vars = Json::array();
        for (const auto& v : template_vars(c["text"].str())) vars.push_back(v);
        const std::string r = render(c["text"].str(), look);
        const std::string rv = python_json_dumps(render_value(c["text"], look));
        if (r != c["render"].str() || !(vars == c["vars"]) || rv != c["value"].str()) {
            if (bad++ == 0) first = c["text"].str() + " -> " + r + " | " + rv;
        }
    }
    CHECK_EQ(report("templates", bad, fixtures()["templates"].size(), first), 0);

    bad = 0;
    first.clear();
    for (const auto& c : fixtures()["intents"].items()) {
        auto [n, conf] = parse_intent(c["reply"].str(), c["count"].int_or(3));
        if (n != c["out"][0].int_or(-1) || conf != c["out"][1].double_or(-1)) {
            if (bad++ == 0) first = c["reply"].str() + std::format(" -> {} {}", n, conf);
        }
    }
    CHECK_EQ(report("intents", bad, fixtures()["intents"].size(), first), 0);
    CHECK_EQ(python_json_dumps(default_system_flows()), fixtures()["defaults"].str());
}
