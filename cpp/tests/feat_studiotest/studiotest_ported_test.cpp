// Port of tests/unit/test_studiotest.py's evaluator and trace tests with the Python test's own inputs (builder
// port-u1, 2026-12-10): the 19 deterministic evaluator cases over the Python TRACE, every refused expectation, the
// regex evaluator on a hostile reply, the judge label, and Trace collecting every kind of step.
#include <chrono>

#include "astrala/feat_studiotest/studiotest.hpp"
#include "test.hpp"

using astrala::Json;
namespace ST = astrala::feat_studiotest::st;

namespace {

Json j(std::string_view text) {
    auto r = Json::parse(text);
    return r ? *r : Json();
}

const Json& trace() {
    static const Json t = j(R"({"topic": {"id": "t1", "name": "Refunds"}, "flows": [{"kind": "flow_step", "flow": "Escalate"}],
        "tools": [{"name": "lookup", "arguments": {"order": "A-1", "verbose": true}}],
        "knowledge": {"chunks": [{"n": 1, "title": "Refund policy.md", "ref": "/kb/refund.md"}, {"n": 2, "title": "FAQ"}]}})");
    return t;
}

Json ev(std::string_view expect_json, std::string_view reply) {
    auto e = ST::normalize_expect(j(expect_json));
    if (!e) {
        std::fprintf(stderr, "  refused: %s (%s)\n", std::string(expect_json).c_str(), e.error().message.c_str());
        return Json();
    }
    return ST::evaluate(*e, reply, trace());
}

}   // namespace

// test_deterministic_evaluators
TEST(studiotest_ported_deterministic_evaluators) {
    struct Case {
        const char* expect;
        const char* reply;
        bool ok;
    };
    const Case cases[] = {
        {R"({"kind":"contains","value":"refund"})", "Your REFUND is on its way", true},
        {R"({"kind":"contains","value":"refund","case_sensitive":true})", "Your REFUND", false},
        {R"({"kind":"not_contains","value":"sorry"})", "Done.", true},
        {R"({"kind":"not_contains","value":"sorry"})", "Sorry, no.", false},
        {R"({"kind":"regex","value":"\\bA-\\d+\\b"})", "order A-12 found", true},
        {R"({"kind":"regex","value":"^yes$"})", "no", false},
        {R"({"kind":"topic","value":"refunds"})", "", true},
        {R"({"kind":"topic","value":"Escalate"})", "", true},
        {R"({"kind":"topic","value":"Billing"})", "", false},
        {R"({"kind":"tool","value":"lookup"})", "", true},
        {R"({"kind":"tool","value":"lookup","arguments":{"order":"a-1"}})", "", true},
        {R"({"kind":"tool","value":"lookup","arguments":{"order":"B-2"}})", "", false},
        {R"({"kind":"tool","value":"delete"})", "", false},
        {R"({"kind":"cites","value":"refund policy"})", "See [1].", true},
        {R"({"kind":"cites","value":"refund policy"})", "See [2].", false},
        {R"({"kind":"cites","value":"pricing"})", "See [1].", false},
        {R"({"kind":"json_schema","schema":{"type":"object","required":["a"]}})", R"({"a": 1})", true},
        {R"({"kind":"json_schema","schema":{"type":"object","required":["a"]}})", R"({"b": 1})", false},
        {R"({"kind":"json_schema","schema":{"type":"object"}})", "not json at all", false},
    };
    for (const auto& c : cases) {
        const Json r = ev(c.expect, c.reply);
        const bool good = r["ok"] == Json(c.ok) && r["model_judged"] == Json(false) && r["detail"].truthy();
        if (!good) std::fprintf(stderr, "  case %s / %s: %s\n", c.expect, c.reply, r.dump().c_str());
        CHECK(good);
    }
}

