// WP-14 feat_studiotest (private): the studiotest feature's service. Routes of astrala/features/studiotest.py, the
// guarded and traced runs of the test pane and of suites, suite runs on the background pool, maintenance.
#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <vector>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_agent/run_seams.hpp"
#include "astrala/feat_studiotest/api.hpp"
#include "astrala/feat_studiotest/studiotest.hpp"

namespace astrala::feat_studiotest {

using namespace st;   // NOLINT(google-build-using-namespace): the logic of this package, used throughout

inline constexpr std::size_t kRunKeep = 30;          // RUN_KEEP: runs kept per suite
inline constexpr int kEventDays = 28;                // EVENT_DAYS
inline constexpr std::size_t kMaxSuitesPerAgent = 50;
inline constexpr std::size_t kMaxPaneMessages = 400;
inline constexpr std::size_t kMaxModelChars = 300;
inline constexpr std::size_t kMaxCheckText = 200'000;
inline constexpr std::size_t kEventDetailChars = 300, kEventQuestionChars = 500;
inline constexpr double kStaleRunSeconds = 86'400.0;
inline constexpr std::size_t kModCacheMax = 4096;     // MOD_CACHE_MAX
inline constexpr std::size_t kModBatchChars = 16'000; // MOD_BATCH_CHARS
inline constexpr std::uintmax_t kMaxKbFileBytes = 20ULL * 1024 * 1024;   // kb_files_of: one file
inline constexpr std::uintmax_t kMaxKbFilesTotal = 64ULL * 1024 * 1024;  // kb_files_of: all files of a solution
inline constexpr std::int64_t kInsightFeedback = 200;      // st_insights: feedback rows
inline constexpr std::int64_t kInsightSessions = 200;      // visible_sessions(limit)
inline constexpr std::int64_t kInsightRefusals = 100;      // st_insights: guardrail refusals
inline constexpr std::size_t kInsightReplyChars = 600;     // st_insights: reply excerpt
inline constexpr std::size_t kInsightGaps = 300;           // st_insights: gaps returned
inline constexpr std::size_t kTraceErrorChars = 300;       // install_search_observer: error text kept
inline constexpr std::size_t kUntrustedPeek = 200;         // OutputFilter: "<untrusted_content" looked for in s["text"][:200]
inline constexpr std::string_view kUnreadableGuardrails = "The guardrail settings of this agent cannot be read.";
inline constexpr std::string_view kGuardNotReady = "Guardrails are not available yet for this agent.";

class StudioTestService final : public StudioTest, public std::enable_shared_from_this<StudioTestService> {
public:
    explicit StudioTestService(app::Services& svc);
    ~StudioTestService() override;

    // StudioTest
    [[nodiscard]] std::expected<std::unique_ptr<app::RunHandle>, app::HttpError>
    test_chat(const app::Principal& principal, std::string_view agent_id, Json body, bool unattended) override;
    [[nodiscard]] std::optional<Json> guardrails(std::string_view agent_id) override;

    // Adds every /api/studiotest route.
    [[nodiscard]] Status install(app::Routes& routes);
    // startup(): the post_tool injection hook (every run) and the agent-deleted cleanup.
    [[nodiscard]] Status startup();
    // shutdown(): cancels the running suite runs.
    void shutdown() noexcept;
    // maintenance(): old guardrail events, stale runs.
    [[nodiscard]] Json maintenance();

