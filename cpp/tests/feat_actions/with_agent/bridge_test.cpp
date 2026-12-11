// call_action and ask_agent on the real agent loop (feat_agent, scripted model; no model is ever loaded), reached only
// through feat_agent::RunBridge: approvals (deny, "always" per action per chat per account, unattended and published
// runs), hand-offs (never wider than the caller's run, other accounts' agents, loop and depth), secrets (never in a
// card, an event, the stored chat, the trace, a log or an upstream error echoed to the model) and the network guard
// on every upstream URL (template substitution, every redirect hop, the pen-test address shapes; zero connection
// attempts). Accounts come from a real feat_auth AuthCore. Python reference: astrala/features/actions.py (_ask,
// tool_call_action, tool_ask_agent), astrala/agent.py Agent._approve, astrala/actions.py guarded_request.
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#include "../accounts.hpp"
#include "astrala/feat_actions/api.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/run_seams.hpp"
#include "feat_agent/fakes.hpp"
#include "netclient/support.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();
const astrala::app::Feature& astrala_feature_actions();

using namespace astrala;
using namespace astrala::agent_test;
namespace fs = std::filesystem;

namespace {

constexpr std::uint16_t kApiPort = 19103;
const std::string kMarker = "MARKER-b41d07-bridge-secret-QWERTY";
const std::string kPublicIp = "93.184.216.34";

// The stored chats (what feat_agent saves for a session).
class Sink final : public feat_agent::SessionSink {
public:
    Result<std::optional<Json>> get(std::string_view id) override {
        std::scoped_lock l(mu);
        auto it = chats.find(std::string(id));
        return it == chats.end() ? std::optional<Json>() : std::optional<Json>(it->second);
    }
    Result<std::optional<std::string>> owner(std::string_view) override { return std::optional<std::string>(); }
    Status put(std::string_view id, const Json& chat) override {
        std::scoped_lock l(mu);
        chats[std::string(id)] = chat;
        return {};
    }
    std::string dump() {
        std::scoped_lock l(mu);
        std::string s;
        for (const auto& [k, v] : chats) s += k + " " + v.dump() + "\n";
        return s;
    }
    Json chat(const std::string& id) {
        std::scoped_lock l(mu);
        auto it = chats.find(id);
        return it == chats.end() ? Json() : it->second;
    }
    std::mutex mu;
    std::map<std::string, Json> chats;
};

// The trace: every model call of every run (the guard's observer sees exactly what is sent).
class TraceGuard final : public feat_agent::RunGuard {
public:
    class Filter final : public feat_agent::RunFilter {
    public:
        explicit Filter(TraceGuard& g) : g_(g) {}
        void on_generate(std::string_view model, const Json& messages, const Json& tools, const Json&) override {
            std::scoped_lock l(g_.mu);
            g_.trace += std::string(model) + " " + messages.dump() + " " + tools.dump() + "\n";
        }

    private:
        TraceGuard& g_;
    };
    Result<std::unique_ptr<feat_agent::RunFilter>> begin(const Json& prepared) override {
        {
            std::scoped_lock l(mu);
            started.push_back(Json::object({{"principal", prepared["_principal"]}, {"channel", prepared["_channel"]},
                                            {"policy", prepared["_policy"]}, {"auto_allow", prepared["auto_allow"]},
                                            {"agent_id", prepared["agent_id"]}}));
        }
        return std::unique_ptr<feat_agent::RunFilter>(std::make_unique<Filter>(*this));
    }
    std::string text() {
        std::scoped_lock l(mu);
        return trace;
    }
    std::vector<Json> runs() {
        std::scoped_lock l(mu);
        return started;
    }
    std::mutex mu;
    std::string trace;
    std::vector<Json> started;   // what each run was started with (principal, channel, policy)
};

app::Principal who(std::string id) { return HeaderAuth::person(id); }

struct Rig {
    Plumbing plumbing{true};
    std::shared_ptr<Sink> sink = std::make_shared<Sink>();
    std::shared_ptr<TraceGuard> guard = std::make_shared<TraceGuard>();
    std::shared_ptr<nt::FakeResolver> resolver = std::make_shared<nt::FakeResolver>();
    nt::Recorder rec;
    std::unique_ptr<nt::RawServer> api;
    std::mutex cmu;
    std::vector<std::string> connects;   // every connection attempt the guard let through (address)
    std::shared_ptr<feat_auth::AuthCore> accounts;
    app::Feature world;
    std::unique_ptr<testing::TestApp> app;

