// Port of tests/unit/test_flows_runtime.py with a fake host (the agent side): every node type, multi-turn
// questions, state persistence (DB and the client's topic_state), step limits, triggers (phrases, intent with cache,
// system flows), hand-offs between flows and agents, plus hostile flows (cycles across flows, self hand-off, huge
// templates) and the hand-off policy rules (a hand-off never gains power).
#include <filesystem>
#include <functional>
#include <map>

#include "astrala/db/database.hpp"
#include "astrala/feat_flows/flows.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_flows;
namespace fs = std::filesystem;

namespace {

Json arr(std::initializer_list<Json> v) { return Json(Json::Array(v)); }
Json obj(std::initializer_list<Json::Member> m) { return Json::object(m); }

struct World {
    db::Database db;
    std::unique_ptr<StateStore> store;
    std::map<std::string, std::function<std::pair<std::string, bool>(const Json&)>> tools;
    std::vector<Json> tool_calls;
    std::vector<std::string> gen_chunks{"reply from a"};
    std::vector<Json> seen;          // messages of every model call (generate and quiet)
    std::string quiet_reply;
    std::map<std::string, Json> agents;   // resolvable hand-off targets
    bool can_switch = true;

    static db::Database open(const std::string& name) {
        const fs::path dir = fs::path(ASTRALA_APP_SCRATCH) / "runtime";
        fs::create_directories(dir);
        fs::remove(dir / (name + ".db"));
        auto d = db::Database::open(dir / (name + ".db"));
        return std::move(*d);
    }
    explicit World(const std::string& name) : db(open(name)) {
        (void)db.script(state_schema());
        store = std::make_unique<StateStore>(&db);
        tools["lookup_order"] = [this](const Json& args) {
            tool_calls.push_back(args);
            return std::pair<std::string, bool>{std::format("Order {} has shipped", to_text(args["id"])), false};
        };
    }
};

class Host final : public FlowHost {
public:
    Host(World& w, Json agent, std::string session, bool temporary)
        : w_(&w), agent_(std::move(agent)), session_(std::move(session)), temporary_(temporary) {}
    void send(Json e) override { events.push_back(std::move(e)); }
    const Json& agent() const override { return agent_; }
    std::string agent_id() const override { return agent_["id"].is_string() ? agent_["id"].str() : "default"; }
    std::string agent_name() const override { return agent_["name"].is_string() ? agent_["name"].str() : "Astrala"; }
    std::string user() const override { return "alice"; }
    std::string session_id() const override { return temporary_ ? std::string() : session_; }
    bool temporary() const override { return temporary_; }
    Json channel() const override { return channel_; }
    int depth() const override { return 0; }
    std::string parent() const override { return {}; }
    bool prefix_mode() const override { return false; }
    std::string model_id() const override { return "fake::a"; }
    Json policy() const override { return policy_; }
    std::string mode() const override { return mode_; }
    bool tools_enabled() const override { return tools_on_; }
    std::stop_token stop() const override { return {}; }
    std::vector<std::string> tool_names() override {
        std::vector<std::string> out;
        if (!tools_on_) return out;
        for (const auto& [k, _] : w_->tools) out.push_back(k);
        return out;
    }
    CallResult run_call(const Json& call) override {
        auto [text, err] = w_->tools[call["name"].str()](call["arguments"]);
        return CallResult{text, err, Json()};
    }
    std::optional<Json> generate(const Json& messages, std::int64_t, std::string_view topic) override {
        w_->seen.push_back(messages);
        std::string text;
        for (const auto& c : w_->gen_chunks) text += c;
        send(obj({{"type", "assistant_start"}, {"topic", std::string(topic)}}));
        send(obj({{"type", "text"}, {"text", text}}));
        return obj({{"role", "assistant"}, {"content", text}});
    }
    Json knowledge(std::string_view) override { return Json(); }
    std::string quiet(const Json& messages) override {
        w_->seen.push_back(messages);
        return w_->quiet_reply;
    }
    Json resolve_agent(std::string_view id) override {
        auto it = w_->agents.find(std::string(id));
        return it == w_->agents.end() ? Json() : it->second;
    }
    bool switch_agent(const Json& target, const Json& policy, std::string_view mode, bool tools_enabled) override {
        if (!w_->can_switch) return false;
        agent_ = target;
        policy_ = policy;
        mode_ = std::string(mode);
        tools_on_ = tools_enabled;
        switched = true;
        return true;
    }
    void forget_topic_state() override { forgot = true; }

