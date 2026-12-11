// Python reference: astrala/audiogen.py (AudioRequest.parse for music, Job.public, AudioGen: submit / cancel /
// position / _work / _run / store_item / _record / library / purge / shutdown), astrala/media.py (engine_failure,
// job_limit). Since 2026-12-10 music runs in acestep.cpp (engines.hpp run_music: ace-lm, then ace-synth, as child
// processes); the MLX models, text-to-speech and voice cloning were removed (their routes answer 410).
#include "audiogen.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <set>
#include <system_error>

#include "astrala/base/clock.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_audio3d/engines.hpp"
#include "astrala/feat_localmodels/modelsafety.hpp"
#include "astrala/media/audio.hpp"

namespace astrala::feat_audio3d::audiogen {

namespace {

// The music models (ACE-Step 1.5 as GGUF for acestep.cpp). "files" are downloaded exactly (and must all be present);
// "lm_model" / "synth_model" name them for the engine (file names, as tools/ace-lm.cpp registry_find matches them).
// Revision and sizes checked against the Hub API on 2026-12-10.
constexpr std::string_view kRegistry = R"JSON([
{"id":"ace-step-1.5-turbo","label":"ACE-Step 1.5 Turbo","family":"acestep","repo":"Serveurperso/ACE-Step-1.5-GGUF","revision":"666ac70204440867d8c01ba4b119cc79c95b370a","files":["acestep-5Hz-lm-4B-Q8_0.gguf","Qwen3-Embedding-0.6B-Q8_0.gguf","acestep-v15-turbo-Q8_0.gguf","vae-BF16.gguf"],"lm_model":"acestep-5Hz-lm-4B-Q8_0.gguf","synth_model":"acestep-v15-turbo-Q8_0.gguf","size_gb":8.13,"lyrics":true,"max_duration":240,"default_duration":60,"steps":8,"max_steps":20,"note":"Songs with sung lyrics (section tags such as [Verse] and [Chorus] on their own lines) or instrumentals ([Instrumental]). Runs in acestep.cpp.","kind":"music"}
])JSON";

constexpr std::string_view kLyricTags =
    R"(["[Intro]","[Verse]","[Pre-Chorus]","[Chorus]","[Bridge]","[Outro]","[Instrumental]","[Hook]","[Break]"])";

struct Recognised {
    std::string_view pattern, label, reason;
};
constexpr Recognised kRecognised[] = {
    {"diffrhythm", "DiffRhythm", "the weights are PyTorch pickle checkpoints, which Astrala never loads, and no C++ engine runs it."},
    {"(^|[-_/])yue([-_]|$)", "YuE", "two large PyTorch language models plus a codec; no C++ engine runs it."},
    {"musicgen", "MusicGen", "PyTorch/transformers only; no C++ engine runs it."},
    {"stable[-_]?audio", "Stable Audio", "no C++ engine for it is installed. ACE-Step 1.5 (GGUF) runs here instead."},
    {"minimax[-_]?music", "MiniMax Music", "an MLX model; MLX was removed. ACE-Step 1.5 (GGUF) runs here instead."},
    {"audioldm|riffusion|songbloom|magnet|jukebox|musicldm", "Music generation", "no C++ engine for it is installed."},
};

std::string label_of(const Json& m) { return m["label"].str(); }

Error err(std::string message, int status = 400) { return Error{"audio", std::move(message), status}; }

// audiogen._num: default when absent / None / ""; the cast; lo <= v <= hi.
Result<std::optional<double>> num(const Json& body, std::string_view key, std::optional<double> dflt, double lo,
                                  double hi, std::string_view los, std::string_view his, bool integer) {
    const Json* v = body.find(key);
    if (v == nullptr || v->is_null() || (v->is_string() && v->str().empty())) return dflt;
    std::optional<double> x;
    if (integer) {
        if (auto i = py_int(*v)) x = static_cast<double>(*i);
    } else {
        x = py_float(*v);
    }
    if (!x) return std::unexpected(err(std::format("{} must be a number.", key)));
    if (!(lo <= *x && *x <= hi)) return std::unexpected(err(std::format("{} must be between {} and {}.", key, los, his)));
    return x;
}

std::string num_repr(const Json& v) {
    if (v.is_int()) return std::to_string(v.int_or(0));
    return py_float_str(v.double_or(0));
}

// modelsafety.require_safe_dir (always strict): safetensors / GGUF only, pickle refused by name and content, code
// files and remote-code configurations refused, unreadable or oversized configs fail closed.
std::optional<std::string> unsafe_reason(const stdfs::path& dir, std::string_view label) {
    auto r = feat_localmodels::require_safe_dir(dir, label, true);
    if (r) return std::nullopt;
    return r.error().message;
}