    Rig() {
        rec.respond = [](const nt::SeenRequest& q) {
            const std::string auth = q.headers.contains("authorization") ? q.headers.at("authorization") : std::string();
            if (q.target.starts_with("/fail"))   // an upstream error that echoes the credential back
                return nt::http_response(401, {{"Content-Type", "text/plain"}}, "bad credential: " + auth + " for " + q.target);
            if (q.target == "/redir")
                return nt::http_response(302, {{"Location", "http://169.254.169.254/latest/meta-data/"}}, "");
            if (q.target == "/redir-local")
                return nt::http_response(302, {{"Location", "http://127.0.0.1:19103/inside"}}, "");
            if (q.target == "/hop") return nt::http_response(302, {{"Location", "/hop2"}}, "");
            if (q.target == "/hop2") return nt::http_response(302, {{"Location", "http://localhost:19103/inside"}}, "");
            return nt::http_response(200, {{"Content-Type", "application/json"}},
                                     python_json_dumps(Json::object({{"echo", auth}, {"target", q.target}, {"method", q.method}})));
        };
        api = std::make_unique<nt::RawServer>(kApiPort, rec.handler());
        resolver->set("api.example.com", {kPublicIp});
        resolver->set("rebind.example.com", {"127.0.0.1"});
        resolver->set("mapped.example.com", {"::ffff:169.254.169.254"});
        resolver->set("mixed.example.com", {kPublicIp, "10.0.0.7"});
        world.name = "actions_bridge_world";
        world.order = -1;
        world.install = [this](app::Routes&, app::Services& svc) -> Status {
            auto core = actions_test::provide_accounts(svc, {{"builder_a", "builder"}, {"builder_b", "builder"}, {"admin", "admin"}});
            if (!core) return std::unexpected(core.error());
            accounts = *core;
            if (auto s = svc.provide<feat_agent::SessionSink>(sink); !s) return s;
            if (auto s = svc.provide<feat_agent::RunGuard>(guard); !s) return s;
            auto net = std::make_shared<feat_actions::ActionsNet>();
            net->resolver = resolver;
            net->test.connect_override = [this](const netclient::IpAddress& ip, std::uint16_t) {
                {
                    std::scoped_lock l(cmu);
                    connects.push_back(ip.to_string());
                }
                return std::optional<netclient::Endpoint>(netclient::Endpoint{*netclient::parse_ip("127.0.0.1"), kApiPort});
            };
            return svc.provide<feat_actions::ActionsNet>(net);
        };
        testing::TestAppOptions o;
        o.features = {&astrala_feature_agent(), &plumbing.feature, &world, &astrala_feature_actions()};
        o.mode = "server";
        o.config = Json::object({{"server", Json::object({{"allow_insecure_http", true}})}});
        o.scratch = ASTRALA_APP_SCRATCH;
        o.name = "bridge";
        app = std::make_unique<testing::TestApp>(o);
        if (!app->ok()) std::fprintf(stderr, "TestApp: %s\n", app->error().c_str());
    }
    app::Services& svc() { return app->services(); }
    FakeModels& models() { return *plumbing.models; }
    std::vector<std::string> attempts() {
        std::scoped_lock l(cmu);
        return connects;
    }
    std::size_t upstream(std::string_view method, std::string_view target_prefix) {
        std::size_t n = 0;
        for (const auto& q : rec.all()) n += (q.method == method && q.target.starts_with(target_prefix)) ? 1 : 0;
        return n;
    }

    testing::HttpReply post(std::string_view user, std::string_view t, const Json& b) {
        return app->post(t, python_json_dumps(b), user_header(user));
    }
    testing::HttpReply put(std::string_view user, std::string_view t, const Json& b) {
        return app->put(t, python_json_dumps(b), user_header(user));
    }
    // A stored agent of `user` (feat_agent's studio).
    std::string agent(std::string_view user, Json def) {
        auto a = svc().studio().save(who(std::string(user)), std::move(def));
        REQUIRE(a.has_value());
        return (*a)["id"].str();
    }
    // The user's secret TOKEN (the marker) and a bearer connection to api.example.com.
    std::string connection(std::string_view user) {
        CHECK_EQ(put(user, "/api/actions/secrets/TOKEN", Json::object({{"value", kMarker}})).status, 200);
        auto c = post(user, "/api/actions/connections",
                      Json::object({{"name", "Ex"}, {"base_url", "http://api.example.com"},
                                    {"auth", Json::object({{"type", "bearer"}, {"value", "{{secret:TOKEN}}"}})}}));
        CHECK_EQ(c.status, 200);
        return c.jstr("id");
    }
    void action(std::string_view user, const std::string& agent_id, const std::string& conn, std::string name, std::string method,
                std::string path, Json props = Json::object()) {
        auto a = post(user, "/api/actions/agents/" + agent_id + "/actions",
                      Json::object({{"name", std::move(name)}, {"method", std::move(method)}, {"path", std::move(path)},
                                    {"connection_id", conn}, {"params", Json::object({{"properties", std::move(props)}})}}));
        CHECK_EQ(a.status, 200);
    }
};

Json user_msg(std::string text) { return Json(Json::Array{Json::object({{"role", "user"}, {"content", std::move(text)}})}); }

std::vector<Json> drain(app::RunHandle& h, const std::function<void(const Json&)>& on = {}) {
    std::vector<Json> out;
    for (int i = 0; i < 1200; ++i) {
        auto ev = h.events().pop(std::chrono::milliseconds(50), {});
        if (!ev) continue;
        out.push_back(*ev);
        if (on) on(*ev);
        if ((*ev)["type"] == Json("done")) break;
    }
    return out;
}
std::vector<Json> run(Rig& rig, std::string_view user, Json body, feat_agent::RunOptions o = {},
                      const std::function<void(const Json&)>& on = {}) {
    auto h = feat_agent::start_run(rig.svc(), who(std::string(user)), std::move(body), std::move(o));
    REQUIRE(h.has_value());
    return drain(**h, on);
}
// Answers every card with `decision` as `user`, keeping the cards.
std::function<void(const Json&)> answer(Rig& rig, std::string user, std::string decision, std::vector<Json>* cards) {
    return [&rig, user, decision, cards](const Json& ev) {
        if (ev["type"] != Json("permission")) return;
        cards->push_back(ev);
        CHECK(rig.svc().agent().resolve_permission(ev["id"].str(), decision, who(user), Json()));
    };
}
Json call(std::string action, Json args = Json::object()) { return Json::object({{"action", std::move(action)}, {"arguments", std::move(args)}}); }
std::string dump_all(const std::vector<Json>& evs) {
    std::string s;
    for (const auto& e : evs) s += e.dump() + "\n";
    return s;
}
std::vector<std::string> results(const std::vector<Json>& evs, bool nested = false) {
    std::vector<std::string> out;
    for (const auto& e : of_type(evs, "tool_result"))
        if (e.contains("parent") == nested) out.push_back(e["content"].str());
    return out;
}
std::string slurp_tree(const fs::path& root) {
    std::string out;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec || !it->is_regular_file(ec)) continue;
        std::ifstream f(it->path(), std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        out += ss.str();
    }
    return out;
}

}   // namespace

