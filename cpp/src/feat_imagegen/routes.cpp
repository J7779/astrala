// Python matched: astrala/features/imagegen.py (install: admin generation jobs, /api/imagegen/*, /v1/images/edits,
// /v1/rerank; _source_image, _v1_items, _v1_item, _rerank_model), astrala/features/videogen.py (install, _first_frame),
// astrala/features/media.py (/v1/images/generations, /api/media/files/{fid} when feat_apicompat is not in the build),
// astrala/engines.py (policy).
#include "routes.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cstdlib>
#include <format>
#include <utility>
#include <vector>

#include "astrala/base/encoding.hpp"
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "astrala/feat_localmodels/rerank.hpp"
#include "astrala/feat_providers/gpu_jobs.hpp"
#include "common.hpp"
#include "engine.hpp"
#include "families.hpp"
#if defined(ASTRALA_IMAGEGEN_APICOMPAT)
#include "astrala/feat_apicompat/apicompat.hpp"
#endif

namespace astrala::feat_imagegen {

namespace {
using app::Context;
using app::HandlerResult;
using app::JsonReply;

// A bundle entry that is the family's own weights (not a VAE, text encoder or other companion). With
// companions_only the Models page downloads the quant the person picked from the repo and only the rest here.
bool main_weights(std::string_view role) {
    return role.starts_with("diffusion model") || role.starts_with("checkpoint") || role.starts_with("video model");
}
using app::Reply;
using encoding::base64_decode;
using encoding::base64_encode;
using encoding::Padding;

std::mutex g_mu;

HandlerResult ok_json(Json body) { return Reply(JsonReply{std::move(body), 200, {}}); }
std::unexpected<app::HttpError> herr(int status, std::string_view msg) { return std::unexpected(app::http_error(status, std::string(msg))); }
std::unexpected<app::HttpError> herr(const Error& e) { return herr(e.status ? e.status : 400, e.message); }
Json ok() { return Json::object({{"ok", Json(true)}}); }

// engines.policy(cfg)
constexpr std::string_view kEngineBundledMissing =
    "The image engine (stable-diffusion.cpp) ships with Astrala, and this copy has none. Reinstall Astrala to get it back; "
    "it is not downloaded or built from the Create page.";
constexpr std::string_view kEngineBundledPresent = "The image engine (stable-diffusion.cpp) ships with Astrala and is installed.";

// engines.policy(cfg): who may install or update engines. Enforced before the bundled-only answer (Python's order).
Json engines_policy(const app::Config& cfg) {
    auto env_set = [](const char* n) {
        const char* v = std::getenv(n);
        return v != nullptr && *v != '\0';
    };
    struct stat st {};
    if (::stat("/.dockerenv", &st) == 0 || env_set("ASTRALA_CONTAINER") || env_set("container") || env_set("KUBERNETES_SERVICE_HOST"))
        return Json::object({{"can_change", Json(false)}, {"reason", Json("Astrala runs in a container: rebuild the image to change versions.")}});
    if (cfg.is_server() && !cfg.updates.allow)
        return Json::object({{"can_change", Json(false)},
                             {"reason", Json("Server mode: updating and restarting are off. Set [updates] allow = true in astrala.toml to "
                                             "turn them on.")}});
    return Json::object({{"can_change", Json(true)}, {"reason", Json("")}});
}

Json engine_info(const ImageGen& g, bool admin) {
    auto b = g.binary();
    Json out = Json::object({{"name", Json("stable-diffusion.cpp")}, {"installed", Json(b.has_value())},
                             {"release", Json(std::string(kSdcppRelease))}, {"repo", Json(std::string(kSdcppRepo))}});
    if (admin) out.set("binary", b ? Json(b->string()) : Json());
    return out;
}

// base64.b64decode(s.split(",", 1)[-1], validate=False): characters outside the alphabet are discarded.
std::optional<std::string> b64_loose(std::string_view s) {
    if (auto comma = s.find(','); comma != std::string_view::npos) s = s.substr(comma + 1);
    std::string clean;
    clean.reserve(s.size());
    for (char c : s)
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=') clean += c;
    auto r = base64_decode(clean, Padding::optional);
    if (!r) return std::nullopt;
    return *r;
}

std::expected<void, app::HttpError> prepare_run(Context& ctx) {
    app::Services& svc = ctx.services();
    if (!svc.config().is_server()) return {};
    auto r = svc.agent().prepare(ctx, Json::object());
    if (!r) return std::unexpected(r.error());
    return {};
}

// _source_image: the caller's own gallery image or base64 data (28 MB of text at most).
std::expected<std::optional<std::string>, app::HttpError> source_image(app::Services& svc, ImageGen& g, std::string_view user, const Json& body) {
    if (body["source_image"].truthy()) {
        auto row = g.image_row(user, py_str(body["source_image"]));
        auto hit = row ? find_file(svc.paths().data, user, (*row)["file_id"].str()) : std::nullopt;
        if (!hit) return herr(404, "No such image");
        auto data = read_regular(hit->first);
        if (!data) return herr(404, "No such image");
        return std::optional<std::string>(std::move(*data));
    }
    const Json& b = body["image_b64"];
    if (b.truthy()) {
        if (!b.is_string() || b.str().size() > 28u * 1024 * 1024) return herr(413, "The image is too large (20 MB at most).");
        auto d = b64_loose(b.str());
        if (!d) return herr(400, "image_b64 is not base64.");
        return std::optional<std::string>(std::move(*d));
    }
    return std::optional<std::string>();
}

// _first_frame
std::expected<std::optional<std::string>, app::HttpError> first_frame(app::Services& svc, std::string_view user, const Json& body) {
    const Json& sid = body["source_image"];
    if (sid.truthy()) {
        if (!sid.is_string() || !id_chars(sid.str(), 8, 64)) return herr(400, "Bad image id");
        auto row = one_json(svc.db(), "SELECT file_id FROM imagegen_images WHERE id=? AND user_id=?",
                            {db::Value(sid.str()), db::Value(std::string(user))});
        auto hit = row && *row ? find_file(svc.paths().data, user, (**row)["file_id"].str()) : std::nullopt;
        if (!hit) return herr(404, "No such image");
        auto data = read_regular(hit->first);
        if (!data) return herr(404, "No such image");
        return std::optional<std::string>(std::move(*data));
    }
    const Json& b = body["image_b64"];
    if (b.truthy()) {
        if (!b.is_string() || b.str().size() > kVideoMaxUpload * 4 / 3 + 1024) return herr(413, "The image is too large (20 MB at most).");
        auto d = b64_loose(b.str());
        if (!d) return herr(400, "image_b64 is not base64.");
        return std::optional<std::string>(std::move(*d));
    }
    return std::optional<std::string>();
}

std::expected<std::pair<std::int64_t, std::int64_t>, app::HttpError> paging(Context& ctx, std::int64_t def, std::int64_t max) {
    auto o = ctx.query_int("offset");
    if (!o) return std::unexpected(o.error());
    auto l = ctx.query_int("limit");
    if (!l) return std::unexpected(l.error());
    return std::pair{std::max<std::int64_t>(0, o->value_or(0)), std::min(std::max<std::int64_t>(1, l->value_or(def)), max)};
}

[[maybe_unused]] HandlerResult media_file(Context& ctx) {
    auto hit = find_file(ctx.services().paths().data, ctx.me().id, ctx.path_param("fid"));
    if (!hit) return herr(404, "No such file");
    app::RawReply r;
    r.status = 200;
    r.content_type = hit->second;
    r.headers = {{"X-Content-Type-Options", "nosniff"}, {"Cache-Control", "private, max-age=86400"},
                 {"Content-Security-Policy", "default-src 'none'; sandbox"}};
    r.body = app::FileBody{hit->first.string(), true};
    return Reply(std::move(r));
}

Json admin_jobs(app::Services& svc, State& S) {
    std::vector<Json> rows;
    for (const Json& j : S.image->admin_list().items()) rows.push_back(j);
    for (const Json& j : S.video->admin_list().items()) rows.push_back(j);
    if (auto others = svc.find<feat_audio3d::GenerationJobs>())
        for (const Json& j : others->admin_list().items()) rows.push_back(j);
    std::ranges::stable_sort(rows, [](const Json& a, const Json& b) {
        auto active = [](const Json& r) { return r["status"].str() == "running" || r["status"].str() == "queued"; };
        const auto ka = std::pair(!active(a), -a["age"].double_or(0));
        const auto kb = std::pair(!active(b), -b["age"].double_or(0));
        return ka < kb;
    });
    Json out = Json::array();
    for (auto& r : rows) out.push_back(std::move(r));
    return Json::object({{"jobs", out}});
}

#if defined(ASTRALA_IMAGEGEN_APICOMPAT)
std::string base_url(Context& ctx) {
    const std::string host(ctx.header("host").value_or("localhost"));
    return std::format("{}://{}", ctx.is_https() ? "https" : "http", host);
}

// _v1_items: b64_json results are returned and not kept in the gallery (X8)
Json v1_items(Context& ctx, ImageGen& g, const Json& rows, std::string_view fmt) {
    app::Services& svc = ctx.services();
    Json out = Json::array();
    for (const Json& r : rows.items()) {
        const std::string user = r["_user"].string_or("").data();
        if (fmt == "b64_json") {
            if (auto hit = find_file(svc.paths().data, user, r["file_id"].str()))
                if (auto data = read_regular(hit->first)) {
                    out.push_back(Json::object({{"b64_json", Json(base64_encode(*data))}, {"revised_prompt", r["prompt"]}}));
                    continue;
                }
        }
        out.push_back(Json::object({{"url", Json(base_url(ctx) + r["url"].str())}, {"revised_prompt", r["prompt"]}}));
    }
    if (fmt == "b64_json")
        for (const Json& r : rows.items()) (void)g.delete_image(r["_user"].string_or(""), r["id"].str());
    return out;
}

std::expected<feat_apicompat::V1Caller, app::HttpError> guard(Context& ctx, const Json* body) {
    auto c = feat_apicompat::v1_principal(ctx, body);
    if (!c) return std::unexpected(c.error());
    if (ctx.services().config().is_server())
        if (auto q = feat_apicompat::account_quota(ctx, c->principal); !q) return std::unexpected(q.error());
    return c;
}

std::expected<void, app::HttpError> check_key_model(const feat_apicompat::V1Caller& c, std::string_view model) {
    if (c.key.is_object() && c.key["models"].truthy() && !feat_apicompat::shapes::model_allowed(c.key, model))
        return herr(403, "This API key may not use this model.");
    return {};
}

// The requested id (when the request names one) and the id the request resolves to must both be on the key's list.
// Nothing resolved: model_allowed(key, "") is false for a restricted key, so it answers 403 before any 404/503.
std::expected<void, app::HttpError> check_key_models(const feat_apicompat::V1Caller& c, std::string_view requested,
                                                      const std::optional<Json>& resolved) {
    if (!(c.key.is_object() && c.key["models"].truthy())) return {};
    if (!requested.empty())
        if (auto k = check_key_model(c, requested); !k) return k;
    return check_key_model(c, resolved ? (*resolved)["id"].str() : std::string(requested));
}
#endif
}   // namespace

Result<std::shared_ptr<State>> state(app::Services& svc, EngineHooks hooks) {
    std::lock_guard lock(g_mu);
    if (auto s = svc.find<State>()) return s;
    auto s = std::make_shared<State>();
    s->image = std::make_shared<ImageGen>(svc, hooks);
    s->video = std::make_shared<VideoGen>(svc, hooks);
    if (auto r = svc.provide<State>(s); !r) return std::unexpected(r.error());
    (void)svc.provide<feat_audio3d::ImageMaker>(std::static_pointer_cast<feat_audio3d::ImageMaker>(s->image));
    return s;
}

void register_classifiers() {
    static std::once_flag once;
    std::call_once(once, [] {
        feat_localmodels::register_classifier([](const std::vector<std::string>& files, const feat_localmodels::RepoMeta& m) -> Json {
            static const Json kNull;
            return classify_image(files, m.config != nullptr ? *m.config : kNull, m.tags, m.library, m.pipeline, m.repo);
        });
    });
}

// ================================================================================================ imagegen
Status install_imagegen(app::Routes& routes, app::Services& svc0) {
    auto st = state(svc0);
    if (!st) return std::unexpected(st.error());
    std::shared_ptr<State> S = *st;
    ImageGen& G = *S->image;

    auto require_admin = [](Context& ctx) -> std::expected<void, app::HttpError> {
        if (!ctx.me().is_admin()) return herr(403, "Administrators only.");
        return {};
    };
    if (auto r = routes.get("/api/admin/generation/jobs", [S, require_admin](Context& ctx) -> HandlerResult {
            if (auto a = require_admin(ctx); !a) return std::unexpected(a.error());
            return ok_json(admin_jobs(ctx.services(), *S));
        }); !r) return r;
    if (auto r = routes.post("/api/admin/generation/jobs/{kind}/{jid}/cancel", [S, require_admin](Context& ctx) -> HandlerResult {
            if (auto a = require_admin(ctx); !a) return std::unexpected(a.error());
            const std::string_view kind = ctx.path_param("kind"), jid = ctx.path_param("jid");
            Status res = fail("not_found", "No such job", 404);
            if (kind == "image") res = S->image->admin_cancel(jid);
            else if (kind == "video") res = S->video->admin_cancel(jid);
            else if (auto others = ctx.services().find<feat_audio3d::GenerationJobs>()) res = others->admin_cancel(kind, jid);
            if (!res) return herr(res.error().status ? res.error().status : 404, res.error().message);
            return ok_json(ok());
        }); !r) return r;

    if (auto r = routes.get("/api/imagegen/status", [S, &G](Context& ctx) -> HandlerResult {
            auto& svc = ctx.services();
            const bool admin = ctx.me().is_admin();
            Json models = G.models();
            auto def = G.pick();
            Json setup;
            {
                std::lock_guard lock(S->setup_mu);
                setup = admin ? S->setup : Json::object({{"state", S->setup["state"]}});
            }
            Json out = Json::object({{"engine", engine_info(G, admin)}, {"models", models}, {"default", def ? (*def)["id"] : Json()},
                                     {"busy", Json(G.busy())}, {"queued", Json(static_cast<long long>(G.queued()))},
                                     {"setup", setup}, {"can_setup", Json(admin)}, {"max_n", Json(static_cast<long long>(kImageMaxN))},
                                     {"families", image_bundle_families()}});
            if (admin) {
                // bundled only: the Create page never offers an engine install
                Json pol = engines_policy(svc.config());
                out.set("can_install_engine", Json(false));
                out.set("engine_install_note",
                        pol["can_change"].truthy() ? Json(std::string(G.engine_available() ? kEngineBundledPresent : kEngineBundledMissing))
                                                   : pol["reason"]);
                out.set("bundle", image_bundle_status(library_items(svc), ""));
            }
            return ok_json(std::move(out));
        }); !r) return r;

    if (auto r = routes.post("/api/imagegen/jobs", [&G](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const app::Principal& p = ctx.me();
            if (auto pr = prepare_run(ctx); !pr) return std::unexpected(pr.error());
            auto init = source_image(ctx.services(), G, p.id, *body);
            if (!init) return std::unexpected(init.error());
            auto req = parse_image_request(*body, std::move(*init));
            if (!req) return herr(req.error());
            auto job = G.submit(p.id, std::move(*req));
            if (!job) return herr(job.error());
            Json out = G.public_job(**job);
            out.erase("position");
            return ok_json(std::move(out));
        }); !r) return r;
    if (auto r = routes.get("/api/imagegen/jobs", [&G](Context& ctx) -> HandlerResult { return ok_json(G.jobs_of(ctx.me().id)); }); !r)
        return r;
    if (auto r = routes.get("/api/imagegen/jobs/{jid}", [&G](Context& ctx) -> HandlerResult {
            auto j = G.get(ctx.me().id, ctx.path_param("jid"));
            if (!j) return herr(404, "No such job");
            return ok_json(G.public_job(*j));
        }); !r) return r;
    if (auto r = routes.get("/api/imagegen/jobs/{jid}/preview", [&G](Context& ctx) -> HandlerResult {
            auto data = G.preview(ctx.me().id, ctx.path_param("jid"));
            if (!data) return herr(404, "No preview");
            if (!sniff_image(*data)) return herr(404, "No preview yet");
            app::RawReply r;
            r.content_type = "image/png";
            r.headers = {{"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"}};
            r.body = std::move(*data);
            return Reply(std::move(r));
        }); !r) return r;
    if (auto r = routes.post("/api/imagegen/jobs/{jid}/cancel", [&G](Context& ctx) -> HandlerResult {
            if (!G.cancel(ctx.me().id, ctx.path_param("jid"))) return herr(404, "No such running job");
            return ok_json(ok());
        }); !r) return r;
    if (auto r = routes.get("/api/imagegen/images", [&G](Context& ctx) -> HandlerResult {
            auto pg = paging(ctx, 24, 100);
            if (!pg) return std::unexpected(pg.error());
            return ok_json(G.list_images(ctx.me().id, pg->first, pg->second));
        }); !r) return r;
    if (auto r = routes.get("/api/imagegen/images/{iid}", [&G](Context& ctx) -> HandlerResult {
            auto row = G.image_row(ctx.me().id, ctx.path_param("iid"));
            if (!row) return herr(404, "No such image");
            return ok_json(public_image(*row));
        }); !r) return r;
    if (auto r = routes.del("/api/imagegen/images/{iid}", [&G](Context& ctx) -> HandlerResult {
            if (!G.delete_image(ctx.me().id, ctx.path_param("iid"))) return herr(404, "No such image");
            return ok_json(ok());
        }); !r) return r;

    if (auto r = routes.post("/api/imagegen/setup", [S](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto& svc = ctx.services();
            const Json& what = (*body)["what"];
            if (!(what.is_string() && (what.str() == "engine" || what.str() == "models")))
                return herr(400, "what must be 'engine' or 'models'.");
            if (what.str() == "engine") {
                // the update policy first, with Python's 403 and text; only then the bundled-only answer
                if (Json pol = engines_policy(svc.config()); !pol["can_change"].truthy()) return herr(403, pol["reason"].str());
                // Lead decision (bundled only): the engine ships with the app. Nothing is downloaded, cloned or built here.
                std::lock_guard lock(S->setup_mu);
                if (S->setup["state"].str() == "running") return herr(409, "Already installing.");
                const bool have = S->image->engine_available();
                S->setup = Json::object({{"state", Json(have ? "done" : "error")},
                                         {"detail", Json(std::string(have ? kEngineBundledPresent : kEngineBundledMissing))},
                                         {"started", Json(now())}});
                return ok_json(Json::object({{"ok", Json(true)}, {"setup", S->setup}}));
            }
            const Json& fam = (*body)["family"];
            const std::string family = fam.truthy() ? (fam.is_string() ? fam.str() : std::string("\x01")) : image_families().front().id;
            bool known = false;
            for (const Json& f : image_bundle_families().items()) known = known || f["id"].str() == family;
            if (!known) return herr(400, "family must name a model family that has a download bundle.");
            const bool companions_only = (*body)["companions_only"].truthy();
            auto lm = svc.find<feat_localmodels::LocalModels>();
            Json jobs = Json::array();
            std::set<std::pair<std::string, std::string>> started;
            for (const Json& b : image_bundle_status(library_items(svc), family).items()) {
                const auto key = std::pair(b["repo"].str(), b["path"].str());
                if (b["installed"].truthy() || started.contains(key)) continue;
                if (companions_only && main_weights(b["role"].str())) continue;
                started.insert(key);
                if (!lm || !lm->downloads) {
                    jobs.push_back(Json());
                    continue;
                }
                const std::string repo = b["repo"].str();
                auto job = lm->downloads->start(repo, {{b["path"].str(), static_cast<std::uint64_t>(b["size"].int_or(0)), b["revision"].str()}},
                                                "image", std::format("{} ({})", repo.substr(repo.rfind('/') + 1), b["role"].str()));
                if (!job) return herr(job.error());
                jobs.push_back((*job)["id"]);
            }
            return ok_json(Json::object({{"ok", Json(true)}, {"downloads", jobs}, {"family", Json(family)}}));
        }); !r) return r;

#if defined(ASTRALA_IMAGEGEN_APICOMPAT)
    if (auto r = routes.post("/v1/images/generations", [&G](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto c = guard(ctx, &*body);
            if (!c) return std::unexpected(c.error());
            const Json& f = (*body)["response_format"];
            const std::string fmt = f.truthy() ? py_str(f) : "url";
            if (fmt != "url" && fmt != "b64_json") return herr(400, "response_format must be url or b64_json.");
            if ((*body)["n"].truthy() && !py_int((*body)["n"])) return herr(400, "n must be an integer.");
            auto req = parse_image_request(*body);
            if (!req) return herr(req.error());
            // authorisation before availability: a restricted key learns nothing about models outside its list
            auto model = G.pick(req->model);
            if (auto k = check_key_models(*c, req->model, model); !k) return std::unexpected(k.error());
            if (!model)
                return herr(503, "No image model is set up. Download one on the Create page, or an administrator can pick an "
                                 "OpenAI-compatible image endpoint in Settings -> Voice & images.");
            auto rows = G.generate(c->principal.id, std::move(*req), c->principal);
            if (!rows) return herr(rows.error());
            return ok_json(Json::object({{"created", Json(static_cast<long long>(now()))}, {"data", v1_items(ctx, G, *rows, fmt)}}));
        }); !r) return r;
    if (auto r = routes.post("/v1/images/edits", [&G](Context& ctx) -> HandlerResult {
            auto c = guard(ctx, nullptr);
            if (!c) return std::unexpected(c.error());
            if (!ctx.header("content-type").value_or("").starts_with("multipart/form-data"))
                return herr(400, "Send multipart/form-data with 'image' and 'prompt'.");
            auto form = ctx.form({}, 25u * 1024 * 1024);
            if (!form) return std::unexpected(form.error());
            const app::UploadedFile* up = nullptr;
            for (const auto& f : form->files)
                if (f.field == "image" || f.field == "image[]") {
                    up = &f;
                    break;
                }
            if (up == nullptr) return herr(400, "The 'image' field is required.");
            auto data = read_regular(up->temp_path, 25u * 1024 * 1024);
            if (!data) return herr(413, "The image is too large (20 MB at most).");
            auto field = [&](std::string_view k) -> std::optional<std::string> {
                for (const auto& [n, v] : form->fields)
                    if (n == k) return v;
                return std::nullopt;
            };
            const std::string fmt = field("response_format").value_or("").empty() ? "url" : *field("response_format");
            if (fmt != "url" && fmt != "b64_json") return herr(400, "response_format must be url or b64_json.");
            Json body = Json::object();
            for (auto k : {"prompt", "model", "size", "n", "seed", "negative_prompt", "steps"})
                if (auto v = field(k); v && !v->empty()) body.set(k, Json(*v));
            auto req = parse_image_request(body, std::move(*data));
            if (!req) return herr(req.error());
            auto model = G.pick(req->model);
            if (auto k = check_key_models(*c, req->model, model); !k) return std::unexpected(k.error());
            auto rows = G.generate(c->principal.id, std::move(*req), c->principal);
            if (!rows) return herr(rows.error());
            return ok_json(Json::object({{"created", Json(static_cast<long long>(now()))}, {"data", v1_items(ctx, G, *rows, fmt)}}));
        }, app::RouteOptions{.max_body = 26u * 1024 * 1024}); !r) return r;
    if (auto r = routes.post("/v1/rerank", [](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto c = guard(ctx, &*body);
            if (!c) return std::unexpected(c.error());
            const Json& query = (*body)["query"];
            const Json& docs = (*body)["documents"];
            if (!query.is_string() || strip(query.str()).empty() || char_len(query.str()) > 32000)
                return herr(400, "query (string, up to 32000 characters) is required.");
            if (!docs.is_array() || docs.items().empty() || docs.items().size() > 1000)
                return herr(400, "documents must be a list of 1 to 1000 items.");
            for (const Json& d : docs.items()) {
                const Json& t = d.is_string() ? d : d.is_object() ? d["text"] : Json();
                if (!t.is_string() || char_len(t.str()) > 32000)
                    return herr(400, "Each document must be a string (or {\"text\": ...}) of at most 32000 characters.");
            }
            const Json& top = (*body)["top_n"];
            if (!top.is_null() && (!top.is_int() || top.int_or(0) < 1)) return herr(400, "top_n must be a positive integer.");
            auto& svc = ctx.services();
            std::string wanted = strip(py_str((*body)["model"].truthy() ? (*body)["model"] : Json("")));
            if (wanted.empty()) {
                const Json& s = settings_of(svc)["rerank_model"];
                wanted = s.truthy() ? py_str(s) : std::string();
            }
            std::optional<Json> m;
            for (const Json& x : local_rerankers(library_items(svc)).items())
                if (wanted.empty() || wanted == x["id"].str() || wanted == x["repo"].str() || wanted == "local::" + x["repo"].str()) {
                    m = x;
                    break;
                }
            // authorisation before availability (404/503 would tell a restricted key which rerankers exist)
            if (auto k = check_key_models(*c, wanted, m); !k) return std::unexpected(k.error());
            if (!m)
                return herr(wanted.empty() ? 503 : 404, wanted.empty() ? "No reranker is downloaded. Download a GGUF reranker (e.g. "
                                                                         "ggml-org/Qwen3-Reranker-0.6B-Q8_0-GGUF)."
                                                                       : "No such reranker.");
            // imagegen.Reranker through feat_localmodels (`llama serve --rerank`, started on demand, reaped when idle)
            auto rr = svc.find<feat_localmodels::Reranker>();
            if (!rr) return herr(503, "llama.cpp is not installed, so reranking is not available.");
            std::vector<std::string> texts;
            texts.reserve(docs.items().size());
            std::int64_t prompt_tokens = static_cast<std::int64_t>(char_len(query.str()) / 4);
            for (const Json& d : docs.items()) {
                texts.push_back((d.is_string() ? d : d["text"]).str());
                prompt_tokens += std::max<std::int64_t>(1, static_cast<std::int64_t>(char_len(texts.back()) / 4));
            }
            auto scores = rr->scores((*m)["path"].str(), query.str(), texts, {});
            if (!scores) return herr(scores.error());
            if (scores->size() != texts.size()) return herr(502, "The reranker answered with the wrong number of scores.");
            record_usage(svc, c->principal, (*m)["id"].str(), Json::object({{"prompt_tokens", Json(static_cast<long long>(prompt_tokens))}}));
            std::vector<std::size_t> order(texts.size());
            for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
            std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return (*scores)[a] > (*scores)[b]; });
            if (top.is_int() && std::cmp_less(top.int_or(0), order.size())) order.resize(static_cast<std::size_t>(top.int_or(0)));
            const Json* rd = body->find("return_documents");
            const bool ret = rd == nullptr || !(rd->is_bool() && !rd->truthy());
            Json results = Json::array();
            for (std::size_t i : order) {
                Json r = Json::object({{"index", Json(static_cast<long long>(i))}, {"relevance_score", Json((*scores)[i])}});
                if (ret) r.set("document", Json::object({{"text", Json(texts[i])}}));
                results.push_back(std::move(r));
            }
            return ok_json(Json::object({{"object", Json("list")}, {"model", (*m)["id"]}, {"results", std::move(results)}}));
        }); !r) return r;
