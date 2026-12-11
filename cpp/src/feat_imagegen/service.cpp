// Python matched: astrala/imagegen.py (Job.public, SdCppEngine.run, heavy_cancellable, ImageGen: pick, available,
// submit, get, cancel, position, _prune, _finish, wait, _work, _run, free_memory, store_image, _record, list_images,
// image_row, delete_image, purge, shutdown, public_image), astrala/videogen.py (Job.percent / eta / public /
// phase_seconds, SdCppVideoEngine.run, VideoGen: pick, submit, list_jobs, position, cancel, _work, _run, store_video,
// _record, list_videos, video_row, delete_video, purge, public_video), astrala/features/imagegen.py (generate,
// _admin_job).
#include "service.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <format>

#include "astrala/base/encoding.hpp"
#include "astrala/proc/memguard.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_providers/openai_compat.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "astrala/feat_providers/gpu_jobs.hpp"
#include "astrala/feat_providers/usage.hpp"
#include "astrala/media/webm.hpp"
#include "common.hpp"
#include "engine.hpp"
#include "families.hpp"

namespace astrala::feat_imagegen {

namespace {
Error media_error(std::string msg, int status = 400) { return Error{"media", std::move(msg), status}; }

// media.Media.resolve("image", want) for a "provider::model" choice: a configured, enabled endpoint, else null.
Json resolve_remote(app::Services& svc, std::string_view want_in) {
    const std::string want = strip(want_in);
    if (want.empty() || want.starts_with("local::")) return Json();
    const auto sep = want.find("::");
    const std::string pid = sep == std::string::npos ? want : want.substr(0, sep);
    const std::string name = sep == std::string::npos ? std::string() : want.substr(sep + 2);
    const Json cfg = svc.settings().config()["providers"][pid];
    auto prov = svc.models().provider(pid);
    if (name.empty() || !prov || !cfg.is_object()) return Json();
    const std::string base = feat_providers::normalize_base(cfg["url"].string_or(""));
    if (base.empty() || (cfg.contains("enabled") && !cfg["enabled"].truthy())) return Json();
    return Json::object({{"source", "remote"}, {"id", Json(want)}, {"provider", Json(pid)}, {"model", Json(name)},
                         {"label", Json(std::string(prov->label()))}});
}

bool size_text(std::string_view s) {   // ^\d{2,4}x\d{2,4}$
    const auto x = s.find('x');
    if (x == std::string_view::npos) return false;
    auto digits = [](std::string_view d) {
        return d.size() >= 2 && d.size() <= 4 && std::ranges::all_of(d, [](char c) { return c >= '0' && c <= '9'; });
    };
    return digits(s.substr(0, x)) && digits(s.substr(x + 1));
}

constexpr std::size_t kRemoteImageMax = 40u * 1024 * 1024;         // one fetched image (Python: 40 MB)
constexpr std::size_t kRemoteAnswerMax = 4u * 56u * 1024 * 1024;   // four base64 images of that size, plus JSON

// media.Media.image(prompt, n, size, model) for a remote endpoint: POST {base}/v1/images/generations with
// response_format b64_json; each item is decoded (or fetched through the same endpoint policy) and sniffed.
Result<std::vector<std::string>> remote_image(app::Services& svc, const Json& r, std::string_view prompt_in, std::int64_t n,
                                              std::string_view size, std::stop_token stop) {
    const std::string prompt = strip(prompt_in);
    if (prompt.empty()) return std::unexpected(media_error("prompt is required."));
    if (char_len(prompt) > 4000) return std::unexpected(media_error("prompt is longer than 4000 characters."));
    n = std::clamp<std::int64_t>(n, 1, 4);
    const Json cfg = svc.settings().config()["providers"][r["provider"].str()];
    const std::string base = feat_providers::normalize_base(cfg["url"].string_or(""));
    auto client = feat_providers::endpoint_client(base);
    if (!client) return std::unexpected(media_error("The image endpoint answered 0.", 502));
    std::vector<netclient::Header> headers;
    const std::string key(cfg["api_key"].string_or(""));
    if (!key.empty()) headers.push_back({"Authorization", "Bearer " + key});
    Json body = Json::object({{"model", r["model"]}, {"prompt", Json(prompt)}, {"n", Json(static_cast<long long>(n))},
                              {"response_format", "b64_json"}});
    if (size_text(size)) body.set("size", Json(std::string(size)));
    netclient::Request req;
    req.method = "POST";
    req.url = base + "/v1/images/generations";
    req.headers = headers;
    req.headers.push_back({"Content-Type", "application/json"});
    req.body = python_json_dumps(body);
    netclient::Limits lim;
    lim.max_body = kRemoteAnswerMax;
    lim.truncate_oversize = false;
    lim.total_timeout = std::chrono::milliseconds(600'000);
    auto resp = (*client)->fetch(req, lim, stop);
    if (!resp) {
        if (stop.stop_requested()) return std::unexpected(Error{"cancelled", "cancelled", 499});
        return std::unexpected(media_error("The image endpoint answered 0.", 502));
    }
    if (resp->status >= 400) return std::unexpected(media_error(std::format("The image endpoint answered {}.", resp->status), 502));
    const Json j = Json::parse(resp->body).value_or(Json());
    std::vector<std::string> out;
    std::int64_t seen = 0;
    for (const Json& item : j["data"].items()) {
        if (seen++ >= n) break;
        std::string data;
        if (item["b64_json"].truthy()) {
            auto d = encoding::base64_decode(py_str(item["b64_json"]), encoding::Padding::optional);
            if (!d) return std::unexpected(media_error("The image endpoint returned something that is not a PNG, JPEG or WebP image.", 502));
            data.assign(d->begin(), d->end());
        } else if (const std::string url = item["url"].is_string() ? item["url"].str() : std::string();
                   url.starts_with("http://") || url.starts_with("https://")) {
            netclient::Request get;
            get.url = url;
            netclient::Limits glim = lim;
            glim.max_body = kRemoteImageMax;
            auto got = (*client)->fetch(get, glim, stop);
            if (!got || got->status >= 400) return std::unexpected(media_error("Could not fetch the generated image.", 502));
            data = std::move(got->body);
        } else {
            continue;
        }
        if (auto ext = sniff_image(data); !ext) return std::unexpected(ext.error());
        out.push_back(std::move(data));
    }
    if (out.empty()) return std::unexpected(media_error("The image endpoint returned no image.", 502));
    return out;
}

Json opt(const std::optional<double>& v) { return v ? Json(*v) : Json(); }
Json opt(const std::optional<std::string>& v) { return v ? Json(*v) : Json(); }
Json i64(std::int64_t v) { return Json(static_cast<long long>(v)); }

std::string first_chars(std::string_view s, std::size_t n) {
    std::size_t i = 0, count = 0;
    while (i < s.size() && count < n) {
        const auto c = static_cast<unsigned char>(s[i]);
        i += c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xe ? 3 : (c >> 3) == 0x1e ? 4 : 1;
        ++count;
    }
    return std::string(s.substr(0, std::min(i, s.size())));
}

std::string join_strs(const Json& arr) {
    std::string out;
    for (const Json& s : arr.items()) out += (out.empty() ? "" : ", ") + py_str(s);
    return out;
}

app::Principal session_principal(std::string_view user) {
    app::Principal p;
    p.id = std::string(user);
    p.via = app::Via::session;
    p.role = app::Role::user;
    return p;
}

// The sd-cli command prefix: the test seam (a fake sd-cli program, run directly), else {astrala-engine, "sd-cli"}.
std::optional<std::vector<std::string>> resolve_command(app::Services& svc, const EngineHooks& hooks) {
    if (hooks.binary) {
        auto b = hooks.binary();
        if (!b) return std::nullopt;
        return std::vector<std::string>{b->string()};
    }
    return sdcpp_command(svc.paths());
}

// image_args / video_args put the program in argv[0]; the rest of the command prefix (the tool name) follows it.
void insert_prefix(std::vector<std::string>& argv, const std::vector<std::string>& command) {
    if (argv.empty() || command.size() < 2) return;
    argv.insert(argv.begin() + 1, command.begin() + 1, command.end());
}

Status rollback_file(const stdfs::path& data, std::string_view user, const std::string& fid) {
    remove_file(data, user, fid);
    return {};
}
}   // namespace

// ------------------------------------------------------------------------------------------------ shared
void free_memory(app::Services& svc) noexcept {
    for (const auto& p : svc.models().providers()) {
        if (!p || !p->managed()) continue;
        for (const std::string& name : p->loaded()) (void)svc.models().unload(std::format("{}::{}", p->id(), name));
    }
    if (auto media = svc.find<feat_audio3d::MediaEngine>()) media->unload_all();
}

void record_usage(app::Services& svc, const app::Principal& principal, std::string_view model_id, const Json& stats) noexcept {
    if (auto rec = svc.find<feat_audio3d::UsageRecorder>()) {
        rec->record(principal, model_id, stats, 0);
        return;
    }
    const std::string model(model_id);
    const std::string provider = model.substr(0, model.find("::"));
    (void)svc.db().execute(
        "INSERT INTO replies (user_id, session_id, ts, agent_id, agent_name, model, provider, subagent, step, "
        "prompt_tokens, cached_tokens, output_tokens, tps, ttft, elapsed, finish_reason, tool_calls) "
        "VALUES (?,NULL,?,'api','API',?,?,NULL,0,?,?,?,?,?,?,?,0)",
        {db::Value(principal.id), db::Value(now()), db::Value(model), db::Value(provider), to_value(stats["prompt_tokens"]),
         to_value(stats["cached_tokens"]), to_value(stats["output_tokens"]), to_value(stats["tps"]), to_value(stats["ttft"]),
         to_value(stats["elapsed"]), to_value(stats["finish_reason"])});
}

Json library_items(app::Services& svc) {
    auto lm = svc.find<feat_localmodels::LocalModels>();
    if (!lm || !lm->library) return Json::array();
    Json r = lm->library->scan();
    return r.is_array() ? r : Json::array();
}

Json admin_job(std::string_view kind, std::string_view id, std::string_view user, std::string_view status, std::string_view phase,
               double created, std::optional<double> started, std::optional<double> limit,
               const std::optional<std::string>& error, const std::optional<std::string>& error_detail) {
    const double t = now();
    return Json::object({{"kind", Json(std::string(kind))}, {"id", Json(std::string(id))}, {"user", Json(std::string(user))},
                         {"status", Json(std::string(status))}, {"phase", Json(std::string(phase))},
                         {"age", Json(pround(t - created, 1))},
                         {"running_for", started ? Json(pround(t - *started, 1)) : Json(0LL)}, {"limit", opt(limit)},
                         {"error", opt(error)}, {"error_detail", opt(error_detail)}});
}

Json public_image(const Json& row) {
    return Json::object({{"id", row["id"]}, {"url", Json(std::format("/api/media/files/{}", py_str(row["file_id"])))},
                         {"file_id", row["file_id"]}, {"created", row["created"]}, {"prompt", row["prompt"]},
                         {"negative", row["negative"]}, {"model", row["model"]}, {"kind", row["kind"]},
                         {"width", row["width"]}, {"height", row["height"]}, {"steps", row["steps"]}, {"cfg", row["cfg"]},
                         {"seed", row["seed"]}, {"seconds", row["seconds"]}, {"bytes", row["bytes"]}});
}

Json public_video(const Json& row) {
    auto file = [](const Json& v) { return v.truthy() ? Json(std::format("/api/media/files/{}", py_str(v))) : Json(); };
    Json duration;
    if (row["frames"].truthy() && row["fps"].truthy())
        duration = Json(pround(row["frames"].double_or(0) / row["fps"].double_or(1), 2));
    return Json::object({{"id", row["id"]}, {"url", Json(std::format("/api/media/files/{}", py_str(row["file_id"])))},
                         {"poster", file(row["poster_id"])}, {"created", row["created"]}, {"prompt", row["prompt"]},
                         {"negative", row["negative"]}, {"model", row["model"]}, {"kind", row["kind"]},
                         {"width", row["width"]}, {"height", row["height"]}, {"frames", row["frames"]}, {"fps", row["fps"]},
                         {"duration", duration}, {"steps", row["steps"]}, {"cfg", row["cfg"]}, {"flow_shift", row["flow_shift"]},
                         {"seed", row["seed"]}, {"seconds", row["seconds"]}, {"bytes", row["bytes"]},
                         {"audio", Json(row["audio"].truthy())}, {"audio_url", file(row["audio_id"])},
                         {"peak_rss_gb", row["peak_rss"].truthy() ? Json(pround(row["peak_rss"].double_or(0) / 1073741824.0, 2)) : Json()}});
}

// ================================================================================================ images
ImageGen::ImageGen(app::Services& svc, EngineHooks hooks)
    : svc_(svc), hooks_(std::move(hooks)), worker_([this](std::stop_token st) { work(st); }) {}

ImageGen::~ImageGen() { shutdown(); }

Json ImageGen::local() { return image_local_models(library_items(svc_)); }

Json ImageGen::models() {
    Json out = strip_keys(local(), {"path", "vae", "llm", "llm_vision", "parts", "lora"});
    for (const Json& m : remote().items()) out.push_back(m);
    return out;
}

Json ImageGen::remote() {
    Json out = Json::array();
    const Json s = settings_of(svc_)["media_image_model"];
    const std::string want = s.truthy() ? py_str(s) : std::string();
    if (want.empty() || want.starts_with("local::")) return out;
    const Json r = resolve_remote(svc_, want);
    if (!r.truthy()) return out;
    out.push_back(Json::object({{"id", Json(want)}, {"label", Json(std::format("{} ({})", r["model"].str(), r["label"].str()))},
                                {"remote", true}, {"ready", true}, {"edit", false}, {"defaults", Json::object()},
                                {"sizes", Json::array()}}));
    return out;
}

std::optional<Json> ImageGen::pick(std::string_view wanted_in) {
    std::string wanted = strip(wanted_in);
    if (wanted.empty()) wanted = py_str(settings_of(svc_)["media_image_model"]);
    if (wanted == "None") wanted.clear();
    if (!wanted.empty() && !wanted.starts_with("local::")) {
        for (const Json& m : remote().items())
            if (m["id"].str() == wanted) return m;
        if (resolve_remote(svc_, wanted).truthy())
            return Json::object({{"id", Json(wanted)}, {"remote", true}, {"ready", true}, {"edit", false}});
        return std::nullopt;
    }
    const Json all = local();
    for (const Json& m : all.items())
        if (wanted.empty() ? m["ready"].truthy() : m["id"].str() == wanted) return m;
    return std::nullopt;
}

std::optional<stdfs::path> ImageGen::binary() const {
    auto c = resolve_command(svc_, hooks_);
    if (!c || c->empty()) return std::nullopt;
    return stdfs::path(c->front());
}
bool ImageGen::engine_available() const { return binary().has_value(); }

bool ImageGen::available() {
    auto m = pick();
    return m && ((*m)["remote"].truthy() || ((*m)["ready"].truthy() && engine_available()));
}

Result<std::shared_ptr<ImageJob>> ImageGen::submit(std::string_view user, ImageRequest req, std::optional<app::Principal> principal) {
    auto model = pick(req.model);
    // a model the request names that does not exist: the status stays 503 (imagegen.py, checked by the ported tests), the
    // message names it instead of saying no model is ready
    if (const std::string named = strip(req.model); !model && !named.empty() && named != "None")
        return std::unexpected(media_error(std::format("There is no image model '{}'. Choose one of the models on the Create page.", named), 503));
    if (!model)
        return std::unexpected(media_error("No image model is ready. Download one on the Create page, or ask an administrator to "
                                           "set an image endpoint.", 503));
    if (req.init_image && !(*model)["edit"].truthy()) return std::unexpected(media_error("This model cannot edit images.", 400));
    if (!req.init_image && (*model)["edit_only"].truthy())
        return std::unexpected(media_error("This model edits images: choose an image from your gallery to edit first.", 400));
    if (auto st = check_storage(svc_, user); !st) return std::unexpected(st.error());
    const Json settings = settings_of(svc_);
    const std::int64_t limit = setting_int(settings, "imagegen_daily_images");
    std::lock_guard lock(mu_);
    std::size_t pending = 0;
    for (const auto& [id, j] : jobs_)
        if (j->user == user && (j->status == "queued" || j->status == "running")) ++pending;
    if (pending >= kImageMaxPending)
        return std::unexpected(media_error(std::format("You already have {} image jobs waiting. Wait for one to finish.", pending), 429));
    if (limit != 0) {
        // G5: counted from the usage ledger, so deleting images (or all of one's data) does not reset it
        auto n = feat_providers::usage_images_used(svc_.db(), user);
        if (n && *n + req.n > limit)
            return std::unexpected(media_error(std::format("Your daily image quota ({}) is used up.", limit), 429));
    }
    prune();
    auto job = std::make_shared<ImageJob>();
    job->id = token(12);
    job->user = std::string(user);
    job->model = (*model)["id"].str();
    job->req = std::move(req);
    job->created = now();
    job->principal = std::move(principal);
    jobs_[job->id] = job;
    queue_.push_back(job);
    cv_.notify_all();
    return job;
}

std::shared_ptr<ImageJob> ImageGen::get(std::string_view user, std::string_view jid) {
    std::lock_guard lock(mu_);
    auto it = jobs_.find(jid);
    return it != jobs_.end() && it->second->user == user ? it->second : nullptr;
}

bool ImageGen::cancel(std::string_view user, std::string_view jid) {
    std::lock_guard lock(mu_);
    auto it = jobs_.find(jid);
    if (it == jobs_.end() || it->second->user != user) return false;
    ImageJob& j = *it->second;
    if (j.status != "queued" && j.status != "running") return false;
    j.cancel.request_stop();
    if (j.status == "queued") finish(j, "cancelled");
    return true;
}

std::int64_t ImageGen::position(const ImageJob& j) const {
    std::vector<const ImageJob*> q;
    for (const auto& [id, x] : jobs_)
        if (x->status == "queued") q.push_back(x.get());
    std::ranges::stable_sort(q, [](const ImageJob* a, const ImageJob* b) { return a->created < b->created; });
    for (std::size_t i = 0; i < q.size(); ++i)
        if (q[i] == &j) return static_cast<std::int64_t>(i) + 1;
    return 0;
}

void ImageGen::prune() {
    const double t = now();
    std::erase_if(jobs_, [&](const auto& kv) { return kv.second->finished && t - *kv.second->finished > kJobKeep; });
}

void ImageGen::finish(ImageJob& j, std::string status, std::optional<std::string> error) {
    j.status = status;
    j.error = std::move(error);
    j.phase = std::move(status);
    j.finished = now();
    cv_.notify_all();
}

Json ImageGen::public_job(const ImageJob& j) {
    std::lock_guard lock(mu_);
#if ASTRALA_WINDOWS
    std::error_code pec;
    const bool preview = !j.preview.empty() && j.status == "running" &&
                         std::filesystem::is_regular_file(std::filesystem::symlink_status(j.preview, pec));
#else
    struct stat st {};
    const bool preview = !j.preview.empty() && j.status == "running" && ::lstat(j.preview.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
    return Json::object({{"id", Json(j.id)}, {"status", Json(j.status)}, {"phase", Json(j.phase)}, {"step", i64(j.step)},
                         {"steps", i64(j.steps)}, {"index", i64(j.index)}, {"n", i64(j.req.n)}, {"model", Json(j.model)},
                         {"error", opt(j.error)}, {"images", j.images}, {"prompt", Json(j.req.prompt)},
                         {"width", i64(j.req.width)}, {"height", i64(j.req.height)}, {"created", Json(j.created)},
                         {"started", opt(j.started)}, {"finished", opt(j.finished)},
                         {"seconds", j.started ? Json(pround(j.finished.value_or(now()) - *j.started, 2)) : Json()},
                         {"preview", Json(preview)},
                         {"peak_rss_gb", j.peak_rss ? Json(pround(static_cast<double>(j.peak_rss) / 1073741824.0, 2)) : Json()},
                         {"position", i64(position(j))}});
}

Json ImageGen::jobs_of(std::string_view user) {
    std::vector<std::shared_ptr<ImageJob>> mine;
    {
        std::lock_guard lock(mu_);
        for (const auto& [id, j] : jobs_)
            if (j->user == user) mine.push_back(j);
    }
    std::ranges::stable_sort(mine, [](const auto& a, const auto& b) { return a->created > b->created; });
    if (mine.size() > 20) mine.resize(20);
    Json out = Json::array();
    for (const auto& j : mine) out.push_back(public_job(*j));
    return Json::object({{"jobs", out}});
}

bool ImageGen::busy() {
    std::lock_guard lock(mu_);
    return current_ != nullptr;
}

std::int64_t ImageGen::queued() {
    std::lock_guard lock(mu_);
    return std::ranges::count_if(jobs_, [](const auto& kv) { return kv.second->status == "queued"; });
}

Status ImageGen::wait(const std::shared_ptr<ImageJob>& job, double timeout, std::stop_token stop) {
    std::unique_lock lock(mu_);
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                              std::chrono::duration<double>(std::max(0.0, timeout)));
    while (!job->finished) {
        if (stop.stop_requested()) return fail("cancelled", "cancelled", 499);
        if (cv_.wait_until(lock, until, [&] { return job->finished.has_value(); }) ) break;
        if (std::chrono::steady_clock::now() >= until) return fail("timeout", "timeout", 504);
        // spurious / periodic wake: re-check stop
    }
    return {};
}

Result<Json> ImageGen::generate(std::string_view user, ImageRequest req, std::optional<app::Principal> principal, double timeout,
                                std::stop_token stop) {
    auto job = submit(user, std::move(req), std::move(principal));
    if (!job) return std::unexpected(job.error());
    // wait in short slices so a stop of the caller is seen
    const double until = now() + timeout;
    while (true) {
        auto w = wait(*job, std::min(0.5, std::max(0.0, until - now())));
        if (w) break;
        if (stop.stop_requested()) {
            (*job)->cancel.request_stop();
            return fail("cancelled", "Image job cancelled.", 499);
        }
        if (now() >= until) {
            (*job)->cancel.request_stop();
            return std::unexpected(media_error("Image generation took too long.", 504));
        }
    }
    std::lock_guard lock(mu_);
    const ImageJob& j = **job;
    if (j.status != "done")
        return std::unexpected(media_error(j.error.value_or(std::format("Image job {}.", j.status)), j.status == "error" ? 500 : 499));
    Json out = Json::array();
    for (const Json& img : j.images.items()) {
        Json c = img;
        c.set("_user", Json(std::string(user)));
        out.push_back(std::move(c));
    }
    return out;
}

Result<Json> ImageGen::generate(const app::Principal& principal, std::string_view prompt, std::string_view image_model,
                                std::int64_t seed, std::stop_token stop) {
    Json body = Json::object({{"prompt", Json(std::string(prompt))}, {"n", Json(1LL)}, {"seed", Json(static_cast<long long>(seed))}});
    if (!image_model.empty()) body.set("model", Json(std::string(image_model)));
    auto req = parse_image_request(body);
    if (!req) return std::unexpected(req.error());
    auto rows = generate(principal.id, std::move(*req), principal, 1800, stop);
    if (!rows) return std::unexpected(rows.error());
    if (rows->items().empty()) return std::unexpected(media_error("The image engine finished but wrote no image.", 500));
    Json r = rows->items().front();
    r.erase("_user");
    return r;
}

Result<Json> ImageGen::generate_request(const app::Principal& principal, const Json& request, std::stop_token stop) {
    // features/media.py _tool_generate_image: IG.ImageRequest.parse({prompt, size, negative_prompt, seed}), then
    // features.imagegen.generate for the caller.
    Json body = Json::object();
    for (const char* k : {"prompt", "size", "negative_prompt", "seed"})
        if (request.contains(k) && !request[k].is_null()) body.set(k, request[k]);
    auto req = parse_image_request(body);
    if (!req) return std::unexpected(req.error());
    auto rows = generate(principal.id, std::move(*req), principal, 1800, stop);
    if (!rows) return std::unexpected(rows.error());
    Json out = Json::array();
    for (const auto& row : rows->items()) {
        Json r = row;
        r.erase("_user");
        out.push_back(std::move(r));
    }
    return out;
}

std::optional<std::string> ImageGen::preview(std::string_view user, std::string_view jid) {
    std::string path;
    {
        std::lock_guard lock(mu_);
        auto it = jobs_.find(jid);
        if (it == jobs_.end() || it->second->user != user) return std::nullopt;
        path = it->second->preview;
    }
    if (path.empty()) return std::nullopt;
    auto data = read_regular(path, 64u * 1024 * 1024);
    if (!data) return std::nullopt;
    return *data;
}

void ImageGen::work(std::stop_token st) {
    while (true) {
        std::shared_ptr<ImageJob> job;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, st, [&] { return !queue_.empty(); });
            if (st.stop_requested() || stopping_) return;
            job = queue_.front();
            queue_.pop_front();
            if (job->status != "queued") continue;
            current_ = job;
            job->status = "running";
            job->phase = "loading";
            job->started = now();
        }
        run(job);
        std::lock_guard lock(mu_);
        current_.reset();
    }
}

