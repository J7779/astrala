// Python reference: astrala/audiogen.py AudioGen.start_setup (snapshot_download with allow/ignore patterns, refs/main
// written when missing), astrala/threed.py download_weights (hf_hub_download of MODEL["files"], token=False).
#include "setup.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <system_error>

#include "astrala/feat_localmodels/hfhub.hpp"
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "astrala/feat_localmodels/modelsafety.hpp"

namespace astrala::feat_audio3d {

namespace lm = feat_localmodels;

bool audio_snapshot_file(std::string_view path) noexcept {
    std::string low(path);
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static constexpr std::string_view kAllow[] = {".json", ".txt", ".safetensors", ".model", ".jinja", ".tiktoken"};
    bool allowed = false;
    for (std::string_view e : kAllow)
        if (low.ends_with(e)) allowed = true;
    if (!allowed) return false;
    for (std::string_view e : lm::kPickleExt)
        if (low.ends_with(e)) return false;
    for (std::string_view e : lm::kCodeExt)
        if (low.ends_with(e)) return false;
    return lm::downloadable(path);
}

Setups::Setups(app::Services& svc) : svc_(svc) {}

Setups::~Setups() { shutdown(); }

void Setups::shutdown() noexcept {
    std::vector<std::jthread> threads;
    std::shared_ptr<lm::DownloadManager> a, b;
    {
        std::lock_guard lock(mu_);
        threads.swap(threads_);
        a = with_token_;
        b = without_token_;
    }
    for (auto& t : threads) t.request_stop();
    if (a) a->shutdown();
    if (b) b->shutdown();
    threads.clear();   // joins
}

std::optional<Json> Setups::state(std::string_view key) const {
    std::lock_guard lock(mu_);
    auto it = states_.find(key);
    if (it == states_.end()) return std::nullopt;
    return it->second;
}

bool Setups::running(std::string_view key) const {
    auto s = state(key);
    return s && (*s)["state"].str() == "running";
}

std::vector<stdfs::path> Setups::roots() const {
    std::vector<stdfs::path> out{stdfs::path(svc_.paths().hf_hub)};
    if (auto models = svc_.find<lm::LocalModels>(); models && models->library) {
        const stdfs::path d = models->library->download_root();
        if (!d.empty() && d != out[0]) out.push_back(d);
    }
    return out;
}

void Setups::update(std::string_view key, const Json& patch) {
    std::lock_guard lock(mu_);
    Json& s = states_[std::string(key)];
    if (!s.is_object()) s = Json::object();
    for (const auto& [k, v] : patch.members()) s.set(k, v);
}

Result<std::shared_ptr<lm::DownloadManager>> Setups::manager(bool send_token) {
    auto models = svc_.find<lm::LocalModels>();
    if (!models || !models->hub || !models->library)
        return fail("unavailable", "Model downloads are not available in this build.", 503);
    std::lock_guard lock(mu_);
    auto& slot = send_token ? with_token_ : without_token_;
    if (!slot) {
        lm::HubConfig cfg = models->hub->config();
        if (!send_token) cfg.token = [] { return std::string(); };
        auto hub = std::make_shared<lm::HubClient>(std::move(cfg), models->library);
        lm::DownloadManager::Options o;
        o.embeddings_dir = stdfs::path(svc_.paths().runtime) / "audio3d-unused-embeddings";
        slot = std::make_shared<lm::DownloadManager>(std::move(hub), models->library, o);
    }
    return slot;
}

Result<Json> Setups::start(SetupPlan plan) {
    auto dm = manager(plan.send_token);
    if (!dm) return std::unexpected(dm.error());
    std::lock_guard lock(mu_);
    if (auto it = states_.find(plan.key); it != states_.end() && it->second["state"].str() == "running") return it->second;
    Json st = plan.initial;
    st.set("state", Json("running"));
    st.set("started", Json(now()));
    states_[plan.key] = st;
    std::erase_if(threads_, [](const std::jthread& t) { return !t.joinable(); });
    threads_.emplace_back([this, p = std::move(plan)](std::stop_token stop) mutable { run(std::move(p), stop); });
    return st;
}

void Setups::run(SetupPlan plan, std::stop_token stop) {
    auto fail_with = [&](std::string_view msg) {
        update(plan.key, Json::object({{"state", Json("error")}, {"detail", Json(cut_chars(msg, 400))}}));
    };
    auto dm = manager(plan.send_token);
    auto models = svc_.find<lm::LocalModels>();
    if (!dm || !models) return fail_with("Model downloads are not available in this build.");
    lm::HubConfig cfg = models->hub->config();
    if (!plan.send_token) cfg.token = [] { return std::string(); };
    lm::HubClient hub(std::move(cfg), models->library);
    for (const SetupRepo& r : plan.repos) {
        auto tree = hub.tree(r.repo, r.revision, stop);
        if (!tree) return fail_with(std::format("{}: {}", r.repo, tree.error().message));
        std::vector<lm::DownloadFile> files;
        for (const lm::TreeFile& f : *tree) {
            const bool want = r.only.empty() ? audio_snapshot_file(f.path)
                                             : std::find(r.only.begin(), r.only.end(), f.path) != r.only.end() && lm::downloadable(f.path);
            if (want) files.push_back(lm::DownloadFile{f.path, f.size, r.revision});
        }
        if (!r.only.empty() && files.size() != r.only.size())
            return fail_with(std::format("{} at {} does not list every pinned file.", r.repo, r.revision.substr(0, 10)));
        if (files.empty()) return fail_with(std::format("{} at {} has no model files to download.", r.repo, r.revision.substr(0, 10)));
        bool main_ref = false;
        if (r.main_ref_if_missing) {
            std::string dir = "models--";
            for (char c : r.repo) dir += c == '/' ? std::string("--") : std::string(1, c);
            std::error_code ec;
            main_ref = !stdfs::exists(models->library->download_root() / dir / "refs" / "main", ec);
        }
        auto job = (*dm)->start(r.repo, std::move(files), "model", plan.label, main_ref);
        if (!job) return fail_with(std::format("{}: {}", r.repo, job.error().message));
        const std::string id = (*job)["id"].str();
        std::map<std::string, std::uint64_t, std::less<>> sizes;
        for (const auto& f : *tree) sizes[f.path] = f.size;
        std::string shown;
        Json last;
        while (true) {
            if (stop.stop_requested()) {
                (void)(*dm)->cancel(id);
                return fail_with("Cancelled (the server is stopping).");
            }
            for (const Json& j : (*dm)->list().items())
                if (j["id"].str() == id) last = j;
            const std::string s = last["status"].is_string() ? last["status"].str() : "";
            if (s == "done") break;
            // threed.download_weights: "Downloading <rel> (<GB> GB)" per file (pinned file lists only).
            if (const Json& cur = last["current"]; !r.only.empty() && cur.is_string() && cur.str() != shown) {
                shown = cur.str();
                const auto it = sizes.find(shown);
                const std::uint64_t sz = it == sizes.end() ? 0 : it->second;
                update(plan.key, Json::object({{"detail", Json(sz > 1'000'000 ? std::format("Downloading {} ({:.2f} GB)", shown, static_cast<double>(sz) / 1e9)
                                                                               : std::format("Downloading {}", shown))}}));
            }
            if (s == "error" || s == "cancelled")
                return fail_with(std::format("{}: {}", r.repo, last["error"].is_string() ? last["error"].str() : s));
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    (void)models->library->scan(0);   // library.invalidate()
    Json done = Json::object({{"state", Json("done")}, {"detail", Json(plan.done_detail)}});
    if (plan.initial.contains("step")) done.set("step", Json(""));
    update(plan.key, done);
}

}   // namespace astrala::feat_audio3d
