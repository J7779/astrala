// Ports astrala/providers/manager.py (ModelManager: providers, model list, policy, scheduling, explicit control, idle
// sweep, status, generate) and astrala/presets.py section_for / effective / update (ini_presets).
//
// Invariant (Core::mu): every member of Core below the mutex is read and written only with mu held. Provider calls
// that may block (load, unload, verify_unloaded, list_models, detect, stream, embed) are made without mu; quick
// provider getters (status, context_size, supports_vision, concurrency, loaded, managed, multi) are called with mu
// held — a provider never calls back into the manager. Hooks (estimator, admission) run with mu held and must not
// call the manager either.
#include "astrala/feat_providers/manager.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <ranges>

#include <unistd.h>

#include "astrala/base/clock.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ini.hpp"
#include "astrala/feat_providers/openai_compat.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "internal.hpp"

namespace astrala::feat_providers {

std::pair<std::string, std::string> split_id(std::string_view model_id) {
    const auto pos = model_id.find("::");
    if (pos == std::string_view::npos) return {"", std::string(model_id)};
    return {std::string(model_id.substr(0, pos)), std::string(model_id.substr(pos + 2))};
}

std::string section_for(std::string_view model_id) {
    const auto pos = model_id.find("::");
    const std::string_view provider = pos == std::string_view::npos ? model_id : model_id.substr(0, pos);
    const std::string_view name = pos == std::string_view::npos ? std::string_view() : model_id.substr(pos + 2);
    if (provider == "llamacpp") return std::string(name);
    return std::format("{}:{}", provider, name);
}

// ------------------------------------------------------------------------------------------------ ini presets

namespace {

class IniPresets final : public PresetStore {
public:
    explicit IniPresets(std::string path) : path_(std::move(path)) {
        if (auto text = read_file(path_, 16 * 1024 * 1024)) doc_ = ini::Document::parse(*text);
    }
    std::map<std::string, std::string> effective(std::string_view model_id) const override {
        std::lock_guard lock(mu_);
        std::map<std::string, std::string> out;
        if (model_id.starts_with("llamacpp::"))
            for (auto& [k, v] : doc_.get("*")) out[k] = v;
        for (auto& [k, v] : doc_.get(section_for(model_id))) out[k] = v;
        return out;
    }
    bool has(std::string_view section) const override {
        std::lock_guard lock(mu_);
        return doc_.has(section);
    }
    Status update(std::string_view section, const std::map<std::string, std::string>& values) override {
        std::lock_guard lock(mu_);
        ini::Patch patch;
        for (const auto& [k, v] : values) patch.emplace_back(k, v.empty() ? std::nullopt : std::optional<std::string>(v));
        doc_.update(section, patch);
        if (path_.empty()) return {};
        return write_file_atomic(path_, doc_.text(), 0600);
    }

private:
    std::string path_;
    mutable std::mutex mu_;   // guards doc_ and the file
    ini::Document doc_;
};

}   // namespace

std::shared_ptr<PresetStore> ini_presets(std::string path) { return std::make_shared<IniPresets>(std::move(path)); }

// ------------------------------------------------------------------------------------------------ the core

namespace {

struct Slot {
    std::string model_id, provider, name;
    std::optional<std::int64_t> context;
    std::string state = "loading";   // loading | downloading | ready | unloading | error
    int active = 0;
    int active_shared = 0;           // those of `active` that run in reserved parts of the context pool
    double last_used = 0;
    std::optional<double> loaded_at;
    std::int64_t est_bytes = 0;
    bool loading = false;            // a loader thread is working on it (Python: task not done)
    std::stop_source cancel;
};

struct Waiter {
    enum class St : std::uint8_t { pending, granted, failed, declined };
    std::uint64_t seq = 0;
    std::string model_id, user;
    std::optional<std::int64_t> context;
    double t0 = 0;
    bool wants_notices = false;
    bool preload = false, polite = false;
    bool shared = false;             // StreamOptions::shared_context
    std::string told;
    St st = St::pending;
    std::shared_ptr<Slot> slot;
    std::string error;
    std::deque<Json> inbox;          // queue notices, delivered on the waiting thread
};

Json opt(const std::optional<std::int64_t>& v) { return v ? Json(static_cast<long long>(*v)) : Json(); }

double json_number(const Json& v, double fallback) {   // float(x) for numbers and numeric strings
    if (v.is_number()) return v.double_or(fallback);
    if (v.is_string()) {
        const std::string s(text_strip(v.str()));
        double d = 0;
        const auto r = std::from_chars(s.data(), s.data() + s.size(), d);
        if (r.ec == std::errc() && r.ptr == s.data() + s.size()) return d;
    }
    return fallback;
}

bool all_digits(std::string_view s) {
    return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; });
}

}   // namespace

struct ProviderManager::Core {
    explicit Core(Options& o) : opts(o) {}
    Options& opts;   // owned by the ProviderManager; outlives every thread (joined in shutdown)

    mutable std::mutex mu;
    std::condition_variable_any cv;
    std::vector<std::pair<std::string, std::shared_ptr<app::Provider>>> providers;
    std::set<std::string, std::less<>> remote_ids;
    std::vector<std::shared_ptr<Slot>> slots;     // insertion order (Python dict)
    std::vector<std::shared_ptr<Waiter>> queue;
    std::vector<std::shared_ptr<Hold>> holds;
    std::map<std::string, double, std::less<>> asleep;
    std::map<std::string, std::string, std::less<>> errors;
    std::map<std::string, int, std::less<>> user_active;
    std::map<std::string, Json, std::less<>> detected;
    std::string active, error;
    int generating = 0;
    double last_used = 0;
    std::deque<Json> events;
    std::uint64_t seq = 1;
    Json models = Json::array();
    double models_at = 0, detected_at = 0, swept_at = 0;
    std::optional<double> pump_at;
    std::uint64_t pump_gen = 0;   // bumped by pump_later so the ticker recomputes its deadline
    bool reaping = false;
    bool closing = false;
    double hold_pause_grace = kHoldPauseGrace;
    std::function<std::int64_t(std::string_view)> estimator;
    std::function<std::optional<std::string>(std::string_view, std::optional<std::int64_t>)> admission;
    std::vector<std::function<void(double)>> sweepers;
    std::vector<std::function<void(Json&)>> reporters;
    std::shared_ptr<ModelMeta> meta;
    struct Loader {
        std::jthread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Loader> loaders;

    [[nodiscard]] double now() const { return opts.clock(); }
    [[nodiscard]] Json settings() const { return opts.store.settings ? opts.store.settings() : Json::object(); }
    [[nodiscard]] Json config() const { return opts.store.config ? opts.store.config() : Json::object(); }

    std::shared_ptr<app::Provider> prov(std::string_view id) const {
        for (const auto& [pid, p] : providers)
            if (pid == id) return p;
        return nullptr;
    }
    std::shared_ptr<Slot> slot(std::string_view mid) const {
        for (const auto& s : slots)
            if (s->model_id == mid) return s;
        return nullptr;
    }
    void erase_slot(const std::shared_ptr<Slot>& s) { std::erase(slots, s); }

    void log(std::string action, std::string_view model, Json extra = Json::object()) {
        Json e = Json::object({{"t", now()}, {"action", std::move(action)}, {"model", std::string(model)}});
        for (const auto& [k, v] : extra.members()) e.set(k, v);
        events.push_back(std::move(e));
        while (events.size() > kEventLog) events.pop_front();
    }

