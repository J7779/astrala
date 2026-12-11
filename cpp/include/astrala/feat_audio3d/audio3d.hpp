// WP-22 audio3d: what this package offers other packages and what it expects from them (through Services::provide /
// find). The interfaces are header-only; the audio probe and audio-input functions at the end need
// astrala_feat_audio3d linked (they run the sandboxed astrala-media-probe child).
//
// Offered (provided when the first of the features threed / audiogen / audioin installs; find them at startup or
// later, never in install):
//   svc.find<feat_audio3d::SpeechService>()   -> /v1/audio/speech (WP-10)
//   svc.find<feat_audio3d::AudioInput>()      -> chat and /v1 message builders (WP-10, agent)
//   svc.find<feat_audio3d::GenerationJobs>()  -> /api/admin jobs list and cancel, kinds "audio" and "3d" (WP-21)
// Looked up by this package on every use (provide them in your install; all optional):
//   svc.provide<feat_audio3d::MediaEngine>(...)    WP-10: speech-to-text, unloading engines
//   svc.provide<feat_audio3d::UsageRecorder>(...)  WP-10: server._v1_record with the per-key hooks
//   svc.provide<feat_audio3d::ImageMaker>(...)     WP-21: text-to-3D pictures and gallery sources
//
// Python reference: astrala/features/audiogen.py (speak), astrala/features/imagegen.py (_generators, _admin_job: the
// admin list / cancel of every generator's jobs), astrala/features/media.py (engine().transcribe, _record_stt,
// unload_all), server.py (_v1_record), astrala/features/imagegen.py (generate, image_row, available: text-to-3D).
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/principal.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_audio3d {

// ---------------------------------------------------------------------------------------- offered by this package

// /v1/audio/speech (WP-10): a registry speech model with a BUILT-IN voice only (custom voices are never reachable),
// charged once to `principal` by audio seconds; the result is returned and not kept in the account's library.
// Errors carry the Python statuses: 400/404/413/429/503/507 from parsing and submitting, 504 "Speech generation took
// too long.", 500 / 499 when the job failed or was cancelled.
class SpeechService {
public:
    SpeechService() = default;
    SpeechService(const SpeechService&) = delete;
    SpeechService& operator=(const SpeechService&) = delete;
    virtual ~SpeechService() = default;
    [[nodiscard]] virtual Result<std::string> speak(const app::Principal& principal, std::string_view model_id,
                                                    std::string_view text, std::string_view voice,
                                                    double timeout_seconds) = 0;
};

// One generator's jobs for the admin routes GET /api/admin/generation/jobs and
// POST /api/admin/generation/jobs/{kind}/{jid}/cancel (owned by WP-21 imagegen). This package provides
// `GenerationJobs` with kinds "audio" and "3d".
class GenerationJobs {
public:
    GenerationJobs() = default;
    GenerationJobs(const GenerationJobs&) = delete;
    GenerationJobs& operator=(const GenerationJobs&) = delete;
    virtual ~GenerationJobs() = default;
    // [{"kind","id","user","status","phase","age","running_for","limit","error","error_detail"}] (_admin_job), every
    // account; never the prompt or text.
    [[nodiscard]] virtual Json admin_list() const = 0;
    // "not_found" (404 "No such job") for an unknown kind or id; "conflict" (409 "This job has already finished.").
    [[nodiscard]] virtual Status admin_cancel(std::string_view kind, std::string_view job_id) = 0;
};

// Audio input for chat turns (Agent.build_messages -> audioin.attach / turn_event), used by the chat package.
class AudioInput {
public:
    AudioInput() = default;
    AudioInput(const AudioInput&) = delete;
    AudioInput& operator=(const AudioInput&) = delete;
    virtual ~AudioInput() = default;
    // audioin.attach: `message` is the model message being built (role user, "content"), `ui_message` the UI message
    // with its "audio" references. Only `user`'s own clips are used. `info` collects the "audio" report.
    virtual void attach(Json& message, const Json& ui_message, std::string_view user, bool audio_ok,
                        bool mark_used, Json& info) = 0;
    // audioin.turn_event: {"type":"audio_input","clips":[...],"tokens":n} or null.
    [[nodiscard]] virtual Json turn_event(const Json& info) const = 0;
};

// ------------------------------------------------------------------------------- expected from other packages

// The speech-to-text engine of WP-10 (features/media.py engine()). Optional: without it uploads are stored with
// stt_error and /api/audioin/status says "stt": false.
class MediaEngine {
public:
    MediaEngine() = default;
    MediaEngine(const MediaEngine&) = delete;
    MediaEngine& operator=(const MediaEngine&) = delete;
    virtual ~MediaEngine() = default;
    // {"text", "model", "duration"} for a 16 kHz mono WAV. Errors carry MediaError's status and text.
    [[nodiscard]] virtual Result<Json> transcribe(std::span<const std::uint8_t> wav, std::string_view filename,
                                                  std::stop_token stop) = 0;
    [[nodiscard]] virtual bool stt_available() = 0;
    // Unloads the speech engines (before a heavy generation).
    virtual void unload_all() noexcept = 0;
};

// server._v1_record (replies row + per-key hooks), WP-10. Optional: without it this package writes the `replies` row
// itself (what _v1_record does before its hooks) and the per-key hooks are not run.
class UsageRecorder {
public:
    UsageRecorder() = default;
    UsageRecorder(const UsageRecorder&) = delete;
    UsageRecorder& operator=(const UsageRecorder&) = delete;
    virtual ~UsageRecorder() = default;
    virtual void record(const app::Principal& principal, std::string_view model_id, const Json& stats,
                        std::int64_t tool_calls) noexcept = 0;
};

// Image generation for text-to-3D and gallery pictures (WP-21). Optional: without it text-to-3D answers 503 and a
// gallery source answers 404.
class ImageMaker {
public:
    ImageMaker() = default;
    ImageMaker(const ImageMaker&) = delete;
    ImageMaker& operator=(const ImageMaker&) = delete;
    virtual ~ImageMaker() = default;
    [[nodiscard]] virtual bool available() = 0;
    // The caller's own gallery row {"id", "file_id", ...} or nullopt.
    [[nodiscard]] virtual std::optional<Json> image_row(std::string_view user, std::string_view image_id) = 0;
    // One picture for `prompt` ({"id","url","width","height","model","seed","file_id"}), stored in the gallery.
    // `seed` < 0: random. Errors carry the HTTP status and detail of the image route.
    [[nodiscard]] virtual Result<Json> generate(const app::Principal& principal, std::string_view prompt,
                                                std::string_view image_model, std::int64_t seed, std::stop_token stop) = 0;
    // The generate_image agent tool (features/media.py _tool_generate_image): an image request body as
    // /v1/images/generations takes it ({"prompt", "size", "negative_prompt", "seed", ...}); the stored rows (each with
    // "url"). The default makes one picture with generate() and ignores the other fields.
    [[nodiscard]] virtual Result<Json> generate_request(const app::Principal& principal, const Json& request, std::stop_token stop) {
        auto one = generate(principal, request["prompt"].is_string() ? request["prompt"].str() : std::string(), "",
                            request["seed"].is_number() ? request["seed"].int_or(-1) : -1, stop);
        if (!one) return std::unexpected(one.error());
        return Json(Json::Array{*one});
    }
};

}   // namespace astrala::feat_audio3d

