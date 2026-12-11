// Routes over real HTTP. Ownership is table-driven with two accounts over every agent route; role limits on what a
// builder may switch on; chat / stop / permission bound to the caller.
#include <fstream>
#include <thread>

#include "astrala/db/database.hpp"

#include "astrala/feat_agent/agent.hpp"
#include "fakes.hpp"
#include "service.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();

using namespace astrala;
using namespace astrala::feat_agent;
using namespace astrala::agent_test;

namespace {

std::string str(const Json& j) { return std::string(j.string_or("")); }

struct Server {
    Plumbing plumbing;
    testing::TestApp app;
    explicit Server(std::string mode = "server", Json config = Json::object())
        : plumbing(mode == "server"),
          app({.features = {&astrala_feature_agent(), &plumbing.feature}, .mode = mode, .config = std::move(config),
               .scratch = std::string(ASTRALA_APP_SCRATCH), .name = "routes"}) {
        if (!app.ok()) std::fprintf(stderr, "TestApp: %s\n", app.error().c_str());
    }
    testing::HttpReply get(std::string_view who, std::string_view path) { return app.get(path, user_header(who)); }
    testing::HttpReply post(std::string_view who, std::string_view path, const Json& body) {
        return app.post(path, body.dump(), user_header(who) + "Content-Type: application/json\r\n");
    }
    testing::HttpReply put(std::string_view who, std::string_view path, const Json& body) {
        return app.put(path, body.dump(), user_header(who) + "Content-Type: application/json\r\n");
    }
    testing::HttpReply del(std::string_view who, std::string_view path) { return app.del(path, user_header(who)); }
    std::string create(std::string_view who, Json body) {
        auto r = post(who, "/api/agents", body);
        CHECK_EQ(r.status, 200);
        return str(r.json()["id"]);
    }
};

// Stands in for the custom_tool helper's compile-only check (the real one needs a helper process).
struct FakeChecker final : CustomToolRunner {
    int checks = 0;
    Json run(std::string_view, const Json&, double, std::string_view, std::stop_token) override { return Json::object({{"ok", false}}); }
    std::optional<std::string> syntax_problem(std::string_view code) override {
        ++checks;
        if (code.find("function run(:") != std::string_view::npos) return "syntax error on line 1: invalid syntax";
        return std::nullopt;
    }
};

}   // namespace

TEST(agent_routes_owner_only_table) {
    Server s;
    REQUIRE(s.app.ok());
    const std::string id = s.create("builder", Json::object({{"name", "Mine"}, {"instructions", "secret prompt"}}));
    REQUIRE(!id.empty());
    struct Case {
        std::string method, path;
        Json body;
    };
    const std::vector<Case> cases = {
        {"GET", "/api/agents/" + id, Json()},
        {"PUT", "/api/agents/" + id, Json::object({{"name", "Stolen"}})},
        {"POST", "/api/agents/" + id + "/duplicate", Json::object()},
        {"GET", "/api/agents/" + id + "/export", Json()},
        {"POST", "/api/chat", Json::object({{"agent_id", id}, {"messages", Json::array()}})},
        {"POST", "/api/compact", Json::object({{"agent_id", id}, {"messages", Json::array()}})},
        {"DELETE", "/api/agents/" + id, Json()},
    };
    auto call = [&](std::string_view who, const Case& c) {
        if (c.method == "GET") return s.get(who, c.path);
        if (c.method == "PUT") return s.put(who, c.path, c.body);
        if (c.method == "DELETE") return s.del(who, c.path);
        return s.post(who, c.path, c.body);
    };
    for (const auto& c : cases) {
        auto r = call("builder2", c);
        CHECK_EQ(r.status, 404);
        CHECK_EQ(str(r.json()["detail"]), std::string("No such agent"));
    }
    // Not listed for the other account either.
    auto list = s.get("builder2", "/api/agents").json()["agents"];
    CHECK_EQ(list.size(), std::size_t{0});
    // The owner gets every route (DELETE last).
    for (const auto& c : cases) {
        auto r = call("builder", c);
        CHECK(r.status == 200);
    }
    CHECK_EQ(s.get("builder", "/api/agents/" + id).status, 404);
    // An admin may edit anyone's agent (access.can_edit_agent).
    const std::string id2 = s.create("builder", Json::object({{"name", "Two"}}));
    CHECK_EQ(s.put("admin", "/api/agents/" + id2, Json::object({{"name", "Renamed"}})).status, 200);
    CHECK_EQ(str(s.get("builder", "/api/agents/" + id2).json()["name"]), std::string("Renamed"));
    CHECK_EQ(str(s.get("builder", "/api/agents/" + id2).json()["owner_id"]), std::string("builder"));
}