// Every listed file is present (the snapshot's links resolve to regular files) and is GGUF / safetensors.
bool complete_snapshot(const stdfs::path& snap, const Json& files) {
    if (!files.is_array() || files.size() == 0) return false;
    std::error_code ec;
    for (const Json& f : files.items()) {
        if (!f.is_string() || f.str().contains("..") || f.str().starts_with('/')) return false;
        if (feat_localmodels::kind_of(f.str()) != feat_localmodels::FileKind::weights) return false;
        if (!stdfs::is_regular_file(snap / f.str(), ec)) return false;
    }
    return true;
}

std::string today_key(std::string_view user) {
    return std::format("audiogen:seconds:{}:{}", user, format_date_local(now_micros()));
}

const Json& model_files(std::string_view repo) {
    static const Json none = Json::array();
    for (const Json& m : all_models().items())
        if (m["repo"].str() == repo) return m["files"];
    return none;
}

}   // namespace

const Json& all_models() {
    static const Json reg = Json::parse(kRegistry).value_or(Json::array());
    return reg;
}

const Json& lyric_tags() {
    static const Json tags = Json::parse(kLyricTags).value_or(Json::array());
    return tags;
}

Json recognised(std::size_t first_n) {
    Json out = Json::array();
    for (std::size_t i = 0; i < std::size(kRecognised) && i < first_n; ++i)
        out.push_back(Json::object({{"name", Json(kRecognised[i].label)}, {"reason", Json(kRecognised[i].reason)}}));
    return out;
}

