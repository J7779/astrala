// WP-14 feat_studiotest: agent testing logic without HTTP or database (astrala/studiotest.py): step traces of a run,
// expectations and their evaluation, test suites and runs (run_case, diff_runs), cases from a conversation, agent
// templates, solution files, environment variables and the "unanswered questions" scan.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_studiotest::st {

inline constexpr std::size_t kMaxCases = 200, kMaxTurns = 20, kMaxExpect = 20;   // studiotest.MAX_*
inline constexpr std::size_t kMaxText = 4000;                                     // studiotest.MAX_TEXT
inline constexpr std::size_t kMaxTurnUser = 20'000;
inline constexpr std::size_t kMaxSuites = 50;                                     // parse_solution
inline constexpr std::size_t kMaxEnvVars = 100, kMaxEnvValue = 2000;
inline constexpr std::size_t kMaxKbFile = 20u << 20, kMaxKbTotal = 64u << 20;
inline constexpr std::int64_t kSolutionVersion = 1;
inline constexpr std::string_view kQuotaStop = "quota_stop";   // Error code of a stop that ends the whole suite run
inline constexpr std::string_view kCancelled = "cancelled";    // Error code of a cancelled run (asyncio.CancelledError)

// studiotest.EXPECT_KINDS / EXPECT_LABELS / ENVS.
[[nodiscard]] const std::vector<std::string>& expect_kinds();
[[nodiscard]] std::string expect_label(std::string_view kind);
[[nodiscard]] const std::vector<std::string>& envs();
// uuid4().hex[:12].
[[nodiscard]] std::string new_id();
// time.strftime("%Y-%m-%dT%H:%M:%S") in local time.
[[nodiscard]] std::string local_timestamp();

// ---------------------------------------------------------------- trace
[[nodiscard]] std::string tool_kind(std::string_view name);
[[nodiscard]] Json files_touched(const Json& tools);
[[nodiscard]] std::vector<std::int64_t> cited_numbers(std::string_view reply);

// studiotest.Trace: built from the agent's event stream (and the model calls when observed). Not thread-safe: feed it
// from one thread (or under the caller's lock).
class Trace {
public:
    using Clock = std::function<double()>;   // seconds, monotonic (time.perf_counter)
    explicit Trace(std::string query = "", Clock clock = {});
    void feed(const Json& ev);
    void on_generate(std::string_view model, const Json& messages, const Json& tools, const Json& params);
    void on_search(const Json& kb, std::string_view query, const Json& res, double seconds, std::optional<std::string> error);
    [[nodiscard]] Json tokens() const;
    [[nodiscard]] Json result() const;
    // The last topic_state seen (nullopt = none: the caller keeps its own).
    [[nodiscard]] const std::optional<Json>& topic_state() const noexcept { return topic_state_; }
    [[nodiscard]] double now() const;
    // Trace.live: extra live events (kb_search) for the test stream; empty = none.
    std::function<void(Json)> live;

private:
    [[nodiscard]] Json knowledge(const Json& queries) const;
    Json* tool(const std::string& id);
    Clock clock_;
    double t0_ = 0;
    std::string query_;
    Json topic_, variables_;
    Json flows_ = Json::array();
    std::vector<std::pair<std::string, Json>> tools_;
    Json sources_ = Json::array(), generations_ = Json::array(), stats_ = Json::array(), guardrails_ = Json::array();
    Json notices_ = Json::array(), errors_ = Json::array(), searches_ = Json::array();
    Json context_ = Json::object();
    std::string reply_;
    std::optional<double> ttft_;
    std::optional<Json> topic_state_;
};

// ---------------------------------------------------------------- expectations
// normalize_expect: the clean expectation or Error{"invalid", Python's text}.
[[nodiscard]] Result<Json> normalize_expect(const Json& raw);
// evaluate(expect, reply, trace): {kind, label, ok, detail, model_judged}; judge expectations come back ok=null.
[[nodiscard]] Json evaluate(const Json& expect, std::string_view reply, const Json& trace);
[[nodiscard]] Json judge_messages(std::string_view criterion, std::string_view user, std::string_view reply);

// ---------------------------------------------------------------- suites
[[nodiscard]] Result<Json> normalize_case(const Json& raw, bool keep_id = true);
[[nodiscard]] Result<Json> normalize_suite(const Json& raw);
[[nodiscard]] Json suite_export(const Json& suite);
[[nodiscard]] Result<Json> suite_import(const Json& payload);

// One turn of a scripted conversation on the real agent loop.
struct TurnOutcome {
    Json trace;      // Trace::result()
    Json messages;   // the conversation after the turn
    Json state;      // topic_state
};
using RunTurn = std::function<Result<TurnOutcome>(const Json& messages, const Json& state)>;
// (ok | false | nullopt, reason). An Error with code kQuotaStop ends the run; any other error is a verdict "unclear".
using Judge = std::function<Result<std::pair<std::optional<bool>, std::string>>(std::string_view criterion, std::string_view user,
                                                                               std::string_view reply)>;
// run_case: plays one case. A turn error ends the case (recorded); an Error with code kQuotaStop is returned (the
// whole run stops, as Python's BaseException QuotaStop). `judge` empty = no model to judge.
[[nodiscard]] Result<Json> run_case(const Json& case_, const RunTurn& run_turn, const Judge& judge,
                                    const std::function<double()>& clock = {});
[[nodiscard]] Json diff_runs(const Json& previous, const Json& current);
[[nodiscard]] Result<Json> case_from_transcript(const Json& messages, const Json& traces, std::string_view name);

// ---------------------------------------------------------------- templates
[[nodiscard]] Json load_templates(const std::filesystem::path& folder);
[[nodiscard]] Json template_summary(const Json& t);

// ---------------------------------------------------------------- solutions
[[nodiscard]] Json build_solution(const Json& agent_export, const Json& guardrails, const Json& suites, const Json& env_vars,
                                  const Json& kb_files);
[[nodiscard]] Json mask(const Json& obj, int depth = 0);
// parse_solution: {agent, guardrails, suites, env_vars, kb_files: [{kb_index, kind, title, data (bytes as string)}], name}.
struct KbFile {
    std::int64_t kb_index = 0;
    std::string kind, title, data;
};
struct Solution {
    Json agent, guardrails, suites, env_vars;
    std::vector<KbFile> kb_files;
    std::string name;
};
[[nodiscard]] Result<Solution> parse_solution(const Json& payload);

// ---------------------------------------------------------------- environment variables
[[nodiscard]] std::optional<std::string> env_value_problem(const Json& value);
[[nodiscard]] Result<Json> clean_env_vars(const Json& raw);
[[nodiscard]] std::string substitute_env(std::string_view text, const Json& values);

// ---------------------------------------------------------------- unanswered questions
[[nodiscard]] Json scan_gaps(const Json& sessions, std::size_t limit = 200);

}   // namespace astrala::feat_studiotest::st