void ImageGen::run(const std::shared_ptr<ImageJob>& job) {
    auto fail_job = [&](const Error& e) {
        std::lock_guard lock(mu_);
        if (job->cancel.stop_requested() && (e.code == "cancelled" || e.code == "engine_cancelled")) finish(*job, "cancelled");
        else finish(*job, "error", e.message);
    };
    auto model = pick(job->model);
    if (!model) return fail_job(media_error("The model of this job is no longer available.", 503));
    const Json settings = settings_of(svc_);
    if ((*model)["remote"].truthy()) {   // an image endpoint: no heavy gate, no local engine (Python's _run)
        auto datas = run_remote_job(job, *model);
        if (!datas) return fail_job(datas.error());
        return finish_images(job, *datas, settings);
    }
    {
        std::lock_guard lock(mu_);
        job->phase = "waiting";
        if (!job->limit) job->limit = job_limit(settings, "image");
    }
    std::string label = (*model)["label"].truthy() ? (*model)["label"].str() : (*model)["id"].str();
    // one heavy generation on this machine at a time (images, video, 3D, audio), first come first served
    auto gate = feat_providers::heavy("image", label, job->cancel.get_token());
    if (!gate || job->cancel.stop_requested()) {
        std::lock_guard lock(mu_);
        finish(*job, "cancelled");
        return;
    }
    if (auto refusal = svc_.check_before_start("generate", Json::object({{"model", Json(job->model)}, {"user", Json(job->user)}}))) {
        return fail_job(media_error(refusal->message, refusal->status));
    }
    {
        std::lock_guard lock(mu_);
        job->phase = "loading";
    }
    free_memory(svc_);
    if (hooks_.before_local) hooks_.before_local();
    {
        std::lock_guard lock(mu_);
        const Json& d = (*model)["defaults"];
        job->steps = d["fixed_steps"].truthy() || !job->req.steps ? d["steps"].int_or(0) : *job->req.steps;
    }
    auto datas = run_engine_job(job, *model);
    if (!datas) return fail_job(datas.error());
    finish_images(job, *datas, settings);
}

