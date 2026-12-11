// WP-19 modelsx: the 36 routes of astrala/features/modelsx.py (install()), same paths, JSON fields, status codes and
// texts. Ownership: arena battles, the arena pool and notes are per account (user_id / kv key with the account id);
// a battle of another account is "No such battle" (404) for every route that takes an id.
#include "routes.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <format>
#include <mutex>
#include <thread>

#include "astrala/app/errors.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_apicompat/apicompat.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "astrala/feat_localmodels/presets.hpp"
#include "astrala/feat_providers/manager.hpp"

namespace astrala::feat_modelsx {

namespace fp = astrala::feat_providers;
namespace lm = astrala::feat_localmodels;
namespace stdfs = std::filesystem;
using app::HandlerResult;

namespace {

constexpr std::size_t kDefaultBodyLimit = 65536;   // _json(request, limit=65536)

HandlerResult ok(Json j) { return app::Reply(app::JsonReply{std::move(j), 200, {}}); }
std::unexpected<app::HttpError> err(int status, std::string message) { return std::unexpected(app::http_error(status, std::move(message))); }
std::unexpected<app::HttpError> err_of(const Error& e) { return std::unexpected(app::to_http_error(e)); }
Json jarr(std::initializer_list<Json> xs) {
    Json a = Json::array();
    for (const auto& x : xs) a.push_back(x);
    return a;
}

// _json(request, limit): a JSON object or 413 / 400 with Python's texts.
std::expected<Json, app::HttpError> body_json(app::Context& ctx, std::size_t limit = kDefaultBodyLimit) {
    auto raw = ctx.bytes(limit + 1);
    if (!raw) return std::unexpected(raw.error());
    if (raw->size() > limit) return std::unexpected(app::http_error(413, "Request too large."));
    if (raw->empty()) return Json::object();
    auto data = Json::parse(*raw);
    if (!data || !data->is_object()) return std::unexpected(app::http_error(400, "Expected a JSON object."));
    return std::move(*data);
}

std::expected<std::string, app::HttpError> required_query(app::Context& ctx, std::string_view name) {
    auto q = ctx.query(name);
    if (!q) return std::unexpected(app::missing_error(jarr({Json("query"), Json(std::string(name))})));
    return std::string(*q);
}

// An int query parameter with a default (FastAPI `limit: int = 100`).
std::expected<std::int64_t, app::HttpError> query_int_or(app::Context& ctx, std::string_view name, std::int64_t fallback) {
    auto v = ctx.query_int(name);
    if (!v) return std::unexpected(v.error());
    return v->value_or(fallback);
}

struct Env {
    app::Services* svc = nullptr;
    std::shared_ptr<Tools> tools;
    std::shared_ptr<Bench> bench;
    ModelsxOptions opts;

