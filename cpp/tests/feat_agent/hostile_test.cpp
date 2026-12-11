// Hostile input: model-provided tool arguments, events, agent files, topics, HTML. A fixed-seed mutation loop (run
// under ASan+UBSan) checks that nothing crashes, hangs or breaks an invariant.
#include <random>

#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "fakes.hpp"
#include "test.hpp"
#include <filesystem>

const astrala::app::Feature& astrala_feature_agent();

using namespace astrala;
using namespace astrala::feat_agent;
using namespace astrala::agent_test;

namespace {

class Gen {
public:
    explicit Gen(std::uint32_t seed) : rng_(seed) {}
    int pick(int n) { return std::uniform_int_distribution<int>(0, n - 1)(rng_); }
    std::string str() {
        static const std::vector<std::string> pool = {"", "a", "..", "/", "~", "\0x", "{{x}}", "def run(", "../../etc/passwd",
                                                      "\xff\xfe", "\xe2\x80\xae", "astrala_x", "read_file", "*", "(", "[", "\\",
                                                      std::string(5000, 'z'), "%00", "0x10", "1e400", "-1", "true"};
        std::string s = pool[static_cast<std::size_t>(pick(static_cast<int>(pool.size())))];
        if (pick(3) == 0) s += pool[static_cast<std::size_t>(pick(static_cast<int>(pool.size())))];
        return s;
    }
    Json value(int depth = 0) {
        switch (depth > 3 ? pick(5) : pick(8)) {
        case 0: return Json();
        case 1: return Json(pick(2) == 0);
        case 2: return Json(static_cast<long long>(pick(2000) - 1000) * (pick(2) ? 1 : 1'000'000'007LL));
        case 3: return Json(static_cast<double>(pick(1000)) / 7.0);
        case 4: return Json(str());
        case 5: {
            Json a = Json::array();
            for (int i = pick(4); i > 0; --i) a.push_back(value(depth + 1));
            return a;
        }
        default: {
            Json o = Json::object();
            static const std::vector<std::string> keys = {"path", "content", "old_string", "new_string", "command", "url",
                                                          "pattern", "offset", "limit", "todos", "name", "id", "type",
                                                          "parent", "tools", "knowledge", "topics", "steps", "settings",
                                                          "custom_tools", "regex", "triggers", "agent", "task", "query"};
            for (int i = pick(6); i > 0; --i) o.set(keys[static_cast<std::size_t>(pick(static_cast<int>(keys.size())))], value(depth + 1));
            return o;
        }
        }
    }

private:
    std::mt19937 rng_;
};

}   // namespace

TEST(mutation_check_arguments_and_read_only_builtins) {
    Gen g(0xA6E17);
    const auto root = scratch("hostile");
    std::filesystem::create_directories(root / "work");
    std::filesystem::create_directories(root / "data");
    ToolEnv env;
    env.cwd = (root / "work").string();
    env.data_dir = root / "data";
    int refused = 0;
    for (int i = 0; i < 3000; ++i) {
        const Json args = g.pick(4) == 0 ? g.value() : Json::object({{"path", g.value()}, {"pattern", g.value()}, {"offset", g.value()},
                                                                     {"limit", g.value()}});
        for (std::string_view tool : {"read_file", "list_directory", "glob", "grep"}) {
            Json a = args;
            // Walking the whole disk is capped (15 s / 20 s) but slow: tree walks stay inside the scratch folder.
            if ((tool == "glob" || tool == "grep") && a.is_object()) a.set("path", env.cwd);
            auto r = run_builtin(tool, a, env);
            if (!r) {
                ++refused;
                CHECK(r.error().message.find(": ") != std::string::npos);   // "<Type>: <message>" as the model sees it
            } else {
                CHECK(r->text.size() < 200'000);
            }
        }
        // Schema validation: whatever comes back matches the declared types.
        const Json params = builtin("read_file")->schema["function"]["parameters"];
        if (auto c = check_arguments(params, args)) {
            CHECK((*c)["path"].is_string());
            CHECK((*c)["path"].str().find('\0') == std::string::npos);
            if (c->contains("offset")) CHECK((*c)["offset"].is_int() || (*c)["offset"].is_null());
        }
    }
    CHECK(refused > 0);
}

TEST(mutation_studio_and_recorder) {
    Gen g(0x5EED);
    for (int i = 0; i < 3000; ++i) {
        Json agent = g.value();
        if (!agent.is_object()) agent = Json::object({{"x", agent}});
        auto n = normalize_agent(agent, g.pick(2) == 0, 1.0, {}, nullptr);
        if (n) {
            CHECK(valid_id((*n)["id"].str()));
            const std::string pm((*n)["permission_mode"].string_or(""));
            CHECK(pm == "ask" || pm == "auto" || pm == "plan");
            CHECK((*n)["name"].str().size() <= 60 * 4);
        }
        Json data = agent;
        (void)sanitize_import(data);
        CHECK_EQ(std::string(data["visibility"].string_or("")), std::string("private"));
        for (const auto& t : data["tools"].items()) CHECK(!t.str().starts_with("astrala_"));
        Json topics = Json::array();
        for (int k = g.pick(3); k > 0; --k) {
            Json t = g.value();
            topics.push_back(clean_topic(t.is_object() ? t : Json::object()));
        }
        (void)match_topic(topics, g.str());
        (void)render_args(g.value(), g.value());
        (void)clean_subagents(g.value());
        Recorder rec(g.value(), g.pick(2) == 0);
        for (int k = 0; k < 12; ++k) {
            Json ev = g.value();
            if (!ev.is_object()) continue;
            static const std::vector<std::string> kinds = {"assistant_start", "text", "thinking", "tool_call", "tool_result",
                                                           "stats", "sources", "notice", "error"};
            ev.set("type", kinds[static_cast<std::size_t>(g.pick(static_cast<int>(kinds.size())))]);
            rec.feed(ev);
        }
        CHECK(rec.result().is_array());
        (void)html_to_text(g.str() + "<script>" + g.str() + "<p>" + g.str());
        (void)parse_search_results(g.str() + "<a class=\"result__a\" href=\"" + g.str() + "\">" + g.str(), 5);
    }
}

TEST(mutation_loop_with_a_hostile_model) {
    Plumbing plumbing(false);
    testing::TestApp app({.features = {&astrala_feature_agent(), &plumbing.feature}, .mode = "local",
                          .scratch = std::string(ASTRALA_APP_SCRATCH), .name = "hostile"});
    REQUIRE(app.ok());
    Gen g(0xBAD5EED);
    app::Principal owner;
    owner.id = "owner";
    owner.role = app::Role::admin;
    owner.via = app::Via::local;
    static const std::vector<std::string> names = {"read_file", "list_directory", "todo_write", "delegate",
                                                   "nope", "", "write_file", "knowledge_search", "mcp__x__y"};
    for (int i = 0; i < 120; ++i) {
        std::vector<Turn> turns;
        for (int t = 0; t < 3; ++t) {
            Turn turn;
            for (int k = g.pick(4); k > 0; --k) {
                switch (g.pick(4)) {
                case 0: turn.events.push_back(text_ev(g.str())); break;
                case 1: {
                    ProviderEvent e;
                    e.kind = ProviderEvent::Kind::reasoning;
                    e.text = g.str();
                    turn.events.push_back(e);
                    break;
                }
                default:
                    turn.events.push_back(call_ev(g.pick(3) == 0 ? g.str() : std::format("c{}", g.pick(5)),
                                                  names[static_cast<std::size_t>(g.pick(static_cast<int>(names.size())))], g.value()));
                }
            }
            if (g.pick(6) == 0) {
                ProviderEvent e;
                e.kind = ProviderEvent::Kind::error;
                e.text = g.str();
                turn.events.push_back(e);
            } else {
                turn.events.push_back(done_ev(g.pick(2) ? "stop" : "length"));
            }
            turns.push_back(std::move(turn));
        }
        plumbing.models->script(turns);
        // Plan mode: nothing may write, whatever the model asks for.
        Json body = Json::object({{"messages", g.pick(3) == 0 ? g.value() : Json(Json::Array{Json::object({{"role", "user"}, {"content", g.str()}})})},
                                  {"settings", Json::object({{"permission_mode", "plan"}, {"max_steps", 3}})},
                                  {"options", g.pick(4) == 0 ? g.value() : Json()}, {"todos", g.value()}});
        auto h = start_run(app.services(), owner, body, {});
        REQUIRE(h.has_value());
        bool done = false;
        for (int k = 0; k < 4000 && !done; ++k) {
            auto ev = (*h)->events().pop(std::chrono::milliseconds(50), {});
            if (!ev) continue;
            CHECK((*ev)["type"].is_string());
            CHECK((*ev)["type"] != Json("permission"));   // plan mode never needs to ask
            done = (*ev)["type"] == Json("done");
        }
        CHECK(done);
    }
    CHECK(!std::filesystem::exists(std::filesystem::path(app.services().settings().settings()["cwd"].string_or("")) / "x"));
}