Json classify_hook(const Json& files, const Json& config, const Json& tags, std::string_view repo) {
    (void)config;
    (void)tags;
    std::string low(repo);
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (re_search(R"(ace[-_]?step)", low)) {
        const bool gguf = std::ranges::any_of(files.items(), [](const Json& f) {
            std::string n = f.str();
            for (char& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return n.ends_with(".gguf");
        });
        if (gguf)
            return Json::object({{"type", Json("music")}, {"task", Json("music")}, {"runnable", Json(true)},
                                 {"engine", Json("acestep")}, {"family", Json("acestep")},
                                 {"reason", Json("ACE-Step (GGUF): runs on the Create page, Audio tab, in acestep.cpp.")}});
        return Json::object({{"type", Json("unsupported")}, {"task", Json("music")}, {"runnable", Json(false)},
                             {"family", Json("acestep")},
                             {"reason", Json("Recognised: ACE-Step. This build is not GGUF; the GGUF build "
                                             "(Serveurperso/ACE-Step-1.5-GGUF) runs here instead.")}});
    }
    for (const auto& r : kRecognised)
        if (re_search(r.pattern, low))
            return Json::object({{"type", Json("unsupported")}, {"task", Json("music")}, {"runnable", Json(false)},
                                 {"reason", Json(std::format("Recognised: {} (music/song generation). Not runnable here: {}",
                                                             r.label, r.reason))}});
    return Json();
}

std::optional<std::pair<stdfs::path, bool>> find_snapshot(std::string_view repo, std::string_view revision,
                                                          const std::vector<stdfs::path>& roots) {
    const Json& files = model_files(repo);
    std::string dir = "models--";
    for (char c : repo) dir += c == '/' ? std::string("--") : std::string(1, c);
    std::error_code ec;
    if (revision.empty() || revision.contains('/') || revision.contains("..")) return std::nullopt;
    for (const auto& root : roots) {
        const stdfs::path snap = root / dir / "snapshots" / std::string(revision);
        if (stdfs::is_directory(snap, ec) && complete_snapshot(snap, files)) return std::pair{snap, true};
    }
    for (const auto& root : roots) {
        const stdfs::path base = root / dir / "snapshots";
        if (!stdfs::is_directory(base, ec)) continue;
        std::vector<std::pair<stdfs::file_time_type, stdfs::path>> snaps;
        for (const auto& e : stdfs::directory_iterator(base, ec)) snaps.emplace_back(e.last_write_time(ec), e.path());
        std::ranges::sort(snaps, std::greater<>{}, &std::pair<stdfs::file_time_type, stdfs::path>::first);
        for (const auto& [t, p] : snaps) {
            (void)t;
            if (complete_snapshot(p, files)) return std::pair{p, false};
        }
    }
    return std::nullopt;
}

// ------------------------------------------------------------------------------------------------ requests
bool AudioRequest::song() const {
    if (kind != "music" || !model["lyrics"].truthy()) return false;
    std::string l = strip(lyrics);
    if (l.empty()) return false;
    for (char& c : l) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return l != "[instrumental]" && l != "[inst]";
}

double AudioRequest::estimate_seconds() const {
    return kind == "music" ? duration : std::max(1.0, static_cast<double>(char_len(text)) / 14.0);
}

std::string AudioRequest::title() const { return cut_chars(kind == "speech" ? text : caption, 120); }

Result<AudioRequest> AudioRequest::parse(const Json& body, const Json& models) {
    if (!body.is_object()) return std::unexpected(err("Send a JSON object."));
    const Json& k = body["kind"];
    if (k.is_string() && k.str() == "speech") return std::unexpected(err(std::string(kSpeechRemoved), 410));
    if (!k.is_string() || k.str() != "music") return std::unexpected(err("kind must be 'music'."));
    const std::string kind = k.str();
    const std::string want = body["model"].truthy() ? py_str(body["model"]) : "";
    const Json* model = nullptr;
    for (const Json& m : models.items()) {
        if (m["kind"].str() != kind) continue;
        if (want.empty() ? m["ready"].truthy() : m["id"].str() == want) {
            model = &m;
            break;
        }
    }
    if (model == nullptr)
        return std::unexpected(want.empty() ? err(std::format("No {} model is installed.", kind), 503) : err("No such model.", 404));
    if (!(*model)["ready"].truthy())
        return std::unexpected(err(std::format("{} is not downloaded. An administrator can install it on the Create page.",
                                               label_of(*model)), 503));
    AudioRequest r;
    r.kind = kind;
    r.model = *model;
    auto seed = num(body, "seed", -1.0, -1, 2147483647.0, "-1", "2147483647", true);
    if (!seed) return std::unexpected(seed.error());
    r.seed = static_cast<std::int64_t>(**seed);
    const Json& m = *model;
    std::string cap = strip(body["caption"].truthy() ? py_str(body["caption"]) : "");
    if (cap.empty()) return std::unexpected(err("Describe the music (style, instruments, mood, tempo)."));
    if (char_len(cap) > kMaxCaption)
        return std::unexpected(err(std::format("The description is too long ({} characters at most).", kMaxCaption), 413));
    r.caption = std::move(cap);
    std::string lyrics = strip(body["lyrics"].truthy() ? py_str(body["lyrics"]) : "");
    if (!lyrics.empty() && !m["lyrics"].truthy())
        return std::unexpected(err(std::format("{} makes instrumentals only; it does not take lyrics.", label_of(m))));
    if (char_len(lyrics) > kMaxLyrics)
        return std::unexpected(err(std::format("The lyrics are too long ({} characters at most).", kMaxLyrics), 413));
    if (m["lyrics"].truthy() && lyrics.empty()) lyrics = "[Instrumental]";
    r.lyrics = std::move(lyrics);
    auto d = num(body, "duration", m["default_duration"].double_or(0), 5, m["max_duration"].double_or(0), "5",
                 num_repr(m["max_duration"]), false);
    if (!d) return std::unexpected(d.error());
    r.duration = d->value_or(0);
    auto s = num(body, "steps", m["steps"].double_or(1), 1, m["max_steps"].double_or(1), "1", num_repr(m["max_steps"]), true);
    if (!s) return std::unexpected(s.error());
    r.steps = static_cast<std::int64_t>(s->value_or(1));
    return r;
}

// ------------------------------------------------------------------------------------------------ rows
Json public_item(const Json& row) {
    const std::string base = std::format("/api/audiogen/items/{}/audio", row["id"].str());
    Json params = Json::object();
    if (row["params"].is_string())
        if (auto p = Json::parse(row["params"].str().empty() ? std::string("{}") : row["params"].str())) params = *p;
    return Json::object({{"id", row["id"]}, {"created", row["created"]}, {"kind", row["kind"]}, {"model", row["model"]},
                         {"title", row["title"]}, {"text", row["text"]}, {"lyrics", row["lyrics"]},
                         {"voice_name", row["voice_name"]}, {"params", params}, {"seconds", row["seconds"]},
                         {"sample_rate", row["sample_rate"]}, {"rms_db", row["rms_db"]}, {"bytes", row["bytes"]},
                         {"gen_seconds", row["gen_seconds"]}, {"url", Json(base)},
                         {"m4a_url", row["has_m4a"].truthy() ? Json(base + "?fmt=m4a") : Json()}});
}

// ------------------------------------------------------------------------------------------------ engines
AudioEngineFn default_engine(app::Services& svc) {
    return [&svc](EngineCall& call) -> Result<EngineOutput> {
        engines::MusicJob job;
        job.data = svc.paths().data;
        job.models = call.payload["model_path"].str();
        job.request = Json::object({{"caption", call.payload["caption"]}, {"lyrics", call.payload["lyrics"]},
                                    {"duration", call.payload["duration"]}, {"seed", call.payload["seed"]},
                                    {"inference_steps", call.payload["steps"].is_null() ? Json(0) : call.payload["steps"]},
                                    {"lm_model", call.payload["lm_model"]}, {"synth_model", call.payload["synth_model"]}});
        job.limit = call.limit;
        job.on_event = call.on_event;
        job.on_pid = call.on_pid;
        job.error_detail = call.error_detail;
        auto wav = engines::run_music(job, call.stop);
        if (!wav) {
            const Error& e = wav.error();
            if (e.code == "cancelled" || e.code == "timeout" || e.code == "unavailable" || e.code == "invalid")
                return std::unexpected(e);
            return std::unexpected(Error{"engine", engine_failure(&svc, "The music engine", std::nullopt, e.message, call.error_detail), 500});
        }
        return EngineOutput{std::move(*wav), Json::object()};
    };
}

// ------------------------------------------------------------------------------------------------ service
AudioGen::AudioGen(app::Services& svc, Storage storage, AudioEngineFn engine, std::shared_ptr<Setups> setups)
    : svc_(svc), storage_(std::move(storage)), engine_(std::move(engine)), setups_(std::move(setups)) {}

AudioGen::~AudioGen() { shutdown(); }

Json AudioGen::models() {
    const std::vector<stdfs::path> roots = setups_ ? setups_->roots() : std::vector<stdfs::path>{stdfs::path(svc_.paths().hf_hub)};
    Json out = Json::array();
    for (const Json& m : all_models().items()) {
        std::optional<std::pair<stdfs::path, bool>> hit;
        hit = find_snapshot(m["repo"].str(), m["revision"].str(), roots);
        bool extras_ok = true;
        for (const Json& e : m["extra"].items())
            if (!find_snapshot(e[0].str(), e[1].str(), roots)) extras_ok = false;
        std::optional<std::string> unsafe;
        if (hit) unsafe = unsafe_reason(hit->first, m["label"].str());
        Json x = m;
        x.set("ready", Json(hit && extras_ok && !unsafe));
        x.set("tested", Json(true));
        x.set("pinned", Json(hit && hit->second));
        x.set("_path", hit ? Json(hit->first.string()) : Json());
        std::optional<Json> setup;
        if (setups_) setup = setups_->state(m["id"].str());
        x.set("setup", setup ? *setup : Json());
        x.set("unsafe", unsafe ? Json(*unsafe) : Json());
        out.push_back(std::move(x));
    }
    return out;
}

Json AudioGen::public_model(const Json& m) {
    Json o = Json::object();
    for (const auto& [k, v] : m.members())
        if (!k.starts_with('_')) o.set(k, v);
    return o;
}

double AudioGen::used_today(std::string_view user) {
    auto v = db::kv_get(svc_.db(), today_key(user), Json(0));
    if (!v) return 0;
    return py_float(*v).value_or(0);
}

void AudioGen::prune() {
    const double t = now();
    std::erase_if(jobs_, [&](const auto& kv) { return kv.second->finished && t - *kv.second->finished > kJobKeep; });
}

void AudioGen::ensure_worker() {
    if (!worker_.joinable()) worker_ = std::jthread([this](std::stop_token st) { work(st); });
}

Result<std::shared_ptr<AudioJob>> AudioGen::submit(std::string_view user, AudioRequest req,
                                                   std::optional<app::Principal> principal) {
    if (auto st = check_storage(svc_, storage_, user); !st) return std::unexpected(st.error());
    const double used = used_today(user);
    const Json settings = settings_of(svc_);
    std::lock_guard lock(mu_);
    if (stopping_) return std::unexpected(err("The server is shutting down.", 503));
    const auto pending = static_cast<std::size_t>(std::ranges::count_if(jobs_, [&](const auto& kv) {
        return kv.second->user == user && (kv.second->status == "queued" || kv.second->status == "running");
    }));
    if (pending >= kMaxPendingPerUser)
        return std::unexpected(err(std::format("You already have {} audio jobs waiting. Wait for one to finish.", pending), 429));
    const double limit = setting_number(settings, "audiogen_daily_seconds", 0);
    if (limit > 0 && used + req.estimate_seconds() > limit)
        return std::unexpected(err(std::format("Your daily audio quota ({:.0f} s) is used up.", limit), 429));
    prune();
    auto job = std::make_shared<AudioJob>();
    job->id = token_urlsafe(12);
    job->user = std::string(user);
    job->req = std::move(req);
    job->created = now();
    job->principal = std::move(principal);
    jobs_.emplace(job->id, job);
    queue_.push_back(job);
    ensure_worker();
    cv_.notify_all();
    return job;
}

std::shared_ptr<AudioJob> AudioGen::get(std::string_view user, std::string_view jid) {
    std::lock_guard lock(mu_);
    auto it = jobs_.find(jid);
    if (it == jobs_.end() || it->second->user != user) return nullptr;
    return it->second;
}

void AudioGen::finish(AudioJob& job, std::string_view status, std::optional<std::string> error) {
    job.status = std::string(status);
    job.error = std::move(error);
    job.phase = std::string(status);
    job.finished = now();
    cv_.notify_all();
}

bool AudioGen::cancel(std::string_view user, std::string_view jid) {
    std::lock_guard lock(mu_);
    auto it = jobs_.find(jid);
    if (it == jobs_.end() || it->second->user != user) return false;
    AudioJob& j = *it->second;
    if (j.status != "queued" && j.status != "running") return false;
    j.cancel.request_stop();
    if (j.status == "queued") finish(j, "cancelled");
    return true;
}

std::size_t AudioGen::position_locked(const AudioJob& job) const {
    if (job.status != "queued") return 0;
    std::size_t before = 0;
    for (const auto& [id, j] : jobs_) {
        (void)id;
        if (j.get() != &job && j->status == "queued" && j->created < job.created) ++before;
    }
    return before + 1;
}

Json AudioGen::public_job(const AudioJob& j) const {
    const AudioRequest& r = j.req;
    auto opt = [](const std::optional<double>& d) { return d ? Json(*d) : Json(); };
    return Json::object({
        {"id", Json(j.id)}, {"status", Json(j.status)}, {"phase", Json(j.phase)}, {"kind", Json(r.kind)},
        {"model", r.model["id"]}, {"title", Json(r.title())}, {"done", Json(static_cast<long long>(j.done_chunks))},
        {"total", Json(static_cast<long long>(j.total_chunks))}, {"error", j.error ? Json(*j.error) : Json()},
        {"item", j.item}, {"voice_cache_hit", j.cache_hit ? Json(*j.cache_hit) : Json()}, {"created", Json(j.created)},
        {"started", opt(j.started)}, {"finished", opt(j.finished)},
        {"duration", r.kind == "music" ? Json(r.duration) : Json()},
        {"seconds", j.started ? Json(pround(j.finished.value_or(now()) - *j.started, 1)) : Json()},
        {"peak_rss_gb", j.peak_rss ? Json(pround(static_cast<double>(j.peak_rss) / 1073741824.0, 2)) : Json()},
    });
}

Json AudioGen::job_json(const AudioJob& job) {
    std::lock_guard lock(mu_);
    Json o = public_job(job);
    o.set("position", Json(static_cast<unsigned long long>(position_locked(job))));
    return o;
}

Json AudioGen::jobs_json(std::string_view user) {
    std::lock_guard lock(mu_);
    std::vector<std::shared_ptr<AudioJob>> mine;
    for (const auto& [id, j] : jobs_)
        if (j->user == user) mine.push_back(j);
    std::ranges::sort(mine, [](const auto& a, const auto& b) { return a->created > b->created; });
    Json arr = Json::array();
    for (std::size_t i = 0; i < mine.size() && i < kJobsListed; ++i) {
        Json o = public_job(*mine[i]);
        o.set("position", Json(static_cast<unsigned long long>(position_locked(*mine[i]))));
        arr.push_back(std::move(o));
    }
    return Json::object({{"jobs", arr}});
}

std::size_t AudioGen::queued() const {
    std::lock_guard lock(mu_);
    return static_cast<std::size_t>(std::ranges::count_if(jobs_, [](const auto& kv) { return kv.second->status == "queued"; }));
}

bool AudioGen::wait(const std::shared_ptr<AudioJob>& job, std::chrono::milliseconds timeout) {
    std::unique_lock lock(mu_);
    return cv_.wait_for(lock, timeout, [&] { return job->finished.has_value(); });
}

void AudioGen::work(std::stop_token stop) {
    while (!stop.stop_requested()) {
        std::shared_ptr<AudioJob> job;
        {
            std::unique_lock lock(mu_);
            if (!cv_.wait(lock, stop, [&] { return !queue_.empty(); })) return;
            job = queue_.front();
            queue_.pop_front();
            if (job->status != "queued") continue;
        }
        std::string label = std::format("{}: {}", job->req.kind, job->req.title());
        auto hold = gpu_heavy("audio", label, job->cancel.get_token());
        {
            std::lock_guard lock(mu_);
            if (!hold || job->status != "queued") {
                if (job->status == "queued") finish(*job, "cancelled");
                continue;
            }
            current_ = job;
            job->status = "running";
            job->phase = "loading";
            job->started = now();
        }
        Status st = run(job);
        std::lock_guard lock(mu_);
        if (st) finish(*job, "done");
        else if (st.error().code == "cancelled" || job->cancel.stop_requested()) finish(*job, "cancelled");
        else finish(*job, "error", st.error().message);
        current_.reset();
    }
}

Result<Json> AudioGen::payload(AudioJob& job) {
    const AudioRequest& r = job.req;
    const Json all = models();
    const Json* model = nullptr;
    for (const Json& x : all.items())
        if (x["id"].str() == r.model["id"].str()) model = &x;
    if (model == nullptr || !(*model)["ready"].truthy())
        return std::unexpected(err("The model of this job is no longer installed.", 503));
    // The folder is checked again right before it is handed to the engine (fail closed).
    if (const Json& mp = (*model)["_path"]; mp.is_string())
        if (auto bad = unsafe_reason(mp.str(), label_of(*model)))
            return std::unexpected(err(*bad, feat_localmodels::kUnsafeStatus));
    Json p = Json::object({{"kind", Json(r.kind)}, {"family", (*model)["family"]}, {"model_path", (*model)["_path"]},
                           {"lm_model", (*model)["lm_model"]}, {"synth_model", (*model)["synth_model"]}});
    p.set("caption", Json(r.caption));
    p.set("lyrics", Json(r.lyrics));
    p.set("duration", Json(r.duration));
    p.set("steps", r.steps ? Json(static_cast<long long>(*r.steps)) : Json());
    const std::int64_t seed = r.seed >= 0 ? r.seed : static_cast<std::int64_t>(random_below(2147483647ULL));
    p.set("seed", Json(static_cast<long long>(seed)));
    {
        std::lock_guard lock(mu_);
        job.req.seed = seed;   // Python stores the drawn seed back on the request
    }
    return p;
}

Status AudioGen::run(const std::shared_ptr<AudioJob>& job) {
    free_memory(svc_);
    const double limit = job_limit(settings_of(svc_), "audio");
    {
        std::lock_guard lock(mu_);
        job->limit = limit;
    }
    auto p = payload(*job);
    if (!p) return std::unexpected(p.error());
    std::optional<std::string> detail;
    EngineCall call;
    call.payload = std::move(*p);
    call.limit = std::chrono::milliseconds(static_cast<std::int64_t>(limit * 1000.0));
    call.stop = job->cancel.get_token();
    call.error_detail = &detail;
    call.on_pid = [&](pid_t pid) {
        std::lock_guard lock(mu_);
        job->pid = pid;
    };
    call.on_event = [&](const Json& ev) {
        std::lock_guard lock(mu_);
        const std::string kind = ev["event"].str();
        if (kind == "phase") job->phase = cut_chars(py_str(ev["phase"]), 20);
        else if (kind == "progress") {
            job->done_chunks = py_int(ev["done"]).value_or(0);
            job->total_chunks = py_int(ev["total"]).value_or(0);
        } else if (kind == "cache") job->cache_hit = ev["hit"].truthy();
    };
    auto out = engine_(call);
    {
        std::lock_guard lock(mu_);
        if (detail) job->error_detail = detail;
    }
    if (!out) return std::unexpected(out.error());
    {
        std::lock_guard lock(mu_);
        job->phase = "saving";
        if (out->result["peak_memory_gb"].is_number()) job->peak_gb = out->result["peak_memory_gb"].double_or(0);
    }
    auto item = store_item(*job, out->wav);
    if (!item) return std::unexpected(item.error());
    {
        std::lock_guard lock(mu_);
        job->item = *item;
    }
    record(*job);
    return {};
}

Result<Json> AudioGen::store_item(AudioJob& job, std::string_view wav) {
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(wav.data()), wav.size());   // byte view
    auto pcm = media::read_wav(bytes, {.max_input_bytes = 512u << 20, .max_seconds = 3600});
    if (!pcm) return std::unexpected(err("Unexpected WAV sample format from the engine.", 500));
    const media::Pcm mono = media::to_mono(*pcm);
    const media::Levels st = media::levels(mono.samples, mono.rate);
    if (st.seconds < 0.2 || st.rms_db < -60) return std::unexpected(err("The model produced silence.", 500));
    auto fid = save_file(storage_, job.user, wav, "wav");
    if (!fid) return std::unexpected(fid.error());
    int has_m4a = 0;
    if (auto m4a = media::encode_m4a_aac(mono); m4a && !m4a->empty()) {
        const std::string_view m(reinterpret_cast<const char*>(m4a->data()), m4a->size());   // byte view
        if (write_bytes(storage_.user_dir(job.user) / std::format("{}.m4a", *fid), m)) has_m4a = 1;
    }
    const AudioRequest& req = job.req;
    Json params = Json::object();
    params.set("duration", Json(req.duration));
    if (req.steps) params.set("steps", Json(static_cast<long long>(*req.steps)));
    params.set("seed", Json(static_cast<long long>(req.seed)));
    const std::string id = token_urlsafe(12);
    const double created = now();
    const std::string kind = req.song() ? "song" : "music";
    const double gen = pround(created - job.started.value_or(created), 2);
    db::NamedParams row = {
        {"id", db::Value(id)}, {"user_id", db::Value(job.user)}, {"created", db::Value(created)}, {"kind", db::Value(kind)},
        {"model", db::Value(req.model["id"].str())}, {"title", db::Value(req.title())},
        {"text", db::Value(!req.text.empty() ? req.text : req.caption)},
        {"lyrics", req.song() ? db::Value(req.lyrics) : db::Value()},
        {"voice_id", db::Value()}, {"voice_name", db::Value()},
        {"params", db::Value(python_json_dumps(params))}, {"file_id", db::Value(*fid)}, {"has_m4a", db::Value(has_m4a)},
        {"seconds", db::Value(st.seconds)}, {"sample_rate", db::Value(static_cast<long long>(mono.rate))},
        {"rms_db", db::Value(st.rms_db)}, {"peak_db", db::Value(st.peak_db)},
        {"bytes", db::Value(static_cast<long long>(wav.size()))}, {"gen_seconds", db::Value(gen)},
        {"peak_gb", job.peak_gb ? db::Value(*job.peak_gb) : db::Value()},
    };
    if (auto r = svc_.db().insert("audiogen_items", row); !r) return std::unexpected(r.error());
    const double used = used_today(job.user);
    (void)db::kv_set(svc_.db(), today_key(job.user), Json(pround(used + st.seconds, 2)));
    auto saved = one_json(svc_, "SELECT * FROM audiogen_items WHERE id=?", {db::Value(id)});
    if (!saved || !*saved) return std::unexpected(err("The item could not be stored.", 500));
    return public_item(**saved);
}