#else
    // Without feat_apicompat this package serves the owner-only media files itself (same layout and headers).
    if (auto r = routes.get("/api/media/files/{fid}", media_file); !r) return r;
#endif
    return {};
}

// ================================================================================================ videogen
Status install_videogen(app::Routes& routes, app::Services& svc0) {
    auto st = state(svc0);
    if (!st) return std::unexpected(st.error());
    std::shared_ptr<State> S = *st;
    VideoGen& V = *S->video;

    if (auto r = routes.get("/api/videogen/status", [&V](Context& ctx) -> HandlerResult {
            auto& svc = ctx.services();
            const bool admin = ctx.me().is_admin();
            Json models = V.models();
            Json def;
            bool any_ready = false;
            for (const Json& m : models.items())
                if (m["ready"].truthy()) {
                    if (!any_ready) def = m["id"];
                    any_ready = true;
                }
            const bool engine = V.engine_available();
            const Json g = feat_providers::gpu_status();
            Json fams = Json::array();
            for (const auto& f : video_families()) {
                std::int64_t size = 0;
                for (const auto& b : f.bundle) size += b.size;
                fams.push_back(Json::object({{"id", Json(f.id)}, {"label", Json(f.label)}, {"i2v", Json(f.i2v)},
                                             {"download_gb", Json(pround(static_cast<double>(size) / 1e9, 1))}}));
            }
            Json out = Json::object(
                {{"engine", Json::object({{"name", Json("stable-diffusion.cpp")}, {"installed", Json(engine)}})}, {"models", models},
                 {"default", def}, {"available", Json(any_ready && engine)}, {"busy", g["busy"]}, {"busy_kind", g["kind"]},
                 {"can_setup", Json(admin)},
                 {"limits", Json::object({{"max_frames", Json(static_cast<long long>(kVideoMaxFrames))},
                                          {"max_side", Json(static_cast<long long>(kVideoMaxSide))},
                                          {"min_side", Json(static_cast<long long>(kVideoMinSide))},
                                          {"max_steps", Json(static_cast<long long>(kVideoMaxSteps))},
                                          {"max_prompt", Json(static_cast<long long>(kVideoMaxPrompt))},
                                          {"max_upload", Json(static_cast<long long>(kVideoMaxUpload))},
                                          {"max_pending", Json(static_cast<long long>(kVideoMaxPending))},
                                          {"daily", Json(static_cast<long long>(setting_int(settings_of(svc), "videogen_daily_videos")))}})},
                 {"families", fams}});
            if (admin) out.set("bundle", video_bundle_status(library_items(svc)));
            return ok_json(std::move(out));
        }); !r) return r;
    if (auto r = routes.post("/api/videogen/jobs", [&V](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const app::Principal& p = ctx.me();
            if (auto pr = prepare_run(ctx); !pr) return std::unexpected(pr.error());
            auto init = first_frame(ctx.services(), p.id, *body);
            if (!init) return std::unexpected(init.error());
            auto req = parse_video_request(*body, std::move(*init));
            if (!req) return herr(req.error());
            auto job = V.submit(p.id, std::move(*req));
            if (!job) return herr(job.error());
            return ok_json(V.public_job(**job));
        }); !r) return r;
    if (auto r = routes.get("/api/videogen/jobs", [&V](Context& ctx) -> HandlerResult {
            return ok_json(Json::object({{"jobs", V.list_jobs(ctx.me().id)}}));
        }); !r) return r;
    if (auto r = routes.get("/api/videogen/jobs/{jid}", [&V](Context& ctx) -> HandlerResult {
            auto j = V.get(ctx.me().id, ctx.path_param("jid"));
            if (!j) return herr(404, "No such job");
            return ok_json(V.public_job(*j));
        }); !r) return r;
    if (auto r = routes.post("/api/videogen/jobs/{jid}/cancel", [&V](Context& ctx) -> HandlerResult {
            if (!V.cancel(ctx.me().id, ctx.path_param("jid"))) return herr(404, "No such running job");
            return ok_json(ok());
        }); !r) return r;
    if (auto r = routes.get("/api/videogen/videos", [&V](Context& ctx) -> HandlerResult {
            auto pg = paging(ctx, 12, 48);
            if (!pg) return std::unexpected(pg.error());
            return ok_json(V.list_videos(ctx.me().id, pg->first, pg->second));
        }); !r) return r;
    if (auto r = routes.get("/api/videogen/videos/{vid}", [&V](Context& ctx) -> HandlerResult {
            auto row = V.video_row(ctx.me().id, ctx.path_param("vid"));
            if (!row) return herr(404, "No such video");
            return ok_json(public_video(*row));
        }); !r) return r;
    if (auto r = routes.del("/api/videogen/videos/{vid}", [&V](Context& ctx) -> HandlerResult {
            if (!V.delete_video(ctx.me().id, ctx.path_param("vid"))) return herr(404, "No such video");
            return ok_json(ok());
        }); !r) return r;
    if (auto r = routes.post("/api/videogen/setup", [](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto& svc = ctx.services();
            const Json& f = (*body)["family"];
            const std::string fam = f.truthy() ? (f.is_string() ? f.str() : std::string("\x01")) : video_families().front().id;
            const bool companions_only = (*body)["companions_only"].truthy();
            if (video_family_by_id(fam) == nullptr) return herr(400, "Unknown family.");
            auto lm = svc.find<feat_localmodels::LocalModels>();
            Json jobs = Json::array();
            for (const Json& b : video_bundle_status(library_items(svc)).items()) {
                if (b["family"].str() != fam || b["installed"].truthy()) continue;
                if (companions_only && main_weights(b["role"].str())) continue;
                if (!lm || !lm->downloads) {
                    jobs.push_back(Json());
                    continue;
                }
                const std::string repo = b["repo"].str();
                auto job = lm->downloads->start(repo, {{b["path"].str(), static_cast<std::uint64_t>(b["size"].int_or(0)), b["revision"].str()}},
                                                "video", std::format("{} ({})", repo.substr(repo.rfind('/') + 1), b["role"].str()));
                if (!job) return herr(job.error());
                jobs.push_back((*job)["id"]);
            }
            return ok_json(Json::object({{"ok", Json(true)}, {"downloads", jobs}}));
        }); !r) return r;
    return {};
}

}   // namespace astrala::feat_imagegen
