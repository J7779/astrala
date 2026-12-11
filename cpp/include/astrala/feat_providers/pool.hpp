// Several OpenAI-compatible inference servers behind one model name ([[backends]] in astrala.toml) (WP-04).
// Ports astrala/providers/pool.py: least-busy healthy backend first; a backend that cannot be reached or answers
// 5xx/429 before anything reached the caller is skipped for COOLDOWN seconds and the request goes to the next one.
#pragma once

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "astrala/app/config.hpp"
#include "astrala/feat_providers/openai_compat.hpp"

namespace astrala::feat_providers {

inline constexpr double kPoolCooldown = 30.0;   // pool.COOLDOWN
inline constexpr int kPoolPerBackend = 8;       // pool.PER_BACKEND

// pool._retryable: an error worth trying the next backend for.
[[nodiscard]] bool pool_retryable(std::string_view message);

class PoolProvider final : public app::Provider, public PublicInfo {
public:
    struct Options {
        netclient::ClientOptions client;                  // tests: resolver / seam
        std::function<double()> clock;                    // default time.time()
        std::function<std::string(std::string_view)> env; // reads the api_key_env variable; default getenv
    };
    PoolProvider(const std::vector<app::BackendConfig>& backends, Options options);

    [[nodiscard]] std::string_view id() const noexcept override { return "pool"; }
    [[nodiscard]] std::string_view kind() const noexcept override { return "pool"; }
    [[nodiscard]] std::string_view label() const noexcept override { return "Inference pool"; }
    [[nodiscard]] bool managed() const noexcept override { return false; }
    [[nodiscard]] bool multi() const noexcept override { return true; }
    [[nodiscard]] Json detect(std::stop_token stop) override;
    [[nodiscard]] Result<Json> list_models(std::stop_token stop) override;
    [[nodiscard]] Status load(std::string_view, std::optional<std::int64_t>) override { return {}; }
    [[nodiscard]] Status unload(std::string_view) override { return {}; }
    [[nodiscard]] Json status(std::string_view name) const override;
    [[nodiscard]] std::vector<std::string> loaded() const override { return {}; }
    [[nodiscard]] bool verify_unloaded(std::string_view) override { return true; }
    [[nodiscard]] std::optional<std::int64_t> context_size(std::string_view) const override { return std::nullopt; }
    [[nodiscard]] bool supports_vision(std::string_view) const override { return false; }
    [[nodiscard]] std::optional<int> concurrency(std::string_view name) const override;
    [[nodiscard]] std::set<std::string> request_features(std::string_view) const override;
    [[nodiscard]] std::optional<std::int64_t> memory_bytes() const override { return std::nullopt; }
    void stream(std::string_view name, const app::ChatRequest& request, const app::ProviderSink& sink,
                std::stop_token stop) override;
    [[nodiscard]] Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>&,
                                                                std::stop_token) override {
        return fail("unsupported", "Inference pool does not provide embeddings.", 400);
    }
    void shutdown() noexcept override {}
    [[nodiscard]] Json public_json() const override;

    // Backends for one request: healthy first, then least in flight, then least served.
    [[nodiscard]] std::vector<std::string> order(std::string_view name) const;
    // GET <url>/v1/models per backend: [{model, url, ok, inflight, served, cooling_down}].
    [[nodiscard]] Json health(std::stop_token stop) const;
    [[nodiscard]] int failovers() const;
    [[nodiscard]] std::map<std::string, int> served() const;

private:
    struct Backend {
        std::vector<std::string> urls;
        std::string key_env;
        std::vector<std::shared_ptr<const netclient::Client>> clients;   // one per url (its origin trusted)
    };
    [[nodiscard]] std::vector<netclient::Header> headers(const Backend& b) const;
    [[nodiscard]] double now() const;
    std::vector<std::pair<std::string, Backend>> backends_;   // config order
    Options o_;
    mutable std::mutex mu_;                                   // guards the counters below
    std::map<std::string, int, std::less<>> inflight_, served_;
    std::map<std::string, double, std::less<>> down_until_;
    int failovers_ = 0;
};

}   // namespace astrala::feat_providers