    // ---- policy
    double unload_after(std::string_view mid) const {
        if (opts.presets) {
            const auto eff = opts.presets->effective(mid);
            if (const auto it = eff.find("astrala-idle-unload"); it != eff.end()) {
                std::string own(text_strip(it->second));
                std::ranges::transform(own, own.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (own == "never" || own == "off") return 0.0;
                if (!own.empty()) {
                    const double v = json_number(Json(own), std::nan(""));
                    if (!std::isnan(v)) return std::max(0.0, v);
                }
            }
        }
        const Json v = settings()["idle_unload_seconds"];
        return std::max(0.0, v.truthy() ? json_number(v, 0.0) : 0.0);
    }
    int limit_for(std::string_view mid) const {
        const auto [pid, name] = split_id(mid);
        const auto p = prov(pid);
        if (!p || pid == "mlx") return 1;
        if (const auto own = p->concurrency(name); own && *own != 0) return *own;
        return std::max(1, p->managed() ? opts.limits.max_concurrent_per_model : opts.limits.remote_concurrency);
    }
    double budget() const {
        double v = json_number(settings()["memory_budget_gb"], 0.0);
        if (v == 0) v = opts.limits.memory_budget_gb;
        return v * 1e9;
    }
    const Json* model_entry(std::string_view mid) const {
        for (const auto& m : models.items())
            if (m["id"].string_or("") == mid) return &m;
        return nullptr;
    }
    std::int64_t estimate(std::string_view mid) const {
        if (estimator) {
            const std::int64_t v = estimator(mid);
            if (v > 0) return v;
        }
        const Json* m = model_entry(mid);
        const double size = m != nullptr ? (*m)["size"].double_or(0) : 0;
        return size != 0 ? static_cast<std::int64_t>(size * 1.12 + 6e8) : 0;
    }
    std::vector<std::shared_ptr<Slot>> victims(std::string_view mid) const {
        const auto [pid, name] = split_id(mid);
        const auto p = prov(pid);
        if (!p || !p->managed()) return {};
        std::vector<std::shared_ptr<Slot>> others;
        for (const auto& s : slots) {
            const auto sp = prov(s->provider);
            if (s->model_id != mid && sp && sp->managed()) others.push_back(s);
        }
        const double b = budget();
        if (b <= 0) return others;
        std::vector<std::shared_ptr<Slot>> out, keep;
        for (const auto& s : others) (s->provider == pid && !p->multi() ? out : keep).push_back(s);
        const double need = static_cast<double>(estimate(mid)) != 0 ? static_cast<double>(estimate(mid)) : kDefaultModelBytes;
        std::ranges::stable_sort(keep, [](const auto& a, const auto& c) {
            return std::pair{a->active > 0, a->last_used} < std::pair{c->active > 0, c->last_used};
        });
        auto total = [&] {
            double t = 0;
            for (const auto& s : keep) t += s->est_bytes != 0 ? static_cast<double>(s->est_bytes) : kDefaultModelBytes;
            return t;
        };
        while (!keep.empty() && need + total() > b) {
            out.push_back(keep.front());
            keep.erase(keep.begin());
        }
        return out;
    }
    bool held(std::string_view mid, double t) const {
        return std::ranges::any_of(holds, [&](const auto& h) {
            if (h->model_id != mid) return false;
            if (h->paused_at && t - *h->paused_at > hold_pause_grace) return false;
            return t - h->touched < kHoldStale;
        });
    }
    int queue_position(const Waiter& w) const {
        int n = 1;
        for (const auto& x : queue)
            if (x->seq < w.seq && !x->preload) ++n;
        return n;
    }

    // ---- scheduling (mu held)
    void tell(Waiter& w, Json info) {
        const std::string key = info.canonical();
        if (w.wants_notices && w.told != key) {
            w.told = key;
            w.inbox.push_back(std::move(info));
        }
    }
    Json queued(const Waiter& w, std::string_view reason) const {
        return Json::object({{"type", "queued"}, {"position", queue_position(w)}, {"reason", std::string(reason)}});
    }
    void pump_later(double delay) {
        pump_at = now() + std::max(0.05, delay);
        ++pump_gen;
        cv.notify_all();
    }
    void grant(const std::shared_ptr<Waiter>& w, const std::shared_ptr<Slot>& s) {
        std::erase(queue, w);
        const double t = now();
        if (!w->preload) {
            ++s->active;
            if (w->shared) ++s->active_shared;
            ++generating;
            ++user_active[w->user];
            for (auto& h : holds)
                if (h->model_id == s->model_id) h->touched = t;
        }
        s->last_used = last_used = t;
        w->st = Waiter::St::granted;
        w->slot = s;
    }
    // May `w` start on the ready slot now? Requests with a reserved part of the context pool run side by side; an
    // ordinary one may use a whole conversation's context, so it only joins them where the limit leaves room for one more.
    bool has_room(const Waiter& w, const Slot& s) const {
        const int limit = limit_for(s.model_id), ordinary = s.active - s.active_shared;
        if (w.shared || s.active_shared == 0) return ordinary < limit;
        return ordinary < limit - 1;
    }
    void fail_waiters(std::string_view mid, const std::string& message) {
        for (const auto& w : std::vector(queue)) {
            if (w->model_id != mid) continue;
            std::erase(queue, w);
            if (w->preload) w->st = Waiter::St::declined;
            else {
                w->st = Waiter::St::failed;
                w->error = message;
            }
        }
    }
    void pump();
    void start_load(std::string_view mid, std::optional<std::int64_t> context, const std::vector<std::shared_ptr<Slot>>& victims);
    void do_load(const std::shared_ptr<Slot>& slot, std::vector<std::shared_ptr<Slot>> victims, bool reload);
    void drop_failed(std::unique_lock<std::mutex>& lock, const std::shared_ptr<Slot>& slot, const std::string& message);
    bool unload_slot(std::unique_lock<std::mutex>& lock, const std::shared_ptr<Slot>& slot, std::string_view reason);
    void join_finished_loaders() {
        std::erase_if(loaders, [](Loader& l) { return l.done->load(); });   // a done loader no longer takes mu
    }
};

void ProviderManager::Core::pump() {
    const double t = now();
    std::set<std::string, std::less<>> barrier;
    std::set<std::string, std::less<>> turn;   // an ordinary request waits here: nothing shared starts before it
    const int cap = opts.limits.per_user_concurrent;
    for (const auto& w : std::vector(queue)) {
        if (w->st != Waiter::St::pending) {
            std::erase(queue, w);
            continue;
        }
        const std::string& m = w->model_id;
        if (barrier.contains(m)) {
            tell(*w, queued(*w, "another model is taking its turn"));
            continue;
        }
        if (cap != 0 && !w->preload && user_active[w->user] >= cap) {
            tell(*w, queued(*w, "your earlier request is still running"));
            continue;
        }
        const auto s = slot(m);
        if (s && s->state == "ready") {
            if (s->provider == "llamacpp" && s->context != w->context && !w->polite) {
                if (s->active == 0) {   // llama.cpp fixes the context window at start: restart with the requested size
                    start_load(m, w->context, {s});
                    tell(*w, Json::object({{"type", "loading"}, {"model", m}, {"reason", "context"}}));
                } else {
                    barrier.insert(m);
                }
                continue;
            }
            if (w->preload || (has_room(*w, *s) && !(w->shared && turn.contains(m)))) {
                grant(w, s);
            } else {
                if (!w->shared) turn.insert(m);
                tell(*w, queued(*w, "the model is busy"));
            }
            continue;
        }
        if (s && (s->state == "loading" || s->state == "downloading" || s->state == "unloading")) {
            if (s->state != "unloading") tell(*w, Json::object({{"type", "loading"}, {"model", m}}));
            else tell(*w, queued(*w, "another model is taking its turn"));
            continue;
        }
        const auto vs = victims(m);
        if (w->polite) {
            const bool disturbs = std::ranges::any_of(vs, [&](const auto& v) { return v->active > 0 || held(v->model_id, t) || v->state != "ready"; });
            const bool others = std::ranges::any_of(queue, [&](const auto& x) { return x != w && !x->preload; });
            if ((!vs.empty() && disturbs) || others) {
                std::erase(queue, w);
                w->st = Waiter::St::declined;
                continue;
            }
        }
        bool blocked = false;
        const double slice = opts.limits.slice_seconds;
        const bool patient = t - w->t0 < slice;   // the loaded model may serve its waiting requests for one slice
        for (const auto& v : vs) {
            const bool wanted = std::ranges::any_of(queue, [&](const auto& x) { return x->model_id == v->model_id && !x->preload; });
            if (!patient) barrier.insert(v->model_id);   // after that nothing newer starts on it: no starvation
            if (v->state != "ready" || v->active > 0) blocked = true;
            else if (patient && (wanted || held(v->model_id, t))) {
                blocked = true;
                pump_later(w->t0 + slice - t);
            }
        }
        if (blocked) {
            tell(*w, queued(*w, "waiting for another model to finish"));
            continue;
        }
        start_load(m, w->context, vs);
        tell(*w, Json::object({{"type", "loading"}, {"model", m}}));
    }
    cv.notify_all();
}

void ProviderManager::Core::start_load(std::string_view mid, std::optional<std::int64_t> context,
                                       const std::vector<std::shared_ptr<Slot>>& vs) {
    if (closing) return;
    if (admission) {
        if (auto reason = admission(mid, context)) {   // refused before anything is unloaded
            errors[std::string(mid)] = *reason;
            log("load_refused", mid, Json::object({{"error", cut_utf8(*reason, 300)}}));
            fail_waiters(mid, *reason);
            return;
        }
    }
    const auto [pid, name] = split_id(mid);
    for (const auto& v : vs) v->state = "unloading";
    auto s = std::make_shared<Slot>();
    s->model_id = std::string(mid);
    s->provider = pid;
    s->name = name;
    s->context = context;
    s->last_used = now();
    s->est_bytes = estimate(mid);
    s->loading = true;
    bool reload = false;
    std::vector<std::shared_ptr<Slot>> others;
    for (const auto& v : vs) {
        if (v->model_id == mid) reload = true;
        else others.push_back(v);
    }
    if (auto old = slot(mid)) std::ranges::replace(slots, old, s);   // self.slots[model_id] = slot
    else slots.push_back(s);
    models_at = 0;
    join_finished_loaders();
    auto done = std::make_shared<std::atomic<bool>>(false);
    Core* self = this;
    loaders.push_back(Loader{std::jthread([self, s, others, reload, done] {
                                 self->do_load(s, others, reload);
                                 done->store(true);
                             }),
                             done});
}

void ProviderManager::Core::do_load(const std::shared_ptr<Slot>& s, std::vector<std::shared_ptr<Slot>> vs, bool reload) {
    std::unique_lock lock(mu);
    const auto p = prov(s->provider);
    const double t0 = now();
    const std::stop_token cancel = s->cancel.get_token();
    std::optional<std::string> failure;
    for (const auto& v : vs) (void)unload_slot(lock, v, "evicted");
    if (!p) failure = "The provider was removed.";
    if (!failure) {
        lock.unlock();
        if (reload) (void)p->unload(s->name);
        Status st = cancel.stop_requested() ? Status{} : p->load(s->name, s->context);
        lock.lock();
        if (!st) failure = st.error().message;
    }
    double poll = 0.01;
    while (!failure) {
        if (cancel.stop_requested()) {
            failure = "The load was cancelled.";
            break;
        }
        const Json st = p->status(s->name);
        const std::string state(st["state"].string_or(""));
        if (state == "ready" && st["model"].string_or("") == s->name) break;
        if (state == "error") {
            failure = st["error"].truthy() && st["error"].is_string() ? st["error"].str() : "The model failed to load.";
            break;
        }
        if (state == "idle") {
            failure = "The model stopped while it was loading.";
            break;
        }
        s->state = state == "downloading" ? "downloading" : "loading";
        if (now() - t0 > opts.limits.load_timeout) {
            failure = "Timed out waiting for the model to load.";
            break;
        }
        cv.wait_for(lock, cancel, std::chrono::duration<double>(poll), [] { return false; });
        poll = std::min(0.25, poll * 1.5);
    }
    if (!failure) {
        s->state = "ready";
        s->loaded_at = s->last_used = now();
        Json extra = Json::object({{"seconds", round_to(now() - t0, 1)}, {"context", opt(s->context)}});
        log("load", s->model_id, std::move(extra));
    } else {
        s->state = "error";
        drop_failed(lock, s, *failure);
    }
    s->loading = false;
    models_at = 0;
    pump();
}

void ProviderManager::Core::drop_failed(std::unique_lock<std::mutex>& lock, const std::shared_ptr<Slot>& s, const std::string& message) {
    if (const auto p = prov(s->provider)) {   // a failed load must not leave anything in memory
        lock.unlock();
        (void)p->unload(s->name);
        lock.lock();
    }
    if (slot(s->model_id) == s) erase_slot(s);
    errors[s->model_id] = message;
    log("load_failed", s->model_id, Json::object({{"error", cut_utf8(message, 300)}}));
    fail_waiters(s->model_id, message);
}

bool ProviderManager::Core::unload_slot(std::unique_lock<std::mutex>& lock, const std::shared_ptr<Slot>& s, std::string_view reason) {
    const auto p = prov(s->provider);
    s->state = "unloading";
    Json before;
    bool verified = false;
    std::string note;
    if (p) {
        before = p->status(s->name)["memory_bytes"];
        lock.unlock();
        const Status st = p->unload(s->name);
        verified = st && p->verify_unloaded(s->name);
        if (const auto* ut = dynamic_cast<const UsageTracking*>(p.get())) note = ut->unload_note();
        lock.lock();
    }
    if (slot(s->model_id) == s) erase_slot(s);
    if (reason == "idle") asleep[s->model_id] = now();
    log("unload", s->model_id, Json::object({{"reason", std::string(reason)}, {"verified", verified}, {"freed_bytes", before},
                                             {"note", note.empty() ? Json() : Json(note)}}));
    models_at = 0;
    cv.notify_all();
    return verified;
}

// ------------------------------------------------------------------------------------------------ the lease

namespace {

class LeaseImpl final : public app::Lease {
public:
    LeaseImpl(std::shared_ptr<ProviderManager::Core> core, std::shared_ptr<Slot> slot, std::string user,
              std::optional<std::int64_t> context, bool counted, bool shared, double waited)
        : core_(std::move(core)), slot_(std::move(slot)), user_(std::move(user)), context_(context), counted_(counted), shared_(shared), waited_(waited) {}
    ~LeaseImpl() override {
        std::lock_guard lock(core_->mu);
        if (counted_) {
            slot_->active = std::max(0, slot_->active - 1);
            if (shared_) slot_->active_shared = std::max(0, slot_->active_shared - 1);
            core_->generating = std::max(0, core_->generating - 1);
            auto& n = core_->user_active[user_];
            n = std::max(0, n - 1);
        }
        slot_->last_used = core_->last_used = core_->now();
        core_->pump();
    }
    [[nodiscard]] const std::string& model() const noexcept override { return slot_->model_id; }
    [[nodiscard]] std::optional<std::int64_t> context() const noexcept { return context_; }
    [[nodiscard]] double waited() const noexcept { return waited_; }

private:
    std::shared_ptr<ProviderManager::Core> core_;
    std::shared_ptr<Slot> slot_;
    std::string user_;
    std::optional<std::int64_t> context_;
    bool counted_, shared_;
    double waited_;
};

}   // namespace

// ------------------------------------------------------------------------------------------------ ProviderManager

ProviderManager::ProviderManager(Options options) : o_(std::move(options)) {
    if (!o_.clock) o_.clock = [] { return now_unix(); };
    if (!o_.presets) o_.presets = ini_presets("");
    if (!o_.make_remote) {
        o_.make_remote = [](std::string_view id, const Json& c) -> std::shared_ptr<app::Provider> {
            OpenAICompatProvider::Options po;
            po.id = std::string(id);
            po.kind = c["kind"].is_string() ? c["kind"].str() : "custom";
            po.label = c["name"].truthy() && c["name"].is_string() ? c["name"].str() : std::string(id);
            po.base_url = c["url"].string_or("");
            po.api_key = c["api_key"].string_or("");
            po.enabled = c.contains("enabled") ? c["enabled"].truthy() : true;
            return std::make_shared<OpenAICompatProvider>(std::move(po));
        };
    }
    core_ = std::make_shared<Core>(o_);
    core_->last_used = o_.clock();
    reload_remote_config();
    Core* c = core_.get();
    ticker_ = std::jthread([c](std::stop_token stop) {
        double next_reap = c->now() + 1.0;
        std::unique_lock lock(c->mu);
        while (!stop.stop_requested()) {
            const double t = c->now();
            double until = next_reap;
            if (c->pump_at) until = std::min(until, *c->pump_at);
            const std::uint64_t seen = c->pump_gen;
            c->cv.wait_for(lock, stop, std::chrono::duration<double>(std::max(0.005, until - t)), [&] {
                return c->pump_gen != seen || (c->pump_at && *c->pump_at <= c->now());
            });
            if (stop.stop_requested()) break;
            if (c->pump_at && *c->pump_at <= c->now()) {
                c->pump_at.reset();
                c->pump();
            }
            if (c->now() >= next_reap) {
                next_reap = c->now() + 1.0;
                if (c->reaping && !c->closing) {
                    lock.unlock();
                    // the owner (ProviderManager) is reached through a static helper that only uses the core
                    ProviderManager::reap_core(*c);
                    lock.lock();
                }
            }
        }
    });
}

ProviderManager::~ProviderManager() { shutdown(); }

void ProviderManager::start() {
    std::lock_guard lock(core_->mu);
    core_->reaping = true;
}

void ProviderManager::set_hold_pause_grace(double seconds) {
    std::lock_guard lock(core_->mu);
    core_->hold_pause_grace = seconds;
}

void ProviderManager::add_provider(std::shared_ptr<app::Provider> provider) {
    if (!provider) return;
    std::lock_guard lock(core_->mu);
    const std::string id(provider->id());
    for (auto& [pid, p] : core_->providers)
        if (pid == id) {
            p = std::move(provider);
            return;
        }
    // managed / pool providers go before the remote ones (Python: mlx, llamacpp, then the config, pool)
    auto pos = std::ranges::find_if(core_->providers, [&](const auto& e) { return core_->remote_ids.contains(e.first); });
    core_->providers.insert(pos, {id, std::move(provider)});
    core_->models_at = 0;
}

std::shared_ptr<app::Provider> ProviderManager::provider(std::string_view id) const {
    std::lock_guard lock(core_->mu);
    return core_->prov(id);
}

std::vector<std::shared_ptr<app::Provider>> ProviderManager::providers() const {
    std::lock_guard lock(core_->mu);
    std::vector<std::shared_ptr<app::Provider>> out;
    for (const auto& [id, p] : core_->providers) out.push_back(p);
    return out;
}

namespace {
constexpr std::string_view kBuiltinRemote[][3] = {{"ollama", "ollama", "Ollama"}, {"lmstudio", "lmstudio", "LM Studio"}};
constexpr std::string_view kBuiltinUrl[] = {"http://127.0.0.1:11434", "http://127.0.0.1:1234"};

Json providers_config(const Json& config) {
    Json cfg = config["providers"].is_object() ? config["providers"] : Json::object();
    for (std::size_t i = 0; i < 2; ++i) {
        if (cfg.contains(kBuiltinRemote[i][0])) continue;
        cfg.set(kBuiltinRemote[i][0], Json::object({{"kind", std::string(kBuiltinRemote[i][1])}, {"name", std::string(kBuiltinRemote[i][2])},
                                                    {"url", std::string(kBuiltinUrl[i])}, {"enabled", true}, {"api_key", ""}}));
    }
    return cfg;
}
}   // namespace

void ProviderManager::reload_remote_config() {
    const Json cfg = providers_config(core_->config());
    std::vector<std::pair<std::string, std::shared_ptr<app::Provider>>> made;
    for (const auto& [pid, c] : cfg.members()) made.emplace_back(pid, o_.make_remote(pid, c));
    std::lock_guard lock(core_->mu);
    std::erase_if(core_->providers, [&](const auto& e) { return core_->remote_ids.contains(e.first); });
    core_->remote_ids.clear();
    for (auto& [pid, p] : made) {
        if (!p) continue;   // a test's make_remote may decline an entry
        std::erase_if(core_->providers, [&](const auto& e) { return e.first == pid; });
        core_->remote_ids.insert(pid);
        core_->providers.emplace_back(pid, std::move(p));
    }
    core_->models_at = 0;
}

Json ProviderManager::provider_list() const {
    std::vector<std::shared_ptr<app::Provider>> ps;
    std::map<std::string, Json, std::less<>> det;
    {
        std::lock_guard lock(core_->mu);
        for (const auto& [id, p] : core_->providers) ps.push_back(p);
        det = core_->detected;
    }
    Json out = Json::array();
    for (const auto& p : ps) {
        if (const auto* pub = dynamic_cast<const PublicInfo*>(p.get())) {
            out.push_back(pub->public_json());
            continue;
        }
        const auto d = det.find(p->id());
        const Json st = d != det.end() ? d->second : Json::object();
        out.push_back(Json::object({{"id", std::string(p->id())}, {"kind", std::string(p->kind())}, {"label", std::string(p->label())},
                                    {"url", Json()}, {"enabled", true}, {"available", st["available"].truthy()},
                                    {"detail", st["detail"].is_string() ? st["detail"] : Json("")}, {"has_key", false},
                                    {"managed", p->managed()}}));
    }
    return out;
}

Json ProviderManager::detect(bool force, std::stop_token stop) {
    std::vector<std::shared_ptr<app::Provider>> ps;
    {
        std::lock_guard lock(core_->mu);
        if (!force && core_->now() - core_->detected_at <= kDetectTtl) {
            ps.clear();
        } else {
            for (const auto& [id, p] : core_->providers) ps.push_back(p);
        }
    }
    if (!ps.empty()) {
        std::vector<Json> results(ps.size());
        {
            std::vector<std::jthread> threads;
            for (std::size_t i = 0; i < ps.size(); ++i)
                threads.emplace_back([&, i] { results[i] = ps[i]->detect(stop); });
        }
        std::lock_guard lock(core_->mu);
        for (std::size_t i = 0; i < ps.size(); ++i) core_->detected[std::string(ps[i]->id())] = results[i];
        core_->detected_at = core_->now();
        core_->models_at = 0;
    }
    return provider_list();
}

Result<Json> ProviderManager::list_models(bool force, std::stop_token stop) {
    {
        std::lock_guard lock(core_->mu);
        if (!force && core_->now() - core_->models_at < kModelsTtl) return core_->models;
    }
    (void)detect(force, stop);
    std::vector<std::shared_ptr<app::Provider>> ps = providers();
    std::vector<Result<Json>> results(ps.size(), Json::array());
    {
        std::vector<std::jthread> threads;
        for (std::size_t i = 0; i < ps.size(); ++i)
            threads.emplace_back([&, i] { results[i] = ps[i]->list_models(stop); });
    }
    std::lock_guard lock(core_->mu);
    Json out = Json::array();
    for (std::size_t i = 0; i < ps.size(); ++i) {
        if (!results[i]) continue;
        const auto& p = ps[i];
        for (const auto& m : results[i]->items()) {
            const std::string name(m["name"].string_or(""));
            const std::string mid = std::format("{}::{}", p->id(), name);
            const auto s = core_->slot(mid);
            Json item = m;
            item.set("id", mid);
            item.set("provider", std::string(p->id()));
            item.set("provider_label", std::string(p->label()));
            item.set("provider_kind", std::string(p->kind()));
            item.set("managed", p->managed());
            item.set("active", mid == core_->active);
            item.set("has_preset", o_.presets->has(section_for(mid)));
            item.set("context", m["context"].truthy() ? m["context"] : opt(p->context_size(name)));
            item.set("unload_after", core_->unload_after(mid));
            if (p->managed()) item.set("loaded", s && s->state == "ready");
            item.set("state", s ? s->state : (core_->asleep.contains(mid) ? "asleep" : "idle"));
            out.push_back(std::move(item));
        }
    }
    core_->models = out;
    core_->models_at = core_->now();
    return out;
}

std::optional<Json> ProviderManager::model_entry(std::string_view model_id) const {
    std::lock_guard lock(core_->mu);
    if (const Json* m = core_->model_entry(model_id)) return *m;
    return std::nullopt;
}

std::string ProviderManager::default_model() const {
    const Json s = core_->settings();
    if (s["default_model"].truthy() && s["default_model"].is_string()) return s["default_model"].str();
    const Json c = core_->config();
    if (c["model"].truthy() && c["model"].is_string()) return c["model"].str();
    return {};
}

std::string ProviderManager::resolve(std::string_view wanted) const {
    if (wanted.empty()) {
        const std::string a = active();
        return a.empty() ? default_model() : a;
    }
    std::lock_guard lock(core_->mu);
    if (const auto pos = wanted.find("::"); pos != std::string_view::npos && core_->prov(wanted.substr(0, pos))) return std::string(wanted);
    for (const auto& m : core_->models.items())
        if (m["name"].string_or("") == wanted || m["id"].string_or("") == wanted) return m["id"].str();
    return {};
}

std::string ProviderManager::active() const {
    std::lock_guard lock(core_->mu);
    return core_->active;
}

void ProviderManager::invalidate_models() {
    std::lock_guard lock(core_->mu);
    core_->models_at = 0;
}

double ProviderManager::unload_after(std::string_view model_id) const {
    std::lock_guard lock(core_->mu);
    return core_->unload_after(model_id);
}

int ProviderManager::limit_for(std::string_view model_id) const {
    std::lock_guard lock(core_->mu);
    return core_->limit_for(model_id);
}

int ProviderManager::queued() const {
    std::lock_guard lock(core_->mu);
    return static_cast<int>(std::ranges::count_if(core_->queue, [](const auto& w) { return !w->preload; }));
}

int ProviderManager::generating() const {
    std::lock_guard lock(core_->mu);
    return core_->generating;
}

Json ProviderManager::events() const {
    std::lock_guard lock(core_->mu);
    Json out = Json::array();
    for (const auto& e : core_->events) out.push_back(e);
    return out;
}

std::shared_ptr<Hold> ProviderManager::hold(std::string_view model_id) {
    std::lock_guard lock(core_->mu);
    auto h = std::make_shared<Hold>(Hold{std::string(model_id), core_->now(), std::nullopt});
    core_->holds.push_back(h);
    return h;
}

void ProviderManager::unhold(const std::shared_ptr<Hold>& h) {
    std::lock_guard lock(core_->mu);
    if (std::ranges::find(core_->holds, h) == core_->holds.end()) return;
    std::erase(core_->holds, h);
    if (auto s = core_->slot(h->model_id)) s->last_used = core_->now();
    core_->pump();
}

void ProviderManager::pause_hold(const std::shared_ptr<Hold>& h, bool paused) {
    std::lock_guard lock(core_->mu);
    if (paused) h->paused_at = core_->now();
    else {
        h->paused_at.reset();
        h->touched = core_->now();
    }
}

Result<std::unique_ptr<app::Lease>> ProviderManager::acquire(std::string_view model_id, const app::StreamOptions& options,
                                                             std::stop_token stop) {
    const auto [pid, name] = split_id(model_id);
    bool need_models = false;
    {
        std::lock_guard lock(core_->mu);
        if (!core_->prov(pid)) return fail("not_found", std::format("Unknown model: {}", model_id), 404);
        const auto waiting = std::ranges::count_if(core_->queue, [](const auto& w) { return !w->preload; });
        if (waiting >= o_.limits.queue_max)
            return fail("limit", "The server is busy: too many requests are waiting. Try again in a moment.", 429);
        need_models = core_->models.size() == 0;
    }
    if (need_models) (void)list_models(false, stop);
    std::unique_lock lock(core_->mu);
    if (core_->closing) return fail("unavailable", "The server is shutting down.", 503);
    auto w = std::make_shared<Waiter>();
    w->seq = core_->seq++;
    w->model_id = std::string(model_id);
    w->user = options.user;
    w->context = options.context && *options.context != 0 ? options.context : std::nullopt;
    w->t0 = core_->now();
    w->wants_notices = static_cast<bool>(options.on_wait);
    w->shared = options.shared_context;
    core_->queue.push_back(w);
    core_->errors.erase(w->model_id);
    core_->asleep.erase(w->model_id);
    core_->pump();
    while (true) {
        core_->cv.wait(lock, stop, [&] { return w->st != Waiter::St::pending || !w->inbox.empty() || core_->closing; });
        if (!w->inbox.empty()) {
            std::deque<Json> notes;
            notes.swap(w->inbox);
            lock.unlock();
            for (const auto& n : notes) options.on_wait(n);
            lock.lock();
            continue;
        }
        if (w->st == Waiter::St::pending) {   // stopped (the client left) or shutting down
            std::erase(core_->queue, w);
            core_->pump();
            if (core_->closing) return fail("unavailable", "The server is shutting down.", 503);
            return fail("cancelled", "The request was cancelled.", 499);
        }
        break;
    }
    switch (w->st) {
    case Waiter::St::granted: {
        auto lease = std::make_unique<LeaseImpl>(core_, w->slot, w->user, w->context, !w->preload, w->shared, core_->now() - w->t0);
        if (stop.stop_requested()) {
            lock.unlock();
            lease.reset();   // released: the generation never starts
            return fail("cancelled", "The request was cancelled.", 499);
        }
        return std::unique_ptr<app::Lease>(std::move(lease));
    }
    case Waiter::St::failed: return fail("load_failed", w->error, 503);
    default: return fail("declined", "The model is in use; it was not loaded.", 409);
    }
}

Status ProviderManager::load(std::string_view model_id, std::optional<std::int64_t> context) { return load(model_id, context, "owner", false); }

Status ProviderManager::load(std::string_view model_id, std::optional<std::int64_t> context, std::string_view user, bool polite) {
    const auto [pid, name] = split_id(model_id);
    bool need_models = false;
    {
        std::lock_guard lock(core_->mu);
        if (!core_->prov(pid)) return fail("invalid", std::format("Unknown provider in model id: {}", model_id), 400);
        core_->active = std::string(model_id);
        core_->error.clear();
        need_models = core_->models.size() == 0;
    }
    if (need_models) (void)list_models(false, {});
    std::lock_guard lock(core_->mu);
    if (core_->closing) return {};
    auto w = std::make_shared<Waiter>();   // a preload nobody waits for (Python: a task whose result is dropped)
    w->seq = core_->seq++;
    w->model_id = std::string(model_id);
    w->user = std::string(user);
    w->context = context && *context != 0 ? context : std::nullopt;
    w->t0 = core_->now();
    w->preload = true;
    w->polite = polite;
    core_->queue.push_back(w);
    core_->errors.erase(w->model_id);
    core_->asleep.erase(w->model_id);
    core_->pump();
    return {};
}

Status ProviderManager::unload(std::string_view model_id) {
    (void)unload(model_id, "manual");
    return {};
}

int ProviderManager::unload(std::string_view model_id, std::string_view reason) {
    std::unique_lock lock(core_->mu);
    std::vector<std::shared_ptr<Slot>> targets;
    for (const auto& s : core_->slots)
        if (model_id.empty() || s->model_id == model_id) targets.push_back(s);
    int n = 0;
    for (const auto& s : targets) {
        if (s->loading) {
            s->cancel.request_stop();
            core_->cv.notify_all();
            core_->cv.wait_for(lock, std::chrono::duration<double>(o_.limits.load_timeout), [&] { return !s->loading; });
            ++n;
            continue;
        }
        const double t0 = core_->now();
        core_->cv.wait_for(lock, std::chrono::seconds(5), [&] { return s->active <= 0 || core_->now() - t0 >= 5; });
        if (core_->slot(s->model_id) == s) {
            (void)core_->unload_slot(lock, s, reason);
            ++n;
        }
    }
    if (model_id.empty()) {
        lock.unlock();
        (void)sweep(true);
        lock.lock();
        core_->asleep.clear();
        core_->errors.clear();
        core_->error.clear();
    } else {
        if (auto it = core_->asleep.find(model_id); it != core_->asleep.end()) core_->asleep.erase(it);
    }
    core_->pump();
    return n;
}

bool ProviderManager::sleep(std::string_view model_id) {
    std::unique_lock lock(core_->mu);
    bool done = false;
    for (const auto& s : std::vector(core_->slots)) {
        if (!model_id.empty() && s->model_id != model_id) continue;
        if (s->state == "ready" && s->active == 0) {
            (void)core_->unload_slot(lock, s, "idle");
            done = true;
        }
    }
    core_->pump();
    return done;
}

void ProviderManager::reap_core(Core& c) {
    // the ticker's periodic reap (no ProviderManager needed: everything lives in the core)
    std::unique_lock lock(c.mu);
    const double t = c.now();
    bool gone = false;
    for (const auto& s : std::vector(c.slots)) {
        if (s->state != "ready" || s->active > 0) continue;
        if (std::ranges::any_of(c.queue, [&](const auto& w) { return w->model_id == s->model_id; }) || c.held(s->model_id, t)) continue;
        const double secs = c.unload_after(s->model_id);
        if (secs > 0 && t - s->last_used >= secs) {
            (void)c.unload_slot(lock, s, "idle");
            gone = true;
        }
    }
    std::erase_if(c.holds, [&](const auto& h) { return t - h->touched >= kHoldStale; });
    if (gone) c.pump();
    // Python's _reap_loop runs reap(), which sweeps every 5 s: models used outside a slot (embeddings on Ollama /
    // LM Studio) are unloaded once idle, and the sweepers (reranker, llama.cpp strays) run.
    if (t - c.swept_at > 5) {
        c.swept_at = t;
        lock.unlock();
        (void)sweep_core(c, false);
    }
}

std::vector<std::string> ProviderManager::reap(std::optional<double> now_in) {
    std::unique_lock lock(core_->mu);
    const double t = now_in.value_or(core_->now());
    std::vector<std::string> gone;
    for (const auto& s : std::vector(core_->slots)) {
        if (s->state != "ready" || s->active > 0) continue;
        if (std::ranges::any_of(core_->queue, [&](const auto& w) { return w->model_id == s->model_id; }) || core_->held(s->model_id, t))
            continue;
        const double secs = core_->unload_after(s->model_id);
        if (secs > 0 && t - s->last_used >= secs) {
            const std::string mid = s->model_id;
            (void)core_->unload_slot(lock, s, "idle");
            gone.push_back(mid);
        }
    }
    std::erase_if(core_->holds, [&](const auto& h) { return t - h->touched >= kHoldStale; });
    if (!gone.empty()) core_->pump();
    if (t - core_->swept_at > 5) {
        core_->swept_at = t;
        lock.unlock();
        (void)sweep(false);
    }
    return gone;
}

std::vector<std::string> ProviderManager::sweep(bool force) { return sweep_core(*core_, force); }

std::vector<std::string> ProviderManager::sweep_core(Core& core, bool force) {
    std::vector<std::pair<std::string, std::shared_ptr<app::Provider>>> ps;
    std::set<std::string> slot_ids;
    std::vector<std::function<void(double)>> sweepers;
    double idle = 0, t = 0;
    {
        std::lock_guard lock(core.mu);
        ps = core.providers;
        for (const auto& s : core.slots) slot_ids.insert(s->model_id);
        sweepers = core.sweepers;
        const Json v = core.settings()["idle_unload_seconds"];
        idle = v.truthy() ? json_number(v, 0) : 0;
        t = core.now();
    }
    std::vector<std::string> stray;
    for (const auto& [pid, p] : ps) {
        for (const auto& name : p->loaded()) {
            const std::string mid = std::format("{}::{}", pid, name);
            if (slot_ids.contains(mid)) continue;
            std::optional<double> used;
            if (const auto* ut = dynamic_cast<const UsageTracking*>(p.get())) used = ut->last_used(name);
            if (!force && used && (idle <= 0 || t - *used < idle)) continue;   // a remote model touched recently
            if (!p->unload(name)) continue;
            const bool verified = p->verify_unloaded(name);
            std::lock_guard lock(core.mu);
            core.log("unload", mid, Json::object({{"reason", "stray"}, {"verified", verified}}));
            stray.push_back(mid);
        }
    }
    for (const auto& fn : sweepers) fn(force ? 0.0 : idle);
    return stray;
}

Json ProviderManager::loaded_public() const {
    std::lock_guard lock(core_->mu);
    const double t = core_->now();
    Json out = Json::array();
    for (const auto& s : core_->slots) {
        const auto p = core_->prov(s->provider);
        if (!p) continue;
        const Json st = (s->state == "ready" || s->state == "loading") ? p->status(s->name) : Json::object();
        const double secs = core_->unload_after(s->model_id);
        const bool busy = s->active > 0 || core_->held(s->model_id, t);
        const Json& mb = st["memory_bytes"];
        out.push_back(Json::object(
            {{"model", s->model_id}, {"provider", s->provider}, {"managed", p->managed()}, {"state", s->state},
             {"memory_gb", mb.truthy() ? Json(round_to(mb.double_or(0) / 1073741824.0, 2)) : Json()},
             {"context", s->state == "ready" ? opt(p->context_size(s->name)) : opt(s->context)},
             {"generating", s->active}, {"pid", st["pid"]},
             {"idle_seconds", busy ? Json(0) : Json(round_to(t - s->last_used, 1))},
             {"unload_in", (secs <= 0 || busy || s->state != "ready") ? Json()
                                                                     : Json(std::max(0.0, round_to(secs - (t - s->last_used), 1)))}}));
    }
    return out;
}

Json ProviderManager::status() const { return status(std::string_view{}); }

Json ProviderManager::status_of(std::string_view wanted) const {
    return status(wanted.empty() ? std::string() : resolve(wanted));
}

Json ProviderManager::status(std::string_view model_id) const {
    const Json loaded = loaded_public();
    std::unique_lock lock(core_->mu);
    const std::string target = model_id.empty() ? core_->active : std::string(model_id);
    Json base = Json::object({{"state", "idle"}, {"model", Json()}, {"name", Json()}, {"provider", Json()}, {"provider_label", Json()},
                              {"backend", Json()}, {"error", core_->error.empty() ? Json() : Json(core_->error)},
                              {"progress", Json()}, {"generating", core_->generating > 0}, {"memory_gb", Json()},
                              {"context_size", Json()}, {"vision", false}, {"warnings", Json::array()}, {"sleeping", false},
                              {"loaded", loaded},
                              {"queue", static_cast<long long>(std::ranges::count_if(core_->queue, [](const auto& w) { return !w->preload; }))}});
    if (auto mem = proc::system_memory(); mem && mem->total != 0)
        base.set("system_memory", Json::object({{"total_gb", round_to(static_cast<double>(mem->total) / 1073741824.0, 1)},
                                                {"used_gb", round_to(static_cast<double>(mem->used) / 1073741824.0, 1)}}));
    else base.set("system_memory", Json());
    if (target.empty()) return base;
    const auto [pid, name] = split_id(target);
    const auto p = core_->prov(pid);
    if (!p) {
        base.set("state", "error");
        base.set("error", std::format("Provider '{}' is not configured.", pid));
        return base;
    }
    const auto s = core_->slot(target);
    Json out = base;
    const auto err = core_->errors.find(target);
    out.set("model", target);
    out.set("name", name);
    out.set("provider", pid);
    out.set("provider_label", std::string(p->label()));
    out.set("backend", std::string(p->kind()));
    out.set("error", err != core_->errors.end() ? Json(err->second) : Json());
    out.set("generating", s && s->active > 0);
    if (!s) {
        const bool has_err = err != core_->errors.end();
        out.set("state", has_err ? "error" : "idle");
        out.set("sleeping", core_->asleep.contains(target) && !has_err);
        lock.unlock();
        out.set("context_size", opt(context_size(target, std::nullopt)));
        return out;
    }
    const Json st = p->status(s->name);
    out.set("state", s->state == "unloading" ? "loading" : s->state);
    out.set("backend", st["backend"].truthy() ? st["backend"] : Json(std::string(p->kind())));
    out.set("warnings", st["warnings"].truthy() ? st["warnings"] : Json::array());
    out.set("progress", st["progress"]);
    if (st["memory_bytes"].truthy()) out.set("memory_gb", round_to(st["memory_bytes"].double_or(0) / 1073741824.0, 2));
    if (s->state == "ready") {
        const auto ctx = s->context;
        const bool vision = p->supports_vision(name);
        lock.unlock();
        out.set("context_size", opt(context_size(target, ctx)));
        out.set("vision", vision);
    }
    return out;
}

std::optional<std::int64_t> ProviderManager::context_size(std::string_view model_id) const { return context_size(model_id, std::nullopt); }

std::optional<std::int64_t> ProviderManager::context_size(std::string_view model_id, std::optional<std::int64_t> override_) const {
    if (override_ && *override_ != 0) return override_;
    const auto [pid, name] = split_id(model_id);
    const auto eff = o_.presets->effective(model_id);
    const auto p = provider(pid);
    const auto loaded = p ? p->context_size(name) : std::nullopt;
    if (pid == "llamacpp" && loaded && *loaded != 0) return loaded;
    if (const auto it = eff.find("astrala-context"); it != eff.end() && all_digits(it->second)) {
        std::int64_t n = 0;
        if (std::from_chars(it->second.data(), it->second.data() + it->second.size(), n).ec == std::errc()) return n;
    }
    return loaded;
}

bool ProviderManager::supports_vision(std::string_view model_id) const {
    const auto [pid, name] = split_id(model_id);
    std::lock_guard lock(core_->mu);
    const auto p = core_->prov(pid);
    if (p && p->supports_vision(name)) return true;
    const auto s = core_->slot(model_id);
    if (pid == "mlx" && !(s && s->state == "ready")) {
        const Json* m = core_->model_entry(model_id);
        return m != nullptr && (*m)["vision"].truthy();
    }
    return false;
}

std::set<std::string> ProviderManager::request_features(std::string_view model_id) const {
    const auto [pid, name] = split_id(model_id);
    const auto p = provider(pid);
    return p ? p->request_features(name) : std::set<std::string>{};
}

void ProviderManager::stream(std::string_view model_id, const app::ChatRequest& request, const app::StreamOptions& options,
                             const app::ProviderSink& sink, std::stop_token stop) {
    const auto [pid, name] = split_id(model_id);
    auto lease = acquire(model_id, options, stop);
    if (!lease) {
        app::ProviderEvent ev;
        if (lease.error().code == "cancelled") {
            ev.kind = app::ProviderEvent::Kind::done;
            ev.stats.cancelled = true;
        } else {
            ev.kind = app::ProviderEvent::Kind::error;
            ev.text = lease.error().message;
        }
        (void)sink(ev);
        return;
    }
    const auto* impl = static_cast<const LeaseImpl*>(lease->get());
    if (impl->waited() > 0.05 && options.on_wait)
        options.on_wait(Json::object({{"type", "ready"}, {"model", std::string(model_id)}, {"waited", round_to(impl->waited(), 2)}}));
    Json params = request.params.is_object() ? request.params : Json::object();
    const double secs = unload_after(model_id);
    params.set("keep_alive", secs <= 0 ? static_cast<long long>(-1) : static_cast<long long>(secs));
    if (impl->context()) params.set("context", static_cast<long long>(*impl->context()));
    if (auto m = meta()) {
        const ModelInfo info = m->info(model_id);
        if (ModelMeta::reasoning_known(info)) {
            const Json& r = params["reasoning"];
            const Json plan = reasoning_params(info, r.truthy() && r.is_string() ? std::string_view(r.str()) : std::string_view("high"));
            params.set("reasoning_plan", plan.is_object() ? plan : Json());
        }
    }
    const auto p = provider(pid);
    if (!p) {
        app::ProviderEvent ev;
        ev.kind = app::ProviderEvent::Kind::error;
        ev.text = std::format("Unknown model: {}", model_id);
        (void)sink(ev);
        return;
    }
    app::ChatRequest req{request.messages, request.tools.truthy() ? request.tools : Json(), std::move(params)};
    p->stream(name, req, sink, stop);
}

Result<std::vector<std::vector<float>>> ProviderManager::embed(std::string_view model_id, const std::vector<std::string>& texts,
                                                               std::stop_token stop) {
    const auto [pid, name] = split_id(model_id);
    const auto p = provider(pid);
    if (!p) return fail("not_found", std::format("Unknown model: {}", model_id), 404);
    if (p->managed()) {
        auto lease = acquire(model_id, {}, stop);
        if (!lease) return std::unexpected(lease.error());
        return p->embed(name, texts, stop);
    }
    return p->embed(name, texts, stop);   // remote: tracked by the provider, unloaded by sweep() when idle
}

Result<Json> ProviderManager::save_provider(std::optional<std::string_view> pid_in, const Json& body) {
    Json cfg = providers_config(core_->config());
    std::optional<std::string> url;
    auto py_str = [](const Json& v) -> std::string {
        if (v.is_string()) return v.str();
        if (v.is_bool()) return v.bool_or(false) ? "True" : "False";
        if (v.is_null()) return "None";
        return v.dump();
    };
    if (body.contains("url") || !pid_in) {
        url = normalize_base(body["url"].truthy() ? py_str(body["url"]) : std::string());
        // re.match(r"^https?://[^/\s]+", url)
        const std::string_view u(*url);
        std::size_t i = u.starts_with("https://") ? 8 : (u.starts_with("http://") ? 7 : 0);
        const bool ok = i != 0 && i < u.size() && u[i] != '/' && !(u[i] == ' ' || u[i] == '\t' || u[i] == '\n' || u[i] == '\r' ||
                                                                    u[i] == '\f' || u[i] == '\v');
        if (!ok) return fail("invalid", "Enter a full http(s) URL, e.g. http://127.0.0.1:8000", 400);
    }
    std::string pid;
    if (!pid_in) {
        std::string name(text_strip(body["name"].truthy() ? py_str(body["name"]) : std::string()));
        if (name.empty()) name = "Custom endpoint";
        std::string slug;
        bool dash = false;
        for (const char ch : name) {
            const auto c = static_cast<unsigned char>(ch);
            const char l = static_cast<char>(std::tolower(c));
            if ((l >= 'a' && l <= 'z') || (l >= '0' && l <= '9')) {
                slug.push_back(l);
                dash = false;
            } else if (!dash) {
                slug.push_back('-');
                dash = true;
            }
        }
        std::string_view sv(slug);
        while (!sv.empty() && sv.front() == '-') sv.remove_prefix(1);
        while (!sv.empty() && sv.back() == '-') sv.remove_suffix(1);
        const std::string base = "custom-" + (sv.empty() ? std::string("endpoint") : std::string(sv.substr(0, 24)));
        pid = base;
        for (int n = 2; cfg.contains(pid); ++n) pid = std::format("{}-{}", base, n);
        cfg.set(pid, Json::object({{"kind", "custom"}, {"name", name}, {"url", ""}, {"enabled", true}, {"api_key", ""}}));
    } else {
        pid = std::string(*pid_in);
    }
    Json* c = cfg.find_mutable(pid);
    if (c == nullptr) return fail("not_found", "No such provider", 404);
    if (url) c->set("url", *url);
    if (body.contains("name") && (*c)["kind"].string_or("") == "custom") {
        std::string n(text_strip(py_str(body["name"])));
        // [:60] counts code points
        std::size_t cps = 0, cut = 0;
        for (; cut < n.size() && cps < 60; ++cut)
            if ((static_cast<unsigned char>(n[cut]) & 0xC0U) != 0x80U) ++cps;
        while (cut < n.size() && (static_cast<unsigned char>(n[cut]) & 0xC0U) == 0x80U) ++cut;
        n.resize(cps < 60 ? n.size() : cut);
        if (!n.empty()) c->set("name", n);
    }
    if (body.contains("enabled")) c->set("enabled", body["enabled"].truthy());
    if (body.contains("api_key") && !body["api_key"].is_null()) c->set("api_key", std::string(text_strip(py_str(body["api_key"]))));
    if (o_.save_providers) {
        if (auto st = o_.save_providers(cfg); !st) return std::unexpected(st.error());
    }
    reload_remote_config();
    (void)detect(true);
    const auto p = provider(pid);
    if (const auto* pub = dynamic_cast<const PublicInfo*>(p.get())) return pub->public_json();
    return Json::object();
}

Status ProviderManager::remove_provider(std::string_view pid) {
    Json cfg = providers_config(core_->config());
    if (pid == "ollama" || pid == "lmstudio" || !cfg.contains(pid)) return fail("invalid", "Only custom endpoints can be removed.", 400);
    {
        std::unique_lock lock(core_->mu);
        for (const auto& s : std::vector(core_->slots))
            if (s->provider == pid) (void)core_->unload_slot(lock, s, "provider removed");
        if (core_->active.starts_with(std::string(pid) + "::")) core_->active.clear();
    }
    cfg.erase(pid);
    if (o_.save_providers) {
        if (auto st = o_.save_providers(cfg); !st) return st;
    }
    reload_remote_config();
    return {};
}

std::vector<SlotInfo> ProviderManager::slots() const {
    std::lock_guard lock(core_->mu);
    std::vector<SlotInfo> out;
    for (const auto& s : core_->slots) {
        SlotInfo i;
        i.model = s->model_id;
        i.provider = s->provider;
        i.state = s->state;
        i.generating = s->active;
        i.queued = static_cast<int>(std::ranges::count_if(core_->queue, [&](const auto& w) { return !w->preload && w->model_id == s->model_id; }));
        i.loaded_at = s->loaded_at;
        i.last_used = s->last_used;
        i.context = s->context;
        if (s->state == "ready") {
            if (const auto p = core_->prov(s->provider)) i.context_size = p->context_size(s->name);
        }
        i.est_bytes = s->est_bytes;
        out.push_back(std::move(i));
    }
    return out;
}

SchedulerLimits ProviderManager::limits() const {
    std::lock_guard lock(core_->mu);
    SchedulerLimits l = o_.limits;
    l.memory_budget_gb = core_->budget() / 1e9;
    return l;
}

void ProviderManager::log_event(std::string_view action, std::string_view model, const Json& extra) {
    std::lock_guard lock(core_->mu);
    core_->log(std::string(action), model, extra.is_object() ? extra : Json::object());
}

Result<std::vector<double>> ProviderManager::rerank(std::string_view model_id, std::string_view query,
                                                    const std::vector<std::string>& texts, std::stop_token stop) {
    const auto [pid, name] = split_id(model_id);
    const auto p = name.empty() ? nullptr : provider(pid);
    if (!p) return fail("invalid", std::format("Unknown rerank model '{}'.", model_id), 400);
    auto* rr = dynamic_cast<Reranking*>(p.get());
    if (rr == nullptr)
        return fail("unavailable", "This provider has no HTTP endpoint for reranking (add the rerank server as a custom provider).", 502);
    return rr->rerank(name, query, texts, stop);
}

void ProviderManager::set_estimator(std::function<std::int64_t(std::string_view)> fn) {
    std::lock_guard lock(core_->mu);
    core_->estimator = std::move(fn);
}
void ProviderManager::set_admission(std::function<std::optional<std::string>(std::string_view, std::optional<std::int64_t>)> fn) {
    std::lock_guard lock(core_->mu);
    core_->admission = std::move(fn);
}
void ProviderManager::add_sweeper(std::function<void(double)> fn) {
    std::lock_guard lock(core_->mu);
    core_->sweepers.push_back(std::move(fn));
}
void ProviderManager::add_loaded_reporter(std::function<void(Json&)> fn) {
    std::lock_guard lock(core_->mu);
    core_->reporters.push_back(std::move(fn));
}
Json ProviderManager::loaded_report() const {
    Json out = Json::object({{"loaded", loaded_public()}, {"queue", queued()}, {"llama_processes", Json::array()}, {"mlx_bytes", 0},
                             {"embedders", Json::array()}});
    Json ev = events();
    Json last = Json::array();
    const std::size_t n = ev.size(), from = n > 50 ? n - 50 : 0;
    for (std::size_t i = from; i < n; ++i) last.push_back(ev[i]);
    out.set("events", std::move(last));
    const auto bytes = proc::process_footprint(::getpid());
    out.set("process_bytes", bytes ? Json(static_cast<unsigned long long>(*bytes)) : Json());
    std::vector<std::function<void(Json&)>> reporters;
    {
        std::lock_guard lock(core_->mu);
        reporters = core_->reporters;
    }
    for (const auto& fn : reporters) fn(out);
    return out;
}
void ProviderManager::set_meta(std::shared_ptr<ModelMeta> m) {
    std::lock_guard lock(core_->mu);
    core_->meta = std::move(m);
}
std::shared_ptr<ModelMeta> ProviderManager::meta() const {
    std::lock_guard lock(core_->mu);
    return core_->meta;
}

void ProviderManager::shutdown() noexcept {
    std::vector<Core::Loader> loaders;
    {
        std::unique_lock lock(core_->mu);
        if (core_->closing) return;
        core_->closing = true;
        core_->reaping = false;
        for (const auto& w : core_->queue) {
            if (w->st == Waiter::St::pending) {
                w->st = Waiter::St::failed;
                w->error = "The server is shutting down.";
            }
        }
        core_->queue.clear();
        for (const auto& s : core_->slots)
            if (s->loading) s->cancel.request_stop();
        core_->cv.notify_all();
    }
    {
        std::unique_lock lock(core_->mu);
        for (const auto& s : std::vector(core_->slots)) {
            if (s->loading) core_->cv.wait_for(lock, std::chrono::seconds(30), [&] { return !s->loading; });
        }
        loaders.swap(core_->loaders);
    }
    loaders.clear();   // joins: every loader has finished or will finish without waiting for anything
    {
        std::unique_lock lock(core_->mu);
        for (const auto& s : std::vector(core_->slots))
            if (!s->loading && core_->slot(s->model_id) == s) (void)core_->unload_slot(lock, s, "shutdown");
    }
    for (const auto& p : providers()) p->shutdown();
    ticker_.request_stop();
    core_->cv.notify_all();
    if (ticker_.joinable()) ticker_.join();
}

}   // namespace astrala::feat_providers