void AudioGen::record(const AudioJob& job) {
    const Json s = settings_of(svc_);
    const auto per = static_cast<std::int64_t>(setting_number(s, "audiogen_tokens_per_second", 25));
    const double secs = job.item["seconds"].double_or(0);
    app::Principal p;
    if (job.principal) p = *job.principal;
    else {
        p.id = job.user;
        p.via = app::Via::session;
        p.role = app::Role::user;
    }
    const double t = now();
    record_usage(svc_, p, job.req.model["id"].str(),
                 Json::object({{"output_tokens", Json(static_cast<long long>(static_cast<double>(per) * secs))},
                               {"elapsed", Json(pround(t - job.started.value_or(t), 2))}}));
}

// ------------------------------------------------------------------------------------------------ library
Result<Json> AudioGen::list_items(std::string_view user, std::int64_t offset, std::int64_t limit, std::string_view kind) {
    const bool filter = kind == "speech" || kind == "music" || kind == "song";
    auto rows = filter ? query_json(svc_, "SELECT * FROM audiogen_items WHERE user_id=? AND kind=? ORDER BY created DESC LIMIT ? OFFSET ?",
                                    {db::Value(user), db::Value(kind), db::Value(static_cast<long long>(limit)),
                                     db::Value(static_cast<long long>(offset))})
                       : query_json(svc_, "SELECT * FROM audiogen_items WHERE user_id=? ORDER BY created DESC LIMIT ? OFFSET ?",
                                    {db::Value(user), db::Value(static_cast<long long>(limit)),
                                     db::Value(static_cast<long long>(offset))});
    if (!rows) return std::unexpected(rows.error());
    auto total = filter ? one_json(svc_, "SELECT COUNT(*) n FROM audiogen_items WHERE user_id=? AND kind=?",
                                   {db::Value(user), db::Value(kind)})
                        : one_json(svc_, "SELECT COUNT(*) n FROM audiogen_items WHERE user_id=?", {db::Value(user)});
    if (!total) return std::unexpected(total.error());
    Json items = Json::array();
    for (const Json& r : *rows) items.push_back(public_item(r));
    return Json::object({{"items", items}, {"total", (*total).value_or(Json::object())["n"]},
                         {"offset", Json(static_cast<long long>(offset))}, {"limit", Json(static_cast<long long>(limit))}});
}

