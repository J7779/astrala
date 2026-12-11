// feat_mcp::V1Gate: /v1/mcp gets the same per-key hook (revoked/expired, surface, model, rpm, tokens_day) and the same
// usage path (api_requests row, key counters) as the rest of /v1. Python matched: astrala/features/apicompat.py
// (_principal_hook, _record_hook with the apicompat_log middleware), server.V1_HOOKS.
// Only feat_mcp's public header is used (its interface is header-only), so this builds with or without feat_mcp.
#include "apicompat_internal.hpp"
#include "astrala/feat_mcp/mcp.hpp"

namespace astrala::feat_apicompat {

namespace {

class Gate final : public feat_mcp::V1Gate {
public:
    explicit Gate(app::Services& svc) : svc_(svc) {}
    std::optional<app::HttpError> check(const app::Context& ctx, const app::Principal& p) override {
        auto key = key_hook(ctx, p, nullptr);
        if (!key) return key.error();
        return std::nullopt;
    }
    void record(const app::Principal& p, std::string_view model_id, const Json& stats, int) noexcept override {
        auto n = [&](std::string_view k) { return stats[k].is_number() ? std::optional(stats[k].int_or(0)) : std::nullopt; };
        record_foreign(svc_, p, "mcp", "/v1/mcp", model_id, n("prompt_tokens"), n("output_tokens"));
    }

private:
    app::Services& svc_;
};

}   // namespace

Status provide_mcp_gate(app::Services& svc) { return svc.provide<feat_mcp::V1Gate>(std::make_shared<Gate>(svc)); }

}   // namespace astrala::feat_apicompat