    [[nodiscard]] std::shared_ptr<fp::ProviderManager> mgr() const { return svc->find<fp::ProviderManager>(); }
    [[nodiscard]] std::shared_ptr<lm::Presets> presets() const { return svc->find<lm::Presets>(); }
    [[nodiscard]] std::shared_ptr<lm::LocalModels> local() const { return svc->find<lm::LocalModels>(); }
    [[nodiscard]] db::Database& db() const { return svc->db(); }
    [[nodiscard]] double now() const { return svc->clock().now(); }
};

std::unexpected<app::HttpError> no_manager() { return err(503, "The model manager is not available in this build."); }
std::unexpected<app::HttpError> no_presets() { return err(503, "The model presets are not available in this build."); }
std::unexpected<app::HttpError> no_library() { return err(503, "The model library is not available in this build."); }

std::expected<Json, app::HttpError> list_models(const Env& env, bool force = false) {
    auto m = env.mgr();
    if (!m) return std::unexpected(no_manager().error());
    auto items = m->list_models(force, {});
    if (!items) return std::unexpected(app::to_http_error(items.error()));
    return std::move(*items);
}

// _chat_models
Json chat_models(const Json& items) {
    Json out = Json::array();
    for (const auto& m : items.items()) {
        const Json* task = m.find("task");
        const bool chat_task = task == nullptr || task->is_null() || (task->is_string() && task->str() == "chat");
        if (!m["embedding"].truthy() && !m["missing"].truthy() && chat_task) out.push_back(m);
    }
    return out;
}

std::set<std::string, std::less<>> ids_of(const Json& items) {
    std::set<std::string, std::less<>> out;
    for (const auto& x : items.items()) out.insert(x["id"].str());
    return out;
}

// _known(svc, model)
std::expected<std::string, app::HttpError> known(const Env& env, const Json& model) {
    if (!model.is_string() || model.str().empty() || py_len(model.str()) > kMaxModelIdChars) return std::unexpected(app::http_error(400, "model is required"));
    auto items = list_models(env);
    if (!items) return std::unexpected(items.error());
    if (!ids_of(*items).contains(model.str())) return std::unexpected(app::http_error(404, "No such model"));
    return model.str();
}

// _ctx(v)
std::expected<std::optional<std::int64_t>, app::HttpError> ctx_param(std::optional<std::int64_t> v) {
    if (!v || *v == 0) return std::optional<std::int64_t>{};
    if (*v < fp::kMinContext || *v > 10'000'000) return std::unexpected(app::http_error(400, "context is out of range"));
    return v;
}

double store_budget(const Env& env) {
    const Json s = env.svc->settings().settings();
    return s["memory_budget_gb"].truthy() ? py_float(s["memory_budget_gb"]).value_or(0.0) : 0.0;
}

bool in_slots(const Env& env, std::string_view mid) {
    auto m = env.mgr();
    if (!m) return false;
    for (const auto& s : m->loaded_public().items()) {
        if (s["model"].str() == mid) return true;
    }
    return false;
}

std::string section_of(std::string_view mid) { return lm::section_for(mid); }

Json preset_json(const Env& env, std::string_view section) {
    auto p = env.presets();
    return p ? lm::kv_to_json(p->get(section)) : Json::object();
}

// ------------------------------------------------------------------------------------------------ arena stream
class ArenaQueue final : public app::EventQueue {
public:
    bool push(app::Event event) override {
        std::unique_lock lock(mu_);
        if (!cv_.wait_for(lock, app::kEmitBlockLimit, [&] { return q_.size() < app::kEventQueueCapacity || closed_; })) return false;
        if (closed_) return false;
        q_.push_back(std::move(event));
        cv_.notify_all();
        return true;
    }
    std::optional<app::Event> pop(std::chrono::milliseconds wait, std::stop_token stop) override {
        std::unique_lock lock(mu_);
        if (!cv_.wait_for(lock, stop, wait, [&] { return !q_.empty(); })) return std::nullopt;
        app::Event e = std::move(q_.front());
        q_.pop_front();
        cv_.notify_all();
        return e;
    }
    void close() noexcept override {
        std::lock_guard lock(mu_);
        closed_ = true;
        cv_.notify_all();
    }

private:
    std::mutex mu_;   // guards q_ and closed_
    std::condition_variable_any cv_;
    std::deque<app::Event> q_;
    bool closed_ = false;
};

class ArenaRun final : public app::RunHandle {
public:
    explicit ArenaRun(std::string id) : id_(std::move(id)) {}
    ~ArenaRun() override {
        q_.close();
        worker_.request_stop();
        if (worker_.joinable()) worker_.join();
    }
    const std::string& request_id() const noexcept override { return id_; }
    app::EventQueue& events() noexcept override { return q_; }
    void request_stop() noexcept override { worker_.request_stop(); }
    void start(std::function<void(ArenaQueue&, std::stop_token)> body) {
        worker_ = std::jthread([this, b = std::move(body)](std::stop_token st) { b(q_, st); });
    }

private:
    std::string id_;
    ArenaQueue q_;
    std::jthread worker_;   // last: stopped and joined first
};

std::string scrub(std::string text, const std::vector<std::string>& models) {
    for (const auto& mid : models) {
        for (const std::string& s : {mid, fp::split_id(mid).second}) {
            if (!s.empty()) text = text::replace_all(text, s, "model");
        }
    }
    return text;
}

Json public_battle(const db::Row& r) {
    auto t = [&](std::string_view k) { return r.is_null(k) ? Json() : Json(std::string(r.text_or(k, ""))); };
    Json out = Json::object({{"id", t("id")},
                             {"ts", Json(r.double_or("ts", 0))},
                             {"prompt", t("prompt")},
                             {"left", Json::object({{"answer", t("answer_left")}})},
                             {"right", Json::object({{"answer", t("answer_right")}})},
                             {"vote", t("vote")}});
    if (r.truthy("vote")) {
        out.find_mutable("left")->set("model", t("model_left"));
        out.find_mutable("right")->set("model", t("model_right"));
    }
    return out;
}

bool valid_bid(std::string_view bid) {
    return bid.size() == 16 && std::ranges::all_of(bid, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::expected<db::Row, app::HttpError> battle(const Env& env, app::Context& ctx, std::string_view bid) {
    if (!valid_bid(bid)) return std::unexpected(app::http_error(404, "No such battle"));
    auto row = env.db().one("SELECT * FROM mx_arena WHERE id = ? AND user_id = ?", {db::Value(std::string(bid)), db::Value(std::string(ctx.me().id))});
    if (!row) return std::unexpected(app::to_http_error(row.error()));
    if (!*row) return std::unexpected(app::http_error(404, "No such battle"));
    return std::move(**row);
}

std::string pool_key(std::string_view uid) { return std::format("modelsx.arena_pool.{}", uid); }

Json saved_pool(const Env& env, std::string_view uid) {
    auto v = db::kv_get(env.db(), pool_key(uid));
    return v && v->is_array() ? *v : Json::array();
}

// ------------------------------------------------------------------------------------------------ template helpers
Json template_of(const Env& env, const std::string& mid) {
    const auto [pid, name] = fp::split_id(mid);
    Json override_text, kind;
    if (pid == "llamacpp") {
        std::map<std::string, std::string, std::less<>> v;
        if (auto p = env.presets()) {
            for (auto& [k, x] : p->effective(mid)) v[k] = x;
        }
        if (auto f = v.find("chat-template-file"); f != v.end() && !f->second.empty()) {
            kind = Json("file");
            auto t = fs::read_file(stdfs::path(f->second), 4 * kMaxTemplateChars);
            override_text = t ? Json(py_head(text::repair_utf8(*t), kMaxTemplateChars)) : Json();
        } else if (auto b = v.find("chat-template"); b != v.end() && !b->second.empty()) {
            kind = Json("builtin");
            override_text = Json(b->second);
        }
    }
    Json base;
    if (auto m = env.mgr(); m && m->meta()) {
        const auto info = m->meta()->info(mid);
        if (info.template_) base = Json(*info.template_);
    }
    return Json::object({{"model", mid},
                         {"template", base},
                         {"override", override_text},
                         {"override_kind", kind},
                         {"can_override", pid == "llamacpp"},
                         {"note", pid == "llamacpp" ? Json() : Json("Overriding the template is available for llama.cpp models only.")}});
}

// ------------------------------------------------------------------------------------------------ LoRA helpers
Json lora_files(const Env& env) {
    const stdfs::path d(env.svc->paths().lora);
    std::error_code ec;
    if (!stdfs::is_directory(d, ec)) return Json::array();
    std::vector<stdfs::path> all;
    for (stdfs::directory_iterator it(d, ec), stop; !ec && it != stop; it.increment(ec)) all.push_back(it->path());
    std::ranges::sort(all);
    Json out = Json::array();
    for (const auto& f : all) {
        std::error_code e2;
        if (!stdfs::is_regular_file(f, e2) || text::to_lower_ascii(f.extension().string()) != ".gguf") continue;
        out.push_back(Json::object({{"file", f.filename().string()}, {"size", static_cast<long long>(stdfs::file_size(f, e2))}}));
        if (out.size() >= 500) break;
    }
    return out;
}

Json attached(const Json& values) {
    Json out = Json::array();
    for (auto p : text::split(values["lora"].string_or(""), ',')) {
        const auto t = text::trim(p);
        if (!t.empty()) out.push_back(Json::object({{"file", stdfs::path(std::string(t)).filename().string()}, {"path", std::string(t)}, {"scale", 1.0}}));
    }
    for (auto p0 : text::split(values["lora-scaled"].string_or(""), ',')) {
        const auto p = text::trim(p0);
        if (p.empty()) continue;
        // re.match(r"^(.*):([\d.]+)$", p): the last ":" followed by digits and dots only
        std::string path(p);
        double scale = 1.0;
        const auto colon = p.rfind(':');
        if (colon != std::string_view::npos && colon + 1 < p.size() &&
            std::ranges::all_of(p.substr(colon + 1), [](char c) { return (c >= '0' && c <= '9') || c == '.'; })) {
            if (auto f = py_float(Json(std::string(p.substr(colon + 1))))) {
                path = std::string(p.substr(0, colon));
                scale = *f;
            }
        }
        out.push_back(Json::object({{"file", stdfs::path(path).filename().string()}, {"path", path}, {"scale", scale}}));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ disk helpers
std::map<std::string, double, std::less<>> last_used(const Env& env) {
    std::map<std::string, double, std::less<>> out;
    auto bump = [&](const std::string& n, double t) {
        auto it = out.find(n);
        if (it == out.end()) out[n] = t;
        else it->second = std::max(it->second, t);
    };
    if (auto rows = env.db().query("SELECT model, MAX(ts) AS t FROM replies GROUP BY model")) {
        for (const auto& r : *rows) {
            const std::string m(r.text_or("model", ""));
            if (!m.empty()) out[fp::split_id(m).second] = r.double_or("t", 0);
        }
    }
    if (auto rows = env.db().query("SELECT model, MAX(ts) AS t FROM mx_loads GROUP BY model")) {
        for (const auto& r : *rows) bump(fp::split_id(std::string(r.text_or("model", ""))).second, r.double_or("t", 0));
    }
    if (auto m = env.mgr()) {
        for (const auto& e : m->events().items()) {
            const std::string n = fp::split_id(e["model"].string_or("")).second;
            if (!n.empty()) bump(n, e["t"].double_or(0));
        }
    }
    return out;
}

Json external_items(const Env& env) {
    const char* home_env = std::getenv("HOME");          // NOLINT(concurrency-mt-unsafe): read-only
    const char* ollama_env = std::getenv("OLLAMA_MODELS");   // NOLINT(concurrency-mt-unsafe): read-only
    const stdfs::path home = env.opts.home ? *env.opts.home : stdfs::path(home_env != nullptr ? home_env : "");
    const std::optional<std::string> oll = env.opts.home ? env.opts.ollama_models
                                                         : (ollama_env != nullptr ? std::optional<std::string>(ollama_env) : std::nullopt);
    const ExternalRoots roots = external_roots(home, oll);
    Json items = scan_ollama(roots.ollama);
    for (const auto& x : scan_lmstudio(roots.lmstudio).items()) items.push_back(x);
    std::set<std::string> known_paths;
    if (auto p = env.presets()) {
        for (const auto& s : p->llama_sections()) {
            const auto kv = p->get(s);
            if (const auto* m = lm::kv_find(kv, "model")) known_paths.insert(*m);
        }
    }
    for (auto& it : *items.mutable_items()) {
        it.set("imported", Json(known_paths.contains(it["path"].str())));
        it.set("section", Json(import_section_name(it)));
    }
    return items;
}

Json roots_json(const Env& env) {
    const char* home_env = std::getenv("HOME");              // NOLINT(concurrency-mt-unsafe): read-only
    const char* ollama_env = std::getenv("OLLAMA_MODELS");   // NOLINT(concurrency-mt-unsafe): read-only
    const stdfs::path home = env.opts.home ? *env.opts.home : stdfs::path(home_env != nullptr ? home_env : "");
    const std::optional<std::string> oll = env.opts.home ? env.opts.ollama_models
                                                         : (ollama_env != nullptr ? std::optional<std::string>(ollama_env) : std::nullopt);
    const ExternalRoots r = external_roots(home, oll);
    Json lms = Json::array();
    for (const auto& p : r.lmstudio) lms.push_back(Json(p.string()));
    return Json::object({{"ollama", r.ollama.string()}, {"lmstudio", lms}});
}

}   // namespace

Status install_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<Tools> tools, std::shared_ptr<Bench> bench,
                                    ModelsxOptions opts) {
    auto env = std::make_shared<Env>(Env{&svc, std::move(tools), std::move(bench), std::move(opts)});
    Status st;
    auto add = [&](app::MethodSet m, std::string_view path, app::Handler h, app::RouteOptions o = {}) {
        if (st) st = routes.add(m, path, std::move(h), o);
    };
    const auto GET = app::methods(app::Method::get);
    const auto POST = app::methods(app::Method::post);
    const auto PUT = app::methods(app::Method::put);
    const auto DEL = app::methods(app::Method::del);

    // ---------------------------------------------------------------------------------------- will it fit
    add(GET, "/api/modelsx/fit", [env](app::Context& ctx) -> HandlerResult {
        auto model = required_query(ctx, "model");
        if (!model) return std::unexpected(model.error());
        auto c = ctx.query_int("context");
        if (!c) return std::unexpected(c.error());
        auto mid = known(*env, Json(*model));
        if (!mid) return std::unexpected(mid.error());
        auto cx = ctx_param(*c);
        if (!cx) return std::unexpected(cx.error());
        return ok(env->tools->fit_payload(*mid, *cx));
    });

    add(POST, "/api/modelsx/fit/sizes", [env](app::Context& ctx) -> HandlerResult {
        auto body = body_json(ctx);
        if (!body) return std::unexpected(body.error());
        const Json& items = (*body)["items"];
        if (!items.is_array() || items.size() > 100) return err(400, "items must be a list of at most 100");
        const auto [limit, why] = env->tools->current_limit();
        Json out = Json::array();
        for (const auto& it : items.items()) {
            if (!it.is_object()) continue;
            const auto size = it["size"].truthy() ? py_int(it["size"]) : std::optional<std::int64_t>(0);
            const auto params = it["params"].truthy() ? py_int(it["params"]) : std::optional<std::int64_t>(0);
            const auto cx = it["context"].truthy() ? py_int(it["context"]) : std::optional<std::int64_t>(0);
            if (!size || !params || !cx) return err(400, "size, params and context must be numbers");
            const Json e = fit_for_size(*size, *params != 0 ? params : std::nullopt, *cx != 0 ? cx : std::nullopt, limit);
            out.push_back(Json::object({{"id", py_head(it["id"].truthy() ? py_str(it["id"]) : std::string(), 200)},
                                        {"total", e["total"]},
                                        {"verdict", e["verdict"]},
                                        {"context", e["context"]}}));
        }
        return ok(Json::object({{"limit", static_cast<long long>(limit)}, {"limit_reason", why}, {"items", out}}));
    });

    add(GET, "/api/modelsx/fit/pair", [env](app::Context& ctx) -> HandlerResult {
        auto main = required_query(ctx, "main");
        if (!main) return std::unexpected(main.error());
        auto helper = required_query(ctx, "helper");
        if (!helper) return std::unexpected(helper.error());
        auto a_id = known(*env, Json(*main));
        if (!a_id) return std::unexpected(a_id.error());
        const Json a = env->tools->fit_payload(*a_id, std::nullopt);
        auto b_id = known(*env, Json(*helper));
        if (!b_id) return std::unexpected(b_id.error());
        const Json b = env->tools->fit_payload(*b_id, std::nullopt);
        const std::int64_t need = a["total"].int_or(0) + b["total"].int_or(0);
        const auto mem = env->tools->deps().memory ? env->tools->deps().memory() : std::nullopt;
        const std::int64_t total = mem ? mem->first : 0;
        const Json s = env->tools->settings();
        return ok(Json::object({{"main", a},
                                {"helper", b},
                                {"need", static_cast<long long>(need)},
                                {"suggested_budget_gb", py_round(static_cast<double>(need) / 1e9 + 0.5, 1)},
                                {"fits", total != 0 && static_cast<double>(need) <= static_cast<double>(total) * s["ram_fraction"].double_or(0.75)},
                                {"budget_gb", store_budget(*env)}}));
    });

    auto autocontext = [env](const std::string& mid) -> Json {
        const Json f = env->tools->fit_payload(mid, std::nullopt);
        const std::int64_t lim = f["limit"].int_or(0);
        const std::int64_t fie = f["free_if_evicted"].int_or(0);
        std::int64_t free = 0;
        if (lim != 0 || fie != 0) free = (lim != 0 && fie != 0) ? std::min(lim, fie) : (lim != 0 ? lim : fie);
        const std::int64_t fixed = f["total"].int_or(0) - static_cast<std::int64_t>(static_cast<double>(f["kv"].int_or(0)) * f["factor"].double_or(1));
        const auto per = static_cast<std::int64_t>(static_cast<double>(f["kv_per_1k"].int_or(0)) * f["factor"].double_or(1));
        const auto n = auto_context(per != 0 ? std::optional<std::int64_t>(per) : std::nullopt, fixed, free,
                                    f["context_max"].is_number() ? std::optional<std::int64_t>(f["context_max"].int_or(0)) : std::nullopt);
        return Json::object({{"model", mid},
                             {"context", n ? Json(static_cast<long long>(*n)) : Json()},
                             {"free", static_cast<long long>(free)},
                             {"fixed", static_cast<long long>(fixed)},
                             {"kv_per_1k", f["kv_per_1k"]},
                             {"note", n ? Json() : Json("The KV-cache size of this model is unknown or even 4K tokens would not fit.")}});
    };

    add(GET, "/api/modelsx/autocontext", [env, autocontext](app::Context& ctx) -> HandlerResult {
        auto model = required_query(ctx, "model");
        if (!model) return std::unexpected(model.error());
        auto mid = known(*env, Json(*model));
        if (!mid) return std::unexpected(mid.error());
        return ok(autocontext(*mid));
    });

    add(GET, "/api/modelsx/status", [env](app::Context& ctx) -> HandlerResult {
        const auto [limit, why] = env->tools->current_limit();
        const auto mem = env->tools->deps().memory ? env->tools->deps().memory() : std::nullopt;
        Json out = Json::object({{"pressure", env->tools->pressure_state()},
                                 {"power", env->tools->power_state()},
                                 {"limit", static_cast<long long>(limit)},
                                 {"limit_reason", why},
                                 {"memory", mem ? Json::object({{"total", static_cast<long long>(mem->first)}, {"used", static_cast<long long>(mem->second)}})
                                                : Json()},
                                 {"budget_gb", store_budget(*env)}});
        if (ctx.me().is_admin()) out.set("settings", env->tools->settings());
        return ok(std::move(out));
    });

    auto get_settings = [env]() -> Json {
        Json out = env->tools->settings();
        out.set("memory_budget_gb", Json(store_budget(*env)));
        const Json s = env->svc->settings().settings();
        out.set("idle_unload_seconds", s["idle_unload_seconds"]);
        out.set("hooks", Json(env->tools->hooked()));
        return out;
    };

    add(GET, "/api/modelsx/settings", [get_settings](app::Context&) -> HandlerResult { return ok(get_settings()); });

    add(PUT, "/api/modelsx/settings", [env, get_settings](app::Context& ctx) -> HandlerResult {
        auto body = body_json(ctx);
        if (!body) return std::unexpected(body.error());
        Json budget;
        if (const Json* b = body->find("memory_budget_gb")) {
            budget = *b;
            body->erase("memory_budget_gb");
        }
        auto fresh = clean_settings(*body, env->tools->settings());
        if (!fresh) return err(400, fresh.error().message);
        if (!budget.is_null()) {
            const auto b = py_float(budget);
            if (!b) return err(400, "memory_budget_gb must be a number");
            if (!(0 <= *b && *b <= 4096)) return err(400, "memory_budget_gb is out of range");
            if (auto r = env->svc->settings().update_settings(Json::object({{"memory_budget_gb", *b}})); !r) return err_of(r.error());
        }
        if (auto s = env->tools->save_settings(*fresh); !s) return err_of(s.error());
        env->tools->clear_estimates();
        return ok(get_settings());
    });

    add(GET, "/api/modelsx/events", [env](app::Context& ctx) -> HandlerResult {
        auto limit = query_int_or(ctx, "limit", 100);
        if (!limit) return std::unexpected(limit.error());
        auto rows = env->db().query("SELECT * FROM mx_events ORDER BY ts DESC LIMIT ?", {db::Value(std::clamp<std::int64_t>(*limit, 1, 500))});
        if (!rows) return err_of(rows.error());
        Json sched = Json::array();
        if (auto m = env->mgr()) {
            const Json ev = m->events();
            const std::size_t n = ev.size();
            for (std::size_t i = n > 50 ? n - 50 : 0; i < n; ++i) sched.push_back(ev[i]);
        }
        auto j = db::to_json(*rows);
        return ok(Json::object({{"events", j ? *j : Json::array()}, {"scheduler", sched}}));
    });

    // ---------------------------------------------------------------------------------------- routing / fallback
    add(POST, "/api/modelsx/route", [env, autocontext](app::Context& ctx) -> HandlerResult {
        auto body = body_json(ctx, 2'000'000);
        if (!body) return std::unexpected(body.error());
        const Json s = env->tools->settings();
        auto items = list_models(*env);
        if (!items) return std::unexpected(items.error());
        auto m = env->mgr();
        RouteInput in;
        in.rules = s["routing"];
        in.available = ids_of(chat_models(*items));
        const Json& tk = (*body)["tokens"];
        if ((tk.is_int() || tk.is_bool()) && py_int(tk).value_or(-1) >= 0) in.tokens = *py_int(tk);
        else in.tokens = rough_tokens((*body)["text"].truthy() ? py_str((*body)["text"]) : std::string());
        in.has_image = (*body)["has_image"].truthy();
        in.vision_ok = [m](std::string_view id) { return m->supports_vision(id); };
        const std::string def = m->default_model();
        if (!def.empty()) in.default_model = def;
        in.on_battery = env->tools->power_state()["on_battery"].truthy() && s["battery_mode"].truthy();
        in.battery_model = s["battery_model"].string_or("");
        Json r = route(in);
        r.set("enabled", s["routing"]["enabled"]);
        r.set("tokens", Json(static_cast<long long>(in.tokens)));
        if (r["model"].truthy() && s["auto_context"].truthy()) {
            auto mid = known(*env, r["model"]);
            r.set("context", mid ? autocontext(*mid)["context"] : Json());
        }
        return ok(std::move(r));
    });

    add(POST, "/api/modelsx/fallback/load", [env](app::Context& ctx) -> HandlerResult {
        auto body = body_json(ctx);
        if (!body) return std::unexpected(body.error());
        auto items = list_models(*env);
        if (!items) return std::unexpected(items.error());
        auto m = env->mgr();
        const auto avail = ids_of(chat_models(*items));
        std::string primary = (*body)["model"].truthy() ? py_str((*body)["model"]) : m->default_model();
        const auto order = fallback_order(primary, env->tools->settings()["fallback"], avail);
        const app::Principal& me = ctx.me();
        Json tried = Json::array();
        for (const auto& mid : order) {
            if (!me.is_admin()) {   // polite: a non-admin never disturbs a model in use
                bool busy_other = false;
                for (const auto& s : m->loaded_public().items()) {
                    if (s["model"].str() != mid && s["managed"].truthy() && s["generating"].int_or(0) > 0) busy_other = true;
                }
                if (busy_other) return ok(Json::object({{"model", Json()}, {"tried", tried}, {"note", "Another model is in use; nothing was changed."}}));
            }
            std::optional<std::string> failure;
            if (auto no = env->svc->check_before_start("load", Json::object({{"model", mid}, {"user", me.id}}))) failure = no->message;
            if (!failure) {
                std::stop_source timer_stop;
                std::jthread timer([&timer_stop](std::stop_token s) {
                    std::mutex mu;
                    std::condition_variable_any cv;
                    std::unique_lock l(mu);
                    if (!cv.wait_for(l, s, std::chrono::seconds(900), [] { return false; }) && !s.stop_requested()) timer_stop.request_stop();
                });
                app::StreamOptions so;
                so.user = me.id;
                auto lease = m->acquire(mid, so, timer_stop.get_token());
                timer.request_stop();
                if (!lease) failure = timer_stop.stop_requested() ? std::string() : lease.error().message;
            }
            if (failure) {
                tried.push_back(Json::object({{"model", mid}, {"error", py_head(*failure, 300)}}));
                env->tools->event("fallback", mid, Json::object({{"error", py_head(*failure, 200)}}));
                continue;
            }
            return ok(Json::object({{"model", mid}, {"tried", tried}, {"fell_back", mid != primary}}));
        }
        return ok(Json::object({{"model", Json()}, {"tried", tried}, {"note", "No model in the fallback chain could be loaded."}}));
    });

    // ---------------------------------------------------------------------------------------- benchmark
    add(POST, "/api/modelsx/bench", [env](app::Context& ctx) -> HandlerResult {
        auto body = body_json(ctx);
        if (!body) return std::unexpected(body.error());
        auto mid = known(*env, (*body)["model"].truthy() ? (*body)["model"] : Json(""));
        if (!mid) return std::unexpected(mid.error());
        Json entry = Json::object();
        if (auto m = env->mgr()) {
            if (auto e = m->model_entry(*mid)) entry = *e;
        }
        std::optional<std::string> quant;
        if (entry["quant"].truthy()) quant = py_str(entry["quant"]);
        else if (entry["bits"].truthy()) quant = py_str(entry["bits"]) + "bit";
        auto job = env->bench->start(*mid, ctx.me().id, quant);
        if (!job) return err(409, job.error().message);
        return ok(*job);
    });

    add(GET, "/api/modelsx/bench", [env](app::Context& ctx) -> HandlerResult {
        auto q = ctx.query("model");
        auto hist = env->bench->history(q ? std::optional<std::string>(std::string(*q)) : std::nullopt, 50);
        if (!hist) return err_of(hist.error());
        auto table = env->bench->table();
        if (!table) return err_of(table.error());
        Json prompts = Json::object();
        for (const auto& [k, v] : kBenchPrompts) prompts.set(k, Json(static_cast<long long>(v)));
        return ok(Json::object({{"job", env->bench->job()}, {"history", *hist}, {"table", *table}, {"prompts", prompts}}));
    });

    add(POST, "/api/modelsx/bench/cancel", [env](app::Context&) -> HandlerResult { return ok(Json::object({{"ok", env->bench->cancel()}})); });

    // ---------------------------------------------------------------------------------------- arena
    add(GET, "/api/modelsx/arena/pool", [env](app::Context& ctx) -> HandlerResult {
        auto items = list_models(*env);
        if (!items) return std::unexpected(items.error());
        const Json chat = chat_models(*items);
        const auto avail = ids_of(chat);
        Json pool = Json::array();
        for (const auto& m : saved_pool(*env, ctx.me().id).items()) {
            if (m.is_string() && avail.contains(m.str())) pool.push_back(m);
        }
        Json av = Json::array();
        for (const auto& x : chat.items()) av.push_back(Json::object({{"id", x["id"]}, {"label", x["label"].truthy() ? x["label"] : x["id"]}}));
        return ok(Json::object({{"pool", pool}, {"available", av}}));
    });

    add(PUT, "/api/modelsx/arena/pool", [env](app::Context& ctx) -> HandlerResult {
        auto body = body_json(ctx);
        if (!body) return std::unexpected(body.error());
        const Json& pool = (*body)["pool"];
        if (!pool.is_array() || pool.size() > 32 ||
            !std::ranges::all_of(pool.items(), [](const Json& x) { return x.is_string() && py_len(x.str()) < 300; }))
            return err(400, "pool must be a list of model ids");
        auto items = list_models(*env);
        if (!items) return std::unexpected(items.error());
        const auto avail = ids_of(chat_models(*items));
        std::set<std::string> kept;
        for (const auto& m : pool.items()) {
            if (avail.contains(m.str())) kept.insert(m.str());
        }
        Json out = Json::array();
        for (const auto& m : kept) out.push_back(Json(m));
        if (auto s = db::kv_set(env->db(), pool_key(ctx.me().id), out); !s) return err_of(s.error());
        return ok(Json::object({{"pool", out}}));
    });

    add(POST, "/api/modelsx/arena/battles", [env](app::Context& ctx) -> HandlerResult {
        auto body = body_json(ctx, 200'000);
        if (!body) return std::unexpected(body.error());
        const Json& prompt = (*body)["prompt"];
        if (!prompt.is_string() || text::trim(prompt.str()).empty() || py_len(prompt.str()) > 20000)
            return err(400, "prompt is required (at most 20,000 characters)");
        const app::Principal me = ctx.me();
        if (env->svc->config().is_server()) {
            if (auto q = feat_apicompat::account_quota(ctx, me); !q) return std::unexpected(q.error());
        }
        auto items = list_models(*env);
        if (!items) return std::unexpected(items.error());
        const auto avail = ids_of(chat_models(*items));
        std::vector<std::string> pool;
        for (const auto& m : saved_pool(*env, me.id).items()) {
            if (m.is_string() && avail.contains(m.str())) pool.push_back(m.str());
        }
        if (pool.size() < 2) return err(400, "Pick at least two models for the arena pool first.");
        auto pair = pick_pair(pool);
        if (!pair) return err(400, pair.error().message);
        const auto [left, right] = *pair;
        const std::string bid = ids::token_hex(8);
        if (auto r = env->db().insert("mx_arena", {{"id", db::Value(bid)},
                                                   {"user_id", db::Value(me.id)},
                                                   {"ts", db::Value(env->now())},
                                                   {"prompt", db::Value(prompt.str())},
                                                   {"model_left", db::Value(left)},
                                                   {"model_right", db::Value(right)}});
            !r)
            return err_of(r.error());
        (void)env->db().execute(
            "DELETE FROM mx_arena WHERE user_id = ? AND id NOT IN (SELECT id FROM mx_arena WHERE user_id = ? ORDER BY ts DESC LIMIT ?)",
            {db::Value(me.id), db::Value(me.id), db::Value(kArenaKeep)});
        const Json& mt = (*body)["max_tokens"];
        const auto mtv = mt.truthy() ? py_int(mt) : std::optional<std::int64_t>(1024);
        if (!mtv) return err(500, "Internal Server Error");
        const std::int64_t max_tokens = std::clamp<std::int64_t>(*mtv, 16, 4096);
        auto mgr = env->mgr();
        auto run = std::make_unique<ArenaRun>(bid);
        const std::string ptext = prompt.str();
        run->start([env, mgr, me, bid, left, right, ptext, max_tokens](ArenaQueue& q, std::stop_token stop) {
            auto emit = [&](Json e) { (void)q.push(std::move(e)); };
            emit(Json::object({{"type", "battle"}, {"id", bid}}));
            for (const auto& [side, model] : {std::pair<std::string, std::string>{"left", left}, {"right", right}}) {
                emit(Json::object({{"type", "side_start"}, {"side", side}}));
                std::string textv;
                Json stats = Json::object();
                std::optional<app::GenerationStats> full;
                app::ChatRequest rq;
                rq.messages = jarr({Json::object({{"role", "user"}, {"content", ptext}})});
                rq.params = Json::object({{"max_tokens", static_cast<long long>(max_tokens)}});
                app::StreamOptions so;
                so.user = me.id;
                const std::string sd = side;
                so.on_wait = [&](const Json&) { emit(Json::object({{"type", "wait"}, {"side", sd}})); };
                mgr->stream(model, rq, so, [&](const app::ProviderEvent& ev) {
                    using K = app::ProviderEvent::Kind;
                    if (ev.kind == K::text) {
                        textv += ev.text;
                        emit(Json::object({{"type", "text"}, {"side", sd}, {"text", ev.text}}));
                    } else if (ev.kind == K::error) {
                        emit(Json::object({{"type", "error"}, {"side", sd}, {"message", py_head(scrub(ev.text, {left, right}), 300)}}));
                    } else if (ev.kind == K::done) {
                        full = ev.stats;
                        const Json sj = ev.stats.to_json();
                        stats = Json::object({{"output_tokens", sj["output_tokens"]}, {"tps", sj["tps"]}});
                    }
                    return !stop.stop_requested();
                }, stop);
                (void)env->db().execute(std::format("UPDATE mx_arena SET answer_{} = ? WHERE id = ?", sd),
                                        {db::Value(py_head(textv, 100'000)), db::Value(bid)});
                app::GenerationStats used;
                if (full) used = *full;
                else {
                    used.prompt_tokens = std::max<std::int64_t>(1, static_cast<std::int64_t>(py_len(ptext) / 4));
                    used.output_tokens = static_cast<std::int64_t>(py_len(textv) / 4);
                    used.finish_reason = "aborted";
                }
                feat_apicompat::v1_record(*env->svc, me, model, used, 0);
                if (stop.stop_requested()) return;
                emit(Json::object({{"type", "side_done"}, {"side", sd}, {"stats", stats}}));
            }
            emit(Json::object({{"type", "done"}, {"id", bid}}));
        });
        return app::Reply(app::StreamReply{std::move(run), {{"Cache-Control", "no-store"}}, false});
    }, app::RouteOptions{.stream = true});

    add(GET, "/api/modelsx/arena/battles", [env](app::Context& ctx) -> HandlerResult {
        auto limit = query_int_or(ctx, "limit", 50);
        if (!limit) return std::unexpected(limit.error());
        auto rows = env->db().query("SELECT * FROM mx_arena WHERE user_id = ? ORDER BY ts DESC LIMIT ?",
                                    {db::Value(std::string(ctx.me().id)), db::Value(std::clamp<std::int64_t>(*limit, 1, 200))});
        if (!rows) return err_of(rows.error());
        Json out = Json::array();
        for (const auto& r : *rows) out.push_back(public_battle(r));
        return ok(Json::object({{"battles", out}}));
    });

    add(GET, "/api/modelsx/arena/battles/{bid}", [env](app::Context& ctx) -> HandlerResult {
        auto r = battle(*env, ctx, ctx.path_param("bid"));
        if (!r) return std::unexpected(r.error());
        return ok(public_battle(*r));
    });

    add(POST, "/api/modelsx/arena/battles/{bid}/vote", [env](app::Context& ctx) -> HandlerResult {
        auto body = body_json(ctx);
        if (!body) return std::unexpected(body.error());
        const std::string bid(ctx.path_param("bid"));
        auto r = battle(*env, ctx, bid);
        if (!r) return std::unexpected(r.error());
        const Json& v = (*body)["vote"];
        if (!v.is_string() || std::ranges::find(kVotes, v.str()) == std::end(kVotes)) return err(400, "vote must be left, right, tie or bad");
        if (r->truthy("vote")) return err(409, "This battle already has a vote.");
        if (!r->truthy("answer_left") && !r->truthy("answer_right")) return err(409, "The battle has not finished.");
        if (auto u = env->db().execute("UPDATE mx_arena SET vote = ?, voted_ts = ? WHERE id = ? AND user_id = ?",
                                       {db::Value(v.str()), db::Value(env->now()), db::Value(bid), db::Value(std::string(ctx.me().id))});
            !u)
            return err_of(u.error());
        Json out = public_battle(*r);
        out.set("vote", v);
        out.find_mutable("left")->set("model", Json(std::string(r->text_or("model_left", ""))));
        out.find_mutable("right")->set("model", Json(std::string(r->text_or("model_right", ""))));
        return ok(std::move(out));
    });

    add(DEL, "/api/modelsx/arena/battles/{bid}", [env](app::Context& ctx) -> HandlerResult {
        const std::string bid(ctx.path_param("bid"));
        auto r = battle(*env, ctx, bid);
        if (!r) return std::unexpected(r.error());
        (void)env->db().execute("DELETE FROM mx_arena WHERE id = ? AND user_id = ?", {db::Value(bid), db::Value(std::string(ctx.me().id))});
        return ok(Json::object({{"ok", true}}));
    });

    add(GET, "/api/modelsx/arena/leaderboard", [env](app::Context& ctx) -> HandlerResult {
        auto rows = env->db().query("SELECT model_left AS left, model_right AS right, vote FROM mx_arena "
                                    "WHERE user_id = ? AND vote IS NOT NULL ORDER BY voted_ts",
                                    {db::Value(std::string(ctx.me().id))});
        if (!rows) return err_of(rows.error());
        std::vector<Battle> bs;
        for (const auto& r : *rows) {
            auto t = [&](std::string_view k) { return r.is_null(k) ? std::optional<std::string>() : std::optional<std::string>(std::string(r.text_or(k, ""))); };
            bs.push_back(Battle{t("left"), t("right"), t("vote")});
        }
        return ok(Json::object({{"leaderboard", elo_table(bs)}, {"votes", static_cast<long long>(rows->size())}}));
    });

    // ---------------------------------------------------------------------------------------- notes
    add(GET, "/api/modelsx/notes", [env](app::Context& ctx) -> HandlerResult {
        auto rows = env->db().query("SELECT model, favorite, tags, note, alias, updated FROM mx_notes WHERE user_id = ?",
                                    {db::Value(std::string(ctx.me().id))});
        if (!rows) return err_of(rows.error());
        Json out = Json::array();
        for (const auto& r : *rows) {
            auto j = db::to_json(r);
            if (!j) continue;
            auto tags = Json::parse(r.is_null("tags") || r.text_or("tags", "").empty() ? std::string_view("[]") : r.text_or("tags", "[]"));
            j->set("tags", tags ? *tags : Json::array());
            j->set("favorite", Json(r.truthy("favorite")));
            out.push_back(std::move(*j));
        }
        return ok(Json::object({{"notes", out}}));
    });

    add(PUT, "/api/modelsx/notes", [env](app::Context& ctx) -> HandlerResult {
        auto body = body_json(ctx);
        if (!body) return std::unexpected(body.error());
        const Json& model = (*body)["model"];
        if (!model.is_string() || model.str().empty() || py_len(model.str()) > 300) return err(400, "model is required");
        const Json tags = (*body)["tags"].truthy() ? (*body)["tags"] : Json::array();
        if (!tags.is_array() || tags.size() > 20 ||
            !std::ranges::all_of(tags.items(), [](const Json& t) { return t.is_string() && !t.str().empty() && py_len(t.str()) <= 40; }))
            return err(400, "tags must be up to 20 short strings");
        const std::string note = (*body)["note"].truthy() ? py_str((*body)["note"]) : std::string();
        const std::string alias = (*body)["alias"].truthy() ? py_str((*body)["alias"]) : std::string();
        if (py_len(note) > 4000 || py_len(alias) > 80) return err(400, "note or alias is too long");
        const std::string uid(ctx.me().id);
        const bool fav = (*body)["favorite"].truthy();
        if (!(fav || tags.size() != 0 || !note.empty() || !alias.empty())) {
            (void)env->db().execute("DELETE FROM mx_notes WHERE user_id = ? AND model = ?", {db::Value(uid), db::Value(model.str())});
            return ok(Json::object({{"ok", true}, {"removed", true}}));
        }
        std::set<std::string> uniq;
        for (const auto& t : tags.items()) uniq.insert(std::string(text::trim(t.str())));
        Json tl = Json::array();
        for (const auto& t : uniq) tl.push_back(Json(t));
        if (auto r = env->db().execute(
                "INSERT INTO mx_notes (user_id, model, favorite, tags, note, alias, updated) VALUES (?,?,?,?,?,?,?) "
                "ON CONFLICT(user_id, model) DO UPDATE SET favorite=excluded.favorite, tags=excluded.tags, "
                "note=excluded.note, alias=excluded.alias, updated=excluded.updated",
                {db::Value(uid), db::Value(model.str()), db::Value(fav ? 1 : 0), db::Value(python_json_dumps(tl)), db::Value(note),
                 db::Value(alias), db::Value(env->now())});
            !r)
            return err_of(r.error());
        return ok(Json::object({{"ok", true}}));
    });

    // ---------------------------------------------------------------------------------------- disk / updates / import
    add(GET, "/api/modelsx/disk", [env](app::Context& ctx) -> HandlerResult {
        auto days = query_int_or(ctx, "days", 30);
        if (!days) return std::unexpected(days.error());
        auto local = env->local();
        if (!local || !local->library) return no_library();
        Json entries = local->library->scan(0);
        if (auto p = env->presets()) {
            for (const auto& s : p->llama_sections()) {
                if (!(s.starts_with("ollama/") || s.starts_with("lmstudio/"))) continue;
                const auto kv = p->get(s);
                const auto* model = lm::kv_find(kv, "model");
                if (model == nullptr || model->empty()) continue;
                std::int64_t size = 0;
                for (const auto& part : gguf_parts(*model)) size += file_size(part.string());
                entries.push_back(Json::object({{"name", s},
                                                {"repo", s},
                                                {"type", "gguf"},
                                                {"size", static_cast<long long>(size)},
                                                {"root", stdfs::path(*model).parent_path().string()},
                                                {"path", *model},
                                                {"external", true}}));
            }
        }
        return ok(disk_report(entries, last_used(*env), env->now(), std::clamp<std::int64_t>(*days, 1, 3650)));
    });

    add(GET, "/api/modelsx/updates", [env](app::Context&) -> HandlerResult {
        auto local = env->local();
        if (!local || !local->library || !local->hub) return no_library();
        std::vector<std::pair<std::string, std::string>> repos;
        for (const auto& e : local->library->scan().items()) {
            const std::string repo(e["repo"].string_or(""));
            if (!e["revision"].truthy() || repo.find('/') == std::string::npos || repo.starts_with("local/")) continue;
            if (std::ranges::none_of(repos, [&](const auto& p) { return p.first == repo; })) repos.emplace_back(repo, py_str(e["revision"]));
        }
        if (repos.size() > 60) repos.resize(60);
        std::vector<Json> res(repos.size());
        auto one = [&](std::size_t i) {
            const auto& [repo, revision] = repos[i];
            const auto slash = repo.find('/');
            auto word = [](std::string_view s) {
                return !s.empty() && std::ranges::all_of(s, [](char c) {
                    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '.' || c == '-' ||
                           static_cast<unsigned char>(c) >= 0x80;
                });
            };
            if (slash == std::string::npos || !word(std::string_view(repo).substr(0, slash)) || !word(std::string_view(repo).substr(slash + 1))) {
                res[i] = Json::object({{"repo", repo}, {"error", "invalid repo id"}});
                return;
            }
            auto info = local->hub->info(repo);
            if (!info) {
                const int s = info.error().status;
                res[i] = Json::object({{"repo", repo}, {"local", revision}, {"error", s >= 400 ? std::format("HTTP {}", s) : info.error().code}});
                return;
            }
            const Json sha = (*info)["sha"];
            res[i] = Json::object({{"repo", repo}, {"local", revision}, {"upstream", sha}, {"update", sha.truthy() && sha.str() != revision}});
        };
        {
            std::atomic<std::size_t> next{0};
            std::vector<std::jthread> pool;
            for (int t = 0; t < 4; ++t) {
                pool.emplace_back([&] {
                    for (std::size_t i = next.fetch_add(1); i < repos.size(); i = next.fetch_add(1)) one(i);
                });
            }
        }
        Json out = Json::array();
        for (auto& r : res) out.push_back(std::move(r));
        return ok(Json::object({{"repos", out}, {"checked", env->now()}}));
    });

    add(GET, "/api/modelsx/import", [env](app::Context&) -> HandlerResult {
        return ok(Json::object({{"items", external_items(*env)}, {"roots", roots_json(*env)}}));
    });

    add(POST, "/api/modelsx/import", [env](app::Context& ctx) -> HandlerResult {
        auto body = body_json(ctx);
        if (!body) return std::unexpected(body.error());
        const Json path = (*body)["path"];
        const Json items = external_items(*env);
        const Json* it = nullptr;
        for (const auto& x : items.items()) {
            if (x["path"] == path) {
                it = &x;
                break;
            }
        }
        if (it == nullptr) return err(404, "Not a detected Ollama or LM Studio GGUF file.");
        const std::string section = (*it)["section"].str();
        if ((*it)["imported"].truthy()) return ok(Json::object({{"ok", true}, {"section", section}, {"already", true}}));
        auto p = env->presets();
        if (!p) return no_presets();
        lm::KeyValues values{{"model", (*it)["path"].str()}};
        if ((*it)["mmproj"].truthy()) values.emplace_back("mmproj", (*it)["mmproj"].str());
        const std::string source = (*it)["source"].str();
        if (auto r = p->ensure(section, values, std::format("Imported by reference from {} (files are not copied or changed).", source)); !r)
            return err_of(r.error());
        (void)list_models(*env, true);
        env->tools->event("import", "llamacpp::" + section, Json::object({{"source", source}}));
        return ok(Json::object({{"ok", true}, {"section", section}, {"model", "llamacpp::" + section}}));
    });

    // ---------------------------------------------------------------------------------------- chat templates
    add(GET, "/api/modelsx/template", [env](app::Context& ctx) -> HandlerResult {
        auto model = required_query(ctx, "model");
        if (!model) return std::unexpected(model.error());
        auto mid = known(*env, Json(*model));
        if (!mid) return std::unexpected(mid.error());
        return ok(template_of(*env, *mid));
    });

    add(POST, "/api/modelsx/template/render", [env](app::Context& ctx) -> HandlerResult {
        if (env->svc->config().is_server() && !ctx.me().is_admin()) return err(403, "Only an administrator can render templates.");
        auto body = body_json(ctx, 400'000);
        if (!body) return std::unexpected(body.error());
        Json tpl = (*body)["template"];
        if (!tpl.truthy()) {
            auto mid = known(*env, (*body)["model"].truthy() ? (*body)["model"] : Json(""));
            if (!mid) return std::unexpected(mid.error());
            const Json t = template_of(*env, *mid);
            tpl = t["override_kind"].is_string() && t["override_kind"].str() == "file" ? t["override"] : t["template"];
        }
        const Json msgs = body->contains("messages") ? (*body)["messages"] : Json();
        if (!msgs.is_null()) {
            const bool good = msgs.is_array() && msgs.size() <= 50 && std::ranges::all_of(msgs.items(), [](const Json& m) {
                if (!m.is_object()) return false;
                const Json& role = m["role"];
                const bool role_ok = role.is_string() && (role.str() == "system" || role.str() == "user" || role.str() == "assistant" || role.str() == "tool");
                const Json* c = m.find("content");
                return role_ok && (c == nullptr || c->is_string());
            });
            if (!good) return err(400, "messages must be a list of {role, content}");
        }
        RenderRequest rq;
        rq.template_text = tpl.truthy() ? py_str(tpl) : std::string();
        rq.messages = msgs;
        const Json* agp = body->find("add_generation_prompt");
        rq.add_generation_prompt = !(agp != nullptr && agp->is_bool() && !agp->bool_or(true));
        auto text = render_template(env->svc->helpers(), rq, env->opts.template_program);
        if (!text) return err(400, text.error().message);
        return ok(Json::object({{"text", *text}}));
    });

    add(PUT, "/api/modelsx/template/override", [env](app::Context& ctx) -> HandlerResult {
        auto body = body_json(ctx, 400'000);
        if (!body) return std::unexpected(body.error());
        auto mid = known(*env, (*body)["model"].truthy() ? (*body)["model"] : Json(""));
        if (!mid) return std::unexpected(mid.error());
        if (!mid->starts_with("llamacpp::")) return err(400, "Overriding the template is available for llama.cpp models only.");
        auto p = env->presets();
        if (!p) return no_presets();
        const std::string section = section_of(*mid);
        Status up;
        if ((*body)["clear"].truthy()) {
            up = p->update(section, Json::object({{"chat-template-file", ""}, {"chat-template", ""}}));
        } else if ((*body)["builtin"].truthy()) {
            const std::string b = py_str((*body)["builtin"]);
            const bool good = !b.empty() && b.size() <= 40 && std::ranges::all_of(b, [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '.' || c == '-';
            });
            if (!good) return err(400, "builtin must be a template name such as chatml");
            up = p->update(section, Json::object({{"chat-template", b}, {"chat-template-file", ""}}));
        } else {
            const Json& tpl = (*body)["template"];
            if (!tpl.is_string() || text::trim(tpl.str()).empty()) return err(400, "template is required");
            RenderRequest rq;
            rq.template_text = tpl.str();
            if (auto r = render_template(env->svc->helpers(), rq, env->opts.template_program); !r) return err(400, r.error().message);
            const stdfs::path d = stdfs::path(env->svc->paths().data) / "templates";
            if (auto s = fs::create_directories(d, 0700); !s) return err_of(s.error());
            std::string fname;
            bool run = false;
            for (char c : section) {
                const bool keep = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '.' || c == '-';
                if (keep) {
                    fname += c;
                    run = false;
                } else if (!run) {
                    fname += '_';
                    run = true;
                }
            }
            const stdfs::path f = d / (py_head(fname, 100) + ".jinja");
            if (auto s = fs::write_file_atomic(f, tpl.str(), 0644); !s) return err_of(s.error());
            up = p->update(section, Json::object({{"chat-template-file", f.string()}, {"chat-template", ""}, {"jinja", "1"}}));
        }
        if (!up) return err_of(up.error());
        if (auto m = env->mgr(); m && m->meta()) m->meta()->invalidate(*mid);
        (void)list_models(*env, true);
        Json out = template_of(*env, *mid);
        out.set("reload_needed", Json(in_slots(*env, *mid)));
        return ok(std::move(out));
    });

    // ---------------------------------------------------------------------------------------- LoRA
    add(GET, "/api/modelsx/lora", [env](app::Context& ctx) -> HandlerResult {
        Json out = Json::object({{"folder", env->svc->paths().lora}, {"files", lora_files(*env)}});
        if (auto q = ctx.query("model"); q && !q->empty()) {
            auto mid = known(*env, Json(std::string(*q)));
            if (!mid) return std::unexpected(mid.error());
            out.set("model", Json(*mid));
            out.set("attached", mid->starts_with("llamacpp::") ? attached(preset_json(*env, section_of(*mid))) : Json::array());
        }
        return ok(std::move(out));
    });

    add(PUT, "/api/modelsx/lora", [env](app::Context& ctx) -> HandlerResult {
        auto body = body_json(ctx);
        if (!body) return std::unexpected(body.error());
        auto mid = known(*env, (*body)["model"].truthy() ? (*body)["model"] : Json(""));
        if (!mid) return std::unexpected(mid.error());
        if (!mid->starts_with("llamacpp::")) return err(400, "LoRA adapters are attached to llama.cpp models here.");
        const Json& ads = (*body)["adapters"];
        if (!ads.is_array() || ads.size() > 8) return err(400, "adapters must be a list of at most 8");
        std::set<std::string> have;
        for (const auto& f : lora_files(*env).items()) have.insert(f["file"].str());
        std::vector<std::string> parts;
        for (const auto& a : ads.items()) {
            const Json f = a.is_object() ? a["file"] : Json();
            if (!f.is_string() || !have.contains(f.str())) return err(400, "Not a file in the LoRA folder: " + py_head(py_str(f), 80));
            const auto scale = a.contains("scale") ? py_float(a["scale"]) : std::optional<double>(1.0);
            if (!scale) return err(400, "scale must be a number");
            if (!(-4 <= *scale && *scale <= 4)) return err(400, "scale must be between -4 and 4");
            parts.push_back(std::format("{}:{:g}", (stdfs::path(env->svc->paths().lora) / f.str()).string(), *scale));
        }
        auto p = env->presets();
        if (!p) return no_presets();
        if (auto s = p->update(section_of(*mid), Json::object({{"lora", ""}, {"lora-scaled", text::join(parts, ",")}})); !s) return err_of(s.error());
        env->tools->clear_estimates();
        (void)list_models(*env, true);
        return ok(Json::object({{"model", *mid},
                                {"attached", attached(preset_json(*env, section_of(*mid)))},
                                {"reload_needed", in_slots(*env, *mid)}}));
    });

    return st;
}

}   // namespace astrala::feat_modelsx
