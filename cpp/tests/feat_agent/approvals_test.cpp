// Approvals (bound to run, call id, account and argument digest) and tool policies (never widened for nested runs).
#include <thread>

#include "astrala/feat_agent/agent.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_agent;
using namespace std::chrono_literals;

namespace {
ApprovalBroker::Ticket ticket(std::string id, std::string user, std::uint64_t run, Json rules = Json::array()) {
    return ApprovalBroker::Ticket{std::move(id), std::move(user), run, args_digest(Json::object({{"a", 1}})), std::move(rules)};
}
// Answers `call` from another thread once the ticket is open.
std::string answered(ApprovalBroker& b, std::string_view call, std::uint64_t run, std::function<bool()> answer) {
    std::jthread t([&] {
        for (int i = 0; i < 500 && !answer(); ++i) std::this_thread::sleep_for(2ms);
    });
    return b.wait(call, run, {}, 5s);
}
}   // namespace

TEST(approval_only_from_the_owning_account) {
    ApprovalBroker b;
    const auto run = ApprovalBroker::new_run_token();
    REQUIRE(b.open(ticket("c1", "alice", run)).has_value());
    CHECK(!b.resolve("c1", "allow", "bob", nullptr, nullptr));   // somebody else's card
    CHECK(!b.resolve("cX", "allow", "alice", nullptr, nullptr));  // no such card
    const std::string got = answered(b, "c1", run, [&] { return b.resolve("c1", "allow", "alice", nullptr, nullptr); });
    CHECK_EQ(got, std::string("allow"));
    CHECK_EQ(b.pending(), std::size_t{0});
    CHECK(!b.resolve("c1", "allow", "alice", nullptr, nullptr));  // answered once only
}

TEST(approval_bound_to_the_run) {
    ApprovalBroker b;
    const auto run = ApprovalBroker::new_run_token();
    const auto other = ApprovalBroker::new_run_token();
    REQUIRE(b.open(ticket("c2", "alice", run)).has_value());
    CHECK_EQ(b.wait("c2", other, {}, 50ms), std::string("deny"));   // another run cannot collect this answer
    CHECK(!b.open(ticket("c2", "alice", other)).has_value());        // a second pending call with the same id
    CHECK_EQ(b.wait("c2", run, {}, 20ms), std::string("deny"));     // unanswered: timeout = deny
}

TEST(approval_unknown_decision_is_deny_and_stop_denies) {
    ApprovalBroker b;
    const auto run = ApprovalBroker::new_run_token();
    REQUIRE(b.open(ticket("c3", "alice", run)).has_value());
    CHECK_EQ(answered(b, "c3", run, [&] { return b.resolve("c3", "yes please", "alice", nullptr, nullptr); }), std::string("deny"));
    REQUIRE(b.open(ticket("c4", "alice", run)).has_value());
    std::stop_source src;
    std::jthread t([&] {
        std::this_thread::sleep_for(30ms);
        src.request_stop();
    });
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_EQ(b.wait("c4", run, src.get_token(), 10s), std::string("deny"));
    CHECK(std::chrono::steady_clock::now() - t0 < 2s);
}

namespace {
class Rules final : public PermissionRules {
public:
    std::vector<std::string> added;
    std::string evaluate(std::string_view, std::string_view, const Json&, std::string_view) override { return ""; }
    Json suggestions(std::string_view, const Json&, std::string_view) override { return Json::array(); }
    Status add_rule(std::string_view user, std::string_view effect, std::string_view tool, std::string_view pattern) override {
        added.push_back(std::format("{}:{}:{}:{}", user, effect, tool, pattern));
        return {};
    }
    std::pair<std::string, std::string> command_verdict(std::string_view, std::string_view) override { return {"", ""}; }
};
}   // namespace

TEST(rule_answer_only_for_an_offered_rule) {
    ApprovalBroker b;
    Rules rules;
    const auto run = ApprovalBroker::new_run_token();
    const Json offered = Json::object({{"effect", "allow"}, {"tool", "run_command"}, {"pattern", "git status"}});
    REQUIRE(b.open(ticket("c5", "alice", run, Json(Json::Array{offered}))).has_value());
    const Json forged = Json::object({{"effect", "allow"}, {"tool", "run_command"}, {"pattern", "*"}});
    CHECK(!b.resolve("c5", "allow", "alice", &forged, &rules));
    CHECK(!b.resolve("c5", "allow", "alice", &offered, nullptr));   // no rules package: a rule answer is refused
    CHECK(rules.added.empty());
    CHECK_EQ(answered(b, "c5", run, [&] { return b.resolve("c5", "allow", "alice", &offered, &rules); }), std::string("rule"));
    REQUIRE(rules.added.size() == 1);
    CHECK_EQ(rules.added[0], std::string("alice:allow:run_command:git status"));
}

