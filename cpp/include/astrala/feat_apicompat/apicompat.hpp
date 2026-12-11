// WP-10 apicompat: the OpenAI-compatible /v1 API, the Anthropic, Ollama and Responses API shapes, per-key limits and
// the request log, speech / embeddings / media routes. Library astrala_feat_apicompat (features "apicompat_v1" 48,
// "media" 100, "apicompat" 101).
//
// Python reference: server.py (OpenAI-compatible API section: _openai_messages, _v1_principal, _v1_record,
// /v1/models, /v1/chat/completions), astrala/features/apicompat.py, astrala/api_anthropic.py, astrala/api_ollama.py,
// astrala/api_responses.py, astrala/features/media.py, astrala/media.py (files, split_sentences, sniff, cleanup).
//
// Everything in namespaces `shapes` is pure (no server state) and is what the unit tests check field for field.
#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/provider.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_apicompat {

// ------------------------------------------------------------------------------------------------ constants
inline constexpr std::size_t kMaxBody = 64u * 1024 * 1024;          // apicompat.MAX_BODY
inline constexpr double kRetentionDays = 28;                        // apicompat.RETENTION_DAYS
inline constexpr std::int64_t kMaxLogRows = 200'000;                // apicompat.MAX_ROWS
inline constexpr std::int64_t kPruneEvery = 500;                    // apicompat.PRUNE_EVERY
inline constexpr std::string_view kAliasesKv = "apicompat.model_aliases";
inline constexpr std::size_t kMaxStops = 8;                         // stop sequences kept per request
inline constexpr std::size_t kMaxEmbedInputs = 512;
inline constexpr std::size_t kMaxEmbedChars = 32000;                // /v1/embeddings per input (code points)
inline constexpr std::size_t kSttMaxUploadMb = 25;                  // /v1/audio/transcriptions body cap (MB)
inline constexpr double kSttMaxSecondsDefault = 3600.0;             // media.STT_MAX_SECONDS
inline constexpr std::int64_t kSttTokensPerSecond = 25;             // audioin.TOKENS_PER_SECOND (X7)
inline constexpr std::size_t kMaxTtsChars = 8000;                   // media.MAX_TTS_CHARS
inline constexpr std::int64_t kStorageMbDefault = 10240;            // media.STORAGE_MB_DEFAULT
inline constexpr std::string_view kOllamaVersion = "0.12.0";        // api_ollama.VERSION
inline constexpr std::size_t kLogErrorChars = 200;
inline constexpr std::size_t kLogUserAgentChars = 120;

