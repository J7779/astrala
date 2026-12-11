// Port of tests/integration/test_studiotest_server.py (slice I5).
// studiotest on a server-mode harness with real accounts and the fake model backends: the traced test pane (kept out
// of the agent's chats and metrics), suites run against the draft and a published version with history and diffs,
// guardrails enforced on the web-key API and recorded, templates, solutions export / preview / import, environments
// (promote, roll back, variables) and insights; isolation between builders and the role floor.
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "i5_util.hpp"

using namespace astrala::kit;
using namespace i5;

namespace {

constexpr std::string_view REPLY = "Hello from fake-native on ollama.";

struct World {
    Fakes fakes;
    std::unique_ptr<ServerMode> sm;
    Api* b = nullptr;
    Json agent;
    ~World() {
        if (sm) sm->stop();
        fakes.shutdown();
    }
    std::string aid() const { return to_text(agent["id"]); }
};

World& W() {
    return fixture<World>("W", [] {
        auto w = std::make_shared<World>();
        w->fakes = start_fakes();
        w->sm = std::make_unique<ServerMode>("studiotest-int", w->fakes.ports);
        w->sm->start();
        w->b = w->sm->builder.get();
        auto r = w->b->r("POST", "/api/agents", obj({{"name", Json("Shop Helper")}, {"model", Json(FAKE)}, {"tools_enabled", Json(false)},
                                                     {"instructions", Json("Be brief.")}}));
        ASSERT_MSG(status_in(r.status_code, {200, 201}), r.text);
        w->agent = r.json();
        return w;
    });
}

std::string strip(std::string_view s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string_view::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(b, e - b + 1));
}

std::vector<Json> pane(World& w, std::string_view text, const Json& body = Json::object()) {
    auto r = w.b->r("POST", "/api/studiotest/agents/" + w.aid() + "/chat",
                    merged(obj({{"messages", user_msg(text)}}), body));
    ASSERT_MSG(r.status_code == 200, r.text);
    return sse_events(r.text);
}

Json wait_run(Api& api, const Json& rid, double timeout = 60) {
    const double t0 = now_s();
    while (now_s() - t0 < timeout) {
        Json r = api.r("GET", "/api/studiotest/runs/" + to_text(rid)).json();
        if (key(r, "status") != Json("running")) return r;
        sleep_s(0.3);
    }
    fail("AssertionError: run did not finish");
}

const Json& trace_of(const std::vector<Json>& events) {
    for (const auto& e : events)
        if (e["type"] == Json("trace")) return key(e, "trace");
    fail("StopIteration: no trace event");
}

std::string texts(const std::vector<Json>& events) {
    std::string t;
    for (const auto& e : events)
        if (e["type"] == Json("text") && e["text"].is_string()) t += e["text"].str();
    return t;
}

const Json& env_of(const Json& st, std::string_view env) {
    for (const auto& e : key(st, "environments").items())
        if (e["env"] == Json(env)) return e;
    fail("StopIteration: no environment " + std::string(env));
}

TEST(test_test_pane_traces_and_stays_out_of_chats_and_metrics) {
    auto& w = W();
    const auto events = pane(w, "hi there");
    PY_ASSERT(strip(texts(events)) == REPLY);
    const Json& trace = trace_of(events);
    PY_ASSERT(key(trace, "model") == Json(FAKE) && key(key(trace, "tokens"), "total").double_or(0) > 0 &&
              key(trace, "test_session") == Json(true));
    PY_ASSERT(key(trace, "system_prompt").str().starts_with("Be brief.") && key(trace, "target") == Json("draft") &&
              key(trace, "environment") == Json("dev"));
    PY_ASSERT(key(events.back(), "type") == Json("done"));
    const Json chats = w.b->r("GET", "/api/chats").json();
    const Json list = chats.is_object() ? chats["chats"] : chats;
    bool seen = false;
    for (const auto& c : list.items())
        if (has(c.dump(), "hi there")) seen = true;
    PY_ASSERT(!seen);
    auto summary = w.b->r("GET", "/api/analytics/summary?agent=" + w.aid());
    if (summary.status_code == 200) PY_ASSERT(summary.json()["totals"]["replies"].int_or(0) == 0);
}

