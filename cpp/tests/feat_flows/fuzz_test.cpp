// Fixed-seed mutation loops over the expression parser/evaluator, templates, entities and the flow
// normalizer/validator (run under ASan+UBSan), plus a concurrency test (ThreadSanitizer) of many conversations
// sharing one StateStore and the intent cache.
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <random>
#include <thread>

#include "astrala/db/database.hpp"
#include "astrala/feat_flows/flows.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_flows;
namespace fs = std::filesystem;

namespace {

const std::vector<std::string> kSeeds = {
    "age >= 18 and lower(name) == 'sam'", "max(1, n, 3) + len(items) * 2 % 7", "not (a or b) and c contains 'x'",
    "round(number('1,200.5') / 3, 2)", "[1, 'a', true, null] + [x]", "startswith(trim(' q '), 'q') or -f > 2.5",
    "'esc\\'aped' + \"q\\\"d\" + 'n\\nl'", "global.tier in ['gold', 'silver'] and sys.date < '2030-01-01'",
};
const std::string kAlphabet = "()[]'\"\\,.+-*/%<>=!_ aznot0123456789eE\xC3\xA9\xE2\x9C\x93\x00\xFF";

std::string mutate(std::mt19937& rng, std::string s) {
    const int edits = 1 + static_cast<int>(rng() % 6);
    for (int i = 0; i < edits; ++i) {
        const auto pick = rng() % 5;
        const std::size_t at = s.empty() ? 0 : rng() % (s.size() + 1);
        const char c = kAlphabet[rng() % kAlphabet.size()];
        if (pick == 0 && !s.empty() && at < s.size()) s.erase(at, 1 + rng() % 3);
        else if (pick == 1) s.insert(at, 1, c);
        else if (pick == 2 && !s.empty() && at < s.size()) s[at] = c;
        else if (pick == 3) s.insert(at, kSeeds[rng() % kSeeds.size()].substr(0, 1 + rng() % 12));
        else if (!s.empty()) s = s.substr(0, at) + s.substr(0, at);   // duplication grows nesting
    }
    return s;
}

}   // namespace

TEST(flows_fuzz_expressions_fixed_seed) {
    std::mt19937 rng(0xF10E5u);
    const Json vals = Json::object({{"age", 20}, {"name", "Sam"}, {"n", "9223372036854775807"}, {"items", Json(Json::Array{1, "a"})},
                                    {"f", 1e15}, {"x", Json::object({{"o", 1}})}, {"a", ""}, {"b", Json(Json::Array{})}});
    const Lookup look = [&](std::string_view k) { return vals[k]; };
    int parsed = 0, evaluated = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 20000; ++i) {
        const std::string src = mutate(rng, kSeeds[rng() % kSeeds.size()]);
        auto tree = parse_expr(src);
        if (!tree) {
            CHECK(!tree.error().message.empty());
            continue;
        }
        ++parsed;
        (void)expr_vars(*tree);
        auto v = evaluate(*tree, look);
        if (v) {
            ++evaluated;
            (void)to_text(*v);
            (void)truthy(*v);
        } else {
            CHECK(!v.error().message.empty());
        }
    }
    std::fprintf(stderr, "  [fuzz] expressions: 20000 mutants, %d parsed, %d evaluated, %lld ms\n", parsed, evaluated,
                 static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()));
    CHECK(parsed > 100);
}

TEST(flows_fuzz_templates_and_entities_fixed_seed) {
    std::mt19937 rng(0x7E3Au);
    const Json vals = Json::object({{"a", "{b}"}, {"b", std::string(9000, 'b')}, {"global.c", Json(Json::Array{1, 2})}});
    const Lookup look = [&](std::string_view k) { return vals[k]; };
    const std::vector<std::string> ents{"text", "number", "yesno", "choice", "date", "email", "regex"};
    const std::vector<std::string> texts{"{a} {b} {global.c} {sys.x}", "on 12 March 2027 or 2027-02-29", "1,2,3.5e9 twenty",
                                         "yes no y n", "ORD-1234 a@b.co", "31/02/2027 tomorrow"};
    const std::vector<std::string> pats{R"(ORD-\d+)", "(a|b)*c", "[", "(?P<x>a)", "^(a+)+$", R"(\bx\b)", ""};
    for (int i = 0; i < 5000; ++i) {
        std::string t = texts[rng() % texts.size()];
        for (int k = 0; k < 3; ++k) {
            const std::size_t at = rng() % (t.size() + 1);
            t.insert(at, 1, kAlphabet[rng() % kAlphabet.size()]);
        }
        const std::string out = render(t, look);
        CHECK(out.size() <= 4 * 2 * kMaxText);
        (void)template_vars(t);
        (void)render_value(Json(t), look);
        (void)extract(ents[rng() % ents.size()], t, Json(Json::Array{"Red", t.substr(0, 5), "b"}), pats[rng() % pats.size()],
                      Date{2027, 3, 10});
    }
    // a catastrophic pattern on a long text ends within the step budget
    const auto t0 = std::chrono::steady_clock::now();
    auto [ok, v] = extract("regex", std::string(40, 'a') + "!", Json(), "^(a+)+$", Date{2027, 3, 10});
    CHECK(!ok);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10));
}

