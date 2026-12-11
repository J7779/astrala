// Port of tests/unit/test_rules_agent.py (rule enforcement in the agent loop: Ask / Auto / Plan, the suggestion round
// trip and a forged rule, offline filtering, a folder deny rule), builder port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3).
// The real agent loop (feat_agent) with this package's permission rules (feat_studiotest provides
// feat_agent::PermissionRules), a scripted model, local mode; tool calls come from the script and approvals are
// answered from the event stream. Python's account "alice" is the local owner here.
#include <filesystem>
#include <functional>
#include <thread>

#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "feat_agent/fakes.hpp"
#include "service.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();
astrala::app::FeatureSet astrala_features_studiotest();

using namespace astrala;
using namespace astrala::agent_test;
namespace stdfs = std::filesystem;

namespace {

struct Rig {
    Plumbing plumbing{false};
    std::vector<const app::Feature*> features;
    std::unique_ptr<testing::TestApp> app;
    explicit Rig(std::string name) {
        features = {&astrala_feature_agent(), &plumbing.feature};
        for (const auto* f : astrala_features_studiotest()) features.push_back(f);
        app = std::make_unique<testing::TestApp>(testing::TestAppOptions{
            .features = features, .mode = "local", .scratch = std::string(ASTRALA_APP_SCRATCH), .name = std::move(name)});
        if (!app->ok()) std::fprintf(stderr, "TestApp: %s\n", app->error().c_str());
    }
    app::Services& svc() { return app->services(); }
    db::Database& db() { return svc().db(); }
    app::AgentLoop& agent() { return svc().agent(); }
    std::shared_ptr<feat_agent::PermissionRules> rules() { return svc().find<feat_agent::PermissionRules>(); }
    std::string cwd() { return std::string(svc().settings().settings()["cwd"].string_or("")); }
};

app::Principal person(std::string id) {
    app::Principal p;
    p.id = std::move(id);
    p.name = p.id;
    p.role = app::Role::admin;
    p.via = app::Via::local;
    return p;
}

// One tool call through the loop; `on_permission` answers the approval card when one is shown.
struct Call {
    std::vector<Json> events;
    Json result;   // the tool_result event
    bool asked = false;
};
Call call(Rig& rig, std::string_view mode, std::string_view tool, Json args, const std::function<void(const Json&)>& on_permission = {},
          const app::Principal& who = person("owner"), feat_agent::RunOptions opts = {}) {
    rig.plumbing.models->script({Turn{{call_ev("c1", std::string(tool), std::move(args)), done_ev("tool_calls")}}, Turn{{text_ev("end"), done_ev()}}});
    Call out;
    auto h = feat_agent::start_run(rig.svc(), who,
                                   Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "go"}})})},
                                                 {"settings", Json::object({{"permission_mode", std::string(mode)}})}}),
                                   std::move(opts));
    if (!h) {
        std::fprintf(stderr, "  start_run: %s\n", h.error().detail.dump().c_str());
        return out;
    }
    bool answered = false;
    for (int i = 0; i < 400; ++i) {
        auto ev = (*h)->events().pop(std::chrono::milliseconds(50), {});
        if (!ev) continue;
        out.events.push_back(*ev);
        const std::string type((*ev)["type"].string_or(""));
        if (type == "permission") {
            out.asked = true;
            if (!answered) {
                answered = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                if (on_permission) on_permission(*ev);
                else (void)rig.agent().resolve_permission((*ev)["id"].str(), "deny", who, Json());
            }
        }
        if (type == "tool_result" && out.result.is_null()) out.result = *ev;
        if (type == "done") break;
    }
    return out;
}

std::string text(const Call& c) { return std::string(c.result["content"].string_or("")); }
bool is_error(const Call& c) { return c.result["is_error"].truthy(); }

Json last_audit(Rig& rig) {
    auto r = rig.db().one("SELECT tool, decision, how, ok FROM audit_log ORDER BY id DESC LIMIT 1");
    if (!r || !*r) return Json();
    Json o = Json::object();
    for (const char* k : {"tool", "decision", "how"}) o.set(k, Json(std::string((**r).text_or(k, ""))));
    o.set("ok", Json((**r).int_or("ok", -1)));
    return o;
}

}   // namespace

