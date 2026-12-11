// WP-14 feat_studiotest: what other packages use. The test pane as a call (selftools astrala_test_message, WP-24),
// the guardrail configuration of an agent, and the suite-run rate gate (features/studiotest.make_gate).
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

#include "astrala/app/context.hpp"
#include "astrala/app/events.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_studiotest {

inline constexpr double kRunMaxWait = 600.0;     // RUN_MAX_WAIT: total wait for the request limit before a run stops
inline constexpr double kGateMinWait = 0.05, kGateMaxWait = 61.0;
inline constexpr double kRateWindow = 60.0;
inline constexpr std::string_view kTestPrefix = "studiotest:";
inline constexpr std::string_view kQuotaTokens = "Your daily token quota is used up; the run stopped.";
inline constexpr std::string_view kQuotaRequests = "Your request limit was reached for too long; the run stopped.";

// The Studio test pane and guardrails as a service (svc.find<StudioTest>()).
class StudioTest {
public:
    StudioTest() = default;
    StudioTest(const StudioTest&) = delete;
    StudioTest& operator=(const StudioTest&) = delete;
    virtual ~StudioTest() = default;
    // POST /api/studiotest/agents/{id}/chat as `principal`. `unattended` (selftools UNATTENDED, MCP): no host tools,
    // no MCP or custom tools, no Auto, every approval refused without a card, the caller's policy narrowed in.
    // Errors carry the route's status and text (404 "No such agent", 400 ...).
    [[nodiscard]] virtual std::expected<std::unique_ptr<app::RunHandle>, app::HttpError>
    test_chat(const app::Principal& principal, std::string_view agent_id, Json body, bool unattended) = 0;
    // load_guardrails(db, agent_id): the normalized configuration, or nullopt when none is saved (or it is broken).
    [[nodiscard]] virtual std::optional<Json> guardrails(std::string_view agent_id) = 0;
};

// What make_gate needs, as functions (tests replace them).
struct GateDeps {
    bool server = false;                                                     // svc.cfg.is_server
    bool has_principal = true;
    std::function<Json()> quotas;                                            // auth.quotas_for(principal)
    std::function<Result<std::int64_t>()> tokens_used;                       // usage.tokens_used(db, principal.id)
    std::function<std::pair<bool, double>(std::int64_t limit)> hit;          // limiter.hit("chat:<id>", limit, 60)
    std::function<bool(double seconds, std::stop_token stop)> sleep;         // false when stopped while waiting
};
// make_gate: called before every model call of a suite run. Over the per-minute limit it waits for the window (at
// most kRunMaxWait in all); a used-up daily token quota, or too long a wait, is an Error with code kQuotaStop (the
// whole run stops). A stop while waiting is an Error with code "cancelled". Not thread-safe (one run, one gate).
using Gate = std::function<Status(std::stop_token stop)>;
[[nodiscard]] Gate make_gate(GateDeps deps);
// A sleep that returns early (false) when `stop` is requested.
[[nodiscard]] bool stoppable_sleep(double seconds, std::stop_token stop);

}   // namespace astrala::feat_studiotest