TEST(test_suite_against_draft_and_published_version_with_history) {
    auto& w = W();
    const std::string aid = w.aid();
    auto suite = w.b->r("POST", "/api/studiotest/agents/" + aid + "/suites", J(R"x({"name": "Basics", "cases": [
        {"name": "greets", "turns": [{"user": "hello", "expect": [{"kind": "contains", "value": "hello from"},
                                                                  {"kind": "regex", "value": "fake-\\w+"}]},
                                     {"user": "again", "expect": [{"kind": "not_contains", "value": "error"}]}]},
        {"name": "fails", "turns": [{"user": "x", "expect": [{"kind": "contains", "value": "goodbye"}]}]}]})x"));
    ASSERT_MSG(suite.status_code == 200, suite.text);
    const std::string sid = to_text(key(suite.json(), "id"));
    const Json first =
        wait_run(*w.b, key(w.b->r("POST", "/api/studiotest/suites/" + sid + "/run", J(R"({"target": "draft"})")).json(), "run_id"));
    ASSERT_MSG(key(first, "status") == Json("done") && key(first, "passed") == Json(1) && key(first, "failed") == Json(1), first.dump());
    PY_ASSERT(strip(key(nth(key(nth(key(first, "results"), 0), "turns"), 1), "reply").str()) == REPLY);
    PY_ASSERT(str_set(Json([&] {
                  Json v = Json::array();
                  for (const auto& [_, d] : key(first, "diff").members()) v.push_back(d);
                  return v;
              }()),
                      "status") == std::set<std::string>{"new"});
    PY_ASSERT(w.b->r("POST", "/api/publish/" + aid + "/publish", J(R"({"note": "v1"})")).status_code == 200);
    const Json second =
        wait_run(*w.b, key(w.b->r("POST", "/api/studiotest/suites/" + sid + "/run", J(R"({"target": "version:1"})")).json(), "run_id"));
    const std::string case_id = to_text(key(nth(key(first, "results"), 0), "case_id"));
    PY_ASSERT(key(second, "target") == Json("version 1") && key(key(key(second, "diff"), case_id), "status") == Json("same-pass"));
    PY_ASSERT(key(w.b->r("GET", "/api/studiotest/suites/" + sid + "/runs").json(), "runs").size() == 2);
    PY_ASSERT(w.b->r("POST", "/api/studiotest/suites/" + sid + "/run", J(R"({"target": "version:99"})")).status_code == 404);
    auto exported = w.b->r("GET", "/api/studiotest/suites/" + sid + "/export");
    PY_ASSERT(exported.status_code == 200 && has(exported.headers.value("content-disposition"), "attachment"));
    auto imp = w.b->r("POST", "/api/studiotest/agents/" + aid + "/suites/import", exported.json());
    PY_ASSERT(imp.status_code == 200 && key(imp.json(), "cases").size() == 2);
    const Json cs = key(w.b->r("POST", "/api/studiotest/agents/" + aid + "/cases/from-chat",
                               obj({{"messages", user_msg("save me")}, {"suite_id", key(suite.json(), "id")}}))
                            .json(),
                        "case");
    bool any = false;
    for (const auto& c : key(w.b->r("GET", "/api/studiotest/suites/" + sid).json(), "cases").items())
        if (c["id"] == cs["id"]) any = true;
    PY_ASSERT(any);
}

