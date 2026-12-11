// The local speech engine (SpeechEngine): speech-to-text with whisper.cpp (whisper-cli, one child process per request,
// feat_audio3d engines::run_whisper: sandboxed, no network, writes only in its job folder, killed on cancel / at the
// "audio" job time limit). Text-to-speech was removed with MLX (2026-12-10): speech() answers 410.
// Uploaded clips are probed and decoded only in feat_audio3d's sandboxed media child (media.cpp, decode_capped).
// Python matched: astrala/media.py (Media.local_models, Media.resolve for stt, transcribe.work, job_limit,
// timeout_message), astrala/gpu_jobs.py (heavy).
//
// Models: a whisper.cpp model is one file: ggml-<name>.bin (GGML magic, checked by modelsafety) or a .gguf, in a
// library snapshot (ggerganov/whisper.cpp or any repo the library classifies as speech-to-text). The file is checked
// again right before every run (require_safe_file).
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <mutex>

#include "apicompat_internal.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_audio3d/engines.hpp"
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "astrala/feat_localmodels/modelsafety.hpp"
#include "astrala/feat_providers/gpu_jobs.hpp"
#include "astrala/media/audio.hpp"
#include "astrala/netclient/hfcache.hpp"

namespace astrala::feat_apicompat {
namespace {

namespace stdfs = std::filesystem;

constexpr double kAudioJobLimitDefault = 3600;                     // media.JOB_LIMITS["audio"]
constexpr double kMaxWavSeconds = 24 * 3600;                       // read_wav of the route's own decoded clip
constexpr std::uint32_t kWhisperRate = 16'000;
constexpr std::size_t kMaxSnapshotFiles = 2'000;                   // files looked at in one snapshot
constexpr std::string_view kTtsRemoved =
    "Text-to-speech was removed from Astrala (no C++ engine for it yet). Speech-to-text still works.";

std::string_view err_unset() { return "No speech-to-text model is set up. Download one in Settings -> Voice & images."; }

double job_limit(app::Services& svc) {
    const Json v = svc.settings().settings()["generation_max_seconds_audio"];
    const double d = v.is_number() ? v.double_or(0) : (v.is_string() ? text::parse_double(v.str()).value_or(0) : 0);
    return d > 0 && std::isfinite(d) ? d : kAudioJobLimitDefault;
}

std::string lower(std::string_view s) {
    std::string o(s);
    for (char& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return o;
}

// The model file of a snapshot whisper.cpp can load, best first: a larger model before a smaller one, a q8_0 / full
// build before a q5_0 one. nullopt when the snapshot has none.
std::optional<stdfs::path> whisper_file(const stdfs::path& snapshot) {
    static constexpr std::string_view kSizes[] = {"large-v3-turbo", "large-v3", "large-v2", "large", "medium", "small", "base", "tiny"};
    std::optional<std::pair<int, stdfs::path>> best;
    std::error_code ec;
    std::size_t n = 0;
    for (auto it = stdfs::recursive_directory_iterator(snapshot, stdfs::directory_options::none, ec);
         !ec && it != stdfs::recursive_directory_iterator(); it.increment(ec)) {
        if (++n > kMaxSnapshotFiles) break;
        const std::string name = it->path().filename().string();
        const std::string low = lower(name);
        const bool ggml = feat_localmodels::whisper_ggml_name(low);
        const bool gguf = low.ends_with(".gguf") && low.contains("whisper");
        if (!ggml && !gguf) continue;
        if (low.contains("encoder") || low.contains("silero") || low.contains("vad")) continue;   // companions, not models
        int rank = static_cast<int>(std::size(kSizes)) * 3;
        for (std::size_t i = 0; i < std::size(kSizes); ++i)
            if (low.contains(kSizes[i])) {
                rank = static_cast<int>(i) * 3;
                break;
            }
        rank += low.contains("q5") || low.contains("q4") ? 1 : 0;
        if (!best || rank < best->first) best = std::pair{rank, it->path()};
    }
    if (!best) return std::nullopt;
    return best->second;
}

// ------------------------------------------------------------------------------------------------ the engine
class LocalSpeech final : public SpeechEngine {
public:
    LocalSpeech(app::Services& svc, std::string program) : svc_(svc), program_(std::move(program)) {}

    // stt: library snapshots holding a whisper.cpp model file. tts: none (removed).
    Json local_models(std::string_view kind) override {
        Json out = Json::array();
        if (kind != "stt") return out;
        auto lm = svc_.find<feat_localmodels::LocalModels>();
        if (!lm || !lm->library) return out;
        // The cache is read directly (not Library::scan, whose classifier knows MLX and GGUF chat models but not a
        // repository holding only whisper.cpp ggml-*.bin files). Newest revision of each repository; downloads
        // still in progress are skipped.
        for (const auto& root : lm->library->roots()) {
            auto scan = netclient::HfCache(root).scan();
            if (!scan) continue;
            for (const auto& repo : scan->repos) {
                if (repo.type != netclient::RepoType::model || repo.revisions.empty() || repo.incomplete_bytes != 0) continue;
                const netclient::CachedRevision* rev = &repo.revisions.front();
                for (const auto& r : repo.revisions)
                    if (r.last_modified > rev->last_modified) rev = &r;
                auto file = whisper_file(rev->snapshot_path);
                if (!file) continue;
                out.push_back(Json::object({{"repo", Json(repo.repo_id)}, {"name", Json(repo.repo_id)}, {"task", Json("stt")},
                                            {"snapshot", Json(rev->snapshot_path.string())}, {"revision", Json(rev->commit)},
                                            {"root", Json(root.string())}, {"path", Json(file->string())},
                                            {"size", Json(static_cast<unsigned long long>(rev->size_on_disk))},
                                            {"complete", Json(true)}, {"engine", Json("whisper.cpp")}}));
            }
        }
        return out;
    }

    Json resolve(std::string_view kind, std::string_view want) override {
        if (kind != "stt") return Json();   // tts was removed; local image models are feat_imagegen's
        std::string_view repo = want;
        if (repo.starts_with("local::")) repo.remove_prefix(7);
        for (const auto& m : local_models(kind).items()) {
            if (!repo.empty() && m["repo"].string_or("") != repo) continue;
            return Json::object({{"source", "local"}, {"id", "local::" + m["repo"].str()}, {"repo", m["repo"]},
                                 {"path", m["path"]}, {"voices", Json::array()}});
        }
        return Json();
    }

    Result<Json> transcribe(const Json& r, std::string_view wav, std::string_view language, std::string_view prompt,
                            std::stop_token stop) override {
        if (auto refusal = svc_.check_before_start("generate", Json::object({{"kind", Json("stt")}, {"model", r["id"]}})))
            return fail("refused", refusal->message, refusal->status);
        const std::string path(r["path"].string_or(""));
        if (path.empty()) return fail("unavailable", std::string(err_unset()), 503);
        // The route's own 16 kHz mono clip, re-written as the 16-bit PCM WAV whisper-cli reads.
        const std::vector<std::uint8_t> bytes(wav.begin(), wav.end());
        auto pcm = media::read_wav(bytes, media::AudioLimits{.max_input_bytes = bytes.size(), .max_seconds = kMaxWavSeconds});
        if (!pcm) return std::unexpected(pcm.error());
        media::Pcm mono = media::to_mono(*pcm);
        if (mono.rate != kWhisperRate) {
            auto rs = media::resample(mono, kWhisperRate);
            if (!rs) return std::unexpected(rs.error());
            mono = std::move(*rs);
        }
        auto wav16 = media::write_wav(mono, media::WavFormat::pcm16);
        if (!wav16) return std::unexpected(wav16.error());
        auto gate = feat_providers::heavy("speech-to-text", r["id"].string_or(""), stop);
        if (!gate) return std::unexpected(gate.error());
        const double limit_s = job_limit(svc_);
        feat_audio3d::engines::TranscribeJob job;
        job.data = svc_.paths().data;
        job.model = path;
        job.wav.assign(wav16->begin(), wav16->end());
        job.language = lower(language);
        job.prompt = std::string(prompt);
        job.limit = std::chrono::milliseconds(static_cast<std::int64_t>(limit_s * 1000));
        if (!program_.empty()) job.binary = stdfs::path(program_);
        auto t = feat_audio3d::engines::run_whisper(job, stop);
        if (!t) {
            Error e = t.error();
            if (e.status < 400) e.status = 502;
            return std::unexpected(std::move(e));
        }
        Json lang = !t->language.empty() ? Json(t->language) : (language.empty() ? Json() : Json(std::string(language)));
        return Json::object({{"text", Json(t->text)}, {"language", lang}, {"segments", t->segments}});
    }

    Result<std::pair<std::string, std::string>> speech(const Json&, std::string_view, std::string_view, std::string_view,
                                                       double, std::stop_token) override {
        return fail("gone", std::string(kTtsRemoved), 410);
    }

    // One process per request: nothing stays loaded between requests.
    bool loaded(std::string_view) override { return false; }
    void unload_all() noexcept override {}

private:
    app::Services& svc_;
    const std::string program_;   // empty: platform::engine_command("whisper-cli"); tests: a fake program
};

}   // namespace

std::shared_ptr<SpeechEngine> make_local_speech(app::Services& svc, std::string program) {
    return std::make_shared<LocalSpeech>(svc, std::move(program));
}

namespace {
struct LocalSpeechSlot {
    std::shared_ptr<SpeechEngine> engine;
};
}   // namespace

Status provide_local_speech(app::Services& svc) {
    auto slot = std::make_shared<LocalSpeechSlot>();
    slot->engine = make_local_speech(svc, {});
    return svc.provide<LocalSpeechSlot>(std::move(slot));
}

std::shared_ptr<SpeechEngine> speech_engine(app::Services& svc) {
    if (auto e = svc.find<SpeechEngine>()) return e;   // a provided engine (tests: a fake) wins
    if (auto s = svc.find<LocalSpeechSlot>()) return s->engine;
    return nullptr;
}

}   // namespace astrala::feat_apicompat