TEST(rules_agent_ported_deny_rule_refuses_in_every_mode_including_auto) {
    Rig rig("rules-agent-deny");
    REQUIRE(rig.app->ok());
    REQUIRE(rig.rules() != nullptr);
    REQUIRE(rig.rules()->add_rule("owner", "deny", "run_command", "rm *").has_value());
    for (const char* mode : {"ask", "auto"}) {
        Call c = call(rig, mode, "run_command", Json::object({{"command", "echo hi && rm -rf nothing-here"}}));
        CHECK(is_error(c));
        CHECK(text(c).find("Refused by a permission rule") != std::string::npos);
        CHECK(!c.asked);
        if (text(c).find("Refused by a permission rule") == std::string::npos) std::fprintf(stderr, "  %s: %s\n", mode, text(c).c_str());
    }
    auto rows = rig.db().query("SELECT decision, how FROM audit_log ORDER BY id");
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 2u);
    for (const auto& r : *rows) {
        CHECK_EQ(std::string(r.text_or("decision", "")), std::string("deny"));
        CHECK_EQ(std::string(r.text_or("how", "")), std::string("deny_rule"));
    }
    auto ap = rig.db().query("SELECT DISTINCT decision FROM approvals");
    REQUIRE(ap.has_value() && ap->size() == 1u);
    CHECK_EQ(std::string((*ap)[0].text_or("decision", "")), std::string("deny_rule"));
}

TEST(rules_agent_ported_global_deny_beats_account_allow) {
    Rig rig("rules-agent-global");
    REQUIRE(rig.app->ok());
    REQUIRE(rig.rules()->add_rule("owner", "allow", "run_command", "echo *").has_value());
    REQUIRE(rig.rules()->add_rule("*", "deny", "run_command", "echo *").has_value());
    Call c = call(rig, "auto", "run_command", Json::object({{"command", "echo hi"}}));
    CHECK(is_error(c));
    CHECK(text(c).find("permission rule") != std::string::npos);
}

TEST(rules_agent_ported_allow_rule_skips_the_prompt_in_ask_mode_but_only_for_its_owner) {
    Rig rig("rules-agent-allow");
    REQUIRE(rig.app->ok());
    REQUIRE(rig.rules()->add_rule("owner", "allow", "run_command", "echo *").has_value());
    Call c = call(rig, "ask", "run_command", Json::object({{"command", "echo rules-ok"}}));
    CHECK(!is_error(c));
    CHECK(text(c).find("rules-ok") != std::string::npos);
    CHECK(!c.asked);
    Json a = last_audit(rig);
    CHECK_EQ(a["how"].str(), std::string("rule"));
    CHECK_EQ(a["ok"].int_or(-1), 1);
    // A smuggling attempt still asks (denied here: nothing is created).
    Call s = call(rig, "ask", "run_command", Json::object({{"command", "echo a; touch x"}}));
    CHECK(s.asked);
    CHECK(!stdfs::exists(stdfs::path(rig.cwd()) / "x"));
    // bob has no rule.
    const app::Principal bob = person("bob");
    Call b = call(rig, "ask", "run_command", Json::object({{"command", "echo hi"}}),
                  [&](const Json& p) { (void)rig.agent().resolve_permission(p["id"].str(), "deny", bob, Json()); }, bob);
    CHECK(b.asked);
}

TEST(rules_agent_ported_plan_mode_stays_read_only_with_an_allow_rule) {
    Rig rig("rules-agent-plan");
    REQUIRE(rig.app->ok());
    REQUIRE(rig.rules()->add_rule("owner", "allow", "write_file", rig.cwd()).has_value());
    Call c = call(rig, "plan", "write_file", Json::object({{"path", "a.txt"}, {"content", "x"}}));
    CHECK(is_error(c));
    CHECK(text(c).find("Plan mode") != std::string::npos);
    CHECK(!stdfs::exists(stdfs::path(rig.cwd()) / "a.txt"));
    CHECK_EQ(last_audit(rig)["how"].str(), std::string("plan"));
}