    std::vector<Json> events;
    Json policy_;
    std::string mode_ = "ask";
    bool tools_on_ = true;
    Json channel_;
    bool switched = false, forgot = false;

private:
    World* w_;
    Json agent_;
    std::string session_;
    bool temporary_;
};

Json agent_def(Json flows, std::initializer_list<Json::Member> extra = {}) {
    Json a = obj({{"id", "ag1"}, {"name", "Shop"}, {"instructions", "You are the shop assistant."}, {"permission_mode", "ask"},
                  {"flows", *clean_flows(flows)}, {"topics", Json::array()}});
    for (const auto& [k, v] : extra) a.set(k, v);
    return a;
}

struct Chat {
    World* w;
    Json agent;
    std::string session;
    bool temporary;
    Json messages = Json::array();
    Json topic_state;
    std::vector<Json> events;
    Json current_agent;
    Json policy;
    std::string mode = "ask";

    Chat(World& world, Json a, std::string s = "s1", bool temp = false)
        : w(&world), agent(std::move(a)), session(std::move(s)), temporary(temp), current_agent(agent) {}

    std::string say(const std::string& text) {
        messages.push_back(obj({{"role", "user"}, {"content", text}}));
        Json req = obj({{"messages", messages}, {"session_id", session}, {"topic_state", topic_state}});
        Host host(*w, current_agent, session, temporary);
        host.policy_ = policy;
        host.mode_ = mode;
        FlowRun run(host, req, FlowStorage{w->store.get()}, Date{2027, 3, 10});
        const bool handled = run.turn(messages);
        if (host.switched) current_agent = host.agent();
        policy = host.policy_;
        mode = host.mode_;
        events = host.events;
        if (!handled) {   // the normal agent loop answers (FakeProvider: "reply from a")
            const auto c = host.generate(arr({obj({{"role", "system"}, {"content", current_agent["instructions"]}})}), 0, "");
            (void)c;
            events = host.events;
        }
        for (const auto& e : events)
            if (e["type"] == Json("topic_state")) topic_state = e["state"];
        std::string reply;
        for (const auto& e : events)
            if (e["type"] == Json("text")) reply += e["text"].str();
        messages.push_back(obj({{"role", "assistant"}, {"content", reply}}));
        return reply;
    }
    std::vector<Json> trace(std::string_view event = {}) const {
        std::vector<Json> out;
        for (const auto& e : events)
            if (e["type"] == Json("flow") && (event.empty() || e["event"] == Json(std::string(event)))) out.push_back(e);
        return out;
    }
};

Json order_flow() {
    return obj({{"id", "order"}, {"name", "Order status"}, {"description", "Questions about where an order is"},
                {"trigger", obj({{"phrases", arr({"order status", "where is my order"})}})}, {"start", "q"},
                {"nodes", arr({obj({{"id", "q"}, {"type", "question"}, {"text", "What is your order number?"}, {"var", "num"}, {"entity", "number"},
                                    {"retry_text", "Please type the number only."}, {"max_retries", 1}, {"next", "c"}, {"fail_next", "nf"}}),
                               obj({{"id", "c"}, {"type", "condition"}, {"branches", arr({obj({{"expr", "num >= 1000"}, {"next", "t"}})})}, {"else_next", "old"}}),
                               obj({{"id", "t"}, {"type", "tool"}, {"tool", "lookup_order"}, {"args", obj({{"id", "{num}"}})}, {"var", "status"}, {"next", "m"}}),
                               obj({{"id", "m"}, {"type", "message"}, {"text", "Result: {status}"}, {"next", "s"}}),
                               obj({{"id", "s"}, {"type", "set"}, {"var", "global.last_order"}, {"expr", "num"}, {"next", "e"}}),
                               obj({{"id", "e"}, {"type", "end"}}),
                               obj({{"id", "old"}, {"type", "message"}, {"text", "Order {num} is too old to track."}, {"next", "e"}}),
                               obj({{"id", "nf"}, {"type", "end"}, {"text", "Let's try again later."}})})}});
}

}   // namespace