TEST(args_digest_is_canonical) {
    CHECK_EQ(args_digest(Json::object({{"a", 1}, {"b", 2}})), args_digest(Json::object({{"b", 2}, {"a", 1}})));
    CHECK(args_digest(Json::object({{"a", 1}})) != args_digest(Json::object({{"a", 2}})));
}

TEST(narrow_policy_never_widens) {
    const Json parent = Json::object({{"all", false}, {"names", Json(Json::Array{"read_file", "web_fetch"})}, {"mcp", false},
                                      {"auto_mode", false}, {"author_code", false}, {"custom", false}, {"ssrf_guard", true},
                                      {"no_approval", false}, {"preapproved", Json::array()}});
    const Json child_all = Json::object({{"all", true}, {"names", Json::array()}, {"mcp", true}, {"auto_mode", true},
                                         {"author_code", true}, {"custom", true}, {"ssrf_guard", false}, {"no_approval", false},
                                         {"preapproved", Json::array()}});
    const Json n = narrow_policy(parent, child_all);
    CHECK(!n["all"].truthy());
    CHECK_EQ(n["names"].size(), std::size_t{2});
    CHECK(!n["mcp"].truthy());
    CHECK(!n["auto_mode"].truthy());
    CHECK(!n["custom"].truthy());
    CHECK(n["ssrf_guard"].truthy());
    const Json child = Json::object({{"all", false}, {"names", Json(Json::Array{"web_fetch", "run_command"})}});
    const Json m = narrow_policy(parent, child);
    REQUIRE(m["names"].size() == 1);
    CHECK_EQ(m["names"][0].str(), std::string("web_fetch"));
    CHECK(narrow_policy(Json(), child)["names"].size() == 2);   // local mode parent = everything
    // preapproved: intersected when both sides list some, else the side that has a list; no_approval sticks.
    const Json pub = Json::object({{"all", false}, {"names", Json(Json::Array{"web_fetch"})}, {"no_approval", true},
                                   {"preapproved", Json(Json::Array{"web_fetch", "x"})}});
    const Json q = narrow_policy(pub, Json::object({{"all", true}, {"preapproved", Json(Json::Array{"x"})}}));
    CHECK(q["no_approval"].truthy());
    REQUIRE(q["preapproved"].size() == 1);
    CHECK_EQ(q["preapproved"][0].str(), std::string("x"));
    CHECK(!narrow_policy(child, child).contains("no_approval"));
}

TEST(unattended_policy_has_no_host_tools) {
    const Json p = unattended_policy(Json(), {"my_host_tool"});
    CHECK(!p["all"].truthy());
    CHECK(p["no_approval"].truthy());
    CHECK(p["ssrf_guard"].truthy());
    CHECK(!p["auto_mode"].truthy());
    for (const auto& n : p["names"].items()) {
        CHECK(n.str() != "run_command");
        CHECK(n.str() != "write_file");
        CHECK(n.str() != "read_file");
        CHECK(n.str() != "my_host_tool");
    }
    const Json base = Json::object({{"all", false}, {"names", Json(Json::Array{"run_command", "web_fetch", "my_host_tool"})}});
    const Json q = unattended_policy(base, {"my_host_tool"});
    REQUIRE(q["names"].size() == 1);
    CHECK_EQ(q["names"][0].str(), std::string("web_fetch"));
}

TEST(recorder_nests_subagent_events) {
    Recorder r(Json(Json::Array{Json::object({{"role", "user"}, {"content", "hi"}})}));
    r.feed(Json::object({{"type", "assistant_start"}}));
    r.feed(Json::object({{"type", "text"}, {"text", "ok"}}));
    r.feed(Json::object({{"type", "tool_call"}, {"id", "d1"}, {"name", "delegate"}, {"arguments", Json::object()}}));
    r.feed(Json::object({{"type", "assistant_start"}, {"parent", "d1"}}));
    r.feed(Json::object({{"type", "text"}, {"text", "sub"}, {"parent", "d1"}}));
    r.feed(Json::object({{"type", "text"}, {"text", "lost"}, {"parent", "nope"}}));
    r.feed(Json::object({{"type", "tool_result"}, {"id", "d1"}, {"name", "delegate"}, {"content", "done"}, {"is_error", false}}));
    r.feed(Json::object({{"type", "assistant_start"}}));   // empty: dropped by result()
    r.feed(Json::object({{"type", "error"}, {"message", "boom"}}));
    const Json out = r.result();
    REQUIRE(out.size() == 4);
    CHECK_EQ(out[1]["content"].str(), std::string("ok"));
    CHECK_EQ(out[1]["tool_calls"][0]["sub"][0]["content"].str(), std::string("sub"));
    CHECK_EQ(out[2]["role"].str(), std::string("tool"));
    CHECK_EQ(out[3]["role"].str(), std::string("notice"));
    CHECK(out[3]["error"].truthy());
}