    // RunGuard::begin for every agent run (feat_agent::RunGuard seam): the run's filter, nullptr when nothing applies
    // (no guardrails, no traced run, no environment values), an Error when the agent's settings cannot be read.
    [[nodiscard]] Result<std::unique_ptr<feat_agent::RunFilter>> begin_guard(const Json& prepared);
    // load_guardrails without Python's silent fallback: nullopt = none saved; Error = a row that cannot be read.
    [[nodiscard]] Result<std::optional<Json>> load_config(std::string_view agent_id);
    // A traced run (test pane, suite turn): the trace its filter observes (model calls, knowledge searches). The
    // returned token goes into the request as "_st_trace"; `mu` guards the trace.
    [[nodiscard]] std::string register_trace(Trace* trace, std::mutex* mu);
    void unregister_trace(const std::string& token);
    // Calls fn(trace) under the trace's lock when `token` is registered.
    void with_trace(const std::string& token, const std::function<void(Trace&)>& fn);
    // The values of {{env.NAME}} for an agent in one environment ({} when none).
    [[nodiscard]] Json env_values(std::string_view agent_id, std::string_view env);
    // Filters made and finished (tests: exactly one of each per guarded run).
    std::atomic<std::int64_t> guard_begins{0}, guard_finishes{0};
    // Runs `fn` while the suite run `run_id` is registered (tests wait for it).
    [[nodiscard]] bool running(std::string_view run_id);

private:
    struct Task {
        std::stop_source stop;
        std::atomic<bool> done{false};
        std::string user;
    };
    friend class StudioFilter;
    struct Info {
        std::string agent_id, user, session_id, channel, env, trace;
        bool test = false;
        Json cfg;   // null when guardrails are off
    };
    [[nodiscard]] static Info info_of(const Json& prepared);
    void record_event(const Info& info, const Json& ev, const std::optional<std::string>& question);
    [[nodiscard]] std::optional<std::string> check_request(const Info& info, Json& req, const app::EmitFn& emit, std::stop_token stop);
    [[nodiscard]] std::optional<bool> moderate(const Info& info, const Json& req, std::string_view text, std::string& why, std::stop_token stop);
    // _MOD_CACHE (process-wide in Python; per service here, which is one per app): verdicts keyed by agent, policy,
    // model and the exact text, oldest dropped past kModCacheMax.
    [[nodiscard]] static std::string mod_key(const Info& info, std::string_view text);
    [[nodiscard]] std::optional<std::pair<bool, std::string>> mod_get(const std::string& key);
    void mod_remember(const std::string& key, std::pair<bool, std::string> verdict);
    [[nodiscard]] std::pair<std::optional<bool>, std::string> moderate_text(const Info& info, const Json& req, const std::string& text,
                                                                            std::stop_token stop);
    [[nodiscard]] std::pair<std::optional<bool>, std::string> moderate_history(const Info& info, const Json& req,
                                                                               const std::vector<std::string>& texts, std::stop_token stop);
    void execute_run(const std::string& run_id, const Json& suite, const Json& cases, const Json& base_req,
                     const std::string& model, const app::Principal& principal, const std::shared_ptr<Task>& task);
    [[nodiscard]] Gate gate_for(const app::Principal& principal);
    [[nodiscard]] RunTurn turn_runner(const Json& base_req, const app::Principal& principal, bool deny_approvals, Gate gate,
                                      std::stop_token stop);
    [[nodiscard]] Judge judge_for(const std::string& model, const app::Principal& principal, Gate gate, std::stop_token stop);

    app::Services* svc_;
    std::mutex mu_;
    std::map<std::string, std::shared_ptr<Task>, std::less<>> tasks_;
    std::mutex mod_mu_;
    std::map<std::string, std::pair<bool, std::string>, std::less<>> mod_cache_;
    std::deque<std::string> mod_order_;
    std::mutex trace_mu_;
    std::map<std::string, std::pair<Trace*, std::mutex*>, std::less<>> traces_;
};

// The RunGuard every agent run asks (provided by whichever of this library's two features installs first). Until the
// studiotest service is attached it refuses the runs of agents that have guardrails saved, so a failed install never
// lets a guarded agent run unguarded.
class GuardGate final : public feat_agent::RunGuard {
public:
    explicit GuardGate(app::Services& svc) : svc_(&svc) {}
    // The real guard; before this, guarded agents are refused.
    void attach(const std::shared_ptr<StudioTestService>& service);
    [[nodiscard]] Result<std::unique_ptr<feat_agent::RunFilter>> begin(const Json& prepared) override;

private:
    app::Services* svc_;
    std::mutex mu_;
    std::weak_ptr<StudioTestService> service_;
};

}   // namespace astrala::feat_studiotest