// The shared tail of _run: store each image in the account's files, record the usage, mark the job done.
void ImageGen::finish_images(const std::shared_ptr<ImageJob>& job, const std::vector<std::string>& datas, const Json& settings) {
    auto fail_job = [&](const Error& e) {
        std::lock_guard lock(mu_);
        finish(*job, "error", e.message);
    };
    {
        std::lock_guard lock(mu_);
        job->phase = "saving";
    }
    for (std::size_t i = 0; i < datas.size(); ++i) {
        auto img = store_image(job, datas[i], static_cast<std::int64_t>(i));
        if (!img) return fail_job(img.error());
        std::lock_guard lock(mu_);
        job->images.push_back(std::move(*img));
    }
    // images count against the account's daily token quota (imagegen_tokens_per_image each) and show in usage
    const std::int64_t per = setting_int(settings, "imagegen_tokens_per_image");
    std::size_t count = 0;
    double started = 0;
    app::Principal who = session_principal(job->user);
    {
        std::lock_guard lock(mu_);
        count = job->images.items().size();
        started = job->started.value_or(now());
        if (job->principal) who = *job->principal;
    }
    record_usage(svc_, who, job->model,
                 Json::object({{"output_tokens", i64(per * static_cast<std::int64_t>(count))}, {"elapsed", Json(pround(now() - started, 2))}}));
    std::lock_guard lock(mu_);
    finish(*job, "done");
}