TEST(flows_multi_turn_question_condition_tool) {
    World w("multi");
    Chat chat(w, agent_def(arr({order_flow()})));
    CHECK_EQ(chat.say("Hi, what's my order status?"), std::string("What is your order number?"));
    auto tr = chat.trace();
    REQUIRE(tr.size() >= 3);
    CHECK(tr[0]["event"] == Json("started") && tr[1]["event"] == Json("node") && tr[2]["event"] == Json("waiting"));
    CHECK_EQ(chat.say("no idea"), std::string("Please type the number only."));
    CHECK(chat.trace("invalid")[0]["retries"] == Json(1));
    CHECK(chat.say("it's 1234").starts_with("Result: Order 1234 has shipped"));
    REQUIRE(w.tool_calls.size() == 1);
    CHECK(w.tool_calls[0] == obj({{"id", 1234}}));   // a lone {var} keeps its number type
    CHECK(w.tool_calls[0]["id"].is_int());
    CHECK(chat.trace("branch")[0]["branch"] == Json(1));
    const Json st = clean_state(w.store->load(*state_key("alice", "s1", false, "ag1")), Json::object());
    CHECK(st["flow"].is_null());
    CHECK(st["globals"] == obj({{"last_order", 1234}}));
    CHECK_EQ(chat.say("order status"), std::string("What is your order number?"));
    CHECK_EQ(chat.say("7"), std::string("Order 7 is too old to track."));
    (void)chat.say("where is my order");
    (void)chat.say("x");
    CHECK_EQ(chat.say("y"), std::string("Let's try again later."));
}

TEST(flows_state_survives_restart_and_is_per_conversation) {
    World w("restart");
    Chat chat(w, agent_def(arr({order_flow()})));
    (void)chat.say("order status");
    w.tools["lookup_order"] = [](const Json& a) { return std::pair<std::string, bool>{"ok " + to_text(a["id"]), false}; };
    CHECK(chat.say("2001").starts_with("Result: ok 2001"));   // a fresh FlowRun reading the same table
    Chat second(w, agent_def(arr({order_flow()})), "s2");
    CHECK_EQ(second.say("2001"), std::string("reply from a"));
}

TEST(flows_temporary_chat_keeps_state_client_side_and_rejects_tampering) {
    World w("temp");
    Chat chat(w, agent_def(arr({order_flow()})), "", true);
    (void)chat.say("order status");
    CHECK(chat.topic_state["flows"]["awaiting"] == Json("q") && chat.topic_state["flows"]["flow"] == Json("order"));
    CHECK(chat.say("1500").starts_with("Result:"));
    (void)chat.say("order status");
    chat.topic_state = obj({{"flows", obj({{"flow", "order"}, {"awaiting", "t"}, {"vars", obj({{"num", 99999}})}})}});   // a tool node cannot wait
    CHECK_EQ(chat.say("hello"), std::string("reply from a"));
    CHECK(w.tool_calls.size() == 1);
}

TEST(flows_step_limit_stops_a_long_flow) {
    World w("steps");
    Json nodes = Json::array();
    for (int i = 0; i < 60; ++i)
        nodes.push_back(obj({{"id", std::format("s{}", i)}, {"type", "set"}, {"var", "n"}, {"expr", std::to_string(i)}, {"next", std::format("s{}", i + 1)}}));
    nodes.push_back(obj({{"id", "s60"}, {"type", "end"}, {"text", "never"}}));
    const Json lng = obj({{"id", "long"}, {"name", "Long"}, {"trigger", obj({{"phrases", arr({"count"})}})}, {"start", "s0"}, {"nodes", nodes}});
    std::size_t errors = 0;
    for (const auto& e : validate_flow(*clean_flow(lng), Json())->items())
        if (e["level"] == Json("error")) ++errors;
    CHECK_EQ(errors, std::size_t{0});
    Chat chat(w, agent_def(arr({lng})));
    CHECK_EQ(chat.say("count please"), std::string("Sorry, something went wrong on my side. Could you say that again?"));
    CHECK(chat.trace("error")[0]["message"].str().find("50 steps") != std::string::npos);
    CHECK_EQ(chat.say("hello"), std::string("reply from a"));
}