TEST(rules_agent_ported_suggestion_round_trip_and_forged_rule) {
    Rig rig("rules-agent-suggest");
    REQUIRE(rig.app->ok());
    const app::Principal owner = person("owner"), mallory = person("mallory");
    Json suggested;
    Call f = call(rig, "ask", "run_command", Json::object({{"command", "echo forged"}}), [&](const Json& p) {
        suggested = p["suggest"];
        const Json forged = Json::object({{"effect", "allow"}, {"tool", "run_command"}, {"pattern", "*"}});
        CHECK(!rig.agent().resolve_permission(p["id"].str(), "allow", owner, forged));
        CHECK(rig.agent().resolve_permission(p["id"].str(), "deny", owner, Json()));
    });
    CHECK(is_error(f));
    CHECK_EQ(rig.db().one("SELECT COUNT(*) AS n FROM permission_rules").value()->int_or("n", -1), 0);
    REQUIRE(suggested.size() >= 1u);
    CHECK(suggested[std::size_t{0}] ==
          Json::object({{"label", "Always allow `echo forged`"},
                        {"rule", Json::object({{"effect", "allow"}, {"tool", "run_command"}, {"pattern", "echo forged"}})}}));
    if (!(suggested[std::size_t{0}]["label"] == Json("Always allow `echo forged`"))) std::fprintf(stderr, "  suggest: %s\n", suggested.dump().c_str());
    Call h = call(rig, "ask", "run_command", Json::object({{"command", "echo hello there"}}), [&](const Json& p) {
        REQUIRE(p["suggest"].size() >= 2u);
        const Json rule = p["suggest"][std::size_t{1}]["rule"];
        CHECK(!rig.agent().resolve_permission(p["id"].str(), "allow", mallory, rule));
        CHECK(rig.agent().resolve_permission(p["id"].str(), "allow", owner, rule));
    });
    CHECK(!is_error(h));
    CHECK(text(h).find("hello there") != std::string::npos);
    auto rows = rig.db().query("SELECT user_id, pattern FROM permission_rules");
    REQUIRE(rows.has_value() && rows->size() == 1u);
    CHECK_EQ(std::string((*rows)[0].text_or("user_id", "")), std::string("owner"));
    CHECK_EQ(std::string((*rows)[0].text_or("pattern", "")), std::string("echo hello*"));
    CHECK_EQ(last_audit(rig)["how"].str(), std::string("rule_added"));
    Call again = call(rig, "ask", "run_command", Json::object({{"command", "echo hello again"}}));
    CHECK(!is_error(again));
    CHECK(!again.asked);
}

TEST(rules_agent_ported_write_folder_deny) {
    Rig rig("rules-agent-folder");
    REQUIRE(rig.app->ok());
    REQUIRE(rig.rules()->add_rule("owner", "deny", "write_file", (stdfs::path(rig.cwd()) / "secret").string()).has_value());
    Call c = call(rig, "auto", "write_file", Json::object({{"path", "secret/../secret/x.txt"}, {"content", "x"}}));
    CHECK(is_error(c));
    CHECK(text(c).find("permission rule") != std::string::npos);
}

TEST(rules_agent_ported_offline_refuses) {
    Rig rig("rules-agent-offline");
    REQUIRE(rig.app->ok());
    REQUIRE(rig.svc().settings().update_settings(Json::object({{"offline", true}})).has_value());
    Call c = call(rig, "auto", "web_fetch", Json::object({{"url", "https://example.com"}}));
    CHECK(is_error(c));
    CHECK(text(c).find("offline mode") != std::string::npos);
    CHECK_EQ(last_audit(rig)["how"].str(), std::string("offline"));
    for (const auto& t : rig.plumbing.models->requests()[0].tools.items()) {
        CHECK(t["function"]["name"].str() != "web_fetch");
        CHECK(t["function"]["name"].str() != "web_search");
    }
}

