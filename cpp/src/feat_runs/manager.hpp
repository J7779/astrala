// The background-run engine: queue, per-account and global limits, one-at-a-time batches, the event log every page
// can attach to and replay (seq = SSE id), approvals (inbox, timeout, automatic refusal when nobody can answer),
// cancel, restart recovery and retention. Python matched: astrala/runs.py (RunManager, Live), and the execution
// half of astrala/features/runs.py (execute, principal_for, resolve, key checks at start, _on_finish, _book_on_key).
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/events.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/db/database.hpp"

namespace astrala::feat_runs {

inline constexpr std::int64_t kMaxEvents = 20'000;     // runs.MAX_EVENTS (stored per run; later text deltas dropped)
inline constexpr std::size_t kMaxResult = 100'000;     // runs.MAX_RESULT (code points)
inline constexpr std::size_t kMaxSummary = 300;
inline constexpr std::size_t kMaxErrorText = 2000;
inline constexpr std::size_t kEventsPage = 5000;       // events_after default limit
inline constexpr std::chrono::milliseconds kFlushEvery{500};
inline constexpr std::chrono::seconds kStopGrace{60};  // how long a stopped run may take to say "done"
inline constexpr std::string_view kInterrupted = "Interrupted: the server stopped while this run was in progress.";
inline constexpr std::string_view kOwnerGone = "The account that owns this run is disabled or gone.";

// ASTRALA_RUNS_* (features/runs.py LIMITS).
struct Limits {
    int per_user = 2;
    int global = 4;
    double approval_timeout = 900;
    double tick = 30;
    double min_interval = 300;
    int max_schedules = 20;
    int max_queued = 200;
    // Reads the environment with Python's defaults and floors (tick >= 0.2, min_interval >= 1).
    [[nodiscard]] static Limits from_env();
};

// How a run is executed: the agent loop of the core contract by default; tests plug a fake with
// svc.provide<feat_runs::Executor>(). Implementations are thread-safe.
class Executor {
public:
    Executor() = default;
    Executor(const Executor&) = delete;
    Executor& operator=(const Executor&) = delete;
    virtual ~Executor() = default;
    // Binds `request` to `principal` (server._prepare_run) and starts it; `policy` (when set) narrows the tool
    // policy of the prepared request. The handle's queue ends with a "done" event.
    [[nodiscard]] virtual std::expected<std::unique_ptr<app::RunHandle>, app::HttpError>
    start(app::Services& svc, const app::Principal& principal, Json request, const std::optional<Json>& policy) = 0;
    // Answers a pending approval for the run's owner (agent.resolve_permission).
    virtual bool resolve(app::Services& svc, std::string_view call_id, std::string_view decision, const app::Principal& owner) = 0;
};

// The default: svc.agent().prepare_for + svc.runs().start(agent.run), as feat_agent::start_run does.
[[nodiscard]] std::shared_ptr<Executor> agent_executor();

// Narrows a prepared request's tool policy with `extra` (never widens): names intersected, the flags and-ed.
[[nodiscard]] Json narrow_policy(const Json& base, const Json& extra);
// The policy of a run nobody can watch in server mode, and of every API-key run (runs.key_policy shape): the
// account's tools minus everything that acts on the server, no MCP, no custom code, no Auto, web fetch guarded.
[[nodiscard]] Json unattended_policy(app::Services& svc, const app::Principal& principal);

// The `via` of a run's principal: Python's via="run" (core item 31). Checks in the core, feat_auth and feat_agent that
// read `via` are listed in test runs_principal_via_is_not_branched_on.
inline constexpr app::Via kRunVia = app::Via::run;
// features/runs.principal_for: the owner with the CURRENT role, or nullopt when the account is disabled or gone.
[[nodiscard]] std::optional<app::Principal> principal_for(app::Services& svc, std::string_view user);
// features/runs.key_problem for an api_keys row (null = no such key).
[[nodiscard]] std::optional<std::string> key_problem(const Json& key, double now);
// features/runs.key_budget.
[[nodiscard]] std::optional<std::string> key_budget(app::Services& svc, const Json& key, double now);
// apicompat.model_allowed.
[[nodiscard]] bool key_model_ok(const Json& key, std::string_view model_id);
// features/runs.run_model: the model a run with this spec will use.
[[nodiscard]] std::string run_model(app::Services& svc, const Json& spec);

inline constexpr std::size_t kWatchQueue = 2048;   // items one attached stream may have waiting (then it re-reads)
inline constexpr std::chrono::seconds kKeepAlive{15}; // features/runs.run_events: ": keep-alive" after 15 s idle

// One attached event stream (features/runs subscribe / unsubscribe). The run only ever appends to `items` under the
// manager's lock and never waits for a watcher: when a watcher falls kWatchQueue items behind, its queue is dropped
// and `lagged` set, and the watcher re-reads the stored events after the last seq it sent (live-only "progress"
// frames in the dropped part are lost, as they would be for a page that reconnects).
struct Watch {
    std::deque<std::pair<std::optional<std::int64_t>, Json>> items;   // (seq or nullopt for live-only, event)
    bool lagged = false;
    bool ended = false;   // the run left the live set (or the manager is closing)
};

// What RunManager::pull hands a watcher.
struct Pulled {
    std::vector<std::pair<std::optional<std::int64_t>, Json>> items;
    bool lagged = false;
    bool ended = false;
    bool idle = false;    // nothing happened for the whole wait
};

struct StartOptions {
    std::string kind = "run";
    std::optional<std::string> title, batch_id, schedule_id, retry_of;
    std::optional<std::int64_t> batch_index;
};

class RunManager {
public:
    RunManager(app::Services& svc, std::shared_ptr<Executor> executor, Limits limits);
    ~RunManager();
    RunManager(const RunManager&) = delete;
    RunManager& operator=(const RunManager&) = delete;