TEST(test_guardrails_on_the_web_key_api_and_recorded) {
    auto& w = W();
    const std::string aid = w.aid();
    auto bad = w.b->r("PUT", "/api/studiotest/agents/" + aid + "/guardrails",
                      J(R"x({"config": {"enabled": true, "blocked": {"patterns": ["(a+)+"]}}})x"));
    PY_ASSERT(bad.status_code == 400);
    auto ok = w.b->r("PUT", "/api/studiotest/agents/" + aid + "/guardrails", J(R"({"config": {
        "enabled": true, "blocked": {"phrases": ["secret plan"], "refusal": "I cannot discuss that."},
        "pii": {"output": "redact"}, "output": {"forbid_patterns": ["fake-native"], "action": "block", "message": "Withheld by policy."}}})"));
    ASSERT_MSG(ok.status_code == 200, ok.text);
    (void)w.b->r("POST", "/api/publish/" + aid + "/publish", J(R"({"note": "v2"})"));
    auto made = w.b->r("POST", "/api/publish/" + aid + "/keys", J(R"({"name": "api"})"));
    ASSERT_MSG(made.status_code == 201, made.text);
    const auto H = bearer(key(made.json(), "secret").str());
    auto r = w.sm->anon->r("POST", "/api/pub/chat", J(R"({"message": "tell me the secret plan", "stream": false, "user": "eu-1"})"),
                           {.headers = H});
    PY_ASSERT(r.status_code == 200 && has(r.text, "I cannot discuss that.") && !has(r.text, "Hello from"));
    r = w.sm->anon->r("POST", "/api/pub/chat", J(R"({"message": "hi", "stream": false, "user": "eu-1"})"), {.headers = H});
    PY_ASSERT(r.status_code == 200 && has(r.text, "Withheld by policy.") && !has(r.text, "fake-native"));
    const Json events = w.b->r("GET", "/api/studiotest/agents/" + aid + "/guardrails/events").json();
    std::set<std::pair<std::string, std::string>> kinds;
    for (const auto& c : key(events, "counts").items()) kinds.emplace(key(c, "kind").str(), key(c, "action").str());
    PY_ASSERT(kinds.contains({"blocked", "block"}) && kinds.contains({"output_pattern", "block"}));
    bool all_channel = true;
    for (const auto& x : key(events, "recent").items())
        if (!key(x, "channel").truthy()) all_channel = false;
    PY_ASSERT(all_channel);
    // the test pane sees the same guardrails, in the trace, and they count as test events
    const auto pev = pane(w, "the secret plan please");
    const Json& tr = trace_of(pev);
    PY_ASSERT(key(nth(key(tr, "guardrails"), 0), "kind") == Json("blocked"));
    PY_ASSERT(key(w.b->r("GET", "/api/studiotest/agents/" + aid + "/guardrails/events").json(), "total") == key(events, "total"));
    const Json chk = w.b->r("POST", "/api/studiotest/agents/" + aid + "/guardrails/check", J(R"({"text": "mail a@b.example"})")).json();
    PY_ASSERT(key(key(chk, "output"), "text") == Json("mail [REDACTED:email]"));
    const Json insights = w.b->r("GET", "/api/studiotest/agents/" + aid + "/insights").json();
    bool gap = false;
    for (const auto& g : key(insights, "gaps").items())
        if (g["reason"] == Json("guardrail_refusal") && has(key(g, "question").str(), "secret plan")) gap = true;
    PY_ASSERT(gap);
    (void)w.b->r("PUT", "/api/studiotest/agents/" + aid + "/guardrails", J(R"({"config": {"enabled": false}})"));
}

TEST(test_environments_promote_rollback_and_variables) {
    auto& w = W();
    const std::string base = "/api/studiotest/agents/" + w.aid() + "/environments/";
    Json st = w.b->r("POST", base + "test/promote", J(R"({"version": 1})")).json();
    PY_ASSERT(key(env_of(st, "test"), "version") == Json(1));
    (void)w.b->r("POST", base + "test/promote", J(R"({"version": 2})"));
    st = w.b->r("POST", base + "production/promote", J(R"({"from": "test"})")).json();
    PY_ASSERT(key(st, "live_version") == Json(2));
    st = w.b->r("POST", base + "test/rollback").json();
    PY_ASSERT(key(env_of(st, "test"), "version") == Json(1));
    PY_ASSERT(w.b->r("POST", base + "production/rollback").status_code == 400);
    PY_ASSERT(w.b->r("POST", base + "test/promote", J(R"({"version": 77})")).status_code == 404);
    PY_ASSERT(w.b->r("PUT", base + "test/vars", J(R"({"vars": {"KEY": "sk-abcdefghijklmnopqrstuv"}})")).status_code == 400);
    st = w.b->r("PUT", base + "test/vars", J(R"({"vars": {"COMPANY": "Acme", "CRM": "{{secret:CRM}}"}})")).json();
    PY_ASSERT(key(key(env_of(st, "test"), "vars"), "COMPANY") == Json("Acme"));
    const Json run = w.b->r("POST", "/api/studiotest/agents/" + w.aid() + "/suites", J(R"({"name": "env", "cases": [{"turns": [{"user": "q"}]}]})")).json();
    const Json r = wait_run(*w.b, key(w.b->r("POST", "/api/studiotest/suites/" + to_text(key(run, "id")) + "/run",
                                             J(R"({"target": "env:production"})"))
                                          .json(),
                                      "run_id"));
    PY_ASSERT(key(r, "status") == Json("done") && key(r, "target") == Json("production (version 2)"));
}