TEST(rules_agent_ported_published_policy_is_not_widened_by_rules) {
    Rig rig("rules-agent-published");
    REQUIRE(rig.app->ok());
    REQUIRE(rig.rules()->add_rule("owner", "allow", "run_command", "*").has_value());
    auto policy = [](const char* name) {
        return Json::object({{"all", false}, {"names", Json(Json::Array{Json(name)})}, {"mcp", false}, {"custom", false},
                             {"auto_mode", false}, {"ssrf_guard", true}, {"no_approval", true}, {"preapproved", Json::array()}});
    };
    feat_agent::RunOptions o;
    o.unattended = true;
    o.policy_override = policy("run_command");
    Call c = call(rig, "ask", "run_command", Json::object({{"command", "echo hi"}}), {}, person("owner"), o);
    CHECK(is_error(c));
    // Python offered the tool and declined the call; here a host tool that is not preapproved is not offered to a
    // published run at all (loop_test published_runs_use_the_publish_policy_as_given), so it is refused as unknown.
    // Either way the allow rule does not make it run.
    CHECK(text(c).find("declined") != std::string::npos || text(c).find("Unknown tool") != std::string::npos);
    CHECK(!c.asked);
    feat_agent::RunOptions o2;
    o2.unattended = true;
    o2.policy_override = policy("read_file");
    Call d = call(rig, "auto", "run_command", Json::object({{"command", "echo hi"}}), {}, person("owner"), o2);
    CHECK(is_error(d));
    CHECK(text(d).find("Unknown tool") != std::string::npos);
}

TEST(rules_agent_ported_data_folder_still_protected_under_an_allow_rule) {
    Rig rig("rules-agent-datafolder");
    REQUIRE(rig.app->ok());
    const std::string data = rig.svc().paths().data;
    REQUIRE(rig.rules()->add_rule("owner", "allow", "write_file", stdfs::path(data).parent_path().string()).has_value());
    const std::string target = (stdfs::path(data) / "settings-port-u3.json").string();
    Call c = call(rig, "ask", "write_file", Json::object({{"path", target}, {"content", "{}"}}));
    CHECK(is_error(c));
    CHECK(text(c).find("protected") != std::string::npos);
    CHECK(!stdfs::exists(target));
    if (text(c).find("protected") == std::string::npos) std::fprintf(stderr, "  data folder: %s\n", text(c).c_str());
}

TEST(rules_agent_ported_audit_rows_for_every_action_with_redaction) {
    Rig rig("rules-agent-audit");
    REQUIRE(rig.app->ok());
    Call a = call(rig, "auto", "list_directory",
                  Json::object({{"path", "."}, {"api_key", "sk-SECRET"}, {"auth", Json::object({{"password", "pw"}})}}));
    CHECK(!is_error(a));
    Call b = call(rig, "ask", "run_command", Json::object({{"command", "echo no"}}));
    CHECK(b.asked);
    auto rows = rig.db().query("SELECT tool, source, decision, how, ok, arguments, result_size, user_id, cwd FROM audit_log ORDER BY id");
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 2u);
    const auto& r0 = (*rows)[0];
    const auto& r1 = (*rows)[1];
    CHECK_EQ(std::string(r0.text_or("tool", "")), std::string("list_directory"));
    CHECK_EQ(std::string(r0.text_or("decision", "")), std::string("allow"));
    CHECK_EQ(std::string(r0.text_or("how", "")), std::string("auto"));
    const std::string args(r0.text_or("arguments", ""));
    CHECK(args.find("sk-SECRET") == std::string::npos);
    CHECK(args.find("\"pw\"") == std::string::npos);
    CHECK(args.find("[redacted]") != std::string::npos);
    CHECK(r0.int_or("result_size", 0) > 0);
    CHECK_EQ(std::string(r0.text_or("user_id", "")), std::string("owner"));
    CHECK_EQ(std::string(r0.text_or("cwd", "")), rig.cwd());
    CHECK_EQ(std::string(r1.text_or("decision", "")), std::string("deny"));
    CHECK_EQ(std::string(r1.text_or("how", "")), std::string("deny"));
    CHECK_EQ(r1.int_or("ok", -1), std::int64_t{0});
    if (args.find("[redacted]") == std::string::npos) std::fprintf(stderr, "  args: %s\n", args.c_str());
}
