// Ports server.py "models and providers" routes: /api/models, _no_locations, _wanted_model, _context_arg,
// /api/models/load, /unload, /sleep, /loaded, /info (+ _model_info_payload), PUT /api/models/context,
// /api/models/delete, /api/providers (GET, POST, PUT {pid}, DELETE {pid}).
#include "routes.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <thread>

#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "astrala/feat_providers/pool.hpp"
#include "internal.hpp"

namespace astrala::feat_providers {
namespace {

using app::Context;
using app::HandlerResult;
using app::HttpError;
using app::JsonReply;

constexpr std::size_t kOllamaMetaRefresh = 24;   // [:24] of the Ollama ids refreshed per /api/models

Json arr(std::initializer_list<std::string_view> items) {
    Json a = Json::array();
    for (const auto i : items) a.push_back(std::string(i));
    return a;
}

Json one(Json item) {
    Json a = Json::array();
    a.push_back(std::move(item));
    return a;
}

HandlerResult ok(Json body) { return app::Reply(JsonReply{std::move(body), 200, {}}); }
std::unexpected<HttpError> err(int status, std::string message) { return std::unexpected(app::http_error(status, std::move(message))); }
std::unexpected<HttpError> err(const Error& e) { return std::unexpected(app::to_http_error(e)); }

bool location_key(std::string_view k) {
    return k == "path" || k == "file" || k == "folder" || k == "url" || k == "base_url" || k == "mmproj" || k == "pid";
}

}   // namespace

Json no_locations(const Json& value) {
    if (value.is_array()) {
        Json out = Json::array();
        for (const auto& v : value.items()) out.push_back(no_locations(v));
        return out;
    }
    if (!value.is_object()) return value;
    Json out = Json::object();
    for (const auto& [k, v] : value.members()) {
        if (location_key(k)) continue;
        if (k != "id" && k != "name" && k != "label" && k != "model" && v.is_string()) {
            const std::string_view s(v.str());
            if (s.starts_with("/") || s.starts_with("~/") || s.starts_with("http://") || s.starts_with("https://")) continue;
        }
        out.set(k, (v.is_object() || v.is_array()) ? no_locations(v) : v);
    }
    return out;
}

namespace {

struct Env {
    std::shared_ptr<ProviderManager> mgr;
    std::shared_ptr<ModelMeta> meta;
    app::Services* svc = nullptr;
};

std::expected<std::string, HttpError> wanted_model(Env& e, const Json& body) {
    const Json& raw = body["model"].truthy() ? body["model"] : body["repo"];
    std::string wanted = raw.is_string() ? std::string(text_strip(raw.str())) : std::string();
    if (wanted.empty()) return err(400, "model is required");
    if (wanted.find("::") == std::string::npos) {
        (void)e.mgr->list_models(false, {});
        std::string r = e.mgr->resolve(wanted);
        if (r.empty()) r = (e.mgr->presets() != nullptr && e.mgr->presets()->has(wanted) ? "llamacpp::" : "mlx::") + wanted;
        wanted = std::move(r);
    }
    return wanted;
}

// int(value) for what JSON can carry: bool, int, float (truncated), str of an integer (whitespace allowed).
std::optional<std::int64_t> py_int(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_int()) return v.int_or(0);
    if (v.is_number()) {
        const double d = v.double_or(0);
        if (!std::isfinite(d) || std::fabs(d) > 9.0e18) return std::nullopt;
        return static_cast<std::int64_t>(std::trunc(d));
    }
    if (v.is_string()) {
        std::string s(text_strip(v.str()));
        std::erase(s, '_');   // int("1_000") == 1000 (approximation: Python also rejects misplaced underscores)
        std::string_view sv(s);
        if (!sv.empty() && sv.front() == '+') sv.remove_prefix(1);
        std::int64_t n = 0;
        if (sv.empty() || std::from_chars(sv.data(), sv.data() + sv.size(), n).ptr != sv.data() + sv.size()) return std::nullopt;
        return n;
    }
    return std::nullopt;
}

std::expected<std::optional<std::int64_t>, HttpError> context_arg(Env& e, std::string_view mid, const Json& value) {
    if (value.is_null() || (value.is_string() && (value.str().empty() || value.str() == "0")) ||
        (value.is_number() && !value.is_bool() && value.double_or(1) == 0) || (value.is_bool() && !value.bool_or(true)))
        return std::nullopt;
    const auto n = py_int(value);
    if (!n) return err(400, "context must be a number of tokens");
    auto [clamped, problem] = clamp_context(*n, e.meta->info(mid));
    if (problem) {
        std::string head = problem->substr(0, problem->find("; using"));
        while (!head.empty() && head.back() == '.') head.pop_back();
        return err(400, head + ". Nothing was changed.");
    }
    return clamped;
}

Json model_info_payload(Env& e, const std::string& mid, std::optional<std::string_view> chat_id, std::string_view uid) {
    (void)e.meta->refresh(mid);
    std::optional<std::int64_t> override_;
    if (chat_id && !chat_id->empty() && chat_id->size() <= 64 &&
        std::ranges::all_of(*chat_id, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-'; })) {
        auto row = uid.empty() ? e.svc->db().one("SELECT transcript, user_id FROM sessions WHERE id=?", {std::string(*chat_id)})
                               : e.svc->db().one("SELECT transcript, user_id FROM sessions WHERE id=? AND user_id=?",
                                                 {std::string(*chat_id), std::string(uid)});
        if (row && *row) {
            const auto transcript = (**row).get_text("transcript");
            if (auto chat = transcript ? Json::parse(*transcript) : Result<Json>(Json()); chat && chat->is_object()) {
                const Json& m = (*chat)["model"];
                if (m.is_null() || (m.is_string() && m.str() == mid)) {
                    const Json& c = (*chat)["context"];
                    if (c.truthy() && c.is_number()) override_ = c.int_or(0);
                }
            }
        }
    }
    return Json::object({{"model", mid}, {"capabilities", e.meta->public_info(mid)}, {"context", e.meta->context_payload(mid, override_)},
                         {"unload_after", e.mgr->unload_after(mid)}, {"state", e.mgr->status(mid)["state"]}});
}

// `body: dict | None = None`: no body or JSON null is {}; anything else must be an object.
std::expected<Json, HttpError> optional_object(Context& ctx) {
    auto v = ctx.json_any();
    if (!v) {
        const Json& d = v.error().detail;
        if (v.error().status == 422 && d.is_array() && d.size() == 1 && d[0]["type"].string_or("") == "missing") return Json::object();
        return std::unexpected(v.error());
    }
    if (v->is_null()) return Json::object();
    if (!v->is_object()) {
        return std::unexpected(HttpError{422, one(Json::object({{"type", "dict_type"}, {"loc", arr({"body"})},
                                                                         {"msg", "Input should be a valid dictionary"}, {"input", *v}})),
                                         {}});
    }
    return std::move(*v);
}

std::string body_model(Env& e, const Json& body) {
    return body["model"].truthy() && body["model"].is_string() ? e.mgr->resolve(body["model"].str()) : std::string();
}

// PUT /api/chats/{id}/context (feature chats) needs _context_arg and _model_info_payload: provided as
// feat_chats::ModelContext.
class ModelContextImpl final : public feat_chats::ModelContext {
public:
    explicit ModelContextImpl(std::shared_ptr<Env> env) : env_(std::move(env)) {}
    std::expected<std::optional<std::int64_t>, HttpError> context_arg(std::string_view model_id, const Json& value) override {
        return feat_providers::context_arg(*env_, model_id, value);
    }
    std::expected<Json, HttpError> info_payload(const Context& ctx, std::string_view model_id, std::string_view chat_id) override {
        const std::string mid(model_id);
        if (!env_->mgr->provider(split_id(mid).first)) return err(404, "No such model");
        return model_info_payload(*env_, mid, chat_id.empty() ? std::nullopt : std::optional<std::string_view>(chat_id), ctx.uid());
    }

private:
    std::shared_ptr<Env> env_;
};

}   // namespace

Status install_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<ProviderManager> mgr, std::shared_ptr<ModelMeta> meta) {
    auto env = std::make_shared<Env>(Env{std::move(mgr), std::move(meta), &svc});
    if (auto st = svc.provide<feat_chats::ModelContext>(std::make_shared<ModelContextImpl>(env)); !st) return st;

    if (auto st = routes.get("/api/models", [env](Context& ctx) -> HandlerResult {
            auto refresh = ctx.query_int("refresh");
            if (!refresh) return std::unexpected(refresh.error());
            auto listed = env->mgr->list_models(refresh->value_or(0) != 0, {});
            const Json items = listed ? *listed : Json::array();
            std::vector<std::string> remote;
            for (const auto& m : items.items())
                if (m["provider_kind"].string_or("") == "ollama" && remote.size() < kOllamaMetaRefresh) remote.push_back(m["id"].str());
            if (!remote.empty()) {   // Ollama only tells capabilities per model
                std::vector<std::jthread> threads;
                for (const auto& id : remote) threads.emplace_back([env, id] { (void)env->meta->refresh(id); });
            }
            Json out = Json::array();
            for (const auto& m : items.items()) {
                const Json caps = env->meta->public_info(m["id"].str());
                Json item = m;
                item.set("capabilities", caps);
                if (m["provider_kind"].string_or("") == "ollama" && caps["vision"].is_bool()) item.set("vision", caps["vision"]);
                item.set("context_max", caps["context_max"]);
                item.set("context", m["context"].truthy() ? m["context"] : caps["context_default"]);
                out.push_back(std::move(item));
            }
            Json providers = env->mgr->provider_list();
            Json loaded = env->mgr->loaded_public();
            const app::Principal* me = ctx.principal();
            if (env->svc->config().is_server() && !(me != nullptr && me->is_admin())) {
                out = no_locations(out);
                providers = no_locations(providers);
                loaded = no_locations(loaded);
            }
            const std::string active = env->mgr->active();
            return ok(Json::object({{"models", std::move(out)}, {"current", active.empty() ? Json() : Json(active)},
                                    {"default", env->mgr->default_model()}, {"providers", std::move(providers)},
                                    {"loaded", std::move(loaded)}}));
        }); !st) return st;

    if (auto st = routes.post("/api/models/load", [env](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto wanted = wanted_model(*env, *body);
            if (!wanted) return std::unexpected(wanted.error());
            auto ctxn = context_arg(*env, *wanted, (*body)["context"]);
            if (!ctxn) return std::unexpected(ctxn.error());
            const app::Principal& me = ctx.me();
            const bool polite = (*body)["polite"].truthy() || !me.is_admin();
            if (auto st = env->mgr->load(*wanted, *ctxn, me.id, polite); !st) return err(400, st.error().message);
            return ok(Json::object({{"ok", true}, {"model", *wanted}}));
        }); !st) return st;

    if (auto st = routes.post("/api/models/unload", [env](Context& ctx) -> HandlerResult {
            auto b = optional_object(ctx);
            if (!b) return std::unexpected(b.error());
            const Json body = std::move(*b);
            const bool named = body["model"].truthy();
            const std::string target = named ? body_model(*env, body) : std::string();
            if (named && target.empty()) return ok(Json::object({{"ok", true}, {"unloaded", env->mgr->unload("", "manual")}}));
            return ok(Json::object({{"ok", true}, {"unloaded", env->mgr->unload(target, "manual")}}));
        }); !st) return st;

    if (auto st = routes.post("/api/models/sleep", [env](Context& ctx) -> HandlerResult {
            auto b = optional_object(ctx);
            if (!b) return std::unexpected(b.error());
            const Json body = std::move(*b);
            const std::string target = body["model"].truthy() ? body_model(*env, body) : std::string();
            return ok(Json::object({{"ok", env->mgr->sleep(target)}}));
        }); !st) return st;

    if (auto st = routes.get("/api/models/loaded", [env](Context&) -> HandlerResult { return ok(env->mgr->loaded_report()); }); !st)
        return st;

    if (auto st = routes.get("/api/models/info", [env](Context& ctx) -> HandlerResult {
            const auto model = ctx.query("model");
            if (!model) {
                return std::unexpected(HttpError{422, one(Json::object({{"type", "missing"}, {"loc", arr({"query", "model"})},
                                                                                 {"msg", "Field required"}, {"input", Json()}})),
                                                 {}});
            }
            std::string mid = env->mgr->resolve(*model);
            if (mid.empty()) mid = std::string(*model);
            if (!env->mgr->provider(split_id(mid).first.empty() ? mid : split_id(mid).first))
                return err(404, "No such model");
            return ok(model_info_payload(*env, mid, ctx.query("chat"), ctx.uid()));
        }); !st) return st;

    if (auto st = routes.put("/api/models/context", [env](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto mid = wanted_model(*env, *body);
            if (!mid) return std::unexpected(mid.error());
            auto n = context_arg(*env, *mid, (*body)["context"]);
            if (!n) return std::unexpected(n.error());
            const std::string key = mid->starts_with("llamacpp::") ? "ctx-size" : "astrala-context";
            if (auto* ps = env->mgr->presets()) {
                if (auto st = ps->update(section_for(*mid), {{key, *n ? std::to_string(**n) : std::string()}}); !st) return err(st.error());
            }
            env->mgr->invalidate_models();
            env->meta->invalidate(*mid);
            return ok(model_info_payload(*env, *mid, std::nullopt, ctx.uid()));
        }); !st) return st;

    if (auto st = routes.post("/api/models/delete", [env](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Json& kind = (*body)["type"];
            const Json name = (*body)["name"].truthy() ? (*body)["name"] : Json("");
            const bool kind_ok = kind.is_string() && (kind.str() == "gguf" || kind.str() == "mlx" || kind.str() == "embedding" ||
                                                      kind.str() == "stt" || kind.str() == "tts");
            if (!kind_ok || !((*body)["confirm"] == name) || (*body)["confirm"].kind() != name.kind() || !name.is_string())
                return err(400, "type, name and a matching confirm are required");
            auto library = env->svc->find<ModelLibrary>();
            if (!library) return err(503, "NOT IMPLEMENTED: deleting model files belongs to the local-models package.");
            for (const auto& row : env->mgr->loaded_public().items()) {
                const std::string mid(row["model"].string_or(""));
                if (split_id(mid).second == name.str()) (void)env->mgr->unload(mid, "manual");
            }
            auto r = library->delete_model(kind.str(), name.str());
            if (!r) return err(r.error());
            (void)env->mgr->list_models(true, {});
            Json out = Json::object({{"ok", true}});
            for (const auto& [k, v] : r->members()) out.set(k, v);
            return ok(std::move(out));
        }); !st) return st;

    if (auto st = routes.get("/api/providers", [env](Context& ctx) -> HandlerResult {
            auto detect = ctx.query_int("detect");
            if (!detect) return std::unexpected(detect.error());
            Json out = Json::object({{"providers", env->mgr->detect(detect->value_or(0) != 0)}});
            if (auto pool = env->mgr->provider("pool")) {
                if (const auto* p = dynamic_cast<const PoolProvider*>(pool.get())) out.set("pool", p->health({}));
            }
            return ok(std::move(out));
        }); !st) return st;

    if (auto st = routes.post("/api/providers", [env](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto r = env->mgr->save_provider(std::nullopt, *body);
            if (!r) return err(r.error().status == 404 ? 404 : 400, r.error().message);
            return ok(std::move(*r));
        }); !st) return st;

    if (auto st = routes.put("/api/providers/{pid}", [env](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto r = env->mgr->save_provider(ctx.path_param("pid"), *body);
            if (!r) return err(r.error().code == "not_found" ? 404 : 400, r.error().message);
            return ok(std::move(*r));
        }); !st) return st;

    return routes.del("/api/providers/{pid}", [env](Context& ctx) -> HandlerResult {
        if (auto st = env->mgr->remove_provider(ctx.path_param("pid")); !st) return err(400, st.error().message);
        return ok(Json::object({{"ok", true}}));
    });
}

}   // namespace astrala::feat_providers