TEST(flows_cycle_across_flows_and_self_handoff_are_stopped) {
    // goto_flow chains are not seen by per-flow validation: the per-turn step limit stops them
    World w("cycle");
    const Json f1 = obj({{"id", "f1"}, {"name", "One"}, {"trigger", obj({{"phrases", arr({"ping"})}})}, {"start", "g"},
                         {"nodes", arr({obj({{"id", "g"}, {"type", "goto_flow"}, {"flow", "f2"}})})}});
    const Json f2 = obj({{"id", "f2"}, {"name", "Two"}, {"trigger", obj({{"phrases", arr({"pong"})}})}, {"start", "g"},
                         {"nodes", arr({obj({{"id", "g"}, {"type", "goto_flow"}, {"flow", "f1"}})})}});
    const Json self = obj({{"id", "me"}, {"name", "Me"}, {"trigger", obj({{"phrases", arr({"loop"})}})}, {"start", "g"},
                           {"nodes", arr({obj({{"id", "g"}, {"type", "goto_flow"}, {"flow", "me"}})})}});
    Chat chat(w, agent_def(arr({f1, f2, self})));
    CHECK_EQ(chat.say("ping"), std::string("Sorry, something went wrong on my side. Could you say that again?"));
    CHECK(chat.trace("error")[0]["message"].str().find("50 steps") != std::string::npos);
    CHECK(chat.trace("handoff").size() < 60);
    CHECK_EQ(chat.say("loop"), std::string("Sorry, something went wrong on my side. Could you say that again?"));
    // an error flow that itself loops gets only 10 steps and then ends
    const Json bad_err = obj({{"id", "err"}, {"name", "Oops"}, {"system", "error"}, {"start", "g"},
                              {"nodes", arr({obj({{"id", "g"}, {"type", "goto_flow"}, {"flow", "f1"}})})}});
    Chat c2(w, agent_def(arr({f1, f2, bad_err})), "s9");
    (void)c2.say("ping");
    CHECK_EQ(c2.trace("error").size(), std::size_t{2});
    const Json st = w.store->load(*state_key("alice", "s9", false, "ag1"));
    CHECK(!st.truthy() || st["flow"].is_null());
}

TEST(flows_generate_node_and_custom_error_flow) {
    World w("gen");
    w.gen_chunks = {"Our hours are 9 to 5."};
    const Json gen = obj({{"id", "g"}, {"name", "Hours"}, {"trigger", obj({{"phrases", arr({"hours"})}})}, {"start", "a"},
                          {"nodes", arr({obj({{"id", "a"}, {"type", "generate"}, {"instructions", "Answer briefly for {sys.channel}."}, {"var", "ans"}, {"next", "b"}}),
                                         obj({{"id", "b"}, {"type", "message"}, {"text", "({ans})"}})})}});
    const Json broken = obj({{"id", "b"}, {"name", "Broken"}, {"trigger", obj({{"phrases", arr({"refund"})}})}, {"start", "t"},
                             {"nodes", arr({obj({{"id", "t"}, {"type", "tool"}, {"tool", "no_such_tool"}})})}});
    const Json err = obj({{"id", "err"}, {"name", "Oops"}, {"system", "error"}, {"start", "m"},
                          {"nodes", arr({obj({{"id", "m"}, {"type", "message"}, {"text", "Custom error."}})})}});
    Chat chat(w, agent_def(arr({gen, broken, err})));
    CHECK_EQ(chat.say("opening hours?"), std::string("Our hours are 9 to 5.(Our hours are 9 to 5.)"));
    const std::string sys = w.seen.back()[0]["content"].str();
    CHECK(sys.find("Answer briefly for chat.") != std::string::npos && sys.find("shop assistant") != std::string::npos);
    CHECK_EQ(chat.say("I want a refund"), std::string("Custom error."));
}

