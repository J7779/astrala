// studio.py / customtools.py / store.set_subagents ports: normalisation, import sanitising, topics, templates.
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_agent;

TEST(normalize_defaults_and_limits) {
    auto a = normalize_agent(Json::object({{"name", "   "}, {"permission_mode", "yolo"}, {"color", "#zzzzzz"},
                                           {"settings", Json::object({{"temperature", "0.5"}, {"top_k", "7"}, {"reasoning", "extreme"},
                                                                      {"max_steps", 3.9}, {"bogus", 1}})},
                                           {"retention_days", 5}, {"kb_mode", "x"}, {"id", "../../etc"}}),
                             true, 100.0, {}, nullptr);
    REQUIRE(a.has_value());
    const Json& x = *a;
    CHECK_EQ(x["name"].str(), std::string("New agent"));
    CHECK_EQ(x["permission_mode"].str(), std::string("ask"));
    CHECK_EQ(x["color"].str(), std::string("#6f5bd7"));
    CHECK_EQ(x["settings"]["temperature"].double_or(0), 0.5);
    CHECK_EQ(x["settings"]["top_k"].int_or(0), 7);
    CHECK_EQ(x["settings"]["max_steps"].int_or(0), 3);
    CHECK(!x["settings"].contains("reasoning"));
    CHECK(!x["settings"].contains("bogus"));
    CHECK(x["retention_days"].is_null());
    CHECK_EQ(x["kb_mode"].str(), std::string("auto"));
    CHECK(x["id"].str() != "../../etc");
    CHECK(valid_id(x["id"].str()));
    auto long_name = normalize_agent(Json::object({{"name", std::string(100, 'n')}}), false, 1.0, {}, nullptr);
    CHECK_EQ((*long_name)["name"].str().size(), std::size_t{60});
}

TEST(custom_tool_validation) {
    CHECK(!validate_custom_tool(Json::object({{"name", "read_file"}, {"code", "function run(args) { return 1; }\n"}}), {}, nullptr).has_value());
    CHECK(!validate_custom_tool(Json::object({{"name", "1bad"}, {"code", "function run(args) { return 1; }\n"}}), {}, nullptr).has_value());
    CHECK(!validate_custom_tool(Json::object({{"name", "ok"}, {"code", "print(1)"}}), {}, nullptr).has_value());
    CHECK(!validate_custom_tool(Json::object({{"name", "ok"}, {"code", "function run(args) { return 1; }"}}), {"ok"}, nullptr).has_value());
    CHECK(!validate_custom_tool(Json::object({{"name", "ok"}, {"code", "function run(args) { return 1; }"}, {"parameters", "{not json"}}), {}, nullptr)
               .has_value());
    CHECK(!validate_custom_tool(Json::object({{"name", "ok"}, {"code", "function run(args) { return 1; }"}, {"parameters", Json::object({{"type", "array"}})}}),
                                {}, nullptr)
               .has_value());
    auto t = validate_custom_tool(Json::object({{"name", "ok"}, {"code", "function run(args) { return 1; }"}, {"timeout", 99999}}), {}, nullptr);
    REQUIRE(t.has_value());
    CHECK_EQ((*t)["timeout"].int_or(0), std::int64_t{600});
    CHECK((*t)["needs_approval"].truthy());
    CHECK((*t)["trusted"].truthy());
}

TEST(sanitize_import_strips_grants) {
    Json data = Json::object({{"tools", Json(Json::Array{"read_file", "astrala_admin", 3})}, {"visibility", "org"},
                              {"cwd", "/etc"}, {"host_tools", Json(Json::Array{"run_command"})}});
    auto notes = sanitize_import(data);
    CHECK_EQ(data["tools"].size(), std::size_t{1});
    CHECK_EQ(data["visibility"].str(), std::string("private"));
    CHECK_EQ(data["cwd"].str(), std::string(""));
    CHECK(!data.contains("host_tools"));
    CHECK_EQ(notes.size(), std::size_t{3});
}

TEST(topic_matching) {
    Json topics(Json::Array{
        clean_topic(Json::object({{"name", "Refund"}, {"triggers", Json(Json::Array{"get my money back"})}})),
        clean_topic(Json::object({{"name", "Order"}, {"regex", R"(order\s+#?\d+)"}})),
        clean_topic(Json::object({{"name", "Off"}, {"enabled", false}, {"triggers", Json(Json::Array{"hello"})}})),
        clean_topic(Json::object({{"name", "Bad"}, {"regex", "(unclosed"}})),
    });
    auto m = match_topic(topics, "Where is ORDER 1234?");
    REQUIRE(m.is_object());
    CHECK_EQ(m["topic"]["name"].str(), std::string("Order"));
    m = match_topic(topics, "I want to get my money back now");
    CHECK_EQ(m["topic"]["name"].str(), std::string("Refund"));
    m = match_topic(topics, "money... can I get it back?");   // key words in any order
    CHECK_EQ(m["topic"]["name"].str(), std::string("Refund"));
    CHECK(match_topic(topics, "hello there").is_null());
    CHECK_EQ(topics[3]["regex"].str(), std::string(""));
    CHECK_EQ(clean_topic(Json::object({{"steps", Json(Json::Array{Json::object({{"type", "rm"}}),
                                                                  Json::object({{"type", "say"}, {"var", "a b!"}})})}}))["steps"][0]["var"]
                 .str(),
             std::string("a_b_"));
}

TEST(render_templates) {
    const Json vars = Json::object({{"name", "Ann"}, {"n", 3}});
    CHECK_EQ(render_template("Hi {{ name }}, {{n}} {{missing}}!", vars), std::string("Hi Ann, 3 !"));
    const Json args = render_args(Json::object({{"q", "{{name}}"}, {"list", Json(Json::Array{"{{n}}", 1})}}), vars);
    CHECK_EQ(args["q"].str(), std::string("Ann"));
    CHECK_EQ(args["list"][0].str(), std::string("3"));
}

TEST(subagent_cleaning) {
    Json s = clean_subagents(Json(Json::Array{Json::object({{"name", "My Helper!!"}}), Json::object({{"name", "my-helper"}}),
                                             Json::object({{"name", ""}}), Json::object({{"name", "x"}, {"tools", Json(Json::Array{"grep"})}})}));
    REQUIRE(s.size() == 2);
    CHECK_EQ(s[0]["id"].str(), std::string("my-helper"));
    CHECK(s[0]["tools"].is_null());
    CHECK_EQ(s[1]["tools"][0].str(), std::string("grep"));
    CHECK_EQ(default_subagents().size(), std::size_t{3});
}

TEST(custom_tool_result_texts) {
    auto [t, e] = custom_tool_result_text(Json::object({{"ok", true}, {"result", Json::object({{"a", 1}})}, {"stdout", "hi\n"}}));
    CHECK(!e);
    CHECK_EQ(t, std::string("{\n \"a\": 1\n}\n\n[printed output]\nhi"));
    auto [t2, e2] = custom_tool_result_text(Json::object({{"ok", false}, {"error", "ValueError: x"}}));
    CHECK(e2);
    CHECK_EQ(t2, std::string("ValueError: x"));
    // Found by the real-model suite (test_real_agent_custom_tool_errors_and_large_results): a 340 KB error went to the
    // model whole and overflowed a 16k context. Errors are clipped like results.
    auto [t3, e3] = custom_tool_result_text(Json::object({{"ok", false}, {"error", "Error: " + std::string(400000, 'x')}}));
    CHECK(e3);
    CHECK(t3.size() < 40000u);
    CHECK(t3.starts_with("Error: xxx"));
    CHECK(t3.find("characters omitted") != std::string::npos);
}
