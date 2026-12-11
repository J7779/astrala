// The C++ audio engines as child processes (no Python, no MLX): acestep.cpp (music: ace-lm then ace-synth) and
// whisper.cpp (speech-to-text: whisper-cli, one process per request). Each run gets a private job folder
// <data>/runtime/<kind>/<token> (0700), runs in its own process group under a Seatbelt profile (no network; writes only
// in the job folder), is recorded for the next start (track_child), and is stopped (SIGTERM to the group, 5 s, SIGKILL)
// on cancel and at its time limit. Outputs are read only from the job folder, relative to the folder opened once
// (no symlink followed, one hard link, size-capped, the folder's device + inode re-checked), and parsed with limits.
// Programs are run as `astrala-engine <tool>` found only through platform::engine_command (never PATH).
//
// acestep.cpp: docs/ARCHITECTURE.md (AceRequest JSON; `ace-lm --models <dir> --request request.json` writes
// request0.json, `ace-synth --models <dir> --request request0.json` writes request00.<wav|mp3>).
// whisper.cpp: examples/cli (`-m model -f in.wav -l lang --prompt p -oj -of <out> -np`; out.json holds
// {"result":{"language"},"transcription":[{"offsets":{"from","to"} (ms),"text"}]}).
#pragma once

#include <sys/types.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_audio3d::engines {

inline constexpr std::string_view kAceLm = "ace-lm";
inline constexpr std::string_view kAceSynth = "ace-synth";
inline constexpr std::string_view kWhisperCli = "whisper-cli";

inline constexpr std::size_t kMaxAudioOutput = std::size_t{512} << 20;      // one WAV read back from a job folder
inline constexpr std::size_t kMaxRequestJson = std::size_t{1} << 20;        // ace-lm's request0.json
inline constexpr std::size_t kMaxTranscriptJson = std::size_t{16} << 20;    // whisper-cli's out.json
inline constexpr std::size_t kMaxTranscriptBytes = std::size_t{4} << 20;    // the joined text
inline constexpr std::size_t kMaxSegments = 100'000;
inline constexpr std::size_t kMaxSegmentText = 16'384;
inline constexpr std::size_t kMaxLanguage = 32;
inline constexpr std::size_t kTailLines = 40;                                // engine lines kept for the error detail
inline constexpr std::int64_t kMaxProgressTotal = 1'000'000;

// "Engine not installed" errors: code "unavailable", status 503, this text with the program name.
[[nodiscard]] Error engine_missing(std::string_view program);

// The Seatbelt profile of one job: default allow, no network, file writes only below `work` and the tty / null devices.
[[nodiscard]] std::string sandbox_profile(const std::filesystem::path& work);

// A progress line of an engine ("[DiT] Step 3/8", "step 3 / 8", "progress = 40%"): (done, total) with 0 <= done <= total
// <= kMaxProgressTotal, total > 0; nullopt otherwise.
[[nodiscard]] std::optional<std::pair<std::int64_t, std::int64_t>> parse_progress(std::string_view line) noexcept;

// ------------------------------------------------------------------------------------------------ music

struct MusicJob {
    std::filesystem::path data;            // the data folder (runtime/acestep/<token> is created below it)
    std::filesystem::path models;          // the folder of the ACE-Step GGUF files (a pinned snapshot)
    Json request = Json::object();         // AceRequest fields: caption, lyrics, duration, seed, inference_steps, ...
    std::chrono::milliseconds limit{3'600'000};   // both programs together
    std::optional<std::filesystem::path> lm, synth;   // tests; default platform::engine_command(kAceLm / kAceSynth)
    std::function<void(const Json& event)> on_event;  // {"event":"phase","phase":"lyrics"|"audio"} / "progress"
    std::function<void(pid_t pid)> on_pid;
    std::optional<std::string>* error_detail = nullptr;   // the engine's last line (admins only)
};
// Runs ace-lm then ace-synth; returns the WAV bytes (output_format is forced to "wav16"). Errors: "unavailable" (503,
// program missing), "cancelled", "timeout" (504), "engine" (500: exit status, or no / bad output), "escape" (500).
[[nodiscard]] Result<std::string> run_music(const MusicJob& job, std::stop_token stop = {});

// ------------------------------------------------------------------------------------------------ speech to text

struct TranscribeJob {
    std::filesystem::path data;            // runtime/whisper/<token>
    std::filesystem::path model;           // a whisper.cpp ggml-*.bin (GGML magic) or a .gguf file
    std::string wav;                       // 16 kHz mono 16-bit WAV bytes (written to the job folder)
    std::string language;                  // "" = auto
    std::string prompt;
    std::chrono::milliseconds limit{3'600'000};
    std::optional<std::filesystem::path> binary;   // tests; default platform::engine_command(kWhisperCli)
    std::function<void(pid_t pid)> on_pid;
};
struct Transcript {
    std::string text;                      // segments joined, stripped
    std::string language;                  // as whisper-cli reported it ("" when absent)
    Json segments = Json::array();         // [{"id","start","end","text"}] seconds
};
// Runs whisper-cli on the clip. Errors as run_music; "unsafe" (422) for a model file that is not GGML / GGUF data.
[[nodiscard]] Result<Transcript> run_whisper(const TranscribeJob& job, std::stop_token stop = {});
// Parses whisper-cli's JSON output with the limits above. Errors: "engine" (500).
[[nodiscard]] Result<Transcript> parse_whisper_json(std::string_view text);

}   // namespace astrala::feat_audio3d::engines