Result<std::vector<std::string>> ImageGen::run_remote_job(const std::shared_ptr<ImageJob>& job, const Json& model) {
    ImageRequest req;
    {
        std::lock_guard lock(mu_);
        req = job->req;
    }
    if (req.init_image) return std::unexpected(media_error("Editing through an image endpoint is not supported.", 400));
    const Json r = resolve_remote(svc_, model["id"].str());
    if (!r.truthy())
        return std::unexpected(media_error("No image model is set up. An administrator can pick an OpenAI-compatible image endpoint "
                                           "in Settings -> Voice & images.", 503));
    const std::string size = req.size_given ? std::format("{}x{}", req.width, req.height) : std::string();
    return remote_image(svc_, r, req.prompt, req.n, size, job->cancel.get_token());
}

Result<std::vector<std::string>> ImageGen::run_engine_job(const std::shared_ptr<ImageJob>& job, const Json& model) {
    auto bin = resolve_command(svc_, hooks_);
    if (!bin || bin->empty())
        return std::unexpected(media_error("The local image engine (stable-diffusion.cpp) is not installed. An administrator can "
                                           "install it on the Create page.", 503));
    if (!model["ready"].truthy())
        return std::unexpected(media_error(std::format("This model is missing: {}. Download them on the Create page.",
                                                       join_strs(model["missing"])), 503));
    ImageRequest req;
    {
        std::lock_guard lock(mu_);
        if (job->req.seed < 0) job->req.seed = random_seed();
        req = job->req;
    }
    auto work = make_work_dir(svc_.paths().data, "astrala-img-");
    if (!work) return std::unexpected(work.error());
    const std::string tmp = work->path.string();
    std::string ref;
    if (req.init_image) {
        auto ext = sniff_image(*req.init_image);
        if (!ext) return std::unexpected(ext.error());
        const std::string name = "ref." + *ext;
        if (auto w = write_work_file(*work, name, *req.init_image); !w) return std::unexpected(w.error());
        ref = tmp + "/" + name;
    }
    auto argv = image_args(bin->front(), model, req, tmp + "/out_%02d.png", req.seed, tmp + "/preview.png", ref);
    if (!argv) return std::unexpected(argv.error());
    insert_prefix(*argv, *bin);
    EngineRun run;
    run.argv = std::move(*argv);
    run.guardian_exe = hooks_.guardian_exe;
    {
        std::lock_guard lock(mu_);
        run.limit_seconds = job->limit.value_or(kJobLimitImage);
        job->preview = tmp + "/preview.png";
    }
    ImageProgress progress;
    progress.n = req.n;
    run.on_line = [&](std::string_view line) {
        std::lock_guard lock(mu_);
        progress.phase = job->phase;
        progress.index = job->index;
        image_progress_line(progress, line);
        job->phase = progress.phase;
        if (progress.steps) {
            job->step = progress.step;
            job->steps = progress.steps;
        }
        job->index = progress.index;
    };
    run.on_start = [&](pid_t pid) {
        std::lock_guard lock(mu_);
        job->pid = pid;
    };
    auto outcome = run_engine(svc_, *work, run, job->cancel.get_token());
    {
        std::lock_guard lock(mu_);
        job->preview.clear();
        if (outcome) job->peak_rss = std::max<std::uint64_t>(job->peak_rss, outcome->peak_rss);
    }
    if (!outcome) return std::unexpected(outcome.error());
    if (outcome->cancelled) return fail("cancelled", "cancelled", 499);
    if (outcome->out_of_memory) return std::unexpected(media_error(proc::low_memory_message("this job"), 503));
    if (outcome->timed_out) return std::unexpected(media_error(timeout_message(run.limit_seconds), 504));
    if (outcome->returncode != 0) {
        std::string msg;
        for (auto it = outcome->tail.rbegin(); it != outcome->tail.rend(); ++it)
            if (re_search(R"(error|fail|cannot|not found|out of memory)", *it, true)) {
                msg = *it;
                break;
            }
        std::optional<std::string> detail;
        std::string text = engine_failure("image engine", outcome->returncode, msg, detail, &svc_.log());
        std::lock_guard lock(mu_);
        job->error_detail = detail;
        return std::unexpected(media_error(std::move(text), 500));
    }
    auto files = collect_outputs(*work, "out_", ".png");
    if (!files) return std::unexpected(files.error());
    std::vector<std::string> images;
    for (auto& [name, data] : *files) {
        if (static_cast<std::int64_t>(images.size()) >= req.n) break;
        images.push_back(std::move(data));
    }
    if (images.empty()) return std::unexpected(media_error("The image engine finished but wrote no image.", 500));
    for (const auto& d : images)
        if (auto k = sniff_image(d); !k) return std::unexpected(k.error());
    return images;
}