TEST(test_templates_and_solutions) {
    auto& w = W();
    auto& bb = *w.sm->builder_b;
    const Json ts = key(w.b->r("GET", "/api/studiotest/templates").json(), "templates");
    PY_ASSERT(ts.size() >= 8);
    const Json made = w.b->r("POST", "/api/studiotest/templates/support-desk/create", Json::object()).json();
    const std::string aid = to_text(key(key(made, "agent"), "id"));
    PY_ASSERT(key(key(made, "agent"), "permission_mode") == Json("ask") && key(made, "notes").truthy());
    PY_ASSERT(key(key(w.b->r("GET", "/api/studiotest/agents/" + aid + "/guardrails").json(), "config"), "enabled") == Json(true));
    PY_ASSERT(key(w.b->r("GET", "/api/studiotest/agents/" + aid + "/suites").json(), "suites").truthy());
    PY_ASSERT(w.b->r("POST", "/api/studiotest/templates/nope/create", Json::object()).status_code == 404);
    const Json sol = w.b->r("GET", "/api/studiotest/agents/" + aid + "/solution").json();
    PY_ASSERT(key(sol, "astrala_solution") == Json(1) && key(sol, "suites").truthy() && key(key(sol, "guardrails"), "enabled").truthy());
    const Json pv = bb.r("POST", "/api/studiotest/solutions/preview", obj({{"solution", sol}})).json();
    PY_ASSERT(key(pv, "conflicts") == J("[]") && key(key(pv, "counts"), "suites") == Json(1));
    PY_ASSERT(to_text(key(nth(key(w.b->r("POST", "/api/studiotest/solutions/preview", obj({{"solution", sol}})).json(), "conflicts"), 0),
                          "id")) == aid);
    auto imp = bb.r("POST", "/api/studiotest/solutions/import", obj({{"solution", sol}, {"on_conflict", Json("new")}}));
    ASSERT_MSG(imp.status_code == 200, imp.text);
    const std::string new_id = to_text(key(key(imp.json(), "agent"), "id"));
    PY_ASSERT(new_id != aid && key(bb.r("GET", "/api/studiotest/agents/" + new_id + "/suites").json(), "suites").truthy());
    PY_ASSERT(w.b->r("GET", "/api/studiotest/agents/" + new_id + "/suites").status_code == 404);
    // replace into someone else's agent: refused
    PY_ASSERT(bb.r("POST", "/api/studiotest/solutions/import",
                   obj({{"solution", sol}, {"on_conflict", Json("replace")}, {"target_id", key(key(made, "agent"), "id")}}))
                  .status_code == 404);
    auto rep = w.b->r("POST", "/api/studiotest/solutions/import",
                      obj({{"solution", sol}, {"on_conflict", Json("replace")}, {"target_id", key(key(made, "agent"), "id")}}));
    PY_ASSERT(rep.status_code == 200 && to_text(key(key(rep.json(), "agent"), "id")) == aid);
}