// --------------------------------------------------------------------------------------------- audio probe
// Untrusted audio is only ever parsed and decoded in the astrala-media-probe child: sandbox-exec (no network, no file
// writes), 60 s wall clock, its own CPU and 64 MiB input limits. Never decode untrusted audio in the server process.
namespace astrala::feat_audio3d {

inline constexpr double kProbeDefaultMaxSeconds = 300.0;   // media::kAudioMaxSeconds, the child's built-in cap
inline constexpr double kProbeMaxSecondsLimit = 86400.0;   // largest cap accepted (one day)

struct AudioProbe {
    std::string container, codec;
    double rate = 0;
    std::uint32_t channels = 0;
    double seconds = 0;
};
// Container, codec, rate, channels and duration from the header, read in the child. Errors: "limit" (413) when the
// duration is over `max_seconds` (checked by the child and again here), "unsupported" (415), "invalid", "timeout",
// "unavailable" (503: no probe executable). The child takes `max_seconds` as an argument (`audio-info MAX`).
[[nodiscard]] Result<AudioProbe> probe_audio_child(const std::filesystem::path& work, std::span<const std::uint8_t> data,
                                                   double max_seconds = kProbeDefaultMaxSeconds);
// 16-bit mono WAV at `rate`, decoded in the child (`audio-wav RATE 1 MAX`). The output read from the child is bounded
// to (max_seconds + 1) s of samples plus header slack; more is "limit" (413), so a header that under-reports the
// length cannot make the server hold more. A cap above 300 s needs the media probe change listed in audio3d.md
// ("Requests"); until it lands the child refuses clips over 300 s ("limit"), it never falls back to this process.
[[nodiscard]] Result<std::vector<std::uint8_t>> decode_wav_child(const std::filesystem::path& work,
                                                                 std::span<const std::uint8_t> data, std::uint32_t rate,
                                                                 double max_seconds = kProbeDefaultMaxSeconds);

}   // namespace astrala::feat_audio3d

// --------------------------------------------------------------------------------------------- audio input
// audioin (astrala/audioin.py) as used by the chat and /v1 message builders.
namespace astrala::feat_audio3d::audioin {

inline constexpr std::size_t kMaxUploadMb = 25;
inline constexpr double kMaxSeconds = 300.0;
inline constexpr std::size_t kMaxClipsPerMessage = 4;
inline constexpr std::size_t kMaxClipsPerRequest = 8;
inline constexpr std::uint32_t kRate = 16000;

// audioin.sniff: the format by content (wav flac ogg aiff caf m4a mp3 webm), or nullopt.
[[nodiscard]] std::optional<std::string> sniff(std::span<const std::uint8_t> data);
struct Normalized {
    std::vector<std::uint8_t> wav;
    double seconds = 0;
};
// audioin.normalize: probed in the child and refused over kMaxSeconds before anything is decoded; then decoded to
// 16 kHz mono in the child and the WAV checked by our own reader. Python's texts and statuses (413 / 415 / 400 / 503).
[[nodiscard]] Result<Normalized> normalize(const std::filesystem::path& work, std::span<const std::uint8_t> data,
                                           std::string_view fmt);
// audioin.transcript_block: the marked transcript a model gets in place of the audio.
[[nodiscard]] std::string transcript_block(std::string_view name, double seconds, std::string_view text);

}   // namespace astrala::feat_audio3d::audioin
