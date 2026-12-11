// feat_mcp::SecretVault from this package's vault (WP-11 seam). Python reference: astrala/features/mcpx.py (its use of
// vault.shared(...).put / get / mask). Compiled only when the build also has feat_mcp (see CMakeLists.txt): the MCP
// header's SecretVault has its key function (mask) in astrala_feat_mcp, which the server links.
#include <memory>

#include "astrala/feat_mcp/mcp.hpp"
#include "common.hpp"
#include "state.hpp"

namespace astrala::feat_actions {

namespace {

// Same rules as the vault routes: the caller names scope and owner (an account's own id, or "*" for deployment);
// the value is never put in an error, a log line or an audit row (the vault's audit keeps names and purposes only).
class McpVault final : public feat_mcp::SecretVault {
public:
    explicit McpVault(std::weak_ptr<State> s) : state_(std::move(s)) {}
    Status put(std::string_view scope, std::string_view owner, std::string_view name, std::string_view value,
               std::string_view actor) override {
        auto s = state_.lock();
        if (!s) return fail("unavailable", "Secrets are not available.", 503);
        auto r = s->vault().put(scope, owner, name, Json(std::string(value)), actor);
        if (!r) return std::unexpected(r.error());
        return {};
    }
    Result<std::string> get(std::string_view scope, std::string_view owner, std::string_view name, std::string_view purpose) override {
        auto s = state_.lock();
        if (!s) return fail("unavailable", "Secrets are not available.", 503);
        auto secret = s->vault().get(scope, owner, name, scope == "user" ? owner : std::string_view(), purpose);
        if (!secret) return std::unexpected(secret.error());
        return std::string(secret->reveal());
    }
    std::string mask(std::string_view text, const std::vector<std::string>& values) const override {
        return feat_actions::mask(text, values);
    }

private:
    std::weak_ptr<State> state_;
};

}   // namespace

Status provide_mcp_vault(const std::shared_ptr<State>& state) {
    return state->svc.provide<feat_mcp::SecretVault>(std::make_shared<McpVault>(state));
}

}   // namespace astrala::feat_actions
