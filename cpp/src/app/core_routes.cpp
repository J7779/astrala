// Python matched: server.py "UI + status" (bootstrap_state, index, favicon, healthz, readyz, security_selfcheck,
// status), "settings" (_settings_for, get_settings, put_settings), the /static mount (StaticFiles + GZipMiddleware).
#include <format>

#include "astrala/app/errors.hpp"
#include "astrala/app/limits.hpp"
#include "astrala/app/store_impl.hpp"
#include "astrala/app/version.hpp"
#include "astrala/feat_providers/manager.hpp"   // header-only interfaces (ModelStatusQuery)
#include "astrala/http/static_files.hpp"
#include "astrala/base/text.hpp"
#include "internal.hpp"

#include "fileio.hpp"   // cpp/src/http: pread on every platform

namespace astrala::app {

namespace {

constexpr std::array<std::string_view, 4> kLevels = {"critical", "warning", "info", "ok"};

bool personal(std::string_view key) { return std::ranges::find(personal_settings(), key) != personal_settings().end(); }

// server._settings_for
Json settings_for(ServicesImpl& svc, const Principal& p) {
    Json out = svc.settings().public_settings();
    if (svc.config().is_server()) {
        if (auto store = svc.find<PersonalSettings>()) {
            const Json mine = store->get(p.id);
            for (const auto& [k, v] : mine.members()) {
                if (personal(k)) out.set(k, v);
            }
        }
        if (!p.is_admin()) {
            out.erase("cwd");
            out.erase("download_dir");
        }
    }
    return out;
}

// server._retention_plan()[0]
double retention_days(ServicesImpl& svc) {
    if (auto plan = svc.find<RetentionPlan>()) return plan->plan().first;
    return 28;
}

Json retention_json(double days) {
    if (days == static_cast<double>(static_cast<std::int64_t>(days))) return Json(static_cast<std::int64_t>(days));
    return Json(static_cast<std::int64_t>(days));   // int(...) in Python
}

// The static mount with Starlette's GZipMiddleware behaviour: a compressible file of at least 1 KiB is sent as a
// buffered body (the http server gzips buffered bodies when the client accepts gzip); Range requests stay files.
http::Response static_file(const http::StaticFiles& files, http::Request& r, std::string_view rel) {
    auto served = files.serve(r, rel);
    if (!served) {
        const HttpError e = to_http_error(served.error());
        return json_response(Json::object({{"detail", e.status == 404 ? Json("Not Found") : e.detail}}), e.status);
    }
    http::Response resp = std::move(*served);
    const bool gzip_ok = r.header("accept-encoding").value_or("").find("gzip") != std::string_view::npos;
    http::FileBody* fb = resp.file_body();
    if (!gzip_ok || fb == nullptr || resp.status() != 200 || r.header("range") || fb->length < kGzipMinimumBytes ||
        fb->length > kMaxStaticGzipBytes)
        return resp;
    const std::string_view ctype = resp.headers().get_or("content-type", "");
    const bool compressible = ctype.starts_with("text/") || ctype.find("javascript") != std::string_view::npos ||
                              ctype.find("json") != std::string_view::npos || ctype.find("svg") != std::string_view::npos ||
                              ctype.find("wasm") != std::string_view::npos;
    if (!compressible) return resp;
    std::string body(static_cast<std::size_t>(fb->length), '\0');
    std::size_t got = 0;
    while (got < body.size()) {
        const auto n = fileio::pread_at(fb->fd.get(), body.data() + got, body.size() - got, fb->offset + got);
        if (n <= 0) return resp;
        got += static_cast<std::size_t>(n);
    }
    auto out = http::Response::text(std::move(body), 200, ctype);
    for (const auto& [name, value] : resp.headers().fields()) {
        if (text::iequals(name, "content-type") || text::iequals(name, "content-length")) continue;
        out.add_header(name, value);
    }
    return out;
}

}   // namespace

Status install_core_routes(http::Router& router, Routes& routes, ServicesImpl& svc, Runtime& rt) {
    ServicesImpl* s = &svc;
    Runtime* run = &rt;

    // "/" renders the shell with its own nonce CSP, so it is a raw router route (the Context is still set by the
    // pipeline, which also enforced the policy).
    if (auto st = router.get("/", [s](http::Request& r) -> Result<http::Response> {
            ContextImpl* ctx = context_of(r);
            if (ctx == nullptr) return http::Response::text("Internal Server Error", 500);
            const Principal& p = ctx->me();
            const Json me = s->auth().describe(p);
            const Config& cfg = s->config();
            Json bootstrap = Json::object({
                {"me", me},
                {"config", cfg.public_json()},
                {"settings", settings_for(*s, p)},
                {"app", Json::object({{"name", cfg.branding.app_name.empty() ? std::string(kAppName) : cfg.branding.app_name},
                                      {"tagline", kTagline}, {"version", kVersion}})},
            });
            return html_page(r, *s, "app.html", 200,
                             Json::object({{"bootstrap", std::move(bootstrap)}, {"me", me}, {"version", kVersion}, {"tagline", kTagline}}),
                             ctx->csp_nonce());
        }, http::RouteOptions{.tag = "core"});
        !st)
        return st;

    if (auto st = routes.get("/favicon.ico", [s](Context&) -> HandlerResult {
            RawReply raw;
            raw.content_type = "image/svg+xml";
            raw.body = FileBody{s->paths().root + "/static/brand/favicon.svg", true};
            return Reply(std::move(raw));
        });
        !st)
        return st;

    if (auto st = routes.get("/healthz", [](Context&) -> HandlerResult { return Reply(JsonReply{Json::object({{"ok", true}}), 200, {}}); }); !st)
        return st;

    if (auto st = routes.get("/readyz", [s, run](Context&) -> HandlerResult {
            if (auto r = s->db().one("SELECT 1 AS ok"); !r)
                return Reply(JsonReply{Json::object({{"ok", false}, {"error", "OperationalError"}}), 503, {}});
            return Reply(JsonReply{Json::object({{"ok", run->ready.load()}, {"version", kVersion}}), 200, {}});
        });
        !st)
        return st;

    if (auto st = routes.get("/api/admin/security", [s, run](Context&) -> HandlerResult {
            const auto checks = selfcheck::run(s->config(), run->args.host,
                                               run->args.token ? std::optional<std::string_view>(*run->args.token) : std::nullopt,
                                               &s->db(), s->paths().data);
            Json list = Json::array();
            Json counts = Json::object();
            for (auto lvl : kLevels) {
                std::int64_t n = 0;
                for (const auto& c : checks) n += c["level"].str() == lvl ? 1 : 0;
                counts.set(lvl, n);
            }
            for (const auto& c : checks) list.push_back(c);
            return Reply(JsonReply{Json::object({{"checks", std::move(list)}, {"mode", s->config().mode}, {"counts", std::move(counts)}}), 200, {}});
        });
        !st)
        return st;

    if (auto st = routes.get("/api/status", [s, run](Context& ctx) -> HandlerResult {
            // manager.status(manager.resolve(model) if model else None): the providers package answers per model.
            const auto query = s->find<feat_providers::ModelStatusQuery>();
            Json st = query ? query->status_of(ctx.query("model").value_or("")) : s->models().status();
            if (!st.is_object()) st = Json::object();
            const Config& cfg = s->config();
            std::string def = s->models().default_model();
            if (def.empty()) def = std::string(kDefaultModel);
            const Json days = retention_json(retention_days(*s));
            if (!ctx.me().is_admin()) {
                if (Json* loaded = st.find_mutable("loaded"); loaded != nullptr && loaded->is_array()) {
                    Json slim = Json::array();
                    for (const auto& x : loaded->items()) {
                        Json one = Json::object();
                        for (const char* k : {"model", "state", "generating"}) one.set(k, x[k]);
                        slim.push_back(std::move(one));
                    }
                    *loaded = std::move(slim);
                }
                st.set("app", cfg.branding.app_name.empty() ? std::string(kAppName) : cfg.branding.app_name);
                st.set("tagline", kTagline);
                st.set("version", kVersion);
                st.set("default_model", def);
                st.set("retention_days", days);
                st.set("mode", cfg.mode);
                return Reply(JsonReply{std::move(st), 200, {}});
            }
            Json features;
            {
                std::lock_guard lock(run->features_mutex);
                features = run->features.to_json();
            }
            const Json board = s->status().snapshot();
            auto from_board = [&](std::string_view k, Json fallback) { const Json* v = board.find(k); return v != nullptr ? *v : fallback; };
            st.set("mode", cfg.mode);
            st.set("app", kAppName);
            st.set("tagline", kTagline);
            st.set("version", kVersion);
            st.set("default_model", def);
            st.set("retention_days", days);
            st.set("downloads_active", from_board("downloads_active", Json(0)));
            st.set("llama_runtime", from_board("llama_runtime", Json()));
            st.set("purged", from_board("purged", Json()));
            st.set("migration", from_board("migration", Json()));
            st.set("features", std::move(features));
            return Reply(JsonReply{std::move(st), 200, {}});
        });
        !st)
        return st;

    if (auto st = routes.get("/api/settings", [s](Context& ctx) -> HandlerResult {
            return Reply(JsonReply{settings_for(*s, ctx.me()), 200, {}});
        });
        !st)
        return st;

    if (auto st = routes.put("/api/settings", [s](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Principal& p = ctx.me();
            Json rest = Json::object();
            if (s->config().is_server()) {
                Json mine = Json::object();
                std::vector<std::string> refused;
                for (const auto& [k, v] : body->members()) {
                    if (personal(k)) mine.set(k, v);
                    else rest.set(k, v);
                }
                if (!rest.members().empty() && !p.is_admin()) {
                    for (const auto& member : rest.members()) refused.push_back(member.first);
                    std::ranges::sort(refused);
                    return std::unexpected(http_error(403, "Only an administrator can change: " + text::join(refused, ", ")));
                }
                if (!mine.members().empty()) {
                    auto store = s->find<PersonalSettings>();
                    if (!store) return std::unexpected(http_error(503, "Personal settings are not available in this build."));
                    if (auto r = store->put(p.id, mine); !r) return std::unexpected(to_http_error(r.error()));
                }
            } else {
                rest = std::move(*body);
            }
            if (!rest.members().empty()) {
                if (auto r = s->settings().update_settings(rest); !r) return std::unexpected(to_http_error(r.error()));
                if (auto listeners = s->find<SettingsListeners>()) listeners->notify(rest);
            }
            return Reply(JsonReply{settings_for(*s, p), 200, {}});
        });
        !st)
        return st;

    // /static/* (StaticFiles(directory=ROOT / "static")): GET and HEAD, gzip as GZipMiddleware does.
    auto files = http::StaticFiles::open(svc.paths().root + "/static");
    if (!files) return std::unexpected(files.error());
    auto shared = std::make_shared<const http::StaticFiles>(std::move(*files));
    if (auto st = router.get("/static/{path:path}", [shared](http::Request& r) -> Result<http::Response> {
            return static_file(*shared, r, r.path_param("path"));
        }, http::RouteOptions{.tag = "core"});
        !st)
        return st;
    return {};
}

}   // namespace astrala::app