    // After a restart: running/waiting runs become failed ("Interrupted: ..."), queued runs are loaded again.
    [[nodiscard]] Json recover();
    // Starts the flusher (events to the database, approval timeouts, automatic refusals) and the queue.
    void begin();
    // Stops every run (they end "failed", Interrupted), waits for their threads, writes the events.
    void close();

    // Queues a run for `user` (spec from clean_spec) and returns its id.
    [[nodiscard]] Result<std::string> start(std::string_view user, const Json& spec, const StartOptions& options);
    // The runs_runs row as JSON (null when absent, not a valid id, or `user` is set and does not own it).
    [[nodiscard]] Json row(std::string_view rid, std::optional<std::string_view> user = std::nullopt);
    // Cancels a queued or running run; false when it is not live.
    bool cancel(std::string_view rid);
    // Answers the run's pending approval; false when the run does not wait for that call any more.
    bool approve(std::string_view rid, std::string_view call_id, std::string_view decision);
    // Pending approvals of `user` (every account when nullopt), oldest first.
    [[nodiscard]] Json pending_for(std::optional<std::string_view> user);
    // Stored events with seq > after (plus the live part not yet written), at most `limit`.
    [[nodiscard]] std::vector<std::pair<std::int64_t, Json>> events_after(std::string_view rid, std::int64_t after,
                                                                          std::size_t limit = kEventsPage);
    // Attaches a watcher to a live run; nullptr when the run is not live (any more).
    [[nodiscard]] std::shared_ptr<Watch> subscribe(std::string_view rid);
    void unsubscribe(std::string_view rid, const std::shared_ptr<Watch>& w);
    // Takes everything the watcher has waiting, waiting up to `wait` for something to arrive.
    [[nodiscard]] Pulled pull(const std::shared_ptr<Watch>& w, std::chrono::milliseconds wait, std::stop_token stop);
    // Number of watchers attached to a run (tests).
    [[nodiscard]] std::size_t watchers(std::string_view rid);
    // The live status of a run, or nullopt when it is not live (final).
    [[nodiscard]] std::optional<std::string> live_status(std::string_view rid);
    // Waits until the run has an event after `seq`, leaves the live set, or `timeout` passes.
    void wait_change(std::string_view rid, std::int64_t seq, std::chrono::milliseconds timeout, std::stop_token stop);
    // Whether the manager is closing (event streams end).
    [[nodiscard]] bool closing() const;
    // The account was disabled, set aside or deleted: its queued runs fail now, its running runs are stopped and fail.
    void account_off(std::string_view user);
    // Number of live (queued or executing) runs in a session (selftools._background_run).
    [[nodiscard]] bool session_busy(std::string_view session_id);
    // Retention (RunManager.purge).
    [[nodiscard]] Json purge(double days, double now, std::int64_t keep_per_user = 1000);
    // Called with the final row of every run that ends (features/runs._on_finish).
    void on_finish(std::function<void(const Json& row)> listener);
    // Writes buffered events now (tests).
    void flush_all();
    // One flusher step (approval timeouts, refusals, events, thread reaping); also run by the flusher thread.
    void housekeeping();
    [[nodiscard]] const Limits& limits() const noexcept { return limits_; }

private:
    struct Live;
    void pump_locked();
    void work(std::string rid, std::stop_token stop);
    bool set_status_locked(Live& lv, std::string_view status, std::vector<std::pair<std::string, db::Value>> cols);
    void event_locked(Live& lv, Json ev);
    void finish(const std::string& rid, std::string_view status, std::optional<std::string> error);
    void flush_locked(Live& lv);
    void clear_pending_locked(Live& lv);
    [[nodiscard]] double now() const noexcept;
    void log(std::string_view message) noexcept;

    app::Services& svc_;
    std::shared_ptr<Executor> executor_;
    Limits limits_;
    mutable std::mutex mu_;   // guards live_, workers_, finished_, listeners_, closing_, begun_; cv_ signalled on change
    std::condition_variable_any cv_;
    std::map<std::string, std::shared_ptr<Live>, std::less<>> live_;
    std::map<std::string, std::jthread, std::less<>> workers_;   // one per executing run
    std::vector<std::jthread> finished_;                         // threads of ended runs, joined by housekeeping
    std::vector<std::function<void(const Json&)>> listeners_;
    bool closing_ = false;
    bool begun_ = false;
    std::jthread flusher_;
};

}   // namespace astrala::feat_runs