std::optional<Json> AudioGen::item(std::string_view user, std::string_view iid) {
    auto r = one_json(svc_, "SELECT * FROM audiogen_items WHERE id=? AND user_id=?", {db::Value(iid), db::Value(user)});
    if (!r || !*r) return std::nullopt;
    return **r;
}

std::optional<stdfs::path> AudioGen::item_file(std::string_view user, std::string_view iid, std::string_view fmt) {
    auto row = item(user, iid);
    if (!row) return std::nullopt;
    const std::string fid = (*row)["file_id"].str();
    if (fmt == "m4a") {
        if (!media_id_ok(fid)) return std::nullopt;
        stdfs::path p = storage_.user_dir(user) / std::format("{}.m4a", fid);
        return regular_file(p) ? std::optional<stdfs::path>(p) : std::nullopt;
    }
    auto hit = find_file(storage_, user, fid);
    if (!hit) return std::nullopt;
    return hit->first;
}

void AudioGen::unlink_item(const Json& row) {
    const std::string user = row["user_id"].str();
    const std::string fid = row["file_id"].str();
    std::error_code ec;
    if (auto hit = find_file(storage_, user, fid)) stdfs::remove(hit->first, ec);
    if (media_id_ok(fid)) stdfs::remove(storage_.user_dir(user) / std::format("{}.m4a", fid), ec);
}

