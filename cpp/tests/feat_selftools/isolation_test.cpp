// Ownership, escalation and role refusals through the REAL route handlers (feat_agent, feat_chats) in server mode,
// with two builders, a user and an admin (test_selftools_policy.py test_accounts_are_isolated,
// test_builder_cannot_escalate_an_agent, test_role_matrix_and_user_prefs_cap), plus the registered agent tools
// (published / triggered / subagent runs never see them; changes are marked as asking).
#include "astrala/app/tool.hpp"
#include "st_support.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();
#if defined(ASTRALA_HAVE_CHATS)
astrala::app::FeatureSet astrala_features_chats();
#endif

using namespace astrala;
namespace st = astrala::feat_selftools;

namespace {

struct World {
    sttest::AppSet set;
    app::Principal a, b2, user, admin;
    app::Services& svc() { return set.app->services(); }
    testing::HttpReply http(const app::Principal& p, std::string_view method, std::string_view path, const Json& body = Json()) {
        return testing::http_request(set.app->port(), method, path, body.is_null() ? std::string() : body.dump(),
                                     "Content-Type: application/json\r\nX-Test-User: " + p.id + "\r\n");
    }
};
std::unique_ptr<World> make_world(std::string name) {
    auto w = std::make_unique<World>();
    std::vector<const app::Feature*> extra{&astrala_feature_agent()};
#if defined(ASTRALA_HAVE_CHATS)
    for (const auto* f : astrala_features_chats()) extra.push_back(f);
#endif
    w->set = sttest::make_app(true, extra, std::move(name), true);
    w->a = sttest::person("iso_builder_a", app::Role::builder);
    w->b2 = sttest::person("iso_builder_b", app::Role::builder);
    w->user = sttest::person("iso_user", app::Role::user);
    w->admin = sttest::person("iso_admin", app::Role::admin);
    // these tests are about ownership and roles over the agent and chat routes: every tool's feature counts as
    // loaded, so the role decides (the real feature_loaded is used in e2e_test.cpp)
    if (w->set.app->ok())
        if (auto s = st::state_of(w->svc())) s->feature_loaded = [](std::string_view) { return true; };
    return w;
}
std::pair<bool, std::string> call(World& w, const app::Principal& p, std::string_view tool, const Json& args) {
    st::Caller c{.svc = &w.svc(), .p = p, .via = "try", .confirmed = true};
    return st::execute(c, tool, args);
}
std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    for (auto i = s.find(from); i != std::string::npos; i = s.find(from, i + to.size())) s.replace(i, from.size(), to);
    return s;
}
// The answer for another account's object must read exactly like the answer for an id that does not exist.
void same_as_missing(World& w, const app::Principal& p, std::string_view tool, const Json& args, std::string_view key,
                     const std::string& theirs) {
    const std::string missing = "zz" + std::string(theirs.size() > 2 ? theirs.size() - 2 : 1, 'q');
    Json other = args;
    other.set(key, missing);
    auto got = call(w, p, tool, args);
    auto want = call(w, p, tool, other);
    CHECK(!got.first);
    CHECK(!want.first);
    const std::string g = replace_all(got.second, theirs, "<id>"), m = replace_all(want.second, missing, "<id>");
    if (g != m) std::fprintf(stderr, "  %s as %s: '%s' vs missing '%s'\n", std::string(tool).c_str(), p.id.c_str(), g.c_str(), m.c_str());
    CHECK_EQ(g, m);
}

}   // namespace

