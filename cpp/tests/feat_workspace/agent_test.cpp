// Ports of tests/unit/test_workspace_agent.py: the workspace's system-prompt part, memory / skill tools and hook
// adapters, driven through a fake agent loop. Agent context only for the owner's own runs: never a published
// agent's conversation (channel) or an unattended run (no_approval policy).
#include "astrala/db/database.hpp"
#include "astrala/feat_workspace/workspace.hpp"
#include "ws_support.hpp"

using namespace astrala;
using namespace astrala::feat_workspace;
using wstest::FakeRun;
using wstest::World;
namespace fs = std::filesystem;

namespace {
std::string prompt(World& w, FakeRun& run, const Json& req = Json::object()) {
    std::string out;
    for (auto& p : w.agent->parts)
        if (auto s = p(run, req); s && !s->empty()) out += "\n\n" + *s;
    return out;
}
std::string call(World& w, std::string_view tool, const Json& args, FakeRun& run) {
    const auto* t = w.agent->find(tool);
    if (t == nullptr) return "<missing>";
    auto r = t->handler(args, run);
    return r ? r->text : "<error " + r.error().message + ">";
}
}   // namespace

TEST(ws_agent_seams_registered) {
    World w(false, true);
    for (auto name : {"memory_save", "memory_search", "memory_delete", "load_skill", "project_knowledge"})
        CHECK(w.agent->find(name) != nullptr);
    CHECK_EQ(w.agent->parts.size(), 1u);
    CHECK(w.agent->pre.size() == 1 && w.agent->post.size() == 1 && w.agent->start.size() == 1 && w.agent->stop.size() == 1);
    auto st = Json::parse(w.req("GET", "", "/api/workspace/status").body).value_or(Json());
    CHECK(st["seams"]["tools"].bool_or(false) && st["seams"]["prompt"].bool_or(false) && st["seams"]["hooks"].bool_or(false));
}

TEST(ws_agent_prompt_memory_and_skills) {
    World w(false, true);
    auto& db = w.svc().db();
    auto p = create_project(db, "owner", *clean_project(*Json::parse(R"({"name":"Site","instructions":"Use tabs."})"), false));
    REQUIRE(p.has_value());
    const std::string pid = (*p)["id"].str();
    REQUIRE(add_memory(db, "owner", Json("prefers metric units")).has_value());
    REQUIRE(add_memory(db, "owner", Json("site deploys on fridays"), pid).has_value());
    REQUIRE(add_memory(db, "other", Json("other person's fact")).has_value());
    FakeRun run;
    run.user_ = "";   // local mode: the owner
    run.session = "chat01";
    const std::string text = prompt(w, run, Json::object({{"project_id", pid}}));
    CHECK(text.find("# Project: Site\nUse tabs.") != std::string::npos);
    CHECK(text.find("prefers metric units") != std::string::npos);
    CHECK(text.find("site deploys on fridays") != std::string::npos);
    CHECK(text.find("other person's fact") == std::string::npos);
    CHECK(text.find("code-review") != std::string::npos);   // built-in skills listed
    CHECK_EQ(*project_of_chat(db, "owner", "chat01"), pid);   // the chat now belongs to the project
    // A later turn of the same chat finds the project without being told.
    FakeRun again;
    again.user_ = "";
    again.session = "chat01";
    CHECK(prompt(w, again).find("# Project: Site") != std::string::npos);
    // Published agent conversation and unattended runs: nothing of the owner's workspace.
    FakeRun published;
    published.user_ = "";
    published.session = "chat01";
    published.channel_ = Json::object({{"kind", "web"}});
    CHECK_EQ(prompt(w, published, Json::object({{"project_id", pid}})), std::string());
    CHECK(!w.agent->find("memory_save")->available(published));
    FakeRun unattended;
    unattended.user_ = "";
    unattended.policy_ = app::ToolPolicy{};
    unattended.policy_->no_approval = true;
    CHECK_EQ(prompt(w, unattended, Json::object({{"project_id", pid}})), std::string());
    CHECK(!w.agent->find("load_skill")->available(unattended));
    // Memory off: no digest, no memory tools.
    REQUIRE(set_prefs(db, "owner", *Json::parse(R"({"memory_enabled":false})")).has_value());
    CHECK(prompt(w, again).find("prefers metric units") == std::string::npos);
    CHECK(!w.agent->find("memory_save")->available(again));
}