// ------------------------------------------------------------------------------------------------- approvals

TEST(bridge_deny_sends_nothing_upstream_and_get_runs_without_a_card) {
    Rig rig;
    REQUIRE(rig.app->ok());
    const std::string conn = rig.connection("builder_a");
    const std::string aid = rig.agent("builder_a", Json::object({{"name", "Shop"}, {"permission_mode", "ask"}}));
    rig.action("builder_a", aid, conn, "create", "POST", "/orders", Json::object({{"item", Json::object({{"type", "string"}, {"x-in", "body"}})}}));
    rig.action("builder_a", aid, conn, "list", "GET", "/orders");
    rig.models().script({Turn{{call_ev("c1", "call_action", call("create", Json::object({{"item", "x"}}))), done_ev("tool_calls")}},
                         Turn{{call_ev("c2", "call_action", call("list")), done_ev("tool_calls")}},
                         Turn{{text_ev("ok"), done_ev()}}});
    std::vector<Json> cards;
    auto evs = run(rig, "builder_a", Json::object({{"messages", user_msg("go")}, {"agent_id", aid}, {"session_id", "s-deny"}}), {},
                   answer(rig, "builder_a", "deny", &cards));
    REQUIRE(cards.size() == 1);   // the POST asks; the GET (Python: needs_approval defaults to method != GET) does not
    CHECK_EQ(cards[0]["id"].str(), std::string("c1"));   // the card is on the running call
    CHECK_EQ(cards[0]["name"].str(), std::string("action:create"));
    CHECK_EQ(rig.upstream("POST", "/orders"), std::size_t{0});   // denied: nothing was sent
    CHECK_EQ(rig.upstream("GET", "/orders"), std::size_t{1});
    auto res = results(evs);
    REQUIRE(res.size() == 2);
    CHECK(res[0].starts_with("The call to 'create' was not approved (deny)."));
    CHECK(res[1].find("Bearer ****") != std::string::npos);   // the echoed credential is masked (vault.mask)
    CHECK(dump_all(evs).find(kMarker) == std::string::npos);
}

TEST(bridge_always_is_per_action_per_chat_per_account) {
    Rig rig;
    REQUIRE(rig.app->ok());
    const std::string conn = rig.connection("builder_a");
    const std::string aid = rig.agent("builder_a", Json::object({{"name", "Shop"}, {"permission_mode", "ask"}}));
    rig.action("builder_a", aid, conn, "create", "POST", "/create");
    rig.action("builder_a", aid, conn, "update", "POST", "/update");
    rig.models().script({Turn{{call_ev("c1", "call_action", call("create")), done_ev("tool_calls")}},
                         Turn{{call_ev("c2", "call_action", call("create")), call_ev("c3", "call_action", call("update")), done_ev("tool_calls")}},
                         Turn{{text_ev("ok"), done_ev()}}});
    std::vector<Json> cards;
    (void)run(rig, "builder_a", Json::object({{"messages", user_msg("go")}, {"agent_id", aid}, {"session_id", "chat1"}}), {},
              answer(rig, "builder_a", "always", &cards));
    REQUIRE(cards.size() == 2);   // "always" for create answered c2; update still asked
    CHECK_EQ(cards[0]["id"].str(), std::string("c1"));
    CHECK_EQ(cards[1]["id"].str(), std::string("c3"));
    CHECK_EQ(cards[1]["name"].str(), std::string("action:update"));
    CHECK_EQ(rig.upstream("POST", "/create"), std::size_t{2});
    const Json stored = rig.sink->chat("chat1")["auto_allow"];
    std::set<std::string> names;
    for (const auto& n : stored.items()) names.insert(n.str());
    CHECK(names.contains("action:create") && names.contains("action:update"));
    // Another chat of the same account asks again.
    cards.clear();
    rig.models().script({Turn{{call_ev("d1", "call_action", call("create")), done_ev("tool_calls")}}, Turn{{text_ev("ok"), done_ev()}}});
    (void)run(rig, "builder_a", Json::object({{"messages", user_msg("go")}, {"agent_id", aid}, {"session_id", "chat2"}}), {},
              answer(rig, "builder_a", "deny", &cards));
    CHECK_EQ(cards.size(), std::size_t{1});
    CHECK_EQ(rig.upstream("POST", "/create"), std::size_t{2});
    // Another account with an action of the same name asks too (nothing of builder_a's chat carries over).
    const std::string conn_b = rig.connection("builder_b");
    const std::string bid = rig.agent("builder_b", Json::object({{"name", "Shop B"}, {"permission_mode", "ask"}}));
    rig.action("builder_b", bid, conn_b, "create", "POST", "/create");
    cards.clear();
    rig.models().script({Turn{{call_ev("e1", "call_action", call("create")), done_ev("tool_calls")}}, Turn{{text_ev("ok"), done_ev()}}});
    (void)run(rig, "builder_b", Json::object({{"messages", user_msg("go")}, {"agent_id", bid}, {"session_id", "chat-b"}}), {},
              answer(rig, "builder_b", "deny", &cards));
    CHECK_EQ(cards.size(), std::size_t{1});
    CHECK_EQ(rig.upstream("POST", "/create"), std::size_t{2});
    CHECK(rig.sink->chat("chat2")["auto_allow"].size() == 0);
}

