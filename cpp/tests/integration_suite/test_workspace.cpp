// Port of tests/integration/test_workspace.py (slice I6).
// Workspace feature on a server-mode harness with the fake provider: projects, memory, skills, commands and hooks
// over HTTP, with per-account isolation (user A cannot read or change user B's objects) and the admin-only parts
// (working directory, hooks). One chat through the agent loop shows the memory tool scoped to the account.
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "i5_util.hpp"
#include "programs.hpp"

using namespace astrala::kit;
using namespace i5;

namespace {

struct World {
    Fakes fakes;
    std::unique_ptr<ServerMode> sm;
    stdfs::path tmp;
    Json project;
    ~World() {
        if (sm) sm->stop();
        fakes.shutdown();
    }
};

World& W() {
    return fixture<World>("W", [] {
        auto w = std::make_shared<World>();
        w->fakes = start_fakes();
        w->sm = std::make_unique<ServerMode>("workspace-server", w->fakes.ports);
        w->sm->start();
        w->tmp = run_dir("workspace-proj");   // tmp_path_factory.mktemp("workspace-proj")
        return w;
    });
}

void le16(std::string& s, unsigned v) {
    s.push_back(static_cast<char>(v & 0xFF));
    s.push_back(static_cast<char>((v >> 8) & 0xFF));
}
void le32(std::string& s, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
// zipfile.ZipFile(buf, "w").writestr(name, data) for one stored entry.
std::string zip_one(std::string_view name, std::string_view data) {
    const std::uint32_t crc = crc32(data);
    const auto n = static_cast<std::uint32_t>(data.size());
    std::string z;
    le32(z, 0x04034b50);
    le16(z, 20); le16(z, 0); le16(z, 0); le16(z, 0); le16(z, 0x21);
    le32(z, crc); le32(z, n); le32(z, n);
    le16(z, static_cast<unsigned>(name.size())); le16(z, 0);
    z.append(name);
    z.append(data);
    const auto cd_at = static_cast<std::uint32_t>(z.size());
    std::string cd;
    le32(cd, 0x02014b50);
    le16(cd, 20); le16(cd, 20); le16(cd, 0); le16(cd, 0); le16(cd, 0); le16(cd, 0x21);
    le32(cd, crc); le32(cd, n); le32(cd, n);
    le16(cd, static_cast<unsigned>(name.size())); le16(cd, 0); le16(cd, 0); le16(cd, 0); le16(cd, 0);
    le32(cd, 0x81A40000u); le32(cd, 0);
    cd.append(name);
    z += cd;
    le32(z, 0x06054b50);
    le16(z, 0); le16(z, 0); le16(z, 1); le16(z, 1);
    le32(z, static_cast<std::uint32_t>(cd.size())); le32(z, cd_at);
    le16(z, 0);
    return z;
}

TEST(test_feature_loaded) {
    auto& w = W();
    auto st = w.sm->user_a->r("GET", "/api/workspace/status");
    ASSERT_MSG(st.status_code == 200, st.text);
    PY_ASSERT(key(key(st.json(), "seams"), "tools") == Json(true) && key(st.json(), "host") == Json(false));
    PY_ASSERT(key(w.sm->admin->r("GET", "/api/workspace/status").json(), "host") == Json(true));
    PY_ASSERT(status_in(w.sm->anon->r("GET", "/api/workspace/projects").status_code, {401, 403}));
}

TEST(test_projects_isolation_and_working_directory) {
    auto& w = W();
    auto& a = *w.sm->user_a;
    auto& b = *w.sm->user_b;
    auto& admin = *w.sm->admin;
    const std::string tmp = w.tmp.string();
    auto r = a.r("POST", "/api/workspace/projects", J(R"({"name": "Garden", "icon": "yard", "color": "#2e7d32", "instructions": "Be brief.",
                                                         "default_mode": "plan"})"));
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json p = r.json();
    const std::string pid = to_text(key(p, "id"));
    PY_ASSERT(!p.contains("user_id") && key(p, "cwd") == Json(""));
    PY_ASSERT(a.r("POST", "/api/workspace/projects", J(R"({"name": ""})")).status_code == 400);
    PY_ASSERT(a.r("POST", "/api/workspace/projects", obj({{"name", Json("x")}, {"cwd", Json(tmp)}})).status_code == 403);
    PY_ASSERT(a.r("PUT", "/api/workspace/projects/" + pid, obj({{"cwd", Json(tmp)}})).status_code == 403);
    PY_ASSERT(a.r("POST", "/api/workspace/projects", J(R"({"name": "x", "knowledge": [{"agent_id": "nope", "kb_id": "nope"}]})")).status_code ==
              400);
    PY_ASSERT(pluck(key(a.r("GET", "/api/workspace/projects").json(), "projects"), "id") == arr({p["id"]}));
    PY_ASSERT(key(b.r("GET", "/api/workspace/projects").json(), "projects") == J("[]"));
    for (const auto& [method, body] : std::vector<std::pair<std::string, std::optional<Json>>>{
             {"GET", std::nullopt}, {"PUT", J(R"({"name": "mine"})")}, {"DELETE", std::nullopt}})
        PY_ASSERT(b.r(method, "/api/workspace/projects/" + pid, body).status_code == 404);
    PY_ASSERT(admin.r("GET", "/api/workspace/projects/" + pid).status_code == 404);   // per account, admins included
    PY_ASSERT(key(a.r("PUT", "/api/workspace/projects/" + pid, J(R"({"description": "Veg patch"})")).json(), "description") ==
              Json("Veg patch"));
    // admin: working directory validated through the path guards
    auto ap = admin.r("POST", "/api/workspace/projects", obj({{"name", Json("Repo")}, {"cwd", Json(tmp)}}));
    ASSERT_MSG(ap.status_code == 200, ap.text);
    PY_ASSERT(key(ap.json(), "cwd") == Json(stdfs::canonical(w.tmp).string()));
    const std::string apid = to_text(key(ap.json(), "id"));
    PY_ASSERT(admin.r("PUT", "/api/workspace/projects/" + apid, obj({{"cwd", Json(w.sm->data.string())}})).status_code == 400);
    PY_ASSERT(admin.r("PUT", "/api/workspace/projects/" + apid, J(R"({"cwd": "relative"})")).status_code == 400);
    // chats: attach only your own; delete keeps the chat
    (void)a.chat(user_msg("hello"), obj({{"model", Json(FAKE)}, {"session_id", Json("ws-a-chat1")}}));
    PY_ASSERT(b.r("PUT", "/api/workspace/projects/" + pid + "/chats/ws-a-chat1").status_code == 404);
    const Json bp = b.r("POST", "/api/workspace/projects", J(R"({"name": "B's"})")).json();
    PY_ASSERT(b.r("PUT", "/api/workspace/projects/" + to_text(key(bp, "id")) + "/chats/ws-a-chat1").status_code == 404);
    PY_ASSERT(a.r("PUT", "/api/workspace/projects/" + pid + "/chats/ws-a-chat1").status_code == 200);
    const Json got = a.r("GET", "/api/workspace/projects/" + pid).json();
    PY_ASSERT(pluck(key(got, "chat_list"), "id") == J(R"(["ws-a-chat1"])"));
    PY_ASSERT(key(a.r("GET", "/api/workspace/chat-projects").json(), "map") == obj({{"ws-a-chat1", p["id"]}}));
    PY_ASSERT(key(b.r("GET", "/api/workspace/chat-projects").json(), "map") == J("{}"));
    w.project = p["id"];
}

TEST(test_memory_routes_and_isolation) {
    auto& w = W();
    auto& a = *w.sm->user_a;
    auto& b = *w.sm->user_b;
    const std::string proj = to_text(w.project);
    auto m = a.r("POST", "/api/workspace/memory", J(R"({"text": "Prefers tomatoes over peppers"})"));
    ASSERT_MSG(m.status_code == 200, m.text);
    const Json mid = key(m.json(), "id");
    const std::string mids = to_text(mid);
    PY_ASSERT(a.r("POST", "/api/workspace/memory", J(R"({"text": "my api key = sk-abcdefghijklmnopqrstuvwx"})")).status_code == 400);
    PY_ASSERT(a.r("POST", "/api/workspace/memory", obj({{"text", Json(std::string(1001, 'x'))}})).status_code == 400);
    auto pm = a.r("POST", "/api/workspace/memory", obj({{"text", Json("Beds are 1.2 m wide")}, {"project_id", w.project}}));
    PY_ASSERT(pm.status_code == 200 && key(pm.json(), "project_id") == w.project);
    PY_ASSERT(b.r("POST", "/api/workspace/memory", obj({{"text", Json("sneaky")}, {"project_id", w.project}})).status_code == 404);
    PY_ASSERT(pluck(key(a.r("GET", "/api/workspace/memory").json(), "memories"), "id") == arr({mid}));
    PY_ASSERT(key(a.r("GET", "/api/workspace/memory", std::nullopt, {.params = {{"all", "1"}}}).json(), "memories").size() == 2);
    PY_ASSERT(key(nth(key(a.r("GET", "/api/workspace/memory", std::nullopt, {.params = {{"q", "tomato"}}}).json(), "memories"), 0), "id") ==
              mid);
    PY_ASSERT(key(b.r("GET", "/api/workspace/memory", std::nullopt, {.params = {{"all", "1"}}}).json(), "memories") == J("[]"));
    PY_ASSERT(b.r("GET", "/api/workspace/memory", std::nullopt, {.params = {{"project", proj}}}).status_code == 404);
    PY_ASSERT(b.r("PUT", "/api/workspace/memory/" + mids, J(R"({"text": "changed"})")).status_code == 404);
    PY_ASSERT(b.r("DELETE", "/api/workspace/memory/" + mids).status_code == 404);
    PY_ASSERT(key(a.r("PUT", "/api/workspace/memory/" + mids, J(R"({"text": "Prefers cherry tomatoes"})")).json(), "text") ==
              Json("Prefers cherry tomatoes"));
    auto exp = a.r("GET", "/api/workspace/memory/export", std::nullopt, {.params = {{"format", "md"}}});
    PY_ASSERT(exp.status_code == 200 && has(exp.text, "cherry tomatoes") && has(exp.text, "project Garden"));
    PY_ASSERT(!has(b.r("GET", "/api/workspace/memory/export").text, "cherry"));
    PY_ASSERT(key(a.r("PUT", "/api/workspace/prefs", J(R"({"auto_memory": true})")).json(), "auto_memory") == Json(true));
    PY_ASSERT(key(b.r("GET", "/api/workspace/prefs").json(), "auto_memory") == Json(false));
    PY_ASSERT(a.r("PUT", "/api/workspace/prefs", J(R"({"auto_memory": "yes"})")).status_code == 400);
    (void)b.r("POST", "/api/workspace/memory", J(R"({"text": "B's own fact"})"));
    PY_ASSERT(key(a.r("POST", "/api/workspace/memory/clear", obj({{"project_id", w.project}})).json(), "deleted") == Json(1));
    PY_ASSERT(key(b.r("GET", "/api/workspace/memory").json(), "memories").size() == 1);
}

// An org agent whose only tool is memory_search: each account's chat sees only its own memories.
TEST(test_memory_tool_in_a_chat_is_per_account) {
    auto& w = W();
    auto& a = *w.sm->user_a;
    auto& b = *w.sm->user_b;
    auto o = w.sm->builder->r("POST", "/api/agents",
                              J(R"({"name": "Rememberer", "instructions": "x", "visibility": "org", "tools": ["memory_search"]})"));
    ASSERT_MSG(o.status_code == 200, o.text);
    const Json oid = key(o.json(), "id");
    auto ra = a.chat(user_msg("what do you know"), obj({{"agent_id", oid}, {"model", Json(FAKE)}, {"session_id", Json("ws-a-mem")}}));
    auto rb = b.chat(user_msg("what do you know"), obj({{"agent_id", oid}, {"model", Json(FAKE)}, {"session_id", Json("ws-b-mem")}}));
    auto join = [](const std::vector<Json>& results) {
        std::string t;
        for (std::size_t i = 0; i < results.size(); ++i) t += (i ? " " : "") + content_of(results[i]);
        return t;
    };
    const std::string ta = join(ra.results), tb = join(rb.results);
    ASSERT_MSG(has(ta, "cherry tomatoes") && !has(ta, "B's own fact"), ta);
    ASSERT_MSG(has(tb, "B's own fact") && !has(tb, "cherry"), tb);
}

TEST(test_skills_and_commands) {
    auto& w = W();
    auto& a = *w.sm->user_a;
    auto& b = *w.sm->user_b;
    const std::string proj = to_text(w.project);
    auto s = a.r("POST", "/api/workspace/skills", J(R"({"text": "---\nname: pruning\ndescription: How to prune roses\n---\nCut above a bud."})"));
    ASSERT_MSG(s.status_code == 200, s.text);
    const std::string sid = to_text(key(s.json(), "id"));
    PY_ASSERT(a.r("POST", "/api/workspace/skills", J(R"({"text": "---\nname: x\n---\nno description"})")).status_code == 400);
    const Json lst = a.r("GET", "/api/workspace/skills").json();
    bool builtin = false;
    for (const auto& x : key(lst, "builtin").items())
        if (x["name"] == Json("code-review")) builtin = true;
    PY_ASSERT(pluck(key(lst, "skills"), "name") == J(R"(["pruning"])") && builtin);
    PY_ASSERT(key(b.r("GET", "/api/workspace/skills").json(), "skills") == J("[]"));
    PY_ASSERT(b.r("PUT", "/api/workspace/skills/" + sid, J(R"({"enabled": false})")).status_code == 404);
    PY_ASSERT(b.r("DELETE", "/api/workspace/skills/" + sid).status_code == 404);
    PY_ASSERT(key(a.r("PUT", "/api/workspace/skills/" + sid, J(R"({"enabled": false})")).json(), "enabled") == Json(false));
    const std::string zip = zip_one("compost/SKILL.md", "---\nname: compost\ndescription: Compost ratios\n---\nThree parts brown.");
    auto imp = a.r("POST", "/api/workspace/skills/import", std::nullopt,
                   {.content = zip, .params = {{"name", "compost.zip"}, {"project", proj}}, .headers = {{"Content-Type", "application/zip"}}});
    ASSERT_MSG(imp.status_code == 200, imp.text);
    PY_ASSERT(key(imp.json(), "project_id") == w.project);
    PY_ASSERT(b.r("POST", "/api/workspace/skills/import", std::nullopt,
                  {.content = "---\nname: y\ndescription: d\n---\nb", .params = {{"project", proj}}})
                  .status_code == 404);
    // commands
    auto c = a.r("POST", "/api/workspace/commands", J(R"({"name": "water", "description": "Watering plan", "arguments": ["plant", "days"],
                                                         "body": "Plan watering for $plant over $days days. Notes: $ARGUMENTS"})"));
    ASSERT_MSG(c.status_code == 200, c.text);
    PY_ASSERT(a.r("POST", "/api/workspace/commands", J(R"({"name": "help", "body": "x"})")).status_code == 400);
    PY_ASSERT(a.r("POST", "/api/workspace/commands", J(R"({"name": "water", "body": "dup"})")).status_code == 400);
    auto ex = a.r("POST", "/api/workspace/commands/expand", J(R"({"name": "water", "arguments": "basil days=3"})"));
    PY_ASSERT(ex.status_code == 200 && key(ex.json(), "text") == Json("Plan watering for basil over 3 days. Notes: basil days=3"));
    PY_ASSERT(b.r("POST", "/api/workspace/commands/expand", J(R"({"name": "water", "arguments": ""})")).status_code == 404);
    PY_ASSERT(pluck(key(a.r("GET", "/api/workspace/commands").json(), "commands"), "name") == J(R"(["water"])"));
    PY_ASSERT(key(b.r("GET", "/api/workspace/commands").json(), "commands") == J("[]"));
    const std::string cid = to_text(key(c.json(), "id"));
    PY_ASSERT(b.r("PUT", "/api/workspace/commands/" + cid, J(R"({"body": "x"})")).status_code == 404);
    PY_ASSERT(b.r("DELETE", "/api/workspace/commands/" + cid).status_code == 404);
    PY_ASSERT(key(a.r("PUT", "/api/workspace/commands/" + cid, J(R"({"description": "Water"})")).json(), "description") == Json("Water"));
    PY_ASSERT(a.r("DELETE", "/api/workspace/commands/" + cid).status_code == 200);
}

TEST(test_hooks_admin_only_and_audited) {
    auto& w = W();
    auto& admin = *w.sm->admin;
    const Json hooks = J(astrala::testing::hook_json(R"([{"event": "pre_tool", "command": ["/usr/bin/true"], "matcher": "run_command"}])"));
    for (Api* who : {w.sm->user_a.get(), w.sm->builder.get()}) {
        PY_ASSERT(who->r("GET", "/api/workspace/hooks").status_code == 403);
        PY_ASSERT(who->r("PUT", "/api/workspace/hooks", obj({{"hooks", hooks}})).status_code == 403);
        PY_ASSERT(who->r("POST", "/api/workspace/hooks/test", J(R"({"id": "x"})")).status_code == 403);
    }
    PY_ASSERT(admin.r("PUT", "/api/workspace/hooks", J(R"({"hooks": [{"event": "pre_tool", "command": "true"}]})")).status_code == 400);
    auto r = admin.r("PUT", "/api/workspace/hooks", obj({{"hooks", hooks}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json hid = key(nth(key(r.json(), "hooks"), 0), "id");
    auto t = admin.r("POST", "/api/workspace/hooks/test", obj({{"id", hid}}));
    PY_ASSERT(t.status_code == 200 && key(t.json(), "code") == Json(0) && key(t.json(), "timed_out") == Json(false));
    const Json rows = key(admin.r("GET", "/api/audit", std::nullopt, {.params = {{"tool", "hook:pre_tool"}}}).json(), "rows");
    PY_ASSERT(rows.truthy() && key(nth(rows, 0), "source") == Json("hook") && has(to_text(key(rows[0], "arguments")), astrala::testing::hook_json("/usr/bin/true")));
    PY_ASSERT(key(admin.r("PUT", "/api/workspace/hooks", J(R"({"hooks": []})")).json(), "hooks") == J("[]"));
}

TEST(test_delete_project_keeps_chats) {
    auto& w = W();
    auto& a = *w.sm->user_a;
    const std::string proj = to_text(w.project);
    PY_ASSERT(a.r("DELETE", "/api/workspace/projects/" + proj).status_code == 200);
    PY_ASSERT(a.r("GET", "/api/chats/ws-a-chat1").status_code == 200);
    PY_ASSERT(key(a.r("GET", "/api/workspace/chat-projects").json(), "map") == J("{}"));
    PY_ASSERT(a.r("GET", "/api/workspace/projects/" + proj).status_code == 404);
}

}   // namespace

KIT_MAIN