TEST(test_isolation_and_roles) {
    auto& w = W();
    const std::string aid = w.aid();
    auto& other = *w.sm->builder_b;
    const std::string sid = to_text(key(nth(key(w.b->r("GET", "/api/studiotest/agents/" + aid + "/suites").json(), "suites"), 0), "id"));
    const std::vector<std::pair<std::string, std::string>> routes{
        {"GET", "/api/studiotest/agents/" + aid + "/suites"}, {"GET", "/api/studiotest/suites/" + sid},
        {"PUT", "/api/studiotest/suites/" + sid}, {"DELETE", "/api/studiotest/suites/" + sid},
        {"POST", "/api/studiotest/suites/" + sid + "/run"}, {"GET", "/api/studiotest/agents/" + aid + "/guardrails"},
        {"PUT", "/api/studiotest/agents/" + aid + "/guardrails"}, {"GET", "/api/studiotest/agents/" + aid + "/insights"},
        {"GET", "/api/studiotest/agents/" + aid + "/environments"}, {"GET", "/api/studiotest/agents/" + aid + "/solution"},
        {"POST", "/api/studiotest/agents/" + aid + "/chat"}, {"POST", "/api/studiotest/agents/" + aid + "/environments/test/promote"}};
    const Json body = J(R"({"messages": [{"role": "user", "content": "x"}], "version": 1, "config": {}, "name": "x", "cases": []})");
    for (const auto& [method, path] : routes) {
        auto r = other.r(method, path, body);
        ASSERT_MSG(r.status_code == 404, std::format("{} {} {}", method, path, r.status_code));
    }
    const Json runs = key(w.b->r("GET", "/api/studiotest/suites/" + sid + "/runs").json(), "runs");
    PY_ASSERT(other.r("GET", "/api/studiotest/runs/" + to_text(key(nth(runs, 0), "id"))).status_code == 404);
    for (Api* api : {w.sm->user_a.get(), w.sm->anon.get()}) {
        PY_ASSERT(status_in(api->r("GET", "/api/studiotest/templates").status_code, {401, 403}));
        PY_ASSERT(status_in(api->r("GET", "/api/studiotest/agents/" + aid + "/suites").status_code, {401, 403}));
    }
    PY_ASSERT(w.sm->admin->r("GET", "/api/studiotest/agents/" + aid + "/suites").status_code == 200);
}

// ---------------------------------------------------------------------- agententry: activity-map facts and role rules

std::pair<int, std::vector<Json>> stream_(Api& api, const std::string& path, const Json& body) {
    auto r = api.http().stream("POST", path, {.json = body}, [](std::string_view) { return true; }, {}, true);
    if (r.status_code != 200) return {r.status_code, {}};
    std::vector<Json> out;
    std::istringstream in(r.text);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.starts_with("data: ")) out.push_back(J(std::string_view(line).substr(6)));
    }
    return {200, out};
}

Json wait_indexed(Api& api, const std::string& kb_id, double timeout = 30) {
    const double t0 = now_s();
    Json info;
    while (now_s() - t0 < timeout) {
        info = api.r("GET", "/api/kb/" + kb_id).json();
        if (info["chunks"].truthy() && !(info["job"]["state"] == Json("running"))) return info;
        sleep_s(0.3);
    }
    fail("AssertionError: knowledge base was not indexed: " + info.dump());
}