Result<Json> ImageGen::store_image(const std::shared_ptr<ImageJob>& job, const std::string& data, std::int64_t i) {
    auto ext = sniff_image(data);
    if (!ext) return std::unexpected(ext.error());
    const stdfs::path dir(svc_.paths().data);
    auto fid = save_file(dir, job->user, data, *ext);
    if (!fid) return std::unexpected(fid.error());
    ImageRequest req;
    std::int64_t steps = 0;
    double started = 0;
    std::string model;
    {
        std::lock_guard lock(mu_);
        req = job->req;
        steps = job->steps;
        started = job->started.value_or(now());
        model = job->model;
    }
    auto size = png_size(data);
    const double created = now();
    Json row = Json::object({{"id", Json(token(12))}, {"user_id", Json(job->user)}, {"file_id", Json(*fid)}, {"created", Json(created)},
                             {"prompt", Json(req.prompt)}, {"negative", req.negative.empty() ? Json() : Json(req.negative)},
                             {"model", Json(model)}, {"kind", Json(req.init_image ? "edit" : "generate")},
                             {"width", i64(size ? size->first : req.width)}, {"height", i64(size ? size->second : req.height)},
                             {"steps", steps ? i64(steps) : (req.steps ? i64(*req.steps) : Json())},
                             {"cfg", req.cfg ? Json(*req.cfg) : Json()}, {"seed", req.seed >= 0 ? i64(req.seed + i) : Json()},
                             {"seconds", Json(pround(created - started, 2))}, {"bytes", i64(static_cast<std::int64_t>(data.size()))},
                             {"source_id", Json()}});
    db::NamedParams params;
    for (const auto& [k, v] : row.members()) params.emplace_back(k, to_value(v));
    if (auto r = svc_.db().insert("imagegen_images", params); !r) {
        (void)rollback_file(dir, job->user, *fid);
        return std::unexpected(r.error());
    }
    (void)feat_providers::usage_add(svc_.db(), job->user, 0, 1);
    return public_image(row);
}

Json ImageGen::list_images(std::string_view user, std::int64_t offset, std::int64_t limit) {
    auto rows = query_json(svc_.db(), "SELECT * FROM imagegen_images WHERE user_id=? ORDER BY created DESC LIMIT ? OFFSET ?",
                           {db::Value(std::string(user)), db::Value(static_cast<long long>(limit)), db::Value(static_cast<long long>(offset))});
    auto total = one_json(svc_.db(), "SELECT COUNT(*) n FROM imagegen_images WHERE user_id=?", {db::Value(std::string(user))});
    Json images = Json::array();
    if (rows)
        for (const Json& r : *rows) images.push_back(public_image(r));
    return Json::object({{"images", images}, {"total", total && *total ? (**total)["n"] : Json(0LL)}, {"offset", i64(offset)},
                         {"limit", i64(limit)}});
}

std::optional<Json> ImageGen::image_row(std::string_view user, std::string_view iid) {
    auto r = one_json(svc_.db(), "SELECT * FROM imagegen_images WHERE id=? AND user_id=?",
                      {db::Value(std::string(iid)), db::Value(std::string(user))});
    if (!r || !*r) return std::nullopt;
    return **r;
}

bool ImageGen::delete_image(std::string_view user, std::string_view iid) {
    auto row = image_row(user, iid);
    if (!row) return false;
    remove_file(svc_.paths().data, user, (*row)["file_id"].str());
    (void)svc_.db().execute("DELETE FROM imagegen_images WHERE id=? AND user_id=?", {db::Value(std::string(iid)), db::Value(std::string(user))});
    return true;
}

std::int64_t ImageGen::purge(double days) {
    if (!(days > 0)) return 0;
    auto rows = query_json(svc_.db(), "SELECT id, user_id, file_id FROM imagegen_images WHERE created<?", {db::Value(now() - days * 86400)});
    if (!rows) return 0;
    for (const Json& r : *rows) {
        remove_file(svc_.paths().data, r["user_id"].str(), r["file_id"].str());
        (void)svc_.db().execute("DELETE FROM imagegen_images WHERE id=?", {db::Value(r["id"].str())});
    }
    return static_cast<std::int64_t>(rows->size());
}