TEST(shared_agent_is_read_only_for_others) {
    Server s;
    REQUIRE(s.app.ok());
    const std::string id = s.create("builder", Json::object({{"name", "Org"}, {"instructions", "hidden"}, {"visibility", "org"}}));
    auto r = s.get("alice", "/api/agents/" + id);
    REQUIRE(r.status == 200);
    CHECK(r.json()["read_only"].truthy());
    CHECK(!r.json().contains("instructions"));
    CHECK_EQ(s.put("builder2", "/api/agents/" + id, Json::object({{"name", "x"}})).status, 404);
    CHECK_EQ(s.get("builder2", "/api/agents/" + id + "/export").status, 404);
    CHECK_EQ(s.get("builder2", "/api/agents").json()["agents"].size(), std::size_t{1});
    CHECK(!s.get("builder2", "/api/agents").json()["agents"][0]["mine"].truthy());
}

TEST(role_limits_on_what_a_builder_may_switch_on) {
    Server s;
    REQUIRE(s.app.ok());
    auto checker = std::make_shared<FakeChecker>();
    REQUIRE(s.app.services().provide<CustomToolRunner>(checker).has_value());
    const Json tool = Json::object({{"name", "t1"}, {"code", "function run(args) {\n    return 1;\n}\n"}});
    auto r = s.post("builder", "/api/agents", Json::object({{"name", "x"}, {"custom_tools", Json(Json::Array{tool})}}));
    CHECK_EQ(r.status, 403);
    CHECK_EQ(str(r.json()["detail"]), std::string("Only an administrator can add or change custom tool code."));
    r = s.post("builder", "/api/agents", Json::object({{"name", "x"}, {"permission_mode", "auto"}, {"cwd", "/tmp"},
                                                       {"host_tools", Json(Json::Array{"run_command"})}, {"owner_id", "admin"}}));
    REQUIRE(r.status == 200);
    CHECK_EQ(str(r.json()["permission_mode"]), std::string("ask"));
    CHECK_EQ(std::string(r.json()["cwd"].string_or("?")), std::string(""));
    CHECK(!r.json().contains("host_tools"));
    CHECK_EQ(str(r.json()["owner_id"]), std::string("builder"));
    // An admin may set a working folder, but never a protected one (codeenv.refusal at save).
    r = s.post("admin", "/api/agents", Json::object({{"name", "x"}, {"cwd", s.app.services().paths().data}}));
    CHECK_EQ(r.status, 400);
    r = s.post("admin", "/api/agents", Json::object({{"name", "x"}, {"cwd", "/"}}));
    CHECK_EQ(r.status, 400);
    r = s.post("admin", "/api/agents", Json::object({{"name", "x"}, {"custom_tools", Json(Json::Array{tool})}}));
    CHECK_EQ(r.status, 200);
    // A builder may keep (not change) an admin-written tool on an agent it owns.
    // Custom tool test runs: admin only.
    CHECK_EQ(s.post("builder", "/api/tools/test", Json::object({{"code", "function run(args) { return 1; }\n"}})).status, 403);
    // Admin-only routes by policy.
    CHECK_EQ(s.get("builder", "/api/files").status, 403);
    CHECK_EQ(s.post("builder", "/api/checkpoints/1/undo", Json::object()).status, 403);
    CHECK_EQ(s.put("builder", "/api/subagents", Json::object({{"subagents", Json::array()}})).status, 403);
    CHECK_EQ(s.post("alice", "/api/agents", Json::object({{"name", "x"}})).status, 403);
    CHECK_EQ(s.get("none", "/api/agents").status, 401);
}