bool AudioGen::delete_item(std::string_view user, std::string_view iid) {
    auto row = item(user, iid);
    if (!row) return false;
    unlink_item(*row);
    (void)svc_.db().execute("DELETE FROM audiogen_items WHERE id=? AND user_id=?", {db::Value(iid), db::Value(user)});
    return true;
}

std::int64_t AudioGen::purge(double days) {
    if (!(days > 0)) return 0;
    auto rows = query_json(svc_, "SELECT * FROM audiogen_items WHERE created<?", {db::Value(now() - days * 86400)});
    if (!rows) return 0;
    for (const Json& r : *rows) {
        unlink_item(r);
        (void)svc_.db().execute("DELETE FROM audiogen_items WHERE id=?", {db::Value(r["id"].str())});
    }
    return static_cast<std::int64_t>(rows->size());
}

Result<Json> AudioGen::start_setup(std::string_view model_id) {
    for (const Json& m : all_models().items()) {
        if (m["id"].str() != model_id) continue;
        if (!setups_) return std::unexpected(err("Model downloads are not available in this build.", 503));
        SetupPlan plan;
        plan.key = std::string(model_id);
        std::vector<std::string> only;
        for (const Json& f : m["files"].items()) only.push_back(f.str());
        plan.repos.push_back(SetupRepo{m["repo"].str(), m["revision"].str(), std::move(only), true});
        plan.label = m["label"].str();
        plan.done_detail = std::format("Installed {}@{}", m["repo"].str(), m["revision"].str().substr(0, 10));
        plan.initial = Json::object({{"detail", Json(std::format("Downloading {} ({} GB)", m["repo"].str(),
                                                                 py_float_str(m["size_gb"].double_or(0))))}});
        auto st = setups_->start(std::move(plan));
        if (!st) return std::unexpected(st.error());
        return *st;
    }
    return std::unexpected(err("No such model.", 404));
}