Json ImageGen::admin_list() {
    std::lock_guard lock(mu_);
    Json out = Json::array();
    for (const auto& [id, j] : jobs_)
        out.push_back(admin_job("image", j->id, j->user, j->status, j->phase, j->created, j->started, j->limit, j->error, j->error_detail));
    return out;
}

Status ImageGen::admin_cancel(std::string_view jid) {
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

void ImageGen::shutdown() {
    {
        std::lock_guard lock(mu_);
        stopping_ = true;
        for (const auto& [id, j] : jobs_)
            if (j->status == "queued" || j->status == "running") j->cancel.request_stop();
        cv_.notify_all();
    }
    worker_.request_stop();
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) worker_.join();
}

// ================================================================================================ video
VideoGen::VideoGen(app::Services& svc, EngineHooks hooks)
    : svc_(svc), hooks_(std::move(hooks)), worker_([this](std::stop_token st) { work(st); }) {}

VideoGen::~VideoGen() { shutdown(); }

Json VideoGen::local() {
    const std::string converted = (stdfs::path(svc_.paths().hf_hub).parent_path() / "astrala-converted").string();
    return video_local_models(library_items(svc_), converted);
}

Json VideoGen::models() { return strip_keys(local(), {"path", "vae", "t5", "audio_vae", "clip_vision", "high_noise"}); }

std::optional<Json> VideoGen::pick(std::string_view wanted) {
    const Json all = local();
    for (const Json& m : all.items())
        if (wanted.empty() ? m["ready"].truthy() : m["id"].str() == wanted) return m;
    return std::nullopt;
}

bool VideoGen::engine_available() const {
    auto c = resolve_command(svc_, hooks_);
    return c && !c->empty();
}

Result<std::shared_ptr<VideoJob>> VideoGen::submit(std::string_view user, VideoRequest req) {
    auto model = pick(req.model);
    if (const std::string named = strip(req.model); !model && !named.empty() && named != "None")
        return std::unexpected(media_error(std::format("There is no video model '{}'. Choose one of the models on the Create page (Video).", named), 503));
    if (!model)
        return std::unexpected(media_error("No video model is ready. An administrator can download one on the Create page (Video).", 503));
    if (!(*model)["ready"].truthy())
        return std::unexpected(media_error(std::format("This model is missing: {}.", join_strs((*model)["missing"])), 503));
    if (req.init_image && !(*model)["i2v"].truthy()) {
        std::string names;
        for (const auto& f : video_families())
            if (f.i2v) names += (names.empty() ? "" : ", ") + f.label;
        return std::unexpected(media_error(std::format("{} makes video from text only; pick an image-to-video model ({}).",
                                                       (*model)["label"].str(), names), 400));
    }
    if (auto st = check_storage(svc_, user); !st) return std::unexpected(st.error());
    const std::int64_t limit = setting_int(settings_of(svc_), "videogen_daily_videos");
    std::lock_guard lock(mu_);
    std::size_t pending = 0;
    for (const auto& [id, j] : jobs_)
        if (j->user == user && (j->status == "queued" || j->status == "running")) ++pending;
    if (pending >= kVideoMaxPending)
        return std::unexpected(media_error("You already have a clip in progress. Wait for it to finish or cancel it.", 429));
    if (limit != 0) {
        auto n = one_json(svc_.db(), "SELECT COUNT(*) n FROM videogen_usage WHERE user_id=? AND created>?",
                          {db::Value(std::string(user)), db::Value(now() - 86400)});
        if (n && *n && (**n)["n"].int_or(0) >= limit)
            return std::unexpected(media_error(std::format("Your daily video quota ({}) is used up.", limit), 429));
    }
    prune();
    auto job = std::make_shared<VideoJob>();
    job->id = token(12);
    job->user = std::string(user);
    job->model = (*model)["id"].str();
    job->settings = resolve_video(req, *model);
    job->steps = job->settings["steps"].int_or(0);
    job->req = std::move(req);
    job->created = now();
    jobs_[job->id] = job;
    queue_.push_back(job);
    cv_.notify_all();
    return job;
}

std::shared_ptr<VideoJob> VideoGen::get(std::string_view user, std::string_view jid) {
    std::lock_guard lock(mu_);
    auto it = jobs_.find(jid);
    return it != jobs_.end() && it->second->user == user ? it->second : nullptr;
}

bool VideoGen::cancel(std::string_view user, std::string_view jid) {
    std::lock_guard lock(mu_);
    auto it = jobs_.find(jid);
    if (it == jobs_.end() || it->second->user != user) return false;
    VideoJob& j = *it->second;
    if (j.status != "queued" && j.status != "running") return false;
    j.cancel.request_stop();
    if (j.status == "queued") finish(j, "cancelled");
    return true;
}

std::int64_t VideoGen::position(const VideoJob& j) const {
    std::vector<const VideoJob*> q;
    for (const auto& [id, x] : jobs_)
        if (x->status == "queued") q.push_back(x.get());
    std::ranges::stable_sort(q, [](const VideoJob* a, const VideoJob* b) { return a->created < b->created; });
    for (std::size_t i = 0; i < q.size(); ++i)
        if (q[i] == &j) return static_cast<std::int64_t>(i) + 1;
    return 0;
}

void VideoGen::prune() {
    const double t = now();
    std::erase_if(jobs_, [&](const auto& kv) { return kv.second->finished && t - *kv.second->finished > kJobKeep; });
}

void VideoGen::finish(VideoJob& j, std::string status, std::optional<std::string> error) {
    j.status = status;
    j.error = std::move(error);
    j.phase = std::move(status);
    j.finished = now();
    cv_.notify_all();
}

Json VideoGen::public_locked(const VideoJob& j) const {
    const double t = now();
    std::int64_t percent = 0;
    if (j.status == "done") percent = 100;
    else if (j.phase == "sampling" && j.steps) percent = 8 + (80 * j.step) / j.steps;
    else if (j.phase == "loading") percent = 2;
    else if (j.phase == "encoding") percent = 5;
    else if (j.phase == "decoding") percent = 90;
    else if (j.phase == "saving") percent = 98;
    Json eta;
    if (j.phase == "sampling" && j.first_step_at && *j.first_step_at != 0 && j.step >= 2 && j.steps) {
        const double per = (t - *j.first_step_at) / static_cast<double>(j.step - 1);
        eta = Json(pround(per * static_cast<double>(j.steps - j.step) * 1.1 + per, 1));
    }
    auto marks = j.marks;
    std::ranges::stable_sort(marks, [](const auto& a, const auto& b) { return a.second < b.second; });
    Json phases = Json::object();
    const double end = j.finished.value_or(t);
    for (std::size_t i = 0; i < marks.size(); ++i)
        phases.set(marks[i].first, Json(pround((i + 1 < marks.size() ? marks[i + 1].second : end) - marks[i].second, 1)));
    Json out = Json::object({{"id", Json(j.id)}, {"status", Json(j.status)}, {"phase", Json(j.phase)}, {"step", i64(j.step)},
                             {"steps", i64(j.steps)}, {"percent", i64(percent)}, {"eta", eta}, {"model", Json(j.model)},
                             {"error", opt(j.error)}, {"video", j.video}, {"prompt", Json(j.req.prompt)},
                             {"i2v", Json(j.req.init_image.has_value())}});
    for (const auto& [k, v] : j.settings.members()) out.set(k, v);
    out.set("created", Json(j.created));
    out.set("started", opt(j.started));
    out.set("finished", opt(j.finished));
    out.set("elapsed", j.started ? Json(pround(end - *j.started, 1)) : Json());
    out.set("peak_rss_gb", j.peak_rss ? Json(pround(static_cast<double>(j.peak_rss) / 1073741824.0, 2)) : Json());
    out.set("sec_per_step", opt(j.sec_per_step));
    out.set("phase_seconds", phases);
    out.set("position", i64(position(j)));
    return out;
}