TEST(knowledge_base_of_another_agent_cannot_be_taken) {
    Server s;
    REQUIRE(s.app.ok());
    // Without the knowledge package a base nobody is recorded for counts as having content: only an admin may
    // attach it (fails closed).
    auto own = s.post("builder", "/api/agents", Json::object({{"name", "A"}, {"knowledge", Json(Json::Array{Json::object({{"id", "kbZ9"}})})}}));
    CHECK_EQ(own.status, 403);
    auto a = s.post("admin", "/api/agents", Json::object({{"name", "A"}, {"knowledge", Json(Json::Array{Json::object({{"id", "kbA1"}, {"name", "K"}})})}}));
    REQUIRE(a.status == 200);
    auto r = s.post("builder2", "/api/agents", Json::object({{"name", "B"}, {"knowledge", Json(Json::Array{Json::object({{"id", "kbA1"}})})}}));
    CHECK_EQ(r.status, 403);
    CHECK_EQ(str(r.json()["detail"]), std::string("That knowledge base belongs to another agent."));
    r = s.post("builder2", "/api/agents", Json::object({{"name", "B"}, {"knowledge", Json(Json::Array{Json::object({{"id", "tmpXYZ"}})})}}));
    CHECK_EQ(r.status, 403);
    CHECK_EQ(str(r.json()["detail"]), std::string("That knowledge base is not yours to attach."));
}

TEST(import_is_sanitised_for_non_admins) {
    Server s;
    REQUIRE(s.app.ok());
    REQUIRE(s.app.services().provide<CustomToolRunner>(std::make_shared<FakeChecker>()).has_value());
    const Json file = Json::object(
        {{"astrala_agent", 1},
         {"agent", Json::object({{"name", "Imp"}, {"permission_mode", "auto"}, {"cwd", "/etc"}, {"visibility", "org"},
                                 {"tools", Json(Json::Array{"read_file", "astrala_users"})},
                                 {"custom_tools", Json(Json::Array{Json::object({{"name", "t"}, {"code", "function run(args) { return 1; }\n"}})})},
                                 {"knowledge", Json(Json::Array{Json::object({{"name", "K"}, {"sources", Json(Json::Array{Json::object({{"kind", "file"}, {"ref", "/etc/passwd"}})})}})})}})}});
    auto r = s.post("builder", "/api/agents/import", file);
    REQUIRE(r.status == 200);
    const Json a = r.json()["agent"];
    CHECK_EQ(str(a["permission_mode"]), std::string("ask"));
    CHECK_EQ(a["cwd"].string_or("?"), std::string_view(""));
    CHECK_EQ(str(a["visibility"]), std::string("private"));
    CHECK_EQ(str(a["owner_id"]), std::string("builder"));
    CHECK_EQ(a["custom_tools"].size(), std::size_t{0});
    CHECK_EQ(a["tools"].size(), std::size_t{1});
    bool noted = false;
    for (const auto& n : r.json()["notes"].items()) noted = noted || n.str() == "Custom tools were left out: only an administrator can add tool code.";
    CHECK(noted);
    CHECK_EQ(s.post("builder", "/api/agents/import", Json::object({{"agent", "x"}})).status, 400);
    // Export of the result, with Python's download name.
    auto e = s.get("builder", "/api/agents/" + a["id"].str() + "/export");
    CHECK_EQ(e.status, 200);
    CHECK_EQ(e.header("content-disposition"), std::string("attachment; filename=\"Imp.astrala-agent.json\""));
    CHECK(e.json()["agent"].is_object());
    CHECK(!e.json()["agent"].contains("id"));
}

