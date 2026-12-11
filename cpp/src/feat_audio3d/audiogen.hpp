// Music generation (ACE-Step 1.5 in acestep.cpp): registry, request validation, the job queue (one job at a time,
// every job inside the shared GPU gate) and the per-account library. Text-to-speech and voice cloning were removed
// with MLX (2026-12-10): their requests get 410 with kSpeechRemoved.
// Python reference: astrala/audiogen.py.
#pragma once

#include <sys/types.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "astrala/feat_audio3d/audio3d.hpp"
#include "common.hpp"
#include "setup.hpp"

namespace astrala::db {
class Row;
}

namespace astrala::feat_audio3d::audiogen {

inline constexpr std::size_t kMaxText = 5000;
inline constexpr std::size_t kMaxCaption = 1000;
inline constexpr std::size_t kMaxLyrics = 4000;
inline constexpr std::size_t kMaxUploadMb = 15;
inline constexpr double kMinRefSeconds = 5.0, kMaxRefSeconds = 60.0, kMaxRawSeconds = 180.0;
inline constexpr std::size_t kMaxVoices = 20;
inline constexpr std::size_t kMaxPendingPerUser = 3;
inline constexpr double kJobKeep = 3600;
inline constexpr std::size_t kVoiceNameMax = 60, kRefTextMax = 2000, kNegativeMax = 500, kVoiceIdMax = 64;
inline constexpr std::size_t kJobsListed = 20;
inline constexpr std::string_view kSpeechRemoved =
    "Text-to-speech and voice cloning were removed from Astrala (no C++ engine for them yet). Music generation and "
    "speech-to-text still work.";

// The registry (SPEECH_MODELS + MUSIC_MODELS with "kind"), LYRIC_TAGS, RECOGNISED (name, reason).
[[nodiscard]] const Json& all_models();
[[nodiscard]] const Json& lyric_tags();
[[nodiscard]] Json recognised(std::size_t first_n);
// classify_hook (imagegen.KIND_HOOKS): music repos runnable / recognised, or null.
[[nodiscard]] Json classify_hook(const Json& files, const Json& config, const Json& tags, std::string_view repo);
// find_snapshot: (snapshot dir, is the pinned revision) for a complete local copy, or nullopt.
[[nodiscard]] std::optional<std::pair<stdfs::path, bool>> find_snapshot(std::string_view repo, std::string_view revision,
                                                                        const std::vector<stdfs::path>& roots);

struct AudioRequest {
    std::string kind;                   // speech | music
    Json model;                         // the registry entry (with "ready", "_path")
    std::string text, voice;
    std::optional<std::string> voice_id;
    std::string lang;
    std::optional<double> temperature, top_p, repetition_penalty;
    std::string caption, lyrics;
    double duration = 0;
    std::optional<std::int64_t> steps;
    std::int64_t seed = -1;
    std::optional<double> cfg_scale;
    std::string negative_prompt;

    [[nodiscard]] bool song() const;
    [[nodiscard]] double estimate_seconds() const;
    [[nodiscard]] std::string title() const;
    // AudioRequest.parse: errors carry Python's status (400 default, 404, 413, 503) and text.
    [[nodiscard]] static Result<AudioRequest> parse(const Json& body, const Json& models);
};

struct AudioJob {
    std::string id, user;
    AudioRequest req;
    // guarded by AudioGen::mu_
    std::string status = "queued", phase = "queued";
    std::int64_t done_chunks = 0, total_chunks = 0;
    std::optional<std::string> error, error_detail;
    Json item;                                          // null until done
    std::optional<bool> cache_hit;
    double created = 0;
    std::optional<double> started, finished, limit, peak_gb;
    std::uint64_t peak_rss = 0;
    pid_t pid = 0;
    std::optional<app::Principal> principal;
    std::stop_source cancel;
};

// One engine run as the generator sees it (legacy worker or protocol-v1 helper).
struct EngineCall {
    Json payload;                                         // without "out"
    std::chrono::milliseconds limit{3'600'000};
    std::stop_token stop;
    std::function<void(const Json& event)> on_event;      // {"event": "phase"|"progress"|"cache", ...}
    std::function<void(pid_t pid)> on_pid;
    std::optional<std::string>* error_detail = nullptr;   // the engine's own line (admins only)
};
struct EngineOutput {
    std::string wav;
    Json result;                                          // the "done" event / helper result
};
// Errors: "cancelled"; "timeout" (504, timeout text); "engine" (500, the account's text).
using AudioEngineFn = std::function<Result<EngineOutput>(EngineCall& call)>;
// The engine the server uses: acestep.cpp (engines::run_music).
[[nodiscard]] AudioEngineFn default_engine(app::Services& svc);

class AudioGen {
public:
    AudioGen(app::Services& svc, Storage storage, AudioEngineFn engine, std::shared_ptr<Setups> setups = nullptr);
    AudioGen(const AudioGen&) = delete;
    AudioGen& operator=(const AudioGen&) = delete;
    ~AudioGen();