Json VideoGen::public_job(const VideoJob& j) {
    std::lock_guard lock(mu_);
    return public_locked(j);
}

Json VideoGen::list_jobs(std::string_view user) {
    std::lock_guard lock(mu_);
    std::vector<const VideoJob*> mine;
    for (const auto& [id, j] : jobs_)
        if (j->user == user) mine.push_back(j.get());
    std::ranges::stable_sort(mine, [](const VideoJob* a, const VideoJob* b) { return a->created > b->created; });
    if (mine.size() > 10) mine.resize(10);
    Json out = Json::array();
    for (const VideoJob* j : mine) out.push_back(public_locked(*j));
    return out;
}

Status VideoGen::wait(const std::shared_ptr<VideoJob>& job, double timeout) {
    std::unique_lock lock(mu_);
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                              std::chrono::duration<double>(std::max(0.0, timeout)));
    if (!cv_.wait_until(lock, until, [&] { return job->finished.has_value(); })) return fail("timeout", "timeout", 504);
    return {};
}

void VideoGen::work(std::stop_token st) {
    while (true) {
        std::shared_ptr<VideoJob> job;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, st, [&] { return !queue_.empty(); });
            if (st.stop_requested() || stopping_) return;
            job = queue_.front();
            queue_.pop_front();
            if (job->status != "queued") continue;
            job->phase = "waiting";
        }
        auto gate = feat_providers::heavy("video", first_chars(job->req.prompt, 80), job->cancel.get_token());
        if (!gate || job->cancel.stop_requested()) {
            std::lock_guard lock(mu_);
            if (!job->finished) finish(*job, "cancelled");
            continue;
        }
        {
            std::lock_guard lock(mu_);
            job->status = "running";
            job->phase = "loading";
            job->started = now();
        }
        run(job);
    }
}

void VideoGen::run(const std::shared_ptr<VideoJob>& job) {
    auto fail_job = [&](const Error& e) {
        std::lock_guard lock(mu_);
        if (job->cancel.stop_requested() && e.code == "cancelled") finish(*job, "cancelled");
        else finish(*job, "error", e.message);
    };
    auto model = pick(job->model);
    if (!model) return fail_job(media_error("The model of this job is no longer available.", 503));
    if (auto refusal = svc_.check_before_start("generate", Json::object({{"model", Json(job->model)}, {"user", Json(job->user)}})))
        return fail_job(media_error(refusal->message, refusal->status));
    free_memory(svc_);
    {
        std::lock_guard lock(mu_);
        job->limit = job_limit(settings_of(svc_), "video");
    }
    auto data = run_engine_job(job, *model);
    if (!data) return fail_job(data.error());
    {
        std::lock_guard lock(mu_);
        job->phase = "saving";
    }
    auto video = store_video(job, data->first, data->second);
    if (!video) return fail_job(video.error());
    const std::int64_t per = setting_int(settings_of(svc_), "videogen_tokens_per_video");
    app::Principal who = session_principal(job->user);
    double started = 0;
    {
        std::lock_guard lock(mu_);
        job->video = std::move(*video);
        started = job->started.value_or(now());
        if (job->principal) who = *job->principal;
    }
    record_usage(svc_, who, job->model, Json::object({{"output_tokens", i64(per)}, {"elapsed", Json(pround(now() - started, 2))}}));
    std::lock_guard lock(mu_);
    finish(*job, "done");
}

Result<std::pair<std::string, std::optional<std::string>>> VideoGen::run_engine_job(const std::shared_ptr<VideoJob>& job,
                                                                                  const Json& model) {
    auto bin = resolve_command(svc_, hooks_);
    if (!bin || bin->empty())
        return std::unexpected(media_error("The local engine (stable-diffusion.cpp) is not installed. An administrator can install "
                                           "it on the Create page (Image tab).", 503));
    if (!model["ready"].truthy())
        return std::unexpected(media_error(std::format("This model is missing: {}.", join_strs(model["missing"])), 503));
    VideoRequest req;
    Json settings;
    {
        std::lock_guard lock(mu_);
        if (job->req.seed < 0) job->req.seed = random_seed();
        req = job->req;
        settings = job->settings;
    }
    auto work = make_work_dir(svc_.paths().data, "astrala-vid-");
    if (!work) return std::unexpected(work.error());
    const std::string tmp = work->path.string();
    // WebM with sound needs FFmpeg in sd-cli; AVI (MJPEG + PCM) does not, and is converted below.
    const bool avi = model["audio_vae"].truthy();
    const std::string out_name = avi ? "clip.avi" : "clip.webm";
    std::string init;
    if (req.init_image) {
        auto ext = sniff_image(*req.init_image);
        if (!ext) return std::unexpected(ext.error());
        const std::string name = "first." + *ext;
        if (auto w = write_work_file(*work, name, *req.init_image); !w) return std::unexpected(w.error());
        init = tmp + "/" + name;
    }
    auto argv = video_args(bin->front(), model, req, settings, tmp + "/" + out_name, req.seed, init);
    if (!argv) return std::unexpected(argv.error());
    insert_prefix(*argv, *bin);
    EngineRun run;
    run.argv = std::move(*argv);
    run.guardian_exe = hooks_.guardian_exe;
    {
        std::lock_guard lock(mu_);
        run.limit_seconds = job->limit.value_or(kJobLimitVideo);
    }
    VideoProgress p;
    p.settings_steps = settings["steps"].int_or(0);
    run.on_line = [&](std::string_view line) {
        std::lock_guard lock(mu_);
        p.phase = job->phase;
        p.step = job->step;
        p.steps = job->steps;
        p.marks = job->marks;
        p.first_step_at = job->first_step_at;
        p.sampling_since = job->sampling_since;
        p.sec_per_step = job->sec_per_step;
        video_progress_line(p, line, now());
        job->phase = p.phase;
        job->step = p.step;
        job->steps = p.steps;
        job->marks = p.marks;
        job->first_step_at = p.first_step_at;
        job->sampling_since = p.sampling_since;
        job->sec_per_step = p.sec_per_step;
    };
    run.on_start = [&](pid_t pid) {
        std::lock_guard lock(mu_);
        job->pid = pid;
    };
    auto outcome = run_engine(svc_, *work, run, job->cancel.get_token());
    if (!outcome) return std::unexpected(outcome.error());
    {
        std::lock_guard lock(mu_);
        job->peak_rss = std::max<std::uint64_t>(job->peak_rss, outcome->peak_rss);
    }
    if (outcome->cancelled) return fail("cancelled", "cancelled", 499);
    if (outcome->out_of_memory) return std::unexpected(media_error(proc::low_memory_message("this job"), 503));
    if (outcome->timed_out) return std::unexpected(media_error(timeout_message(run.limit_seconds), 504));
    if (outcome->returncode != 0) {
        std::string msg;
        for (auto it = outcome->tail.rbegin(); it != outcome->tail.rend(); ++it)
            if (re_search(R"(error|fail|cannot|not found|out of memory)", *it, true)) {
                msg = *it;
                break;
            }
        std::optional<std::string> detail;
        std::string text = engine_failure("video engine", outcome->returncode, msg, detail, &svc_.log());
        std::lock_guard lock(mu_);
        job->error_detail = detail;
        return std::unexpected(media_error(std::move(text), 500));
    }
    auto files = collect_outputs(*work, out_name, "");
    if (!files) return std::unexpected(files.error());
    const std::string* data = nullptr;
    for (const auto& [name, bytes] : *files)
        if (name == out_name) data = &bytes;
    if (data == nullptr || data->size() < 64) return std::unexpected(media_error("The video engine finished but wrote no clip.", 500));
    if (avi) {
        {
            std::lock_guard lock(mu_);
            job->phase = "saving";
        }
        const std::int64_t fps = settings["fps"].truthy() ? settings["fps"].int_or(24) : 24;
        auto conv = avi_to_webm_wav(*data, fps);
        if (!conv) return std::unexpected(media_error(conv.error().message, 500));
        return *conv;
    }
    return std::pair{*data, std::optional<std::string>()};
}