namespace {

Json random_json(std::mt19937& rng, int depth) {
    switch (rng() % (depth > 2 ? 5 : 8)) {
        case 0: return Json();
        case 1: return Json(rng() % 2 == 0);
        case 2: return Json(static_cast<std::int64_t>(rng() % 200000) - 100000);
        case 3: return Json(static_cast<double>(rng() % 1000) / 7.0);
        case 4: {
            static const std::vector<std::string> s{"a", "q", "e", "{x}", "", "f1", "question", "condition", "goto_flow", "end",
                                                    "fallback", "x >", "global.v", "../", "\xE2\x9C\x93"};
            return Json(s[rng() % s.size()]);
        }
        case 5: {
            Json a = Json::array();
            for (int i = 0, n = static_cast<int>(rng() % 4); i < n; ++i) a.push_back(random_json(rng, depth + 1));
            return a;
        }
        default: {
            static const std::vector<std::string> keys{"id", "type", "next", "else_next", "branches", "expr", "var", "text", "nodes",
                                                       "start", "trigger", "phrases", "flow", "agent", "options", "args", "variables"};
            Json o = Json::object();
            for (int i = 0, n = static_cast<int>(rng() % 5); i < n; ++i) o.set(keys[rng() % keys.size()], random_json(rng, depth + 1));
            return o;
        }
    }
}

}   // namespace

TEST(flows_fuzz_clean_and_validate_fixed_seed) {
    std::mt19937 rng(0xC1EA4u);
    int ok = 0, refused = 0;
    for (int i = 0; i < 3000; ++i) {
        Json flows = Json::array();
        for (int f = 0, n = 1 + static_cast<int>(rng() % 3); f < n; ++f) {
            Json flow = Json::object({{"id", std::format("f{}", rng() % 3)}, {"start", "a"}});
            Json nodes = Json::array();
            for (int k = 0, m = static_cast<int>(rng() % 8); k < m; ++k) {
                Json nd = random_json(rng, 1);
                if (!nd.is_object()) nd = Json::object();
                static const std::vector<std::string> types{"message", "question", "condition", "set", "tool", "generate",
                                                            "goto_flow", "goto_agent", "end"};
                nd.set("id", std::string(1, static_cast<char>('a' + rng() % 6)));
                nd.set("type", types[rng() % types.size()]);
                nd.set("next", std::string(1, static_cast<char>('a' + rng() % 6)));
                nodes.push_back(nd);
            }
            flow.set("nodes", rng() % 50 == 0 ? random_json(rng, 1) : nodes);
            if (rng() % 4 == 0) flow.set("system", rng() % 2 ? "fallback" : "error");
            flows.push_back(flow);
        }
        auto cleaned = clean_flows(flows);
        if (!cleaned) {
            ++refused;
            continue;
        }
        auto errs = validate_flows(*cleaned);
        if (!errs) {
            ++refused;
            continue;
        }
        ++ok;
        (void)runnable(*cleaned);
        (void)payload(*cleaned);
        // cleaning is idempotent
        auto again = clean_flows(*cleaned);
        CHECK(again.has_value() && python_json_dumps(*again) == python_json_dumps(*cleaned));
    }
    std::fprintf(stderr, "  [fuzz] flows: 3000 generated lists, %d validated, %d refused like Python's TypeError\n", ok, refused);
    CHECK(ok > 2000);
}

TEST(flows_hostile_definitions) {
    // 100 nodes in one long cycle of conditions (no waiting point): the validator reports the loop, no recursion blow-up
    Json nodes = Json::array();
    for (int i = 0; i < 150; ++i)
        nodes.push_back(Json::object({{"id", std::format("n{}", i)}, {"type", "condition"},
                                      {"branches", Json(Json::Array{Json::object({{"expr", "1"}, {"next", std::format("n{}", (i + 1) % 100)}})})},
                                      {"else_next", std::format("n{}", (i + 7) % 100)}}));
    auto f = clean_flow(Json::object({{"id", "big"}, {"start", "n0"}, {"nodes", nodes}, {"trigger", Json::object({{"phrases", Json(Json::Array{"x"})}})}}));
    REQUIRE(f.has_value());
    CHECK_EQ((*f)["nodes"].size(), kMaxNodes);
    auto errs = validate_flow(*f, Json());
    REQUIRE(errs.has_value());
    bool loop = false;
    for (const auto& e : errs->items())
        if (e["message"].str().find("loop without waiting") != std::string::npos) loop = true;
    CHECK(loop);
    CHECK(!runnable(Json(Json::Array{*f})).contains("big"));
    // branches are capped; missing start; enormous text and expressions are cut or refused
    Json br = Json::array();
    for (int i = 0; i < 40; ++i) br.push_back(Json::object({{"expr", std::string(600, '1')}, {"next", "a"}}));
    auto g = clean_flow(Json::object({{"start", "missing"}, {"nodes", Json(Json::Array{Json::object({{"id", "a"}, {"type", "condition"}, {"branches", br}})})}}));
    REQUIRE(g.has_value());
    CHECK_EQ((*g)["nodes"][0]["branches"].size(), kMaxBranches);
    CHECK_EQ((*g)["nodes"][0]["branches"][0]["expr"].str().size(), kMaxExprChars);   // cut like Python
    CHECK((*g)["start"] == Json("a"));   // a missing start falls back to the first node, as in Python
    CHECK(validate_flow(*g, Json()).has_value());
}