TEST(stop_and_permission_bound_to_the_caller) {
    Server s;
    REQUIRE(s.app.ok());
    s.plumbing.models->script({Turn{{text_ev("held")}, true}});
    auto h = start_run(s.app.services(), HeaderAuth::person("alice"), Json::object({{"messages", Json::array()}}), {});
    REQUIRE(h.has_value());
    const std::string rid = (*h)->request_id();
    for (int i = 0; i < 300 && s.plumbing.models->streams.load() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    auto r = s.post("bob", "/api/stop", Json::object({{"request_id", rid}}));
    CHECK_EQ(r.status, 200);
    CHECK(!r.json()["ok"].truthy());
    CHECK(!s.post("bob", "/api/permission", Json::object({{"id", "whatever"}, {"decision", "allow"}})).json()["ok"].truthy());
    CHECK(!s.post("bob", "/api/permission", Json::object({{"id", 5}, {"decision", Json::array()}})).json()["ok"].truthy());
    r = s.post("alice", "/api/stop", Json::object({{"request_id", rid}}));
    CHECK(r.json()["ok"].truthy());
}

TEST(chat_stream_over_http_and_quota) {
    Server s;
    REQUIRE(s.app.ok());
    s.plumbing.models->script({Turn{{text_ev("Hi!"), done_ev()}}});
    auto r = s.post("alice", "/api/chat", Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "yo"}})})},
                                                         {"request_id", "req-1"}}));
    CHECK_EQ(r.status, 200);
    CHECK(r.header("content-type").starts_with("text/event-stream"));
    auto evs = sse_events(r.body);
    REQUIRE(!evs.empty());
    CHECK_EQ(str(evs.front()["type"]), std::string("start"));
    CHECK_EQ(str(evs.front()["request_id"]), std::string("req-1"));
    CHECK_EQ(str(evs.back()["type"]), std::string("done"));
    CHECK_EQ(str(of_type(evs, "text")[0]["text"]), std::string("Hi!"));
    // The reply row counts against a daily token quota.
    REQUIRE(s.app.services().db().execute("UPDATE replies SET user_id='quota'").has_value());
    r = s.post("quota", "/api/chat", Json::object({{"messages", Json::array()}}));
    CHECK_EQ(r.status, 429);
    CHECK_EQ(str(r.json()["detail"]), std::string("Your daily token quota is used up. It resets over the next 24 hours."));
    CHECK_EQ(s.post("alice", "/api/chat", Json::object({{"session_id", "../x"}})).status, 400);
    CHECK_EQ(s.post("alice", "/api/chat", Json::object({{"agent_id", "nope"}})).status, 404);
}

TEST(tools_list_is_filtered_by_role) {
    Server s;
    REQUIRE(s.app.ok());
    auto admin = s.get("admin", "/api/tools").json()["tools"];
    auto user = s.get("alice", "/api/tools").json()["tools"];
    CHECK(admin.size() > user.size());
    for (const auto& t : user.items()) {
        CHECK(t["name"].str() != "run_command");
        CHECK(t["name"].str() != "write_file");
    }
}

TEST(local_mode_routes) {
    Server s("local");
    REQUIRE(s.app.ok());
    auto r = s.get("", "/api/subagents");
    REQUIRE(r.status == 200);
    CHECK_EQ(r.json()["defaults"].size(), std::size_t{3});
    r = s.put("", "/api/subagents", Json::object({{"subagents", "nope"}}));
    CHECK_EQ(r.status, 400);
    CHECK_EQ(str(r.json()["detail"]), std::string("subagents must be a list"));
    r = s.put("", "/api/subagents", Json::object({{"subagents", Json(Json::Array{Json::object({{"name", "My Bot"}})})}}));
    CHECK_EQ(str(r.json()["subagents"][0]["id"]), std::string("my-bot"));
    r = s.post("", "/api/topics/match", Json::object({{"topics", Json(Json::Array{Json::object({{"name", "T"}, {"regex", "hello"}})})}, {"text", "say HELLO"}}));
    CHECK_EQ(str(r.json()["topic"]), std::string("T"));
    CHECK_EQ(str(r.json()["trigger"]), std::string("/hello/"));
    r = s.post("", "/api/topics/match", Json::object({{"text", "x"}}));
    CHECK(r.json()["topic"].is_null());
    r = s.post("", "/api/checkpoints/424242/undo", Json::object());
    CHECK_EQ(r.status, 404);
    CHECK_EQ(str(r.json()["detail"]), std::string("That checkpoint no longer exists."));
    r = s.post("", "/api/checkpoints/abc/undo", Json::object());
    CHECK_EQ(r.status, 422);
    const std::string folder = s.app.folder() + "/work";
    std::filesystem::create_directories(folder + "/src");
    std::ofstream(folder + "/src/main.cpp") << "x";
    std::ofstream(folder + "/readme.md") << "x";
    r = s.get("", "/api/files?q=main&cwd=" + folder);
    REQUIRE(r.status == 200);
    CHECK_EQ(r.json()["files"].size(), std::size_t{1});
    CHECK_EQ(str(r.json()["files"][0]), std::string("src/main.cpp"));
    r = s.get("", "/api/files?cwd=" + s.app.services().paths().data);
    CHECK_EQ(r.json()["files"].size(), std::size_t{0});   // never lists the data folder
    auto list = s.get("", "/api/agents").json();
    CHECK(list["tool_template"]["code"].string_or("").starts_with("function run(args) {"));
    CHECK_EQ(list["colors"].size(), std::size_t{8});
}