TEST(flows_intent_is_cached_and_unsure_goes_to_fallback) {
    clear_intent_cache();
    World w("intent");
    const Json ret = obj({{"id", "ret"}, {"name", "Returns"}, {"description", "The user wants to send a product back"},
                          {"trigger", obj({{"intent", true}, {"threshold", 0.7}})}, {"start", "m"},
                          {"nodes", arr({obj({{"id", "m"}, {"type", "message"}, {"text", "Returns: ok."}})})}});
    const Json fb = obj({{"id", "fb"}, {"name", "Fallback"}, {"system", "fallback"}, {"start", "m"},
                         {"nodes", arr({obj({{"id", "m"}, {"type", "message"}, {"text", "Sorry, I can help with returns only."}})})}});
    w.quiet_reply = R"({"flow": 1, "confidence": 0.9})";
    Chat chat(w, agent_def(arr({ret, fb})));
    CHECK_EQ(chat.say("this jacket does not fit, can I give it back"), std::string("Returns: ok."));
    CHECK(chat.trace("started")[0]["trigger"] == Json("intent"));
    const std::size_t n = w.seen.size();
    Chat chat2(w, agent_def(arr({ret, fb})), "s9");
    CHECK_EQ(chat2.say("this jacket does not fit, can I give it back"), std::string("Returns: ok."));
    CHECK_EQ(w.seen.size(), n);   // same message: no second model call
    w.quiet_reply = R"({"flow": 1, "confidence": 0.4})";
    CHECK_EQ(chat.say("what is the weather"), std::string("Sorry, I can help with returns only."));
    CHECK(chat.trace("started")[0]["trigger"] == Json("model unsure"));
    // the cache is bounded
    for (int i = 0; i < 300; ++i) (void)chat.say(std::format("message number {}", i));
    CHECK(intent_cache_size() <= kIntentCache);
}

TEST(flows_greeting_escalate_default_and_no_match_goes_to_model) {
    World w("greet");
    const Json greet = obj({{"id", "hi"}, {"name", "Greeting"}, {"system", "greeting"}, {"start", "m"},
                            {"nodes", arr({obj({{"id", "m"}, {"type", "message"}, {"text", "Welcome to {sys.agent}! Today is {sys.date}."}})})}});
    Chat chat(w, agent_def(arr({order_flow(), greet})));
    CHECK_EQ(chat.say("hello"), std::string("Welcome to Shop! Today is 2027-03-10."));
    CHECK_EQ(chat.say("hello again"), std::string("reply from a"));
    CHECK(chat.say("can I talk to a human?").starts_with("I'm passing this conversation to a person"));
    CHECK(!chat.trace("escalate").empty());
    const Json off = obj({{"id", "esc"}, {"name", "No escalate"}, {"system", "escalate"}, {"enabled", false}, {"start", "m"},
                          {"nodes", arr({obj({{"id", "m"}, {"type", "message"}, {"text", "x"}})})}});
    Chat chat2(w, agent_def(arr({order_flow(), off})), "s3");
    CHECK_EQ(chat2.say("can I talk to a human?"), std::string("reply from a"));
}

