// OpenAI-compatible backends (WP-04): Ollama, LM Studio and custom servers added by URL, plus the streaming client
// shared with llama.cpp (WP-05) and the pool. Ports astrala/providers/openai_compat.py. Request shapes are those of
// tests/fake_openai_server.py field for field. Reasoning and tool calls are taken natively (reasoning_content /
// reasoning / tool_calls deltas; Ollama thinking / tool_calls) and parsed out of the text (<think>, <tool_call>) when
// the server does not separate them.
//
// Outbound requests (server-side request forgery rules; Python: only administrators may configure a provider URL,
// `^/api/providers` is admin in every mode, the URL must be http(s), httpx follows no redirect):
//   * every request goes through astrala::netclient with Policy::public_only() plus exactly the configured origin as
//     a trusted origin (its port allowed, methods GET/POST): a configured local server (127.0.0.1:11434) works, any
//     other private address does not, and the app's own listeners are refused even when configured;
//   * redirects are never followed (a 3xx is reported as an error, so a redirect to a private address goes nowhere);
//   * Authorization is sent only to that origin.
#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/provider.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_providers/scheduler.hpp"
#include "astrala/netclient/client.hpp"

namespace astrala::feat_providers {

inline constexpr std::chrono::milliseconds kConnectTimeout{10'000};      // TIMEOUT connect=10
inline constexpr std::chrono::milliseconds kStreamStallWindow{300'000};  // read=None in Python: 5 min without a byte aborts
inline constexpr std::size_t kMaxStreamBytes = 512ULL * 1024 * 1024;     // one streamed reply (Python: unbounded)
// A stream that delivers fewer bytes than this in any stall window is dropped (a slow-drip upstream holding a
// worker forever); Python has no such rule.
inline constexpr std::size_t kStreamStallMinBytes = 64;
inline constexpr std::size_t kMaxErrorBody = 64 * 1024;                  // error body read before _error_text cuts to 500
inline constexpr std::size_t kMaxJsonBody = 32 * 1024 * 1024;            // /api/tags, /v1/models, /api/show, ...
inline constexpr std::size_t kMaxEmbeddingBody = 256 * 1024 * 1024;      // /v1/embeddings answer
inline constexpr std::size_t kMaxImageBytes = 64 * 1024 * 1024;          // one image sent as a data URL
inline constexpr double kProgressInterval = 0.25;                        // seconds between progress events

// What a stream request may do: the client (its policy decides where it may connect) and the limits.
struct StreamConfig {
    std::shared_ptr<const netclient::Client> client;
    std::chrono::milliseconds connect_timeout = kConnectTimeout;
    std::chrono::milliseconds stall_window = kStreamStallWindow;
    std::size_t max_bytes = kMaxStreamBytes;
};

// The policy for a configured endpoint: public_only + `base_url`'s origin trusted (port allowed), GET/POST only.
// Error "invalid" when the URL has no http(s) origin.
[[nodiscard]] Result<netclient::Policy> endpoint_policy(std::string_view base_url);
// A client for one configured endpoint (endpoint_policy + the given options, e.g. a test seam).
[[nodiscard]] Result<std::shared_ptr<const netclient::Client>> endpoint_client(std::string_view base_url,
                                                                               netclient::ClientOptions options = {});

// openai_compat.normalize_base: trims, drops trailing "/", "/v1/chat/completions", "/chat/completions", "/v1".
[[nodiscard]] std::string normalize_base(std::string_view url);
// store.file_to_data_url: data:image/<jpeg|png|webp|gif>;base64,... for an image file; nullopt otherwise.
[[nodiscard]] std::optional<std::string> file_to_data_url(std::string_view path);
// Canonical messages -> OpenAI chat messages (images as image_url parts when vision, tool-call arguments as JSON text).
// User "audio" parts are NOT IMPLEMENTED here (audioin, its own package): they are dropped.
[[nodiscard]] Json to_openai_messages(const Json& messages, bool vision = true, bool keep_reasoning = false);
// Same with an explicit media root for audio items ("" = the one set with set_media_root()).
[[nodiscard]] Json to_openai_messages(const Json& messages, bool vision, bool keep_reasoning, std::string_view media_root);

// Audio in user messages (astrala/audioin.py openai_part). A canonical user message may carry "audio": [items]; the
// audio-input package sets it only for models that hear audio (others get a transcript in the text instead), and
// to_openai_messages turns each item into {"type":"input_audio","input_audio":{"data": base64, "format": "wav"|"mp3"}}
// placed after the image parts and before the text part. An item is a data:audio/(wav|x-wav|mpeg|mp3);base64,...
// URL, or a .wav/.mp3 file that resolves (symlinks followed) inside <data>/media. Anything else is dropped.
inline constexpr std::size_t kMaxAudioPartBytes = 64 * 1024 * 1024;   // one clip (file or decoded data URL); larger = dropped
[[nodiscard]] std::optional<Json> audio_part(std::string_view item, std::string_view media_root);
// The media root used when none is passed (feature install sets <data>/media). Thread-safe.
void set_media_root(std::string path);
[[nodiscard]] std::string media_root();
// openai_compat.build_payload / request_options / _reduced / ollama_payload.
[[nodiscard]] Json build_payload(std::string_view kind, std::string_view model, const Json& messages, const Json& tools,
                                 const Json& params);
void request_options(std::string_view kind, Json& payload, const Json& params);
[[nodiscard]] Json reduced_payload(const Json& payload);
[[nodiscard]] Json ollama_payload(std::string_view model, const Json& messages, const Json& tools, const Json& params);

// openai_compat.chat_stream: POST a streaming chat completion; events into `sink`, always ending with exactly one
// done or error event. A 400/422 answer is retried once with reduced_payload(). Stopped: done{cancelled: true}.
void chat_stream(const StreamConfig& config, std::string_view url, const std::vector<netclient::Header>& headers,
                 const Json& payload, const Json& tools, const app::ProviderSink& sink, std::stop_token stop);
// openai_compat.ollama_stream: POST <base>/api/chat (NDJSON); a 400 with "think" is retried once without it.
void ollama_stream(const StreamConfig& config, std::string_view base_url, const std::vector<netclient::Header>& headers,
                   const Json& payload, const Json& tools, const app::ProviderSink& sink, std::stop_token stop);

// Optional capability of a provider: the public JSON of /api/providers (provider.public()).
class PublicInfo {
public:
    virtual ~PublicInfo() = default;
    [[nodiscard]] virtual Json public_json() const = 0;
};
// Optional capability: raw per-model metadata the server listed (Ollama /api/show, LM Studio /api/v0/models item,
// /v1/models item) and a fetch of what it only gives per model (Ollama show).
class RemoteMeta {
public:
    virtual ~RemoteMeta() = default;
    [[nodiscard]] virtual Json meta(std::string_view name) const = 0;          // null when unknown
    virtual Json show(std::string_view name, std::stop_token stop) = 0;        // Ollama: /api/show (cached)
    [[nodiscard]] virtual std::optional<std::int64_t> context_max(std::string_view name) const = 0;
};
// Optional capability: the models a remote server touched outside a slot (sweep) and when.
class UsageTracking {
public:
    virtual ~UsageTracking() = default;
    [[nodiscard]] virtual std::optional<double> last_used(std::string_view name) const = 0;
    [[nodiscard]] virtual std::string unload_note() const = 0;
};

// A server that is already running (OpenAICompatProvider): kind ollama | lmstudio | custom.
// rerank._parse: {"results"|"data": [{"index", "relevance_score"|"score"}]} (or a bare list) -> one score per document.
[[nodiscard]] Result<std::vector<double>> parse_rerank(const Json& payload, std::size_t n);

class OpenAICompatProvider final : public app::Provider, public PublicInfo, public RemoteMeta, public UsageTracking, public Reranking {
public:
    struct Options {
        std::string id, kind, label, base_url, api_key;
        bool enabled = true;
        netclient::ClientOptions client;     // tests: resolver / seam
        StreamConfig stream;                 // client is filled from base_url when empty
        std::function<double()> clock;       // wall time; default time.time()
    };
    explicit OpenAICompatProvider(Options options);
    ~OpenAICompatProvider() override = default;

    [[nodiscard]] std::string_view id() const noexcept override { return o_.id; }
    [[nodiscard]] std::string_view kind() const noexcept override { return o_.kind; }
    [[nodiscard]] std::string_view label() const noexcept override { return o_.label; }
    [[nodiscard]] bool managed() const noexcept override { return false; }
    [[nodiscard]] bool multi() const noexcept override { return true; }
    [[nodiscard]] Json detect(std::stop_token stop) override;
    [[nodiscard]] Result<Json> list_models(std::stop_token stop) override;
    [[nodiscard]] Status load(std::string_view name, std::optional<std::int64_t> context) override;
    [[nodiscard]] Status unload(std::string_view name) override;
    [[nodiscard]] Json status(std::string_view name) const override;
    [[nodiscard]] std::vector<std::string> loaded() const override;
    [[nodiscard]] bool verify_unloaded(std::string_view name) override;
    [[nodiscard]] std::optional<std::int64_t> context_size(std::string_view name) const override;
    [[nodiscard]] bool supports_vision(std::string_view name) const override;
    [[nodiscard]] std::optional<int> concurrency(std::string_view) const override { return std::nullopt; }
    [[nodiscard]] std::set<std::string> request_features(std::string_view name) const override;
    [[nodiscard]] std::optional<std::int64_t> memory_bytes() const override { return std::nullopt; }
    void stream(std::string_view name, const app::ChatRequest& request, const app::ProviderSink& sink,
                std::stop_token stop) override;
    [[nodiscard]] Result<std::vector<std::vector<float>>> embed(std::string_view name, const std::vector<std::string>& texts,
                                                                std::stop_token stop) override;
    void shutdown() noexcept override {}

    [[nodiscard]] Json public_json() const override;
    // rerank.model_scores against <base_url>/v1/rerank then /rerank, with this provider's Authorization header.
    [[nodiscard]] Result<std::vector<double>> rerank(std::string_view name, std::string_view query,
                                                     const std::vector<std::string>& texts, std::stop_token stop) override;
    [[nodiscard]] Json meta(std::string_view name) const override;
    Json show(std::string_view name, std::stop_token stop) override;
    [[nodiscard]] std::optional<std::int64_t> context_max(std::string_view name) const override;
    [[nodiscard]] std::optional<double> last_used(std::string_view name) const override;
    [[nodiscard]] std::string unload_note() const override;
    // Models the backend reports as loaded (Ollama /api/ps, LM Studio /api/v0/models); nullopt when it cannot say.
    [[nodiscard]] std::optional<std::vector<std::string>> running(std::stop_token stop);
    [[nodiscard]] const std::string& base_url() const noexcept { return o_.base_url; }

private:
    [[nodiscard]] std::vector<netclient::Header> headers() const;
    [[nodiscard]] Result<Json> get_json(std::string_view path, std::chrono::milliseconds timeout, std::stop_token stop) const;
    [[nodiscard]] Result<netclient::Response> post_json(std::string_view path, const Json& body,
                                                        std::chrono::milliseconds timeout, std::stop_token stop,
                                                        std::size_t max_body = kMaxJsonBody) const;
    Options o_;
    std::shared_ptr<const netclient::Client> client_;   // null when the URL is not usable (detect says why)
    std::string client_error_;
    mutable std::mutex mu_;                     // guards everything below
    bool available_ = false;
    std::string detail_;
    Json models_ = Json::array();
    std::map<std::string, std::int64_t, std::less<>> ctx_, ctx_max_, requested_ctx_;
    std::map<std::string, Json, std::less<>> meta_;
    std::map<std::string, bool, std::less<>> vision_;    // Ollama: what /api/show said; not there for old servers
    std::vector<std::pair<std::string, double>> used_;   // insertion-ordered (Python dict)
    std::string unload_note_;
};

}   // namespace astrala::feat_providers
