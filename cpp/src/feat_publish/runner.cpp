// The default PubRunner: WP-06's feat_agent::start_run with RunOptions{kind "pub", unattended, policy_override,
// agent_snapshot, channel} (publish.py build_request: "_agent", "_user", "_channel", "_policy"). Without feat_agent in
// the build every turn is refused with 503.
#include "astrala/feat_publish/publish.hpp"

#include "astrala/app/services.hpp"
#if defined(ASTRALA_HAVE_AGENT)
#include "astrala/feat_agent/agent.hpp"
#endif

namespace astrala::feat_publish {

namespace {

class AgentRunner final : public PubRunner {
public:
    std::expected<std::unique_ptr<app::RunHandle>, app::HttpError> start(app::Services& svc, const app::Principal& owner, Json body,
                                                                        Json snapshot, Json policy, Json channel) override {
#if defined(ASTRALA_HAVE_AGENT)
        feat_agent::RunOptions o;
        o.kind = "pub";
        o.unattended = true;   // published runs never wait for an approval
        o.policy_override = std::move(policy);
        o.agent_snapshot = std::move(snapshot);
        o.channel = std::move(channel);
        return feat_agent::start_run(svc, owner, std::move(body), std::move(o));
#else
        (void)svc, (void)owner, (void)body, (void)snapshot, (void)policy, (void)channel;
        return std::unexpected(app::http_error(503, "The agent loop is not available in this build."));
#endif
    }
};

}   // namespace

std::shared_ptr<PubRunner> default_runner() { return std::make_shared<AgentRunner>(); }

}   // namespace astrala::feat_publish