TEST(flows_interrupt_handoff_skip_known_and_end_conversation) {
    World w("handoff");
    const Json profile = obj({{"id", "p"}, {"name", "Profile"}, {"trigger", obj({{"phrases", arr({"my name"})}})}, {"start", "q"},
                              {"nodes", arr({obj({{"id", "q"}, {"type", "question"}, {"text", "Your name?"}, {"var", "global.name"}, {"entity", "text"}, {"next", "g"}}),
                                             obj({{"id", "g"}, {"type", "goto_flow"}, {"flow", "hello"}})})}});
    const Json hello = obj({{"id", "hello"}, {"name", "Hello"}, {"trigger", obj({{"phrases", arr({"say hello"})}})}, {"start", "q"},
                            {"nodes", arr({obj({{"id", "q"}, {"type", "question"}, {"text", "Name?"}, {"var", "global.name"}, {"skip_if_known", true}, {"next", "m"}}),
                                           obj({{"id", "m"}, {"type", "message"}, {"text", "Hello {global.name}!"}, {"next", "c"}}),
                                           obj({{"id", "c"}, {"type", "question"}, {"text", "Pick one"}, {"var", "pick"}, {"entity", "choice"},
                                                {"options", arr({"Stay", "Leave"})}, {"next", "d"}}),
                                           obj({{"id", "d"}, {"type", "condition"}, {"branches", arr({obj({{"expr", "pick == 'leave'"}, {"next", "bye"}})})}, {"else_next", "m"}}),
                                           obj({{"id", "bye"}, {"type", "end"}, {"scope", "conversation"}, {"text", "Bye."}})})}});
    Chat chat(w, agent_def(arr({order_flow(), profile, hello})));
    CHECK_EQ(chat.say("set my name"), std::string("Your name?"));
    CHECK_EQ(chat.say("Ada"), std::string("Hello Ada!\n\nPick one"));
    CHECK(chat.trace("handoff")[0]["to_flow"] == Json("hello"));
    CHECK(chat.trace("choices")[0]["options"] == arr({"Stay", "Leave"}));
    CHECK_EQ(chat.say("order status"), std::string("What is your order number?"));
    CHECK(!chat.trace("interrupted").empty());
    CHECK_EQ(chat.say("say hello"), std::string("Hello Ada!\n\nPick one"));
    CHECK_EQ(chat.say("2"), std::string("Bye."));
    CHECK_EQ(chat.say("say hello"), std::string("Name?"));
}

TEST(flows_handoff_to_another_agent_and_fail_closed) {
    World w("agents");
    w.agents["ag2"] = obj({{"id", "ag2"}, {"name", "Billing"}, {"instructions", "You are billing."}, {"permission_mode", "auto"}});
    const Json flow = obj({{"id", "bill"}, {"name", "Billing"}, {"trigger", obj({{"phrases", arr({"invoice"})}})}, {"start", "h"},
                           {"nodes", arr({obj({{"id", "h"}, {"type", "goto_agent"}, {"agent", "ag2"}, {"text", "Passing you to billing."}})})}});
    Chat chat(w, agent_def(arr({flow})));
    const std::string reply = chat.say("question about my invoice");
    CHECK(reply.starts_with("Passing you to billing.") && reply.ends_with("reply from a"));
    CHECK(chat.current_agent["name"] == Json("Billing"));
    CHECK_EQ(chat.mode, std::string("ask"));   // never more than the stricter of the two modes
    CHECK_EQ(chat.say("and another thing"), std::string("reply from a"));
    CHECK(chat.current_agent["name"] == Json("Billing"));   // the conversation stays with billing
    // a target the resolver refuses (another account's private agent): the error flow answers
    w.agents.erase("ag2");
    Chat chat2(w, agent_def(arr({flow})), "s5");
    CHECK_EQ(chat2.say("invoice"), std::string("Sorry, something went wrong on my side. Could you say that again?"));
    // a run that cannot switch agents (no agent bridge) fails closed the same way
    w.agents["ag2"] = obj({{"id", "ag2"}, {"name", "Billing"}});
    w.can_switch = false;
    Chat chat3(w, agent_def(arr({flow})), "s6");
    CHECK_EQ(chat3.say("invoice"), std::string("Sorry, something went wrong on my side. Could you say that again?"));
    CHECK(chat3.current_agent["name"] == Json("Shop"));
}

