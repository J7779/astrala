// WP-19 modelsx: the memory side of astrala/features/modelsx.py — settings(), event(), current_limit, estimate_model,
// fit_payload, admit, install_hooks, record_measurements, idle_unloadable, pressure_step, preload_step, _monitor.
//
// Differences forced by the C++ scheduler (feat_providers::ProviderManager), each listed in the status file:
// - the estimator / admission hooks run with the scheduler's lock held and must not call the manager, so they read
//   the inputs this object cached the last time a route or the monitor (every 5 s) gathered them live; a model never
//   gathered is estimated from its presets alone (no KV information: the conservative per-token fallback);
// - the scheduler's own event log is read-only from here: a "fit_warning" is recorded in mx_events only;
// - slots are seen through loaded_public(): the load identity of a measurement (mx_loads.loaded_at) is the time this
//   object first saw the model ready; models with queued requests are not visible (only active and held ones).
#include <algorithm>
#include <format>

#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_modelsx/tools.hpp"
#include "astrala/feat_providers/manager.hpp"

namespace astrala::feat_modelsx {

namespace fp = astrala::feat_providers;

struct Tools::Gathered {
    Json entry = Json::object();
    std::map<std::string, std::string, std::less<>> values;
    std::optional<fp::ModelInfo> info;
    std::optional<std::int64_t> default_ctx;
    bool managed = false;
    std::optional<std::int64_t> mlx_size;
};

namespace {
double now_of(const ToolsDeps& d) { return d.now ? d.now() : 0.0; }

std::string get(const std::map<std::string, std::string, std::less<>>& m, std::string_view k) {
    const auto it = m.find(k);
    return it == m.end() ? std::string() : it->second;
}
}   // namespace

Tools::Tools(ToolsDeps deps) : d_(std::move(deps)) {}



Json Tools::settings() const {
    Json cur = Json::object();
    if (d_.db != nullptr) {
        if (auto v = db::kv_get(*d_.db, kSettingsKey); v && v->is_object()) cur = std::move(*v);
    }
    auto s = clean_settings(Json::object(), cur);
    return s ? *s : default_settings();
}

Status Tools::save_settings(const Json& s) {
    if (d_.db == nullptr) return fail("unavailable", "no database", 503);
    return db::kv_set(*d_.db, kSettingsKey, s);
}

void Tools::event(std::string_view kind, std::optional<std::string> model, const Json& detail) {
    if (d_.db == nullptr) return;
    const std::string text = python_json_dumps(detail).substr(0, 2000);   // ensure_ascii: one byte per character
    (void)d_.db->insert("mx_events", {{"ts", db::Value(now_of(d_))},
                                      {"kind", db::Value(std::string(kind))},
                                      {"model", model ? db::Value(*model) : db::Value()},
                                      {"detail", db::Value(text)}});
}

std::pair<std::int64_t, std::string> Tools::current_limit() const {
    const Json s = settings();
    const Json store = d_.store_settings ? d_.store_settings() : Json::object();
    const double budget = store["memory_budget_gb"].truthy() ? py_float(store["memory_budget_gb"]).value_or(0.0) : 0.0;
    std::optional<std::int64_t> total;
    if (d_.memory) {
        if (auto m = d_.memory()) total = m->first;
    }
    bool on_battery = false;
    {
        std::lock_guard lock(mu_);
        on_battery = power_["on_battery"].truthy();
    }
    return limit_bytes(total, budget, s["ram_fraction"].double_or(0.75), on_battery, s["battery_mode"].truthy(),
                       s["battery_max_gb"].double_or(0.0));
}

std::vector<std::pair<std::int64_t, std::int64_t>> Tools::samples(std::string_view model_id, std::string_view provider) {
    std::vector<std::pair<std::int64_t, std::int64_t>> out;
    if (d_.db == nullptr) return out;
    auto rows = d_.db->query("SELECT est_raw, measured FROM mx_loads WHERE model = ? AND measured > 0 ORDER BY ts DESC LIMIT 10",
                             {db::Value(std::string(model_id))});
    if (!rows) return out;
    if (rows->empty()) {
        rows = d_.db->query("SELECT est_raw, measured FROM mx_loads WHERE provider = ? AND measured > 0 ORDER BY ts DESC LIMIT 30",
                            {db::Value(std::string(provider))});
        if (!rows || rows->size() < 2) return out;
    }
    for (const auto& r : *rows) out.emplace_back(r.int_or("est_raw", 0), r.int_or("measured", 0));
    return out;
}

Json Tools::estimate_from(const Gathered& g, std::string_view model_id, std::optional<std::int64_t> context, bool calibrated) {
    const auto [pid, name] = fp::split_id(model_id);
    std::int64_t weights = 0, projector = 0, draft = 0, lora = 0;
    if (pid == "llamacpp") {
        std::string model = get(g.values, "model");
        if (model.empty()) model = g.entry["path"].truthy() ? py_str(g.entry["path"]) : std::string();
        for (const auto& p : gguf_parts(model)) weights += file_size(p.string());
        projector = file_size(get(g.values, "mmproj"));
        draft = file_size(get(g.values, "spec-draft-model"));
        for (const auto& p : lora_paths(g.values)) lora += file_size(p);
    }
    if (weights == 0) {
        weights = (g.entry["size"].truthy() ? py_int(g.entry["size"]).value_or(0) : 0) - projector - draft;
        if (pid == "mlx" && weights == 0) weights = g.mlx_size.value_or(0);
    }
    std::optional<std::int64_t> kv, per_1k, ctx_max;
    std::optional<std::int64_t> ctx = context;
    if (g.info) {
        if (!ctx || *ctx == 0) ctx = g.default_ctx && *g.default_ctx != 0 ? *g.default_ctx : 4096;
        const std::string bits = get(g.values, "astrala-mlx-kv-bits");
        int kv_bits = 16;
        if (pid == "mlx" && !bits.empty() && bits.size() < 9 && std::ranges::all_of(bits, [](char c) { return c >= '0' && c <= '9'; }))
            kv_bits = std::stoi(bits);
        kv = fp::estimate_context_memory(*g.info, *ctx, kv_bits);
        per_1k = fp::estimate_context_memory(*g.info, 1000, kv_bits);
        ctx_max = g.info->context_max;
    } else if (!ctx || *ctx == 0) {
        ctx = 4096;
    }
    const auto smp = calibrated ? samples(model_id, pid) : std::vector<std::pair<std::int64_t, std::int64_t>>{};
    Json est = estimate(EstimateInput{.weights = std::max<std::int64_t>(0, weights),
                                      .provider = pid,
                                      .kv_bytes = kv,
                                      .context = ctx,
                                      .projector = projector,
                                      .draft = draft,
                                      .lora = lora,
                                      .factor = calibration(smp)});
    auto opt = [](std::optional<std::int64_t> v) { return v ? Json(static_cast<long long>(*v)) : Json(); };
    est.set("model", Json(std::string(model_id)));
    est.set("managed", Json(g.managed));
    est.set("kv_per_1k", opt(per_1k));
    est.set("context_max", opt(ctx_max));
    est.set("samples", Json(static_cast<long long>(smp.size())));
    return est;
}

Json Tools::estimate_model(std::string_view model_id, std::optional<std::int64_t> context, bool calibrated) {
    const double t = now_of(d_);
    const CacheKey key{std::string(model_id), context, calibrated};
    {
        std::lock_guard lock(mu_);
        if (auto it = est_cache_.find(key); it != est_cache_.end() && t - it->second.first < kEstimateCacheSeconds) return it->second.second;
    }
    auto g = std::make_shared<Gathered>();
    const auto [pid, name] = fp::split_id(model_id);
    if (d_.manager) {
        if (auto e = d_.manager->model_entry(model_id)) g->entry = *e;
        const auto p = d_.manager->provider(pid);
        g->managed = p && p->managed();
    }
    if (d_.preset_values) g->values = d_.preset_values(model_id);
    if (d_.info) g->info = d_.info(model_id);
    if (g->info && d_.default_context) g->default_ctx = d_.default_context(model_id, *g->info);
    if (pid == "mlx" && d_.mlx_library_size) g->mlx_size = d_.mlx_library_size(name);
    Json est = estimate_from(*g, model_id, context, calibrated);
    std::lock_guard lock(mu_);
    gathered_[std::string(model_id)] = g;
    if (g->managed) managed_.insert(pid);
    est_cache_[key] = {t, est};
    if (est_cache_.size() > kEstimateCacheMax) est_cache_.clear();
    return est;
}

Json Tools::estimate_cached(std::string_view model_id, std::optional<std::int64_t> context, bool calibrated) {
    const double t = now_of(d_);
    const CacheKey key{std::string(model_id), context, calibrated};
    std::shared_ptr<const Gathered> g;
    {
        std::lock_guard lock(mu_);
        if (auto it = est_cache_.find(key); it != est_cache_.end() && t - it->second.first < kEstimateCacheSeconds) return it->second.second;
        if (auto it = gathered_.find(model_id); it != gathered_.end()) g = it->second;
    }
    if (!g) {
        auto fresh = std::make_shared<Gathered>();
        if (d_.preset_values) fresh->values = d_.preset_values(model_id);
        std::lock_guard lock(mu_);
        fresh->managed = managed_.contains(fp::split_id(model_id).first);
        g = fresh;
    }
    Json est = estimate_from(*g, model_id, context, calibrated);
    std::lock_guard lock(mu_);
    est_cache_[key] = {t, est};
    if (est_cache_.size() > kEstimateCacheMax) est_cache_.clear();
    return est;
}

void Tools::clear_estimates() {
    std::lock_guard lock(mu_);
    est_cache_.clear();
}

Json Tools::fit_payload(std::string_view model_id, std::optional<std::int64_t> context) {
    Json est = estimate_model(model_id, context);
    const auto [limit, why] = current_limit();
    std::optional<std::pair<std::int64_t, std::int64_t>> mem = d_.memory ? d_.memory() : std::nullopt;
    std::int64_t held = 0;
    if (d_.manager) {
        for (const auto& x : d_.manager->loaded_public().items()) {
            if (x["model"].str() == model_id) continue;
            held += static_cast<std::int64_t>(x["memory_gb"].double_or(0) * 1073741824.0);
        }
    }
    std::optional<std::int64_t> free_now;
    if (mem) free_now = std::max<std::int64_t>(0, mem->first - mem->second);
    const bool managed = est["managed"].truthy();
    est.set("limit", Json(static_cast<long long>(limit)));
    est.set("limit_reason", Json(why));
    est.set("verdict", Json(managed ? verdict(est["total"].int_or(0), limit) : std::string("remote")));
    est.set("free_now", free_now ? Json(static_cast<long long>(*free_now)) : Json());
    est.set("free_if_evicted", free_now ? Json(static_cast<long long>(*free_now + held)) : Json());
    est.set("fit_mode", settings()["fit_mode"]);
    return est;
}

std::optional<std::string> Tools::admit(std::string_view model_id, std::optional<std::int64_t> context) {
    const Json s = settings();
    const std::string mode(s["fit_mode"].string_or("warn"));
    if (mode == "off") return std::nullopt;
    const auto [pid, name] = fp::split_id(model_id);
    {
        std::lock_guard lock(mu_);
        if (!managed_.contains(pid)) return std::nullopt;
    }
    const Json est = estimate_cached(model_id, context, true);
    const auto [limit, why] = current_limit();
    const std::int64_t total = est["total"].int_or(0);
    if (limit == 0 || est["weights"].int_or(0) == 0 || total <= limit) return std::nullopt;
    const std::string ctx = est["context"].truthy() ? py_str(est["context"]) : std::string("its default");
    std::string msg = std::format(
        "This model needs about {:.1f} GB at {} tokens of context, more than the {:.1f} GB allowed ({}). Choose a smaller context "
        "or quantization, or raise the limit in Settings → Memory & performance.",
        static_cast<double>(total) / 1e9, ctx, static_cast<double>(limit) / 1e9, why);
    const Json detail = Json::object({{"need", static_cast<long long>(total)}, {"limit", static_cast<long long>(limit)}, {"why", why}});
    if (mode == "warn") {
        event("fit_warning", std::string(model_id), detail);
        return std::nullopt;
    }
    event("fit_refused", std::string(model_id), detail);
    return msg;
}

std::int64_t Tools::hook_estimate(std::string_view model_id) {
    std::optional<std::int64_t> ctx;
    {
        std::lock_guard lock(mu_);
        if (auto it = loaded_ctx_.find(model_id); it != loaded_ctx_.end()) ctx = it->second;
    }
    const Json e = estimate_cached(model_id, ctx, true);
    return e["weights"].int_or(0) != 0 ? e["total"].int_or(0) : 0;
}

std::string Tools::install_hooks() {
    {
        std::lock_guard lock(mu_);
        if (hooked_) return "already";
    }
    if (!d_.manager) return "none";
    for (const auto& p : d_.manager->providers()) {
        if (p && p->managed()) {
            std::lock_guard lock(mu_);
            managed_.insert(std::string(p->id()));
        }
    }
    d_.manager->set_estimator([this](std::string_view mid) -> std::int64_t { return hook_estimate(mid); });
    d_.manager->set_admission([this](std::string_view mid, std::optional<std::int64_t> ctx) { return admit(mid, ctx); });
    std::lock_guard lock(mu_);
    hooked_ = true;
    return "hooks";
}

bool Tools::hooked() const {
    std::lock_guard lock(mu_);
    return hooked_;
}

void Tools::refresh_caches() {
    if (!d_.manager) return;
    for (const auto& p : d_.manager->providers()) {
        if (p && p->managed()) {
            std::lock_guard lock(mu_);
            managed_.insert(std::string(p->id()));
        }
    }
    std::map<std::string, std::optional<std::int64_t>, std::less<>> ctxs;
    for (const auto& x : d_.manager->loaded_public().items()) {
        ctxs[x["model"].str()] = x["context"].is_number() ? std::optional<std::int64_t>(x["context"].int_or(0)) : std::nullopt;
    }
    {
        std::lock_guard lock(mu_);
        loaded_ctx_ = std::move(ctxs);
    }
    auto models = d_.manager->list_models(false, {});
    if (!models) return;
    for (const auto& m : models->items()) {
        const std::string id = m["id"].str();
        bool managed = false;
        {
            std::lock_guard lock(mu_);
            managed = managed_.contains(fp::split_id(id).first);
        }
        if (managed && !m["embedding"].truthy()) (void)estimate_model(id, std::nullopt);
    }
}

std::int64_t Tools::record_measurements() {
    if (!d_.manager) return 0;
    std::int64_t n = 0;
    const double t = now_of(d_);
    const Json slots = d_.manager->loaded_public();
    std::set<std::string> ready;
    for (const auto& s : slots.items()) {
        if (s["state"].str() == "ready" && s["managed"].truthy()) ready.insert(s["model"].str());
    }
    {
        std::lock_guard lock(mu_);
        std::erase_if(first_ready_, [&](const auto& kv) { return !ready.contains(kv.first); });
        for (const auto& m : ready) first_ready_.try_emplace(m, t);
    }
    for (const auto& s : slots.items()) {
        const std::string mid = s["model"].str();
        if (!ready.contains(mid)) continue;
        const auto [pid, name] = fp::split_id(mid);
        const auto p = d_.manager->provider(pid);
        if (!p) continue;
        const std::int64_t measured = p->status(name)["memory_bytes"].int_or(0);
        if (measured == 0) continue;
        double loaded_at = 0;
        {
            std::lock_guard lock(mu_);
            loaded_at = first_ready_[mid];
        }
        const std::optional<std::int64_t> ctx = s["context"].is_number() ? std::optional<std::int64_t>(s["context"].int_or(0)) : std::nullopt;
        const Json est = estimate_model(mid, ctx, false);
        if (d_.db == nullptr) continue;
        auto row = d_.db->one("SELECT id, measured FROM mx_loads WHERE model = ? AND loaded_at = ?", {db::Value(mid), db::Value(loaded_at)});
        if (!row) continue;
        if (*row) {
            if (measured > (*row)->int_or("measured", 0))
                (void)d_.db->execute("UPDATE mx_loads SET measured = ? WHERE id = ?", {db::Value(measured), db::Value((*row)->int_or("id", 0))});
        } else {
            (void)d_.db->insert("mx_loads", {{"ts", db::Value(t)},
                                             {"model", db::Value(mid)},
                                             {"provider", db::Value(std::string(pid))},
                                             {"context", est["context"].is_number() ? db::Value(est["context"].int_or(0)) : db::Value()},
                                             {"loaded_at", db::Value(loaded_at)},
                                             {"est_raw", db::Value(est["raw"].int_or(0))},
                                             {"measured", db::Value(measured)}});
            ++n;
        }
        std::lock_guard lock(mu_);
        std::erase_if(est_cache_, [&](const auto& kv) { return kv.first.model == mid; });
    }
    return n;
}

std::vector<std::string> Tools::pressure_step(const std::string& level, std::optional<double> now0) {
    const double now = now0 ? *now0 : now_of(d_);
    Json prev;
    bool recent = false;
    {
        std::lock_guard lock(mu_);
        prev = pressure_["level"];
        pressure_ = Json::object({{"level", level}, {"t", now}});
        recent = now - last_pressure_unload_ < 20;
    }
    if (!prev.is_null() && !(prev.is_string() && prev.str() == level))
        event("pressure", std::nullopt, Json::object({{"level", level}, {"previous", prev}}));
    if ((level != "warn" && level != "critical") || !settings()["pressure_unload"].truthy()) return {};
    if (recent && prev.is_string() && prev.str() == level) return {};
    {
        std::lock_guard lock(mu_);
        last_pressure_unload_ = now;
    }
    std::vector<std::string> gone;
    if (!d_.manager) return gone;
    for (const auto& s : d_.manager->loaded_public().items()) {
        const bool busy = s["generating"].int_or(0) > 0 || (s["idle_seconds"].is_int() && s["idle_seconds"].int_or(-1) == 0);
        if (!s["managed"].truthy() || s["state"].str() != "ready" || busy) continue;
        (void)d_.manager->unload(s["model"].str(), "memory_pressure");
        gone.push_back(s["model"].str());
    }
    if (!gone.empty()) {
        Json ms = Json::array();
        for (const auto& g : gone) ms.push_back(Json(g));
        event("pressure_unload", std::nullopt, Json::object({{"level", level}, {"models", ms}}));
    }
    return gone;
}

std::vector<std::string> Tools::preload_step(std::optional<LocalTime> now) {
    const Json s = settings();
    if (!s["preload_enabled"].truthy() || !s["preload"].truthy()) return {};
    Json due;
    {
        std::lock_guard lock(mu_);
        due = due_preloads(s["preload"], now ? *now : local_time(now_of(d_)), fired_);
    }
    std::vector<std::string> out;
    for (const auto& e : due.items()) {
        const std::string model = e["model"].str();
        std::optional<std::string> err;
        if (d_.before_start) err = d_.before_start(Json::object({{"model", model}, {"user", "owner"}}));
        if (!err) {
            if (!d_.manager) err = "The model manager is not available in this build.";
            else if (auto st = d_.manager->load(model, std::nullopt, "owner", true); !st) err = st.error().message;
        }
        if (err) {
            event("preload_failed", model, Json::object({{"error", py_head(*err, 200)}}));
            continue;
        }
        event("preload", model, Json::object({{"time", e["time"]}}));
        out.push_back(model);
    }
    return out;
}

void Tools::monitor_tick() {
    std::int64_t tick = 0;
    {
        std::lock_guard lock(mu_);
        tick = tick_++;
    }
    if (tick % 12 == 0 && d_.power) set_power(d_.power());
    (void)pressure_step(d_.pressure ? d_.pressure() : std::string("unknown"));
    (void)record_measurements();
    (void)preload_step();
    refresh_caches();
}

Json Tools::pressure_state() const {
    std::lock_guard lock(mu_);
    return pressure_;
}

Json Tools::power_state() const {
    std::lock_guard lock(mu_);
    return power_;
}

void Tools::set_power(Json power) {
    std::lock_guard lock(mu_);
    power_ = std::move(power);
}

void Tools::set_pressure_state(Json st, double last_unload) {
    std::lock_guard lock(mu_);
    pressure_ = std::move(st);
    last_pressure_unload_ = last_unload;
}

void Tools::reset_fired() {
    std::lock_guard lock(mu_);
    fired_.clear();
}

}   // namespace astrala::feat_modelsx
