// Background runs for other packages (management tools, flows, MCP): start a run on behalf of an account, ask
// whether a chat has a run in progress, read or cancel a run by id. Python matched: astrala/runs.start (the
// `_STARTER` seam set by astrala/features/runs.install: start_api), astrala/selftools._background_run, and the
// ownership rule of features/runs.my_run.
//
// Get it with `svc.find<astrala::feat_runs::RunsApi>()` (provided by the "runs" feature at install; nullptr when
// feat_runs is not in the build). Every call is thread-safe and may be made from any thread, including a run's.
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_runs {

class RunsApi {
public:
    RunsApi() = default;
    RunsApi(const RunsApi&) = delete;
    RunsApi& operator=(const RunsApi&) = delete;
    virtual ~RunsApi() = default;

    // runs.start(user, spec): queues a background run (kind "api") for account `user`. `spec` as for POST /api/runs:
    // {prompt, model?, agent_id?, cwd?, session_id?, mode?, max_turns?, tools_enabled?, allow?, interactive?}.
    // The run gets exactly what its owner has interactively, checked again when it starts: the owner's CURRENT
    // role and account state (a disabled or deleted account's run fails), the licence, the chat's owner, the agent's
    // visibility, the working-directory rule, the per-account and global limits, and in server mode the unattended
    // policy for a non-admin run with `interactive: false` (no host tools, no MCP, no custom code, no Auto, web
    // fetch guarded). clean_spec keeps only the fields above, so no caller can attach an API key (keys start runs
    // over HTTP only). No queue-length check (Python's start_api has none; the 429 is the HTTP route's).
    // Returns the new run id. Errors (Error.status / message are Python's):
    //   400 "invalid"   - "Unknown or disabled account." or clean_spec's ValueError text ("A prompt is required.", ...)
    //   404 "not_found" - "No such chat" / "No such agent" (not the account's, or invisible to it)
    //   403 / 400       - working directory refused / missing (validate_for texts)
    //   503 "unavailable" - "Background runs are not available." (the feature is not running: before startup,
    //                       after shutdown)
    [[nodiscard]] virtual Result<std::string> start_api(std::string_view user, const Json& spec) = 0;

    // selftools._background_run: whether a queued or executing run belongs to chat `session_id`. False when the
    // feature is not running or the id is empty.
    [[nodiscard]] virtual bool session_busy(std::string_view session_id) = 0;

    // GET /api/runs/{id} for `user`: the run as the route shows it (public_run, full). 404 "not_found" "No such run"
    // when it does not exist OR belongs to another account (identical answers); 503 as above.
    [[nodiscard]] virtual Result<Json> status(std::string_view user, std::string_view run_id) = 0;

    // POST /api/runs/{id}/cancel for `user`: true when a queued or executing run was cancelled, false when it had
    // already ended. Same 404 / 503 as status().
    [[nodiscard]] virtual Result<bool> cancel(std::string_view user, std::string_view run_id) = 0;

    // ---- schedules of account `user` (the /api/runs/schedules routes, same validation and ownership). Every call
    // acts as `user` with its CURRENT role (400 "invalid" "Unknown or disabled account." when it is disabled or
    // gone; 503 as above). Another account's schedule answers exactly like a missing one: 404 "not_found"
    // "No such schedule". API keys cannot touch schedules over HTTP (the core's session-only rule); a caller acting
    // for a key-authenticated request must refuse before calling these, as Python's management tools do.

    // GET /api/runs/schedules: {"schedules": [public schedule, ...], "tz": local zone, "min_interval": seconds}.
    [[nodiscard]] virtual Result<Json> schedule_list(std::string_view user) = 0;
    // POST /api/runs/schedules with `body` {name, prompt, schedule, tz?, enabled?, agent_id?, model?, cwd?, mode?,
    // preapproved?}: the new schedule. 429 "limit" "You can have at most N schedules."; 400 with the parser's or
    // clean_spec's text ("Give the schedule a name.", "Runs must be at least N minute(s) apart (S s).", "Unknown time zone: X", ...);
    // 404 "No such agent" / 403 / 400 cwd (validate_for); 403 "Only an administrator can pre-approve tools that act
    // on the server: ..." in server mode; 422 when `body` is not an object.
    [[nodiscard]] virtual Result<Json> schedule_create(std::string_view user, const Json& body) = 0;
    // PUT /api/runs/schedules/{id}: fields of `body` that are not null replace the stored ones (same checks as
    // create); next_run is recomputed when the timing or zone changes or the schedule is switched on.
    [[nodiscard]] virtual Result<Json> schedule_update(std::string_view user, std::string_view schedule_id, const Json& body) = 0;
    // DELETE /api/runs/schedules/{id} (its past runs stay).
    [[nodiscard]] virtual Status schedule_delete(std::string_view user, std::string_view schedule_id) = 0;
    // POST /api/runs/schedules/{id}/run: starts the schedule's run now (kind "schedule", never interactive, so the
    // unattended policy applies in server mode for a non-admin owner, as when it fires by itself). Returns the run
    // id; 409 "The previous run of this schedule is still in progress.".
    [[nodiscard]] virtual Result<std::string> schedule_run(std::string_view user, std::string_view schedule_id) = 0;
};

}   // namespace astrala::feat_runs
