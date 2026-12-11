// WP-13 feat_flows: the server side of topic flows (features/flows.py): the hand-off resolver, the turn handler the
// agent loop calls, and the daily purge. Python reference: astrala/features/flows.py (resolver, make_handler,
// has_flows, maintenance).
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "astrala/app/principal.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_flows/flows.hpp"

namespace astrala::feat_flows {

// Who hands off (the fields of ctx the resolver reads).
struct HandoffCaller {
    std::string agent_id;                  // ctx.agent_id
    Json agent;                            // ctx.agent
    std::string user;                      // ctx.user ("" = local owner)
    Json channel;                          // ctx.channel (published conversation) or null
    std::optional<app::Principal> principal;
    Json policy;                           // ctx.policy (null = no restriction)
};
// features/flows.resolver: the agent a flow may hand a conversation to, or null. Never itself; in a published
// conversation only an agent the same owner has published (its live snapshot, with its own published policy as
// "_handoff_policy"); otherwise one the account owns or that is shared with everyone, with "_handoff_policy" =
// policy_for(principal, target) in server mode (the caller's own policy when no principal is known).
[[nodiscard]] Json resolve_handoff(app::Services& svc, const HandoffCaller& who, std::string_view agent_id);
// The turn handler (make_handler + the has_flows / depth gate): true when a flow answered the turn.
[[nodiscard]] Result<bool> handle_turn(app::Services& svc, StateStore* store, app::RunContext& run, const Json& request,
                                       const Json& client_messages);
// maintenance: {"flow_states": rows older than STATE_DAYS deleted}.
[[nodiscard]] Json maintenance(app::Services& svc);

}   // namespace astrala::feat_flows