// ------------------------------------------------------------------------------------------------ admin, /v1
Json AudioGen::admin_list() {
    std::lock_guard lock(mu_);
    Json out = Json::array();
    const double t = now();
    for (const auto& [id, j] : jobs_) {
        out.push_back(Json::object({{"kind", Json("audio")}, {"id", Json(j->id)}, {"user", Json(j->user)},
                                    {"status", Json(j->status)}, {"phase", Json(j->phase)},
                                    {"age", Json(pround(t - j->created, 1))},
                                    {"running_for", j->started ? Json(pround(t - *j->started, 1)) : Json(0)},
                                    {"limit", j->limit ? Json(*j->limit) : Json()},
                                    {"error", j->error ? Json(*j->error) : Json()},
                                    {"error_detail", j->error_detail ? Json(*j->error_detail) : Json()}}));
    }
    return out;
}

Status AudioGen::admin_cancel(std::string_view jid) {
    std::string user;
    {
        std::lock_guard lock(mu_);
        auto it = jobs_.find(jid);
        if (it == jobs_.end()) return fail("not_found", "No such job", 404);
        user = it->second->user;
    }
    if (!cancel(user, jid)) return fail("conflict", "This job has already finished.", 409);
    return {};
}

Result<std::string> AudioGen::speak(const app::Principal&, std::string_view, std::string_view, std::string_view, double) {
    return std::unexpected(err(std::string(kSpeechRemoved), 410));
}

void AudioGen::shutdown() {
    {
        std::lock_guard lock(mu_);
        stopping_ = true;
        for (auto& [id, j] : jobs_)
            if (j->status == "queued" || j->status == "running") j->cancel.request_stop();
    }
    if (worker_.joinable()) {
        worker_.request_stop();
        cv_.notify_all();
        worker_.join();
    }
}

}   // namespace astrala::feat_audio3d::audiogen