// ------------------------------------------------------------------------------------------------ pure helpers
namespace shapes {

// apicompat.surface_of: "ollama" | "anthropic" | "responses" | "mcp" | "openai", or "" for other paths.
[[nodiscard]] std::string_view surface_of(std::string_view path) noexcept;
// fnmatch.fnmatchcase (*, ?, [seq], [!seq]) on code points.
[[nodiscard]] bool fnmatch_case(std::string_view name, std::string_view pattern);
// apicompat.model_allowed: key info Json (null = no key) with its "models" patterns against a model id.
[[nodiscard]] bool model_allowed(const Json& key, std::string_view model_id);
// The EFFORT maps of server.py (OpenAI) and api_responses.py: unknown -> "high".
[[nodiscard]] std::string openai_effort(std::string_view value);
// OpenAI response_format: null (absent or {"type": "text"}), the object for json_object / json_schema (a schema object
// required), else the 400 message. stop: null (absent), a list of 1..4 strings (a string becomes a list), else the message.
[[nodiscard]] std::expected<Json, std::string> openai_response_format(const Json& value);
[[nodiscard]] std::expected<Json, std::string> openai_stop(const Json& value);
[[nodiscard]] std::string responses_effort(std::string_view value);

// api_anthropic.StopScanner: holds back text that could start a stop sequence.
class StopScanner {
public:
    explicit StopScanner(std::vector<std::string> stops);
    // (text safe to emit, stop sequence hit or nullopt)
    [[nodiscard]] std::pair<std::string, std::optional<std::string>> feed(std::string_view text);
    [[nodiscard]] std::string flush();
    [[nodiscard]] const std::optional<std::string>& hit() const noexcept { return hit_; }
private:
    std::vector<std::u32string> stops_;
    std::size_t keep_ = 0;
    std::u32string buf_;
    std::optional<std::string> hit_;
};

// Saves a data: image URL and returns the stored path (store.save_data_url), or nullopt.
using SaveImage = std::function<std::optional<std::string>(std::string_view data_url)>;

// Internal request: canonical messages, OpenAI tools (null = none) and the overrides (reasoning, sampling, stop).
struct Internal {
    Json messages = Json::array();
    Json tools;
    Json extra = Json::object();
};

// server._openai_messages (input_audio parts are kept as "audio_in" exactly as Python does).
[[nodiscard]] Json openai_messages(const Json& raw, bool vision, const SaveImage& save);

// ---- Anthropic (api_anthropic.py). Errors: "invalid" with Python's ValueError text.
[[nodiscard]] std::string anthropic_effort(const Json& thinking);
[[nodiscard]] Result<Internal> anthropic_to_internal(const Json& body, bool vision, const SaveImage& save);
[[nodiscard]] std::int64_t anthropic_count_tokens(const Json& messages, const Json& tools);
[[nodiscard]] Json anthropic_error_body(int status, std::string_view message);
[[nodiscard]] std::string anthropic_sse(std::string_view event, const Json& data);
[[nodiscard]] Json anthropic_usage(const app::GenerationStats& stats);

// api_anthropic.MessageStream: provider events -> (event name, data) pairs; message() is the non-streaming answer.
class MessageStream {
public:
    using Out = std::vector<std::pair<std::string, Json>>;
    MessageStream(std::string model, bool thinking, std::vector<std::string> stop, std::string id = {});
    [[nodiscard]] Out start() const;
    [[nodiscard]] Out feed(const app::ProviderEvent& ev);
    [[nodiscard]] Out finish();
    [[nodiscard]] Json message();
    [[nodiscard]] bool stopped() const noexcept { return stopped_; }
    [[nodiscard]] const std::string& id() const noexcept { return id_; }
private:
    Out close_open();
    Out ensure(std::string_view kind);
    Out text(const std::string& value);
    [[nodiscard]] std::string stop_reason() const;
    std::string id_, model_;
    bool thinking_ = false;
    Json blocks_ = Json::array();
    std::string open_;
    std::int64_t n_tools_ = 0;
    app::GenerationStats stats_;
    StopScanner stop_;
    bool started_ = false, stopped_ = false;
};

// ---- Ollama (api_ollama.py)
[[nodiscard]] std::string ollama_now_iso();
[[nodiscard]] Json ollama_images(const Json& raw, bool vision, const SaveImage& save);
[[nodiscard]] Result<Json> ollama_chat_messages(const Json& raw, bool vision, const SaveImage& save);
struct OllamaParams {
    Json extra = Json::object();
    std::optional<std::int64_t> num_ctx;
    std::vector<std::string> stops;
};
[[nodiscard]] OllamaParams ollama_params_of(const Json& body);
[[nodiscard]] Json ollama_model_details(const Json& entry);

// api_ollama.Collector: provider events -> NDJSON chunks (chat: message objects; generate: response / thinking).
class Collector {
public:
    using Now = std::function<std::string()>;
    using Clock = std::function<double()>;
    Collector(std::string model, std::string kind, std::vector<std::string> stop, Now now = {}, Clock clock = {});
    [[nodiscard]] std::vector<Json> feed(const app::ProviderEvent& ev);
    [[nodiscard]] Json finish();
    [[nodiscard]] Json whole();
    [[nodiscard]] bool stopped() const noexcept { return stop_.hit().has_value(); }
private:
    [[nodiscard]] Json chunk(const std::string& content, const std::string& thinking, const Json& calls) const;
    [[nodiscard]] Json final_fields() const;
    std::string model_, kind_;
    std::string text_, think_;
    Json calls_ = Json::array();
    StopScanner stop_;
    app::GenerationStats stats_;
    bool started_ = false;
    Now now_;
    Clock clock_;
    double t0_ = 0;
};

// ---- Responses (api_responses.py)
[[nodiscard]] Result<Internal> responses_to_internal(const Json& body, bool vision, const SaveImage& save);
// api_responses.ResponseBuilder. `new_id(prefix, hex_chars)` makes the ids (tests make them deterministic).
class ResponseBuilder {
public:
    using Out = std::vector<std::pair<std::string, Json>>;
    using NewId = std::function<std::string(std::string_view prefix, std::size_t hex_chars)>;
    ResponseBuilder(std::string model, std::int64_t created, NewId new_id = {});
    [[nodiscard]] Json response(std::string_view status = "completed") const;
    [[nodiscard]] Out start();
    [[nodiscard]] Out feed(const app::ProviderEvent& ev);
    [[nodiscard]] Out finish();
    [[nodiscard]] std::pair<std::string, Json> ev(std::string_view kind, Json data);
private:
    Out close_msg();
    std::string id_, model_;
    std::int64_t created_ = 0;
    Json output_ = Json::array();
    std::optional<std::size_t> msg_;   // index of the open message in output_
    std::int64_t seq_ = 0;
    app::GenerationStats stats_;
    bool started_ = false;
    NewId new_id_;
};

// ---- OpenAI chat completion pieces (server.py v1_chat)
[[nodiscard]] Json openai_usage(const app::GenerationStats& stats);
[[nodiscard]] std::string openai_finish(const app::GenerationStats& stats, std::int64_t n_tools);
[[nodiscard]] Json openai_tool_obj(const app::ProviderEvent& ev, std::int64_t index);

// ---- media.py / features/media.py
// media.split_sentences (limits in code points).
[[nodiscard]] std::vector<std::string> split_sentences(std::string_view text, std::size_t limit = 400);
// features/media._subtitles: fmt "srt" | "vtt".
[[nodiscard]] std::string subtitles(const Json& segments, std::string_view fmt);
// media._safe_user: a folder name for an account id.
[[nodiscard]] std::string safe_user(std::string_view user);
// "png" | "jpg" | "webp" | "wav" | "mp3" | "webm" -> media type (media.MEDIA_TYPES); empty when unknown.
[[nodiscard]] std::string_view media_type(std::string_view ext) noexcept;
// media.ID_RE ^[A-Za-z0-9_-]{16,64}$
[[nodiscard]] bool valid_file_id(std::string_view fid) noexcept;
// audioin.estimate_tokens: 25 tokens per audio second (rounded up as Python's int(math.ceil)).
[[nodiscard]] std::int64_t stt_tokens(double seconds) noexcept;

}   // namespace shapes