Result<Json> VideoGen::store_video(const std::shared_ptr<VideoJob>& job, const std::string& webm, const std::optional<std::string>& wav) {
    const auto bytes = std::span(reinterpret_cast<const std::uint8_t*>(webm.data()), webm.size());   // byte view
    auto info = media::webm_info(bytes);
    if (!info) return std::unexpected(media_error("The video engine wrote something that is not a WebM clip.", 500));
    if (info->frames < 1) return std::unexpected(media_error("The clip has no frames.", 500));
    const stdfs::path dir(svc_.paths().data);
    auto fid = save_file(dir, job->user, webm, "webm");
    if (!fid) return std::unexpected(fid.error());
    std::optional<std::string> poster_id, audio_id;
    if (auto poster = media::poster_from_webm(bytes)) {
        const std::string_view pv(reinterpret_cast<const char*>(poster->data()), poster->size());   // byte view
        if (auto p = save_file(dir, job->user, pv, "webp")) poster_id = *p;
    }
    if (wav)
        if (auto a = save_file(dir, job->user, *wav, "wav")) audio_id = *a;
    VideoRequest req;
    Json s;
    double started = 0;
    std::uint64_t peak = 0;
    std::string model;
    {
        std::lock_guard lock(mu_);
        req = job->req;
        s = job->settings;
        started = job->started.value_or(now());
        peak = job->peak_rss;
        model = job->model;
    }
    const double created = now();
    Json row = Json::object({{"id", Json(token(12))}, {"user_id", Json(job->user)}, {"file_id", Json(*fid)}, {"poster_id", opt(poster_id)},
                             {"created", Json(created)}, {"prompt", Json(req.prompt)},
                             {"negative", req.negative.empty() ? Json() : Json(req.negative)}, {"model", Json(model)},
                             {"kind", Json(req.init_image ? "i2v" : "t2v")},
                             {"width", info->width && *info->width ? i64(static_cast<std::int64_t>(*info->width)) : s["width"]},
                             {"height", info->height && *info->height ? i64(static_cast<std::int64_t>(*info->height)) : s["height"]},
                             {"frames", i64(static_cast<std::int64_t>(info->frames))}, {"fps", s["fps"]}, {"steps", s["steps"]},
                             {"cfg", s["cfg"]}, {"flow_shift", s["flow_shift"]}, {"seed", i64(req.seed)},
                             {"seconds", Json(pround(created - started, 1))}, {"bytes", i64(static_cast<std::int64_t>(webm.size()))},
                             {"peak_rss", peak ? i64(static_cast<std::int64_t>(peak)) : Json()},
                             {"audio", i64(wav || info->audio ? 1 : 0)}, {"audio_id", opt(audio_id)}});
    db::NamedParams params;
    for (const auto& [k, v] : row.members()) params.emplace_back(k, to_value(v));
    if (auto r = svc_.db().insert("videogen_videos", params); !r) {
        remove_file(dir, job->user, *fid);
        if (poster_id) remove_file(dir, job->user, *poster_id);
        if (audio_id) remove_file(dir, job->user, *audio_id);
        return std::unexpected(r.error());
    }
    (void)svc_.db().insert("videogen_usage", {{"user_id", db::Value(job->user)}, {"created", db::Value(created)}});
    return public_video(row);
}

Json VideoGen::list_videos(std::string_view user, std::int64_t offset, std::int64_t limit) {
    auto rows = query_json(svc_.db(), "SELECT * FROM videogen_videos WHERE user_id=? ORDER BY created DESC LIMIT ? OFFSET ?",
                           {db::Value(std::string(user)), db::Value(static_cast<long long>(limit)), db::Value(static_cast<long long>(offset))});
    auto total = one_json(svc_.db(), "SELECT COUNT(*) n FROM videogen_videos WHERE user_id=?", {db::Value(std::string(user))});
    Json videos = Json::array();
    if (rows)
        for (const Json& r : *rows) videos.push_back(public_video(r));
    return Json::object({{"videos", videos}, {"total", total && *total ? (**total)["n"] : Json(0LL)}, {"offset", i64(offset)},
                         {"limit", i64(limit)}});
}

std::optional<Json> VideoGen::video_row(std::string_view user, std::string_view vid) {
    auto r = one_json(svc_.db(), "SELECT * FROM videogen_videos WHERE id=? AND user_id=?",
                      {db::Value(std::string(vid)), db::Value(std::string(user))});
    if (!r || !*r) return std::nullopt;
    return **r;
}

bool VideoGen::delete_video(std::string_view user, std::string_view vid) {
    auto row = video_row(user, vid);
    if (!row) return false;
    for (auto k : {"file_id", "poster_id", "audio_id"})
        if ((*row)[k].truthy()) remove_file(svc_.paths().data, user, (*row)[k].str());
    (void)svc_.db().execute("DELETE FROM videogen_videos WHERE id=? AND user_id=?", {db::Value(std::string(vid)), db::Value(std::string(user))});
    return true;
}

std::int64_t VideoGen::purge(double days) {
    if (!(days > 0)) return 0;
    auto rows = query_json(svc_.db(), "SELECT id, user_id, file_id, poster_id, audio_id FROM videogen_videos WHERE created<?",
                           {db::Value(now() - days * 86400)});
    if (!rows) return 0;
    for (const Json& r : *rows) {
        for (auto k : {"file_id", "poster_id", "audio_id"})
            if (r[k].truthy()) remove_file(svc_.paths().data, r["user_id"].str(), r[k].str());
        (void)svc_.db().execute("DELETE FROM videogen_videos WHERE id=?", {db::Value(r["id"].str())});
    }
    (void)svc_.db().execute("DELETE FROM videogen_usage WHERE created<?", {db::Value(now() - 2 * 86400)});
    return static_cast<std::int64_t>(rows->size());
}

Json VideoGen::admin_list() {
    std::lock_guard lock(mu_);
    Json out = Json::array();
    for (const auto& [id, j] : jobs_)
        out.push_back(admin_job("video", j->id, j->user, j->status, j->phase, j->created, j->started, j->limit, j->error, j->error_detail));
    return out;
}

Status VideoGen::admin_cancel(std::string_view jid) {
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

void VideoGen::shutdown() {
    {
        std::lock_guard lock(mu_);
        stopping_ = true;
        for (const auto& [id, j] : jobs_)
            if (j->status == "queued" || j->status == "running") j->cancel.request_stop();
        cv_.notify_all();
    }
    worker_.request_stop();
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) worker_.join();
}

}   // namespace astrala::feat_imagegen