TEST(accounts_are_isolated_through_the_real_routes) {
    auto w = make_world("iso");
    REQUIRE(w->set.app->ok());
    auto created = w->http(w->a, "POST", "/api/agents", Json::object({{"name", "A private"}, {"instructions", "only mine"}}));
    REQUIRE(created.status == 200);
    const std::string mine = created.json()["id"].str();
    REQUIRE(!mine.empty());
    // B (builder) and the user: another account's private agent answers exactly like a missing one. (Administrators
    // manage every agent through the agent routes, so the tools let them too: never more, never less.)
    for (const auto* p : {&w->b2, &w->user}) {
        for (std::string_view tool : {"astrala_agent_get", "astrala_agent_delete", "astrala_agent_duplicate", "astrala_agent_export",
                                      "astrala_topic_list", "astrala_kb_list", "astrala_test_message", "astrala_publish"})
            same_as_missing(*w, *p, tool,
                            tool == "astrala_test_message" ? Json::object({{"agent", mine}, {"message", "hi"}}) : Json::object({{"agent", mine}}),
                            "agent", mine);
        same_as_missing(*w, *p, "astrala_agent_update", Json::object({{"agent", mine}, {"changes", Json::object({{"name", "x"}})}}), "agent",
                        mine);
        same_as_missing(*w, *p, "astrala_kb_create", Json::object({{"agent", mine}, {"name", "x"}}), "agent", mine);
    }
    auto still = w->http(w->a, "GET", "/api/agents/" + mine);
    CHECK_EQ(still.json()["name"].str(), "A private");
#if defined(ASTRALA_HAVE_CHATS)
    // conversations: of their own only, admins included
    auto put = w->http(w->a, "PUT", "/api/chats/selfisochat01",
                       Json::object({{"title", "A's chat"}, {"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "private"}})})}}));
    REQUIRE(put.status == 200);
    for (const auto* p : {&w->b2, &w->user, &w->admin}) {
        same_as_missing(*w, *p, "astrala_chat_read", Json::object({{"chat", "selfisochat01"}}), "chat", "selfisochat01");
        if (p->role != app::Role::user) {
            same_as_missing(*w, *p, "astrala_chat_rename", Json::object({{"chat", "selfisochat01"}, {"title", "x"}}), "chat", "selfisochat01");
            same_as_missing(*w, *p, "astrala_chat_delete", Json::object({{"chat", "selfisochat01"}}), "chat", "selfisochat01");
        }
        auto list = call(*w, *p, "astrala_chat_list", Json::object());
        CHECK(list.second.find("selfisochat01") == std::string::npos);
    }
    CHECK_EQ(w->http(w->a, "GET", "/api/chats/selfisochat01").json()["title"].str(), "A's chat");
    auto own = call(*w, w->a, "astrala_chat_read", Json::object({{"chat", "selfisochat01"}}));
    CHECK(own.first);
    CHECK(own.second.find("private") != std::string::npos);
#endif
}

TEST(users_get_the_role_refusal_for_every_change) {
    auto w = make_world("roles");
    REQUIRE(w->set.app->ok());
    std::size_t n = 0;
    for (const auto& t : st::catalogue()) {
        // the Create area is open to every role (its routes are "user"; test_create_area_matrix_is_exhaustive)
        if (!t.mutating || t.area == "create") continue;
        st::Caller c{.svc = &w->svc(), .p = w->user, .via = "try", .confirmed = true};
        // a user may change only the areas the role matrix grants as "write" (none by default) and only tools whose
        // minimum role is "user"
        auto [okv, text] = st::execute(c, t.name, Json::object());
        if (text.find("is required") != std::string::npos) {
            // fill the required arguments so the gate decides
            Json args = Json::object();
            for (const auto& r : t.required) {
                const Json& s = t.props[r];
                if (s["type"] == Json("integer")) args.set(r, 1);
                else if (s["type"] == Json("array")) args.set(r, Json::array());
                else if (s["type"] == Json("object")) args.set(r, Json::object());
                else if (s.contains("enum")) args.set(r, s["enum"][0]);
                else args.set(r, "x1");
            }
            std::tie(okv, text) = st::execute(c, t.name, args);
        }
        CHECK(!okv);
        if (text != "Your role may not use this management tool.") std::fprintf(stderr, "  %s: %s\n", t.name.c_str(), text.c_str());
        CHECK_EQ(text, "Your role may not use this management tool.");
        ++n;
    }
    CHECK(n > 30);
    // the role matrix: users read conversations and memory; an admin may let them write memory
    REQUIRE(st::save_role_caps(w->svc().db(), Json::object({{"user", Json::object({{"memory", "write"}})}})).has_value());
    auto add = call(*w, w->user, "astrala_memory_add", Json::object({{"text", "x"}}));
    CHECK(add.second != "Your role may not use this management tool.");
    REQUIRE(st::save_role_caps(w->svc().db(), Json::object({{"user", Json::object({{"memory", "read"}})}})).has_value());
    CHECK_EQ(call(*w, w->user, "astrala_memory_add", Json::object({{"text", "x"}})).second, "Your role may not use this management tool.");
}

TEST(a_builder_cannot_escalate_an_agent) {
    auto w = make_world("escalate");
    REQUIRE(w->set.app->ok());
    const auto& b = w->a;
    auto r1 = call(*w, b, "astrala_agent_create", Json::object({{"name", "Esc"}, {"tools", Json(Json::Array{Json("run_command")})}}));
    CHECK(!r1.first);
    CHECK(r1.second.find("may not give") != std::string::npos);
    auto r2 = call(*w, b, "astrala_agent_create", Json::object({{"name", "Esc"}, {"cwd", "/"}}));
    CHECK_EQ(r2.second, "Only callers who may use host tools can set a working folder.");
    auto r3 = call(*w, b, "astrala_agent_create", Json::object({{"name", "Esc"}, {"tools", Json(Json::Array{Json("astrala_agent_create")})}}));
    CHECK_EQ(r3.second, "Management tools can only be switched on by a person in the agent editor.");
    auto r4 = call(*w, b, "astrala_agent_create", Json::object({{"name", "Esc"}, {"permission_mode", "auto"}}));
    CHECK_EQ(r4.second, "arguments.permission_mode must be one of: ask, plan.");
    auto ok = call(*w, b, "astrala_agent_create", Json::object({{"name", "Fine"}, {"tools", Json(Json::Array{Json("web_search")})}}));
    REQUIRE(ok.first);
    auto made = Json::parse(ok.second);
    REQUIRE(made.has_value());
    const std::string aid = (*made)["created"].str();
    auto a = w->http(b, "GET", "/api/agents/" + aid).json();
    CHECK_EQ(a["permission_mode"].str(), "ask");
    CHECK(a["tools"] == Json(Json::Array{Json("web_search")}));
    CHECK(!a["cwd"].truthy());
    auto up = call(*w, b, "astrala_agent_update",
                   Json::object({{"agent", aid}, {"changes", Json::object({{"tools", Json(Json::Array{Json("web_search"), Json("write_file")})}})}}));
    CHECK(!up.first);
    CHECK(w->http(b, "GET", "/api/agents/" + aid).json()["tools"] == Json(Json::Array{Json("web_search")}));
    // deployment-wide or host tools: never for a builder
    CHECK(!call(*w, b, "astrala_model_unload", Json::object({{"model", "x"}})).first);
    CHECK(!call(*w, b, "astrala_kb_add_file", Json::object({{"agent", aid}, {"kb", "x"}, {"path", "a"}})).first);
    // the second builder cannot touch it
    CHECK(!call(*w, w->b2, "astrala_agent_update", Json::object({{"agent", aid}, {"changes", Json::object({{"name", "x"}})}})).first);
    CHECK_EQ(w->http(b, "GET", "/api/agents/" + aid).json()["name"].str(), "Fine");
}

TEST(registered_agent_tools_never_reach_published_triggered_or_sub_runs) {
    auto w = make_world("registered");
    REQUIRE(w->set.app->ok());
    auto& svc = w->svc();
    Json on = Json::object();
    for (const auto& a : st::kAreas) on.set(a.key, "write");
    REQUIRE(st::save_prefs(svc.db(), w->admin.id, &on, &on, true, 1.0).has_value());
    std::size_t seen = 0;
    for (const auto& t : st::catalogue()) {
        const app::ToolDef* d = svc.tools().find(t.name);
        REQUIRE(d != nullptr);
        ++seen;
        CHECK_EQ(d->read_only, !t.mutating);
        CHECK_EQ(d->needs_approval, t.mutating);
        CHECK_EQ(d->label, "Astrala management: " + t.title);
        if (t.mutating) {
            REQUIRE(static_cast<bool>(d->needs_approval_fn));
            sttest::FakeRun r;
            CHECK(!d->needs_approval_fn(r));
        }
        sttest::FakeRun chat;
        chat.p = w->admin;
        CHECK_EQ(d->available(chat), !st::in_app_block(svc, &chat, t).has_value());
        sttest::FakeRun published;
        published.p = w->admin;
        published.channel_ = Json::object({{"key_id", "k1"}, {"kind", "web"}});
        CHECK(!d->available(published));
        sttest::FakeRun trigger;
        trigger.p = w->admin;
        trigger.pol = app::ToolPolicy{.all = false, .no_approval = true};
        CHECK(!d->available(trigger));
        sttest::FakeRun sub;
        sub.p = w->admin;
        sub.depth_ = 1;
        CHECK(!d->available(sub));
        st::state_of(svc)->end_run(&chat);
        st::state_of(svc)->end_run(&published);
        st::state_of(svc)->end_run(&trigger);
        st::state_of(svc)->end_run(&sub);
    }
    CHECK_EQ(seen, std::size_t{72});
}