// ------------------------------------------------------------------------------------------------ media files
// <data>/media/<safe user>/<fid>.<ext> (media.save_file / find_file / cleanup).
[[nodiscard]] Result<std::string> save_media_file(std::string_view data_dir, std::string_view user, std::string_view data,
                                                  std::string_view ext);
// The caller's own file only: (path, content type) or nullopt.
[[nodiscard]] std::optional<std::pair<std::string, std::string>> find_media_file(std::string_view data_dir,
                                                                                  std::string_view user,
                                                                                  std::string_view fid);
// Deletes media files older than `days` (0 = keep everything); returns how many.
std::int64_t cleanup_media(std::string_view data_dir, double days, double now);
// store.save_data_url into <data>/uploads (sha1 name, sniffed kind, 20 MB cap).
[[nodiscard]] std::optional<std::string> save_data_url(std::string_view uploads_dir, std::string_view data_url);

// ------------------------------------------------------------------------------------------------ the /v1 gate
// What _v1_principal and the per-key hook decided: the caller and its key info (null without a key).
struct V1Caller {
    app::Principal principal;
    Json key;
};
// The error shape a route answers in (each API refuses in its own JSON shape).
enum class ErrorShape : std::uint8_t { fastapi, anthropic, ollama, responses };

// server._v1_principal + apicompat._principal_hook for every /v1 and /ollama route (other packages' /v1 routes,
// e.g. /v1/images/generations, call it too). `body` is the parsed request JSON when the route has one (the
// /v1/chat/completions model restriction reads it). Refusals: 401/403/429 with Python's texts and Retry-After.
[[nodiscard]] std::expected<V1Caller, app::HttpError> v1_principal(app::Context& ctx, const Json* body = nullptr);
// server._prepare_run({}) for API calls in server mode: the account's rate limit and daily token quota.
[[nodiscard]] std::expected<void, app::HttpError> account_quota(app::Context& ctx, const app::Principal& p);
// server._v1_record: a `replies` row (agent "api") + the request log's model/tokens for this request.
void v1_record(app::Services& svc, const app::Principal& p, std::string_view model_id, const app::GenerationStats& stats,
               std::int64_t n_calls) noexcept;
// The api_requests row cap (apicompat.prune): rows older than the newest `keep` go. Returns the number deleted.
[[nodiscard]] Result<std::int64_t> prune_log(db::Database& db, std::int64_t keep = kMaxLogRows);
// Tokens a key used since `since` and the oldest row's ts (apicompat._tokens_used).
[[nodiscard]] Result<std::pair<std::int64_t, std::optional<double>>> tokens_used(db::Database& db, std::string_view key_id,
                                                                                 double since);

}   // namespace astrala::feat_apicompat