// The traced run records each knowledge base searched (live kb_search events too), the base and cited flag per
// excerpt, the files a file tool touched and the tool kind. File tools are host tools: admin in server mode.
TEST(test_trace_records_knowledge_bases_files_and_citations) {
    auto& w = W();
    auto& adm = *w.sm->admin;
    const Json a = adm.r("POST", "/api/agents", obj({{"name", Json("Map Agent")}, {"model", Json(FAKE)}, {"instructions", Json("Be brief.")},
                                                     {"tools_enabled", Json(true)}, {"tools", arr({Json("list_directory")})},
                                                     {"permission_mode", Json("ask")}}))
                       .json();
    const std::string aid = to_text(key(a, "id"));
    Json kb = adm.r("POST", "/api/kb/new", J(R"({"name": "Hours KB"})")).json();
    kb.set("retrieval", Json("bm25"));
    auto r = adm.r("PUT", "/api/agents/" + aid, merged(a, obj({{"knowledge", arr({kb})}})));
    ASSERT_MSG(r.status_code == 200, r.text);
    const std::string kid = to_text(key(kb, "id"));
    (void)adm.r("POST", "/api/kb/" + kid + "/sources",
                obj({{"agent_id", a["id"]}, {"kind", Json("text")}, {"title", Json("Opening hours")},
                     {"ref", Json("The shop opening hours are nine to five on weekdays.")}}));
    (void)adm.r("POST", "/api/kb/" + kid + "/index", obj({{"agent_id", a["id"]}}));
    (void)wait_indexed(adm, kid);
    auto [st, events] = stream_(adm, "/api/studiotest/agents/" + aid + "/chat", obj({{"messages", user_msg("what are the opening hours")}}));
    PY_ASSERT(st == 200);
    std::vector<Json> live;
    bool sources = false;
    for (const auto& e : events) {
        if (e["type"] == Json("kb_search")) live.push_back(e);
        if (e["type"] == Json("sources")) sources = true;
    }
    PY_ASSERT(!live.empty() && key(live[0], "kb") == Json("Hours KB") && key(live[0], "query") == Json("what are the opening hours") &&
              key(live[0], "count").int_or(0) >= 1);
    PY_ASSERT(sources);
    const Json& trace = trace_of(events);
    const Json& k = key(trace, "knowledge");
    const Json& s0 = nth(key(k, "searches"), 0);
    PY_ASSERT(key(s0, "kb") == Json("Hours KB") && key(s0, "method") == Json("bm25") && key(s0, "results").truthy());
    PY_ASSERT(key(k, "chunks").truthy() && key(nth(k["chunks"], 0), "kb") == Json("Hours KB") && key(k["chunks"][0], "cited").is_bool());
    Json cited = Json::array();
    for (const auto& c : k["chunks"].items())
        if (key(c, "cited").truthy()) cited.push_back(key(c, "n"));
    PY_ASSERT(key(k, "cited") == cited);
    const Json& tools = key(trace, "tools");
    PY_ASSERT(tools.truthy() && key(nth(tools, 0), "name") == Json("list_directory") && key(tools[0], "kind") == Json("file"));
    const Json& files = key(trace, "files");
    PY_ASSERT(files.truthy() && key(nth(files, 0), "op") == Json("list") && key(files[0], "path") == Json(".") &&
              key(files[0], "call") == key(tools[0], "id"));
}

// An org-visible agent: a user may see and talk to it, but not open its editor data or a traced run (system
// prompt, tool arguments); another builder may not trace it either; the owner may.
TEST(test_role_rules_for_talking_and_traces) {
    auto& w = W();
    auto& b = *w.b;
    const Json o = b.r("POST", "/api/agents", obj({{"name", Json("Shared Desk")}, {"model", Json(FAKE)},
                                                   {"instructions", Json("SECRET-INSTRUCTIONS-42")}, {"visibility", Json("org")},
                                                   {"tools_enabled", Json(false)}}))
                       .json();
    const std::string oid = to_text(key(o, "id"));
    auto& user = *w.sm->user_a;
    bool listed = false;
    for (const auto& x : key(user.r("GET", "/api/agents").json(), "agents").items())
        if (x["id"] == o["id"]) listed = true;
    PY_ASSERT(listed);
    const Json got = user.r("GET", "/api/agents/" + oid).json();
    PY_ASSERT(got["read_only"] == Json(true) && !got.contains("instructions"));
    auto [st, events] = stream_(user, "/api/chat", obj({{"messages", user_msg("hello")}, {"model", Json(FAKE)}, {"agent_id", o["id"]}}));
    PY_ASSERT(st == 200 && !strip(texts(events)).empty());
    auto [st2, _2] = stream_(user, "/api/studiotest/agents/" + oid + "/chat", obj({{"messages", user_msg("hi")}}));
    PY_ASSERT(status_in(st2, {401, 403}));
    auto [st3, _3] = stream_(*w.sm->builder_b, "/api/studiotest/agents/" + oid + "/chat", obj({{"messages", user_msg("hi")}}));
    PY_ASSERT(st3 == 404);
    auto [st4, ev4] = stream_(b, "/api/studiotest/agents/" + oid + "/chat", obj({{"messages", user_msg("hi")}}));
    PY_ASSERT(st4 == 200 && has(key(trace_of(ev4), "system_prompt").str(), "SECRET-INSTRUCTIONS-42"));
    // a user's private agent elsewhere: not even listed
    const Json p = b.r("POST", "/api/agents", obj({{"name", Json("Private Desk")}, {"model", Json(FAKE)}, {"instructions", Json("x")}})).json();
    bool plisted = false;
    for (const auto& x : key(user.r("GET", "/api/agents").json(), "agents").items())
        if (x["id"] == p["id"]) plisted = true;
    PY_ASSERT(!plisted);
}

}   // namespace

KIT_MAIN
