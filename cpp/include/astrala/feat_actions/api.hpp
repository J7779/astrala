// WP-12 feat_actions: the surface other packages use (WP-13 flows). Obtain it with
// `svc.find<astrala::feat_actions::ActionsService>()` after the "actions" feature (order 111) is installed.
//
// Secrets: no function here returns a secret value. A {{secret:NAME}} reference is resolved only inside
// feat_actions, at the moment a request to the connection's own host is built; what comes back is masked.
#pragma once

#include <expected>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

#include "astrala/app/context.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_actions/vault.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/netclient/guard.hpp"

namespace astrala::feat_actions {

// TEST SEAM (tests only; production never provides it): `svc.provide<ActionsNet>(...)` before the feature is
// installed replaces the DNS resolver and maps pinned addresses to loopback test servers. The guard stays in force.
struct ActionsNet {
    std::shared_ptr<netclient::Resolver> resolver;
    netclient::TestSeam test;
};

class ActionsService {
public:
    ActionsService() = default;
    ActionsService(const ActionsService&) = delete;
    ActionsService& operator=(const ActionsService&) = delete;
    virtual ~ActionsService() = default;

    // Runs the enabled action `action_name` of agent `agent_id` with `args` for `caller`, exactly as the
    // call_action tool does after its approval step (usable actions: the caller's own, or ones on a deployment
    // connection; the connection must still belong to the action's author). No approval is asked here: the caller
    // decides. Result: actions.execute's JSON {ok, status, duration, unmasked_secret, request, response, text}
    // (masked), or an Error with Python's message (code "action", status 400; "not_found" 404).
    [[nodiscard]] virtual Result<Json> call_action(const app::Principal& caller, std::string_view agent_id,
                                                   std::string_view action_name, const Json& args, std::stop_token stop) = 0;

    // Starts a run of trigger `trigger_id` as features/actions.start_run does (unattended, trigger tool policy,
    // `payload` wrapped as untrusted <trigger_data>). Returns the run id, or Python's refusal: 409 "This trigger
    // is paused: ...", 429 "This trigger already has runs waiting.", 404 "No such trigger".
    [[nodiscard]] virtual std::expected<std::string, app::HttpError> fire_trigger(std::string_view trigger_id, std::string_view source,
                                                                                  std::optional<std::string> payload) = 0;

    // The vault of this data folder (list / put / remove / exists / delete_owner for account management).
    // Vault::get is for feat_actions' own request layer only; other packages must not call it.
    [[nodiscard]] virtual Vault& vault() noexcept = 0;
};

}   // namespace astrala::feat_actions