namespace {
class QuietHost final : public FlowHost {
public:
    QuietHost(Json agent, std::string user, std::string session) : agent_(std::move(agent)), user_(std::move(user)), session_(std::move(session)) {}
    void send(Json e) override {
        if (e["type"] == Json("text")) text += e["text"].str();
    }
    const Json& agent() const override { return agent_; }
    std::string agent_id() const override { return "ag1"; }
    std::string agent_name() const override { return "Shop"; }
    std::string user() const override { return user_; }
    std::string session_id() const override { return session_; }
    bool temporary() const override { return false; }
    Json channel() const override { return Json(); }
    int depth() const override { return 0; }
    std::string parent() const override { return {}; }
    bool prefix_mode() const override { return false; }
    std::string model_id() const override { return "fake::a"; }
    Json policy() const override { return Json(); }
    std::string mode() const override { return "ask"; }
    bool tools_enabled() const override { return false; }
    std::stop_token stop() const override { return {}; }
    std::vector<std::string> tool_names() override { return {}; }
    CallResult run_call(const Json&) override { return {"", true, Json()}; }
    std::optional<Json> generate(const Json&, std::int64_t, std::string_view) override { return std::nullopt; }
    Json knowledge(std::string_view) override { return Json(); }
    std::string quiet(const Json&) override { return R"({"flow": 1, "confidence": 0.9})"; }
    Json resolve_agent(std::string_view) override { return Json(); }
    bool switch_agent(const Json&, const Json&, std::string_view, bool) override { return false; }
    void forget_topic_state() override {}
    std::string text;

private:
    Json agent_;
    std::string user_, session_;
};
}   // namespace

TEST(flows_concurrent_conversations_share_store_and_cache) {
    const fs::path dir = fs::path(ASTRALA_APP_SCRATCH) / "concurrency";
    fs::create_directories(dir);
    fs::remove(dir / "c.db");
    auto db = db::Database::open(dir / "c.db");
    REQUIRE(db.has_value());
    (void)db->script(state_schema());
    StateStore store(&*db);
    auto flows = Json::parse(R"([
      {"id": "count", "name": "Count", "description": "Counting with the user", "trigger": {"intent": true}, "start": "q",
       "nodes": [{"id": "q", "type": "question", "text": "Number?", "var": "n", "entity": "number", "next": "s"},
                 {"id": "s", "type": "set", "var": "global.total", "expr": "global.total + n", "next": "m"},
                 {"id": "m", "type": "message", "text": "Total {global.total}"}]}])");
    const Json agent = Json::object({{"id", "ag1"}, {"name", "Shop"}, {"flows", *clean_flows(*flows)}});
    clear_intent_cache();
    std::atomic<int> good{0};
    std::vector<std::jthread> threads;
    for (int t = 0; t < 6; ++t) {
        threads.emplace_back([&, t] {
            const std::string user = std::format("u{}", t % 3), session = std::format("s{}", t);
            for (int round = 0; round < 15; ++round) {
                Json msgs = Json::array();
                msgs.push_back(Json::object({{"role", "user"}, {"content", std::format("let us count {}", round % 4)}}));
                {
                    QuietHost h(agent, user, session);
                    FlowRun run(h, Json::object({{"messages", msgs}, {"session_id", session}}), FlowStorage{&store}, Date{2027, 3, 10});
                    (void)run.turn(msgs);
                }
                msgs.push_back(Json::object({{"role", "assistant"}, {"content", "Number?"}}));
                msgs.push_back(Json::object({{"role", "user"}, {"content", "2"}}));
                QuietHost h(agent, user, session);
                FlowRun run(h, Json::object({{"messages", msgs}, {"session_id", session}}), FlowStorage{&store}, Date{2027, 3, 10});
                (void)run.turn(msgs);
                if (h.text == std::format("Total {}", 2 * (round + 1))) good.fetch_add(1);
            }
        });
    }
    threads.clear();
    CHECK_EQ(good.load(), 6 * 15);   // each conversation keeps its own globals
    CHECK(intent_cache_size() <= 4);
}