TEST(custom_tool_syntax_checked_at_save) {
    {
        Server s;
        REQUIRE(s.app.ok());
        auto checker = std::make_shared<FakeChecker>();
        REQUIRE(s.app.services().provide<CustomToolRunner>(checker).has_value());
        const Json bad = Json::object({{"name", "bad"}, {"code", "function run(:\n    return 1\n"}});
        auto r = s.post("admin", "/api/agents", Json::object({{"name", "x"}, {"custom_tools", Json(Json::Array{bad})}}));
        CHECK_EQ(r.status, 400);
        CHECK_EQ(str(r.json()["detail"]), std::string("bad: syntax error on line 1: invalid syntax"));
        CHECK(checker->checks >= 1);
        auto n = s.app.services().db().one("SELECT COUNT(*) AS n FROM agents");
        CHECK_EQ((**n)["n"].as_int().value_or(-1), std::int64_t{0});   // nothing stored
    }
    {
        // No runner provided and no helper in this build: fails closed (the tool is not stored as runnable).
        Server s;
        REQUIRE(s.app.ok());
        const Json good = Json::object({{"name", "good"}, {"code", "function run(args) {\n    return 1;\n}\n"}});
        auto r = s.post("admin", "/api/agents", Json::object({{"name", "x"}, {"custom_tools", Json(Json::Array{good})}}));
        CHECK_EQ(r.status, 400);
        CHECK(str(r.json()["detail"]).starts_with("good: the code could not be checked ("));
    }
}

TEST(studio_owner_of_kb_and_set_kb_embedded_for_the_knowledge_package) {
    Server s;
    REQUIRE(s.app.ok());
    auto studio = s.app.services().find<StudioStore>();
    REQUIRE(studio != nullptr);
    auto a = studio->store(Json::object({{"name", "KB owner"},
                                         {"knowledge", Json(Json::Array{Json::object({{"id", "abcdef123456"}, {"name", "K"}}),
                                                                        Json::object({{"id", "fedcba654321"}, {"name", "L"}})})}}),
                           std::string("builder"), std::nullopt);
    REQUIRE(a.has_value());
    const std::string id = (*a)["id"].str();
    auto own = studio->owner_of_kb("abcdef123456");
    REQUIRE(own.has_value());
    CHECK_EQ(str((*own)["id"]), id);
    CHECK_EQ(str((*own)["owner_id"]), std::string("builder"));
    CHECK(!studio->owner_of_kb("000000000000").has_value());
    REQUIRE(studio->set_kb_embedded(id, "abcdef123456", std::string("fake::embed")).has_value());
    auto row = s.app.services().db().one("SELECT data FROM agents WHERE id=?", {id});
    REQUIRE(row.has_value() && row->has_value());
    auto data = Json::parse(*(**row)["data"].as_text()).value();
    CHECK(!data.contains("owner_id"));   // as Python: the JSON column never carries owner_id / visibility
    CHECK(!data.contains("visibility"));
    CHECK_EQ(str(data["knowledge"][0]["embedded_with"]), std::string("fake::embed"));
    CHECK(data["knowledge"][1]["embedded_with"].is_null());
    REQUIRE(studio->set_kb_embedded(id, "abcdef123456", std::nullopt).has_value());
    CHECK(studio->find(id).value()["knowledge"][0]["embedded_with"].is_null());
    CHECK(studio->set_kb_embedded("nosuchagent1", "abcdef123456", std::nullopt).has_value());   // nothing happens
}