    // Registry entries with ready / tested / pinned / _path / setup / unsafe.
    [[nodiscard]] Json models();
    [[nodiscard]] static Json public_model(const Json& m);
    // Errors: 404 "No such voice.", 507 storage, 429 pending / quota.
    [[nodiscard]] Result<std::shared_ptr<AudioJob>> submit(std::string_view user, AudioRequest req,
                                                           std::optional<app::Principal> principal = std::nullopt);
    [[nodiscard]] std::shared_ptr<AudioJob> get(std::string_view user, std::string_view jid);
    bool cancel(std::string_view user, std::string_view jid);
    [[nodiscard]] Json job_json(const AudioJob& job);                       // public() + position
    [[nodiscard]] Json jobs_json(std::string_view user);                    // newest 20
    [[nodiscard]] std::size_t queued() const;
    // Waits until the job ends; false on timeout.
    [[nodiscard]] bool wait(const std::shared_ptr<AudioJob>& job, std::chrono::milliseconds timeout);

    [[nodiscard]] double used_today(std::string_view user);
    [[nodiscard]] Result<Json> list_items(std::string_view user, std::int64_t offset, std::int64_t limit, std::string_view kind);
    [[nodiscard]] std::optional<Json> item(std::string_view user, std::string_view iid);
    [[nodiscard]] std::optional<stdfs::path> item_file(std::string_view user, std::string_view iid, std::string_view fmt);
    bool delete_item(std::string_view user, std::string_view iid);
    std::int64_t purge(double days);

    // Pinned download of a registry model and its companion repos (Setups); 404 for an unknown model.
    [[nodiscard]] Result<Json> start_setup(std::string_view model_id);

    [[nodiscard]] Json admin_list();
    [[nodiscard]] Status admin_cancel(std::string_view jid);
    // /v1/audio/speech: always 410 kSpeechRemoved (text-to-speech was removed).
    [[nodiscard]] Result<std::string> speak(const app::Principal& principal, std::string_view model_id,
                                            std::string_view text, std::string_view voice, double timeout_seconds);
    void shutdown();
    [[nodiscard]] const Storage& storage() const noexcept { return storage_; }

private:
    void ensure_worker();
    void work(std::stop_token stop);
    [[nodiscard]] Status run(const std::shared_ptr<AudioJob>& job);
    [[nodiscard]] Result<Json> payload(AudioJob& job);
    [[nodiscard]] Result<Json> store_item(AudioJob& job, std::string_view wav);
    void record(const AudioJob& job);
    void finish(AudioJob& job, std::string_view status, std::optional<std::string> error = std::nullopt);
    void prune();
    [[nodiscard]] Json public_job(const AudioJob& job) const;
    [[nodiscard]] std::size_t position_locked(const AudioJob& job) const;
    void unlink_item(const Json& row);

    app::Services& svc_;
    Storage storage_;
    AudioEngineFn engine_;
    std::shared_ptr<Setups> setups_;
    mutable std::mutex mu_;              // guards jobs_, queue_, current_, stopping_ and the jobs' mutable fields
    std::condition_variable_any cv_;     // queue_ grew / a job ended
    std::map<std::string, std::shared_ptr<AudioJob>, std::less<>> jobs_;
    std::deque<std::shared_ptr<AudioJob>> queue_;
    std::shared_ptr<AudioJob> current_;
    bool stopping_ = false;
    std::jthread worker_;                // last: joined first
};

// public_item of a database row converted to JSON.
[[nodiscard]] Json public_item(const Json& row);

}   // namespace astrala::feat_audio3d::audiogen