TEST(flows_handoff_never_gains_power) {
    // AG-3 shape: an unattended caller (no approvals, no host tools) handing off to an agent whose own policy is wider
    const Json caller = obj({{"all", false}, {"names", arr({"read_file", "web_search"})}, {"mcp", false}, {"custom", false},
                             {"auto_mode", false}, {"author_code", false}, {"ssrf_guard", true}, {"no_approval", true},
                             {"preapproved", Json::array()}});
    const Json wide = obj({{"all", true}, {"names", Json::array()}, {"mcp", true}, {"custom", true}, {"auto_mode", true},
                           {"author_code", true}, {"ssrf_guard", false}});
    auto h = FlowRun::handoff_terms(caller, "auto", true, obj({{"_handoff_policy", wide}, {"permission_mode", "auto"}, {"tools_enabled", true}}));
    CHECK(h.policy["all"] == Json(false));
    CHECK(h.policy["names"] == arr({"read_file", "web_search"}));
    CHECK(h.policy["mcp"] == Json(false) && h.policy["custom"] == Json(false) && h.policy["auto_mode"] == Json(false));
    CHECK(h.policy["no_approval"] == Json(true) && h.policy["ssrf_guard"] == Json(true));
    CHECK_EQ(h.mode, std::string("ask"));
    // the target's narrower policy narrows the caller (names intersected), and tools off on either side stay off
    const Json narrow = obj({{"all", false}, {"names", arr({"read_file"})}, {"auto_mode", true}});
    auto h2 = FlowRun::handoff_terms(wide, "auto", true, obj({{"_handoff_policy", narrow}, {"tools_enabled", false}}));
    CHECK(h2.policy["names"] == arr({"read_file"}));
    CHECK(!h2.tools_enabled);
    CHECK_EQ(h2.mode, std::string("ask"));   // target without a mode counts as ask
    auto h3 = FlowRun::handoff_terms(Json(), "plan", false, obj({{"permission_mode", "auto"}}));
    CHECK(h3.policy.is_null() && h3.mode == "plan" && !h3.tools_enabled);
    // auto survives only when both sides allow it and nothing forbids approvals
    auto h4 = FlowRun::handoff_terms(wide, "auto", true, obj({{"_handoff_policy", wide}, {"permission_mode", "auto"}}));
    CHECK_EQ(h4.mode, std::string("auto"));
}

TEST(flows_with_errors_never_run_and_plain_agents_still_work) {
    World w("errors");
    Json bad = order_flow();
    Json nodes = Json::array();
    nodes.push_back(bad["nodes"][0]);
    nodes.push_back(bad["nodes"][1]);
    bad.set("nodes", nodes);
    Chat chat(w, agent_def(arr({bad})));
    CHECK_EQ(chat.say("order status"), std::string("reply from a"));
    Chat plain(w, obj({{"id", "ag3"}, {"name", "Plain"}, {"permission_mode", "ask"}}), "s7");
    CHECK_EQ(plain.say("order status"), std::string("reply from a"));
    Json off = order_flow();
    off.set("enabled", false);
    Chat disabled(w, agent_def(arr({off})), "s8");
    CHECK_EQ(disabled.say("order status"), std::string("reply from a"));
}

TEST(flows_tool_arguments_are_data_and_huge_text_is_capped) {
    World w("data");
    const Json f = obj({{"id", "d"}, {"name", "Data"}, {"trigger", obj({{"phrases", arr({"go"})}})}, {"start", "q"},
                        {"nodes", arr({obj({{"id", "q"}, {"type", "question"}, {"text", "Say"}, {"var", "v"}, {"entity", "text"}, {"next", "t"}}),
                                       obj({{"id", "t"}, {"type", "tool"}, {"tool", "lookup_order"}, {"args", obj({{"id", "{v}"}, {"q", "x{v}"}})}, {"next", "m"}}),
                                       obj({{"id", "m"}, {"type", "message"}, {"text", "{v}{v}{v}"}})})}});
    Chat chat(w, agent_def(arr({f})));
    (void)chat.say("go");
    (void)chat.say("{global.secret} and {sys.user_id}");
    REQUIRE(!w.tool_calls.empty());
    CHECK(w.tool_calls[0]["id"] == Json("{global.secret} and {sys.user_id}"));
    CHECK(w.tool_calls[0]["q"] == Json("x{global.secret} and {sys.user_id}"));
    Chat big(w, agent_def(arr({f})), "s2");
    (void)big.say("go");
    const std::string reply = big.say(std::string(20000, 'w'));
    CHECK(reply.size() <= kMaxText * 2);
}