TEST(bridge_unattended_and_published_runs_only_run_preapproved_actions) {
    Rig rig;
    REQUIRE(rig.app->ok());
    const std::string conn = rig.connection("builder_a");
    const std::string aid = rig.agent("builder_a", Json::object({{"name", "Shop"}, {"permission_mode", "ask"}}));
    rig.action("builder_a", aid, conn, "create", "POST", "/create");
    rig.action("builder_a", aid, conn, "update", "POST", "/update");
    // A trigger run (unattended): only the pre-approved action runs; nobody is asked.
    auto t = rig.post("builder_a", "/api/actions/agents/" + aid + "/triggers",
                      Json::object({{"kind", "webhook"}, {"name", "T"}, {"prompt", "go"}, {"preapproved", Json(Json::Array{"create"})}}));
    REQUIRE(t.status == 200);
    rig.models().script({Turn{{call_ev("u1", "call_action", call("create")), call_ev("u2", "call_action", call("update")), done_ev("tool_calls")}},
                         Turn{{text_ev("trigger finished"), done_ev()}}});
    auto fired = rig.post("builder_a", "/api/actions/triggers/" + t.jstr("id") + "/run", Json::object());
    REQUIRE(fired.status == 200);
    bool finished = false;
    for (int i = 0; i < 400 && !finished; ++i) {
        auto r = rig.svc().db().one("SELECT status FROM act_runs WHERE trigger_id=?", {db::Value(t.jstr("id"))});
        finished = r && *r && (**r).text_or("status", "") != "queued" && (**r).text_or("status", "") != "running";
        if (!finished) std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    REQUIRE(finished);
    CHECK_EQ(rig.upstream("POST", "/create"), std::size_t{1});
    CHECK_EQ(rig.upstream("POST", "/update"), std::size_t{0});
    auto dec = rig.svc().db().query("SELECT tool, decision FROM approvals WHERE tool LIKE 'action:%' ORDER BY ts", {});
    REQUIRE(dec.has_value());
    std::map<std::string, std::string> how;
    for (const auto& r : *dec) how[std::string(r.text_or("tool", ""))] = std::string(r.text_or("decision", ""));
    CHECK_EQ(how["action:create"], std::string("preapproved"));
    CHECK_EQ(how["action:update"], std::string("deny"));
    // A published run: the request's auto_allow never approves; only the admin's pre-approved names do; no card.
    auto pub = [&](Json pre) {
        feat_agent::RunOptions o;
        o.kind = "pub";
        o.policy_override = Json::object({{"all", false}, {"names", Json(Json::Array{"call_action"})}, {"no_approval", true}, {"preapproved", std::move(pre)}});
        auto agent = rig.svc().studio().get(aid);
        REQUIRE(agent.has_value());
        o.agent_snapshot = *agent;
        o.channel = Json::object({{"key_id", "k1"}});
        return o;
    };
    std::vector<Json> cards;
    rig.models().script({Turn{{call_ev("p1", "call_action", call("create")), done_ev("tool_calls")}}, Turn{{text_ev("ok"), done_ev()}}});
    auto evs = run(rig, "builder_a", Json::object({{"messages", user_msg("go")}, {"auto_allow", Json(Json::Array{"action:create"})}}), pub(Json::array()),
                   answer(rig, "builder_a", "allow", &cards));
    CHECK(cards.empty());
    CHECK_EQ(rig.upstream("POST", "/create"), std::size_t{1});
    REQUIRE(results(evs).size() == 1);
    CHECK(results(evs)[0].starts_with("The call to 'create' was not approved (deny)."));
    rig.models().script({Turn{{call_ev("p2", "call_action", call("create")), done_ev("tool_calls")}}, Turn{{text_ev("ok"), done_ev()}}});
    evs = run(rig, "builder_a", Json::object({{"messages", user_msg("go")}}), pub(Json(Json::Array{"action:create"})),
              answer(rig, "builder_a", "allow", &cards));
    CHECK(cards.empty());
    CHECK_EQ(rig.upstream("POST", "/create"), std::size_t{2});
}

// ------------------------------------------------------------------------------------------------- hand-offs

TEST(bridge_handoff_never_gets_a_tool_or_action_the_caller_lacks) {
    Rig rig;
    REQUIRE(rig.app->ok());
    const std::string conn = rig.connection("builder_a");
    const std::string boss = rig.agent("builder_a", Json::object({{"name", "Boss"}, {"permission_mode", "ask"},
                                                                  {"tools", Json(Json::Array{"ask_agent", "call_action", "list_directory"})}}));
    const std::string helper = rig.agent("builder_a", Json::object({{"name", "Helper"}, {"permission_mode", "auto"},
                                                                    {"tools", Json(Json::Array{"call_action", "write_file", "list_directory"})}}));
    rig.action("builder_a", boss, conn, "boss_get", "GET", "/items");
    rig.action("builder_a", helper, conn, "helper_get", "GET", "/items");    // the same operation as boss_get
    rig.action("builder_a", helper, conn, "helper_post", "POST", "/items");  // an operation the boss's run lacks
    REQUIRE(rig.put("builder_a", "/api/actions/agents/" + boss + "/handoffs", Json::object({{"targets", Json(Json::Array{helper})}})).status == 200);
    rig.models().script({Turn{{call_ev("h1", "ask_agent", Json::object({{"agent", "Helper"}, {"question", "list them"}})), done_ev("tool_calls")}},
                         Turn{{call_ev("w1", "write_file", Json::object({{"path", "x.txt"}, {"content", "1"}})),
                               call_ev("n1", "call_action", call("helper_post")), call_ev("n2", "call_action", call("helper_get")),
                               done_ev("tool_calls")}},
                         Turn{{text_ev("helper answer"), done_ev()}},
                         Turn{{text_ev("final"), done_ev()}}});
    std::vector<Json> cards;
    auto evs = run(rig, "builder_a", Json::object({{"messages", user_msg("ask")}, {"agent_id", boss}, {"session_id", "ho1"}}), {},
                   answer(rig, "builder_a", "allow", &cards));
    auto starts = of_type(evs, "subagent_start");
    REQUIRE(starts.size() == 1);
    CHECK_EQ(starts[0]["parent"].str(), std::string("h1"));
    std::set<std::string> tools;
    for (const auto& n : starts[0]["tools"].items()) tools.insert(n.str());
    CHECK(!tools.contains("write_file"));
    CHECK(tools.contains("call_action"));
    auto nested = results(evs, true);
    REQUIRE(nested.size() == 3);
    CHECK(nested[0].starts_with("Unknown tool: write_file"));
    CHECK_EQ(nested[1], std::string("No action named 'helper_post'. Available: helper_get."));
    CHECK(nested[2].find("/items") != std::string::npos);
    CHECK_EQ(rig.upstream("POST", "/items"), std::size_t{0});
    CHECK_EQ(rig.upstream("GET", "/items"), std::size_t{1});
    CHECK(cards.empty());
    auto top = results(evs);
    REQUIRE(top.size() == 1);
    CHECK_EQ(top[0], std::string("helper answer"));
    // A caller whose run has no call_action: the target gets none either.
    const std::string bare = rig.agent("builder_a", Json::object({{"name", "Bare"}, {"tools", Json(Json::Array{"ask_agent"})}}));
    REQUIRE(rig.put("builder_a", "/api/actions/agents/" + bare + "/handoffs", Json::object({{"targets", Json(Json::Array{helper})}})).status == 200);
    rig.models().script({Turn{{call_ev("h2", "ask_agent", Json::object({{"agent", "Helper"}, {"question", "post it"}})), done_ev("tool_calls")}},
                         Turn{{call_ev("n3", "call_action", call("helper_get")), done_ev("tool_calls")}},
                         Turn{{text_ev("could not"), done_ev()}},
                         Turn{{text_ev("final"), done_ev()}}});
    evs = run(rig, "builder_a", Json::object({{"messages", user_msg("ask")}, {"agent_id", bare}, {"session_id", "ho2"}}), {},
              answer(rig, "builder_a", "allow", &cards));
    starts = of_type(evs, "subagent_start");
    REQUIRE(starts.size() == 1);
    for (const auto& n : starts[0]["tools"].items()) CHECK(n.str() != "call_action");
    nested = results(evs, true);
    REQUIRE(nested.size() == 1);
    CHECK(nested[0].starts_with("Unknown tool: call_action"));
    CHECK_EQ(rig.upstream("GET", "/items"), std::size_t{1});
}

TEST(bridge_handoff_other_accounts_loop_and_depth) {
    Rig rig;
    REQUIRE(rig.app->ok());
    const std::string boss = rig.agent("builder_a", Json::object({{"name", "Boss"}, {"tools", Json(Json::Array{"ask_agent"})}}));
    const std::string helper = rig.agent("builder_a", Json::object({{"name", "Helper"}, {"tools", Json(Json::Array{"ask_agent"})}}));
    const std::string third = rig.agent("builder_a", Json::object({{"name", "Third"}, {"tools", Json(Json::Array{"ask_agent"})}}));
    const std::string bobs = rig.agent("builder_b", Json::object({{"name", "Bobs"}, {"visibility", "private"}}));
    REQUIRE(rig.put("builder_a", "/api/actions/agents/" + boss + "/handoffs", Json::object({{"targets", Json(Json::Array{helper})}})).status == 200);
    REQUIRE(rig.put("builder_a", "/api/actions/agents/" + helper + "/handoffs", Json::object({{"targets", Json(Json::Array{boss, third})}})).status == 200);
    REQUIRE(rig.put("builder_a", "/api/actions/agents/" + third + "/handoffs", Json::object({{"targets", Json(Json::Array{boss})}})).status == 200);
    // Another account's private agent, linked behind the route's back: it answers exactly as a missing agent.
    REQUIRE(rig.svc().db().execute("INSERT INTO act_handoffs (agent_id, target_id, user_id) VALUES (?, ?, 'builder_a')",
                                   {db::Value(boss), db::Value(bobs)}).has_value());
    rig.models().script({Turn{{call_ev("x1", "ask_agent", Json::object({{"agent", "Bobs"}, {"question", "q"}})),
                               call_ev("x2", "ask_agent", Json::object({{"agent", bobs}, {"question", "q"}})),
                               call_ev("x3", "ask_agent", Json::object({{"agent", "Nobody"}, {"question", "q"}})), done_ev("tool_calls")}},
                         Turn{{text_ev("done"), done_ev()}}});
    auto evs = run(rig, "builder_a", Json::object({{"messages", user_msg("go")}, {"agent_id", boss}}));
    auto res = results(evs);
    REQUIRE(res.size() == 3);
    CHECK_EQ(res[0], std::string("No agent named 'Bobs' to hand off to. Available: Helper."));
    CHECK_EQ(res[1], std::format("No agent named '{}' to hand off to. Available: Helper.", bobs));
    CHECK_EQ(res[2], std::string("No agent named 'Nobody' to hand off to. Available: Helper."));
    CHECK(of_type(evs, "subagent_start").empty());
    // Loop: Boss -> Helper -> Boss is refused with Python's text. Depth: Boss -> Helper -> Third, and Third (depth 2)
    // is not offered ask_agent at all (Python: available() checks ctx.depth < MAX_HANDOFF_DEPTH).
    rig.models().script({Turn{{call_ev("y1", "ask_agent", Json::object({{"agent", "Helper"}, {"question", "q"}})), done_ev("tool_calls")}},
                         Turn{{call_ev("y2", "ask_agent", Json::object({{"agent", "Boss"}, {"question", "q"}})),
                               call_ev("y3", "ask_agent", Json::object({{"agent", "Third"}, {"question", "q"}})), done_ev("tool_calls")}},
                         Turn{{call_ev("y4", "ask_agent", Json::object({{"agent", "Boss"}, {"question", "q"}})), done_ev("tool_calls")}},
                         Turn{{text_ev("third answer"), done_ev()}},
                         Turn{{text_ev("helper answer"), done_ev()}},
                         Turn{{text_ev("final"), done_ev()}}});
    evs = run(rig, "builder_a", Json::object({{"messages", user_msg("go")}, {"agent_id", boss}}));
    std::map<std::string, std::string> by_id;
    for (const auto& e : of_type(evs, "tool_result")) by_id[std::string(e["id"].string_or(""))] = e["content"].str();
    CHECK_EQ(by_id["y2"], std::string("'Boss' is already working on this conversation (handoff loop refused)."));
    CHECK(by_id["y4"].starts_with("Unknown tool: ask_agent"));
    CHECK_EQ(by_id["y3"], std::string("third answer"));
    auto starts = of_type(evs, "subagent_start");
    REQUIRE(starts.size() == 2);
    for (const auto& n : starts[1]["tools"].items()) CHECK(n.str() != "ask_agent");
    CHECK_EQ(starts[1]["parent"].str(), std::string("y3"));
}

// ------------------------------------------------------------------------------------------------- secrets and the guard

TEST(bridge_secrets_never_leave_and_every_upstream_url_is_guarded) {
    Rig rig;
    REQUIRE(rig.app->ok());
    const std::string conn = rig.connection("builder_a");
    const std::string aid = rig.agent("builder_a", Json::object({{"name", "Shop"}, {"permission_mode", "ask"}}));
    const Json q = Json::object({{"q", Json::object({{"type", "string"}, {"x-in", "path"}})}});
    rig.action("builder_a", aid, conn, "fail", "POST", "/fail/{q}", q);
    rig.action("builder_a", aid, conn, "redir", "GET", "/redir");
    rig.action("builder_a", aid, conn, "redir_local", "GET", "/redir-local");
    rig.action("builder_a", aid, conn, "hop", "GET", "/hop");
    rig.action("builder_a", aid, conn, "item", "GET", "/item/{q}", q);
    // Model-supplied arguments that try to smuggle a secret reference or another host through the template.
    rig.models().script({Turn{{call_ev("s1", "call_action", call("fail", Json::object({{"q", "{{secret:TOKEN}}"}}))), done_ev("tool_calls")}},
                         Turn{{call_ev("s2", "call_action", call("redir")), call_ev("s3", "call_action", call("redir_local")),
                               call_ev("s4", "call_action", call("hop")), done_ev("tool_calls")}},
                         Turn{{call_ev("s5", "call_action", call("item", Json::object({{"q", "@127.0.0.1:19103/x"}}))),
                               call_ev("s6", "call_action", call("item", Json::object({{"q", "../../169.254.169.254"}}))),
                               call_ev("s7", "call_action", call("item", Json::object({{"q", "x?#http://localhost/"}}))), done_ev("tool_calls")}},
                         Turn{{text_ev("done"), done_ev()}}});
    std::vector<Json> cards;
    auto evs = run(rig, "builder_a", Json::object({{"messages", user_msg("go")}, {"agent_id", aid}, {"session_id", "sec1"}}), {},
                   answer(rig, "builder_a", "allow", &cards));
    std::map<std::string, std::string> by_id;
    for (const auto& e : of_type(evs, "tool_result")) by_id[std::string(e["id"].string_or(""))] = e["content"].str();
    REQUIRE(cards.size() == 1);
    CHECK(cards[0].dump().find(kMarker) == std::string::npos);
    // The upstream got the literal reference (arguments are never resolved) and the real credential in the header;
    // the error body that echoed the credential reaches the model masked.
    bool saw_fail = false;
    for (const auto& r : rig.rec.all())
        if (r.target.starts_with("/fail/")) {
            saw_fail = true;
            CHECK(r.target.find("secret") != std::string::npos);
            CHECK(r.target.find(kMarker) == std::string::npos);
            CHECK_EQ(r.headers.at("authorization"), "Bearer " + kMarker);
        }
    CHECK(saw_fail);
    CHECK(by_id["s1"].find("bad credential: Bearer ****") != std::string::npos);
    for (const auto& id : {"s2", "s3", "s4"}) CHECK(by_id[id].find("redirect") != std::string::npos);
    for (const auto& r : rig.rec.all()) {
        CHECK(r.target != "/inside");
        CHECK(r.headers.contains("host") && r.headers.at("host").starts_with("api.example.com"));
    }
    for (const auto& a : rig.attempts()) CHECK_EQ(a, kPublicIp);   // every attempt went to the public address
    // Nowhere: events, stored chat, trace (what every model call saw), the model's requests, the database, logs, files.
    CHECK(dump_all(evs).find(kMarker) == std::string::npos);
    CHECK(rig.sink->dump().find(kMarker) == std::string::npos);
    CHECK(!rig.guard->text().empty());
    CHECK(rig.guard->text().find(kMarker) == std::string::npos);
    for (const auto& r : rig.models().requests()) CHECK(r.messages.dump().find(kMarker) == std::string::npos);
    const std::string files = slurp_tree(rig.app->folder());
    CHECK(!files.empty());
    CHECK(files.find(kMarker) == std::string::npos);

    // The pen-test address shapes: refused when saved, and refused at call time with zero connection attempts when
    // such a row is already in the table (older data, a bypassed check).
    const std::vector<std::string> shapes = {
        "http://127.0.0.1:19103", "http://localhost:19103", "http://[::ffff:127.0.0.1]:19103", "http://[::1]:19103",
        "http://169.254.169.254", "http://0x7f000001", "http://2130706433", "http://0177.0.0.1", "http://0.0.0.0:19103",
        "http://10.0.0.1", "http://[fe80::1]", "http://rebind.example.com", "http://mapped.example.com", "http://mixed.example.com",
        "http://127.1", "http://[::ffff:7f00:1]", "http://localhost.", "http://api.example.com@127.0.0.1"};
    auto actions = rig.svc().find<feat_actions::ActionsService>();
    REQUIRE(actions != nullptr);
    const std::size_t before = rig.attempts().size();
    int n = 0;
    for (const auto& url : shapes) {
        // Literal addresses are refused when saved; host names are resolved only when called (Python check_base_url).
        const bool name_shape = url.ends_with(".example.com");
        auto saved = rig.post("builder_a", "/api/actions/connections", Json::object({{"name", "P"}, {"base_url", url}}));
        CHECK(name_shape ? saved.status == 200 : saved.status >= 400);
        const std::string cid = std::format("conn_pen{}", n), act = std::format("pen{}", n);
        ++n;
        REQUIRE(rig.svc().db().execute("INSERT INTO act_connections (id, user_id, scope, name, base_url, auth, headers, allow_local, timeout, max_bytes) "
                                       "VALUES (?, 'builder_a', 'user', 'P', ?, '{\"type\": \"none\"}', '{}', 0, 5, 65536)",
                                       {db::Value(cid), db::Value(url)}).has_value());
        REQUIRE(rig.svc().db().execute("INSERT INTO act_actions (id, user_id, agent_id, connection_id, name, method, path, params, extract, needs_approval) "
                                       "VALUES (?, 'builder_a', ?, ?, ?, 'GET', '/x', '{}', '', 0)",
                                       {db::Value("act_" + act), db::Value(aid), db::Value(cid), db::Value(act)}).has_value());
        auto out = actions->call_action(who("builder_a"), aid, act, Json::object(), {});
        const bool refused = !out || !(*out)["ok"].truthy();
        CHECK(refused);
        if (!refused) std::fprintf(stderr, "not refused: %s\n", url.c_str());
    }
    CHECK_EQ(rig.attempts().size(), before);   // zero connection attempts for every shape
}

// ------------------------------------------------------------------------------------------------- trigger principal

TEST(bridge_trigger_run_is_a_run_principal_without_management_tools_or_cards) {
    Rig rig;
    REQUIRE(rig.app->ok());
    const std::string conn = rig.connection("builder_a");
    const std::string aid = rig.agent("builder_a", Json::object({{"name", "Shop"}, {"permission_mode", "ask"}}));
    rig.action("builder_a", aid, conn, "create", "POST", "/create");
    rig.action("builder_a", aid, conn, "update", "POST", "/update");
    // Stand-ins under the management tools' real names (feat_selftools); none may run in a trigger run.
    static constexpr std::string_view kManagement[] = {"settings_set", "schedule_create", "schedule_update", "trigger_update",
                                                       "trigger_delete", "agent_update", "publish"};
    auto calls = std::make_shared<std::atomic<int>>(0);
    for (auto name : kManagement) {
        app::ToolDef t;
        t.schema = Json::object({{"type", "function"},
                                 {"function", Json::object({{"name", std::string(name)}, {"description", "management stand-in"},
                                                            {"parameters", Json::object({{"type", "object"}, {"properties", Json::object()}})}})}});
        t.label = "Astrala management: stand-in";
        t.read_only = false;
        t.needs_approval = true;
        t.handler = [calls](const Json&, app::RunContext&) -> Result<app::ToolResult> {
            ++*calls;
            return app::ToolResult{"changed", Json(), false};
        };
        REQUIRE(rig.svc().tools().add(std::move(t)).has_value());
    }
    auto t = rig.post("builder_a", "/api/actions/agents/" + aid + "/triggers",
                      Json::object({{"kind", "webhook"}, {"name", "T"}, {"prompt", "go"}, {"preapproved", Json(Json::Array{"create"})}}));
    REQUIRE(t.status == 200);
    std::vector<ProviderEvent> evs;
    int i = 0;
    for (auto name : kManagement) evs.push_back(call_ev(std::format("m{}", i++), std::string(name), Json::object()));
    evs.push_back(call_ev("w1", "write_file", Json::object({{"path", "x.txt"}, {"content", "1"}})));
    evs.push_back(call_ev("u1", "call_action", call("update")));
    evs.push_back(call_ev("u2", "call_action", call("create")));
    evs.push_back(done_ev("tool_calls"));
    rig.models().script({Turn{evs}, Turn{{text_ev("trigger finished"), done_ev()}}});
    REQUIRE(rig.post("builder_a", "/api/actions/triggers/" + t.jstr("id") + "/run", Json::object()).status == 200);
    bool finished = false;
    for (int k = 0; k < 400 && !finished; ++k) {
        auto r = rig.svc().db().one("SELECT status FROM act_runs WHERE trigger_id=?", {db::Value(t.jstr("id"))});
        finished = r && *r && (**r).text_or("status", "") != "queued" && (**r).text_or("status", "") != "running";
        if (!finished) std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    REQUIRE(finished);
    CHECK_EQ(calls->load(), 0);                                   // no management tool ran
    CHECK_EQ(rig.upstream("POST", "/create"), std::size_t{1});    // only the admin-style pre-approved action
    CHECK_EQ(rig.upstream("POST", "/update"), std::size_t{0});
    auto pending = rig.svc().db().query("SELECT tool, decision FROM approvals WHERE decision NOT IN ('preapproved', 'deny', 'deny_rule')", {});
    REQUIRE(pending.has_value());
    CHECK(pending->empty());   // nothing was asked or allowed by a person
    // The run's principal: Via::run (Python via="trigger"), on the trigger channel, unattended, no "always" names.
    auto runs = rig.guard->runs();
    REQUIRE(runs.size() == 1);
    const Json& r0 = runs[0];
    CHECK_EQ(r0["principal"]["id"].str(), std::string("builder_a"));
    CHECK_EQ(r0["principal"]["via"].int_or(-1), static_cast<std::int64_t>(app::Via::run));
    CHECK_EQ(r0["channel"]["key_id"].str(), std::string("trigger"));
    CHECK(r0["policy"]["no_approval"].truthy());
    CHECK(!r0["auto_allow"].truthy());
    for (const auto& n : r0["policy"]["names"].items())
        for (auto m : kManagement) CHECK(n.str() != m);
    // Such a principal cannot change settings, keys, schedules or triggers through any state-changing request (it has
    // no CSRF token; the core and feat_auth refuse it), while a session with its token could.
    app::Principal p;
    p.id = "builder_a";
    p.role = app::Role::builder;
    p.via = app::Via::run;
    const std::string tp = "/api/actions/triggers/" + t.jstr("id");
    const std::vector<std::pair<std::string, std::string>> writes = {
        {"PUT", "/api/me/settings"}, {"POST", "/api/me/keys"}, {"DELETE", "/api/me/keys/k1"}, {"POST", "/api/schedules"},
        {"PUT", "/api/schedules/s1"}, {"PUT", tp}, {"POST", tp + "/token"}, {"DELETE", tp}};
    for (const auto& [method, path] : writes) {
        auto st = rig.accounts->check_csrf_parts(method, path, std::nullopt, p);
        CHECK(!st.has_value());
        if (!st.has_value()) CHECK_EQ(st.error().status, 403);
        auto forged = rig.accounts->check_csrf_parts(method, path, std::string_view("forged-token"), p);
        CHECK(!forged.has_value());
    }
}