TEST(ws_agent_memory_tools) {
    World w(false, true);
    FakeRun run;
    run.user_ = "alice";
    const auto* save = w.agent->find("memory_save");
    CHECK(save->needs_approval_fn(run));   // auto_memory off: the user approves each save
    CHECK_EQ(call(w, "memory_save", Json::object({{"text", "likes tea"}}), run).find("Saved to personal memory as ["), 0u);
    CHECK_EQ(call(w, "memory_save", Json::object({{"text", "password: hunter22"}}), run).find("Not saved: "), 0u);
    CHECK(call(w, "memory_search", Json::object({{"query", "tea"}}), run).find("likes tea") != std::string::npos);
    CHECK_EQ(call(w, "memory_search", Json::object({{"query", "coffee"}}), run), std::string("No saved memories match."));
    FakeRun bob;
    bob.user_ = "bob";
    CHECK_EQ(call(w, "memory_search", Json::object({{"query", "tea"}}), bob), std::string("No saved memories match."));
    auto rows = list_memory(w.svc().db(), "alice");
    REQUIRE(rows.has_value() && rows->size() == 1);
    const auto id = (*rows)[0]["id"].int_or(0);
    CHECK_EQ(call(w, "memory_delete", Json::object({{"id", id}}), bob), std::string("No such memory in this chat's scope."));
    CHECK_EQ(call(w, "memory_delete", Json::object({{"id", id}}), run), std::string("Deleted."));
    REQUIRE(set_prefs(w.svc().db(), "alice", *Json::parse(R"({"auto_memory":true})")).has_value());
    CHECK(!save->needs_approval_fn(run));
    CHECK_EQ(call(w, "load_skill", Json::object({{"name", "code-review"}}), run).find("# Skill: code-review"), 0u);
    CHECK_EQ(call(w, "load_skill", Json::object({{"name", "nope"}}), run), std::string("No skill called 'nope'."));
}

TEST(ws_agent_hook_adapters) {
#if ASTRALA_WINDOWS
    std::fputs("  SKIPPED ws_agent_hook_adapters: hooks run /bin/sh scripts (not on Windows)\n", stderr);
    return;
#endif
    World w(false, true);
    const fs::path dir = w.scratch() / "agent-hooks";
    const std::string rec = wstest::write_script(dir, "rec.sh", std::format("cat >> \"{}\"\necho >> \"{}\"\n", (dir / "log").string(), (dir / "log").string()));
    const std::string deny = wstest::write_script(dir, "deny.sh", "echo no writes >&2\nexit 2\n");
    REQUIRE(set_hooks(w.svc().db(), *Json::parse(std::format(R"([
        {{"event":"pre_tool","command":["{}"],"matcher":"write_*"}},
        {{"event":"post_tool","command":["{}"]}},
        {{"event":"session_start","command":["{}"]}},
        {{"event":"session_stop","command":["{}"]}}])", deny, rec, rec, rec))).has_value());
    FakeRun run;
    run.user_ = "";
    CHECK_EQ(w.agent->pre[0](run, "write_file", Json::object({{"api_key", "sk-secret"}, {"path", "a"}})).value_or(""), std::string("no writes"));
    CHECK(!w.agent->pre[0](run, "read_file", Json::object()).has_value());
    CHECK(!w.agent->post[0](run, "read_file", Json::object({{"token", "abc"}}), app::ToolResult{"file text", Json(), false}).has_value());
    w.agent->start[0](run);
    FakeRun sub;
    sub.user_ = "";
    sub.depth_ = 1;
    w.agent->start[0](sub);   // sub-agents do not fire session hooks
    w.agent->stop[0](run);
    const std::string log = wstest::read_file(dir / "log");
    CHECK(log.find("\"result\": \"file text\"") != std::string::npos);
    CHECK(log.find("abc") == std::string::npos);   // arguments are redacted before a hook sees them
    CHECK(log.find("\"event\": \"session_start\"") != std::string::npos && log.find("\"event\": \"session_stop\"") != std::string::npos);
    std::size_t starts = 0;
    for (std::size_t at = 0; (at = log.find("session_start", at)) != std::string::npos; ++at) ++starts;
    CHECK_EQ(starts, 1u);
    // A published agent's conversation never runs the administrator's hooks.
    FakeRun published;
    published.user_ = "";
    published.channel_ = Json::object({{"kind", "web"}});
    CHECK(!w.agent->pre[0](published, "write_file", Json::object()).has_value());
    auto audit = w.svc().db().query("SELECT tool, decision FROM audit_log WHERE source='hook' ORDER BY id", {});
    REQUIRE(audit.has_value());
    CHECK(audit->size() == 4);
}
