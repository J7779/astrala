// Internal pieces shared by the feat_apicompat sources (not a public header).
#pragma once

#include <atomic>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/provider.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/feat_apicompat/apicompat.hpp"
#include "astrala/media/sniff.hpp"

namespace astrala::feat_apicompat {

// ---- text helpers (shapes.cpp)
// A JSON array of the given values.
[[nodiscard]] inline Json jarr(std::initializer_list<Json> values) {
    Json a = Json::array();
    for (const auto& v : values) a.push_back(v);
    return a;
}
[[nodiscard]] std::u32string to_u32(std::string_view s);
[[nodiscard]] std::string from_u32(std::u32string_view s);
[[nodiscard]] bool py_space(char32_t c) noexcept;                  // Python str.isspace
[[nodiscard]] std::string py_strip(std::string_view s, bool left, bool right);
[[nodiscard]] std::string py_str(const Json& v);                  // Python str() of a JSON scalar
[[nodiscard]] std::string new_hex_id(std::string_view prefix, std::size_t hex_chars);
[[nodiscard]] std::string dumps(const Json& v, bool ensure_ascii); // json.dumps with default separators

// ---- what the routes need from the model package (a seam: tests plug a fake with svc.provide<Models>)
class Models {
public:
    Models() = default;
    Models(const Models&) = delete;
    Models& operator=(const Models&) = delete;
    virtual ~Models() = default;
    [[nodiscard]] virtual Json list_models() = 0;                                  // items (array)
    [[nodiscard]] virtual std::string resolve(std::string_view wanted) = 0;
    [[nodiscard]] virtual std::string default_or_active() = 0;                     // default_model() or active
    [[nodiscard]] virtual bool has_provider(std::string_view provider_id) = 0;
    [[nodiscard]] virtual std::optional<Json> model_entry(std::string_view model_id) = 0;
    [[nodiscard]] virtual bool supports_vision(std::string_view model_id) = 0;
    [[nodiscard]] virtual std::optional<std::int64_t> context_size(std::string_view model_id) = 0;
    [[nodiscard]] virtual Json loaded_public() = 0;                                 // array
    [[nodiscard]] virtual Json sampling(std::string_view model_id) = 0;            // presets.sampling
    [[nodiscard]] virtual std::expected<std::optional<std::int64_t>, app::HttpError> context_arg(std::string_view model_id,
                                                                                                const Json& value) = 0;
    virtual void stream(std::string_view model_id, const app::ChatRequest& request, const app::StreamOptions& options,
                        const app::ProviderSink& sink, std::stop_token stop) = 0;
    [[nodiscard]] virtual Result<std::vector<std::vector<float>>> embed(std::string_view model_id,
                                                                        const std::vector<std::string>& texts,
                                                                        std::stop_token stop) = 0;
};
// The plugged Models (svc.find<Models>()), else one over svc.models() and the providers package.
[[nodiscard]] std::shared_ptr<Models> models_of(app::Services& svc);

// ---- request log (apicompat_log middleware)
struct LogInfo {
    std::string model;
    std::optional<std::int64_t> pt, ot;
    std::string error;
    bool stream = false;
    double t0 = 0;   // when the request arrived (set by logged)
};
// What the log row needs from the request, taken while the request is alive (a stream writes its row later).
struct LogSnapshot {
    bool has_principal = false, cross_origin = false;
    std::string user_id, key_id, surface, method, path, user_agent;
    double t0 = 0;
};
[[nodiscard]] LogSnapshot log_snapshot(app::Context& ctx, std::string_view surface, double t0);
void write_log_row(app::Services& svc, const LogSnapshot& snap, const LogInfo& info, int status) noexcept;

// ---- incremental streams (StreamReply::raw): `frame(data, event)` writes one SSE frame (event name optional; CR/LF in
// data cannot forge a frame) and returns false once the client is gone or the run was stopped. The body runs on the
// run's thread; when it returns, the request's log row is written once (status 200, the stream's tokens and error).
using FrameFn = std::function<bool(std::string_view data, std::string_view event)>;
using StreamBody = std::function<void(const FrameFn& frame, std::stop_token stop, LogInfo& info)>;
[[nodiscard]] app::HandlerResult start_stream(app::Context& ctx, const app::Principal& owner, LogInfo info, StreamBody body);
// NDJSON streams (Ollama): `line(obj, ensure_ascii)` writes one JSON value as one line. Lines are only ever produced by
// the JSON serialiser from a Json value (never by concatenating model text), and a serialised value holding CR or LF
// is refused in every build type, so no text can split a line or add one. Same run, log row and stop rules as above.
inline constexpr std::string_view kNdjsonType = "application/x-ndjson";
using LineFn = std::function<bool(const Json& obj, bool ensure_ascii)>;
using NdjsonBody = std::function<void(const LineFn& line, std::stop_token stop, LogInfo& info)>;
[[nodiscard]] app::HandlerResult start_ndjson_stream(app::Context& ctx, const app::Principal& owner, LogInfo info, NdjsonBody body);
// One NDJSON line (with its LF) for a value, or nullopt if the serialised text would hold a line break.
[[nodiscard]] std::optional<std::string> ndjson_line(const Json& obj, bool ensure_ascii);

// Runs `fn` as one logged /v1 or /ollama request: writes the api_requests row with the result's status.
[[nodiscard]] app::HandlerResult logged(app::Context& ctx, const std::function<app::HandlerResult(LogInfo&)>& fn);
void write_log(app::Context& ctx, std::string_view surface, const LogInfo& info, int status, double t0) noexcept;
[[nodiscard]] std::string short_error(std::string_view raw);

// _v1_record with the log info of the current request.
void record(app::Services& svc, const app::Principal& p, std::string_view model_id, const app::GenerationStats& stats,
            std::int64_t n_calls, LogInfo* info) noexcept;

// ---- model choice and parameters
[[nodiscard]] Json aliases(app::Services& svc);
// apicompat.resolve_model: exact id or name, else the first matching alias, else the default model; "" = none.
[[nodiscard]] std::string resolve_model(app::Services& svc, Models& m, const Json& wanted);
// apicompat.build_params
[[nodiscard]] Json build_params(app::Services& svc, Models& m, std::string_view model_id, const Json& extra);
// apicompat.prepare: principal, quotas, model (aliases), key restriction. 503 "No model is selected on this server."
[[nodiscard]] std::expected<std::pair<V1Caller, std::string>, app::HttpError> prepare(app::Context& ctx, Models& m,
                                                                                     const Json& body, const Json& wanted);
[[nodiscard]] std::expected<void, app::HttpError> check_model(const Json& key, std::string_view model_id);
// apicompat.read_json: 400 texts for invalid JSON / not an object.
[[nodiscard]] std::expected<Json, app::HttpError> read_json(app::Context& ctx);

// apicompat.events: manager.stream that records usage once (also when `stopped()` ends the reply early). `on` gets
// every event until it or stopped() says stop.
void run_events(app::Services& svc, Models& m, const app::Principal& p, std::string_view model_id, app::ChatRequest request,
                std::optional<std::int64_t> context, const std::function<void(const app::ProviderEvent&)>& on,
                const std::function<bool()>& stopped, LogInfo* info, std::stop_token stop = {});

// ---- replies
[[nodiscard]] app::Reply json_reply(Json body, int status = 200, std::vector<std::pair<std::string, std::string>> headers = {});
[[nodiscard]] shapes::SaveImage image_saver(app::Services& svc);

// ---- speech engines (media.Media). The routes find one with svc.find<SpeechEngine>(); none = nothing set up.
class SpeechEngine {
public:
    SpeechEngine() = default;
    SpeechEngine(const SpeechEngine&) = delete;
    SpeechEngine& operator=(const SpeechEngine&) = delete;
    virtual ~SpeechEngine() = default;
    // media.Media.resolve(kind, override): {"source","id","voices"} or null. kind "stt" | "tts" | "image".
    [[nodiscard]] virtual Json resolve(std::string_view kind, std::string_view override_) = 0;
    // Speech to text of a 16 kHz mono 16-bit WAV (already probed, capped and decoded by the route):
    // {"text","language","segments"}. Errors carry MediaError's status and text.
    [[nodiscard]] virtual Result<Json> transcribe(const Json& resolved, std::string_view wav, std::string_view language,
                                                  std::string_view prompt, std::stop_token stop) = 0;
    // Text to speech: (bytes, content type). `fmt` "" | "wav" | "pcm" for local engines.
    [[nodiscard]] virtual Result<std::pair<std::string, std::string>> speech(const Json& resolved, std::string_view text,
                                                                             std::string_view voice, std::string_view fmt,
                                                                             double speed, std::stop_token stop) = 0;
    [[nodiscard]] virtual bool loaded(std::string_view kind) = 0;
    // Media.status()["local"][kind]: local model names of a kind.
    [[nodiscard]] virtual Json local_models(std::string_view kind) = 0;
    virtual void unload_all() noexcept = 0;
};

// ---- local engines (local_speech.cpp): speech-to-text with the library's whisper.cpp models (the whisper-cli engine,
// a child process per request); text-to-speech was removed with MLX. `program` replaces the whisper-cli program
// (tests: a fake). The local engine is kept in its own slot; speech_engine()
// answers a provided SpeechEngine first (tests), else the local one.
[[nodiscard]] std::shared_ptr<SpeechEngine> make_local_speech(app::Services& svc, std::string program);
[[nodiscard]] Status provide_local_speech(app::Services& svc);
[[nodiscard]] std::shared_ptr<SpeechEngine> speech_engine(app::Services& svc);

// ---- speech to text shared by the routes, feat_audio3d's MediaEngine and /v1 input audio (media.cpp)
// media.Media.transcribe of a 16 kHz mono WAV through the configured engine (local SpeechEngine or remote endpoint):
// {"text","language","segments","duration","model"}. Error status 503 when none is set up.
[[nodiscard]] Result<Json> transcribe_wav(app::Services& svc, std::span<const std::uint8_t> wav, std::stop_token stop);
// features/media._record_stt: charged by audio length (25 tokens per second).
void record_stt(app::Services& svc, const app::Principal& p, const Json& result, LogInfo* info);
// audioin.v1_prepare: "audio_in" parts -> audio data URLs for a model that hears, else transcripts (audioin_v1.cpp).
[[nodiscard]] std::expected<void, app::HttpError> v1_prepare_audio(app::Services& svc, Json& messages, std::string_view model_id,
                                                                   const app::Principal& principal);

// ---- the per-key hook alone (gate.cpp), also behind feat_mcp::V1Gate (mcp_gate.cpp)
[[nodiscard]] std::expected<Json, app::HttpError> key_hook(const app::Context& ctx, const app::Principal& p, const Json* body);
void record_foreign(app::Services& svc, const app::Principal& p, std::string_view surface, std::string_view path,
                    std::string_view model_id, std::optional<std::int64_t> pt, std::optional<std::int64_t> ot) noexcept;
[[nodiscard]] Status provide_mcp_gate(app::Services& svc);   // no-op when feat_mcp is not in the build

// ---- published agents' web keys (publish_hook.cpp): PUBLISHED_V1["chat"/"models"]; nullopt when the request carries
// no wk_/ws_ token or feat_publish is not in the build.
[[nodiscard]] std::optional<app::HandlerResult> published_v1_chat(app::Context& ctx, const Json& body);
[[nodiscard]] std::optional<app::HandlerResult> published_v1_models(app::Context& ctx);

// ---- route installers
[[nodiscard]] Status install_v1(app::Routes& routes, app::Services& svc);         // /v1/models, /v1/chat/completions
[[nodiscard]] Status install_ollama_and_shapes(app::Routes& routes);              // Anthropic, Ollama, Responses
[[nodiscard]] Status install_compat(app::Routes& routes, app::Services& svc);     // the above + keys, log, usage
[[nodiscard]] Status install_media(app::Routes& routes, app::Services& svc);      // media routes
Json maintenance_log(app::Services& svc);
Json maintenance_media(app::Services& svc);


}   // namespace astrala::feat_apicompat