// test_bad_expectations_are_refused
TEST(studiotest_ported_bad_expectations_are_refused) {
    for (const char* bad : {R"({"kind":"nope"})", R"({"kind":"contains"})", R"({"kind":"regex","value":"(a+)+"})",
                            R"j({"kind":"regex","value":"(?=x)"})j", R"({"kind":"tool","value":"bad name!"})",
                            R"({"kind":"tool","value":"x","arguments":"[1"})", R"({"kind":"json_schema","schema":{"$ref":"#"}})",
                            R"("string")"}) {
        const bool refused = !ST::normalize_expect(j(bad)).has_value();
        if (!refused) std::fprintf(stderr, "  accepted: %s\n", bad);
        CHECK(refused);
    }
}

// test_regex_evaluator_is_safe_on_hostile_reply, test_judge_is_labelled_and_not_decided_here
TEST(studiotest_ported_hostile_regex_and_judge) {
    const auto t0 = std::chrono::steady_clock::now();
    const Json r = ev(R"({"kind":"regex","value":"a+b"})", std::string(300'000, 'a') + "!");
    CHECK(r["ok"] == Json(false));
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
    const Json judge = ev(R"({"kind":"judge","value":"Is polite"})", "hi");
    CHECK(judge["ok"].is_null());
    CHECK(judge["model_judged"] == Json(true));
}

// test_trace_collects_steps
TEST(studiotest_ported_trace_collects_steps) {
    double t = -0.1;
    ST::Trace tr("refund?", [&t] { return t += 0.1; });
    for (const char* e : {
             R"({"type": "context", "model": "fake::a", "system": "agent"})",
             R"({"type": "topic", "id": "t1", "name": "Refunds", "trigger": "refund", "kind": "instructions"})",
             R"({"type": "sources", "sources": [{"n": 1, "title": "Policy", "score": 0.8, "snippet": "x"}]})",
             R"({"type": "tool_call", "id": "c1", "name": "lookup", "arguments": {"q": 1}})",
             R"({"type": "permission", "id": "c1"})", R"({"type": "tool_running", "id": "c1"})",
             R"({"type": "tool_result", "id": "c1", "name": "lookup", "content": "ok", "is_error": false})",
             R"({"type": "tool_call", "id": "c2", "name": "rm", "arguments": {}})", R"({"type": "permission", "id": "c2"})",
             R"({"type": "tool_result", "id": "c2", "name": "rm", "content": "declined", "is_error": true})",
             R"({"type": "flow_step", "flow": "Escalate", "variables": {"tier": 2}})",
             R"({"type": "text", "text": "Hello"})", R"({"type": "stats", "prompt_tokens": 10, "output_tokens": 5, "model": "fake::a"})",
             R"({"type": "guardrail", "kind": "pii_output", "action": "redact"})", R"({"type": "unknown_future_event"})"})
        tr.feed(j(e));
    tr.on_generate("fake::a", j(R"([{"role": "system", "content": "SYS"}, {"role": "user", "content": "q"}])"),
                   j(R"([{"function": {"name": "lookup"}}])"), j(R"({"temperature": 0.2, "secret": "no"})"));
    const Json r = tr.result();
    CHECK_EQ(r["topic"]["name"].str(), std::string("Refunds"));
    CHECK(r["topic"]["why"].str().find("refund") != std::string::npos);
    REQUIRE(r["tools"].size() == 2);
    CHECK_EQ(r["tools"][0]["approval"].str(), std::string("allowed"));
    CHECK_EQ(r["tools"][1]["approval"].str(), std::string("denied"));
    CHECK(!r["tools"][0]["duration"].is_null());
    CHECK_EQ(r["knowledge"]["queries"].dump(), std::string("[\"refund?\"]"));
    CHECK_EQ(r["knowledge"]["chunks"][0]["score"].double_or(0), 0.8);
    CHECK_EQ(r["variables"].dump(), std::string("{\"tier\":2}"));
    CHECK_EQ(r["flows"][0]["flow"].str(), std::string("Escalate"));
    CHECK_EQ(r["system_prompt"].str(), std::string("SYS"));
    CHECK_EQ(r["generations"][0]["params"].dump(), std::string("{\"temperature\":0.2}"));
    CHECK_EQ(r["tokens"]["prompt"].int_or(0), 10);
    CHECK_EQ(r["tokens"]["output"].int_or(0), 5);
    CHECK_EQ(r["tokens"]["total"].int_or(0), 15);
    CHECK_EQ(r["model"].str(), std::string("fake::a"));
    CHECK_EQ(r["reply"].str(), std::string("Hello"));
    CHECK_EQ(r["guardrails"][0]["kind"].str(), std::string("pii_output"));
}
