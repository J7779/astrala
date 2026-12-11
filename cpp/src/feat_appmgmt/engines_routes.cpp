// Python matched: astrala/features/engines.py (routes, _audit, _body, _str, gate/maint, _llama_state) and
// astrala/rules.py summarize_args / redact for the audit rows.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>

#include "astrala/app/errors.hpp"
#include "astrala/db/database.hpp"
#include "astrala/platform/paths.hpp"
#include "engines.hpp"
#include "features.hpp"

namespace astrala::appmgmt {

using app::Context;
using app::HandlerResult;
using app::JsonReply;
using app::Reply;

namespace {

constexpr std::chrono::seconds kKeepAlive{15};
constexpr std::size_t kImportBodyMax = 64 * 1024;   // POST /api/engines/hf-import
constexpr std::size_t kImportReposMax = 2000;

std::string truncate_chars(std::string_view s, std::size_t n) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0U) != 0x80U) {
            if (count == n) return std::string(s.substr(0, i));
            ++count;
        }
    }
    return std::string(s);
}

void audit(app::Services& svc, const Context& ctx, std::string_view action, const Json& args, bool ok, std::string_view how = "") {
    PythonDumpOptions o;
    o.ensure_ascii = false;
    std::string text = python_json_dumps(args, o);   // no secret-looking keys in these arguments (rules.redact)
    if (text.size() > 2000) text = truncate_chars(text, 1999) + "…";
    // Written straight to audit_log as rules.audit does (the core's DbAudit::write passes ":name" column names to
    // Database::insert, which refuses them; reported to the lead).
    db::NamedParams row{{"ts", db::Value(svc.clock().now())}, {"user_id", db::Value(ctx.me().id)},
                        {"tool", db::Value(std::format("engines.{}", action))}, {"source", db::Value("engines")},
                        {"arguments", db::Value(text)}, {"decision", db::Value("admin")},
                        {"how", db::Value(truncate_chars(how, 200))}, {"ok", db::Value(static_cast<std::int64_t>(ok ? 1 : 0))}};
    if (auto r = svc.db().insert("audit_log", row); !r)
        svc.log().write(app::LogLevel::warning, "astrala.engines", "audit write failed: " + r.error().message);
}

std::expected<Json, app::HttpError> body_of(Context& ctx) {
    auto raw = ctx.bytes(kEngineBodyMax);
    if (!raw) {
        if (raw.error().status == 413) return std::unexpected(app::http_error(413, "Request too large."));
        return std::unexpected(raw.error());
    }
    auto data = Json::parse(raw->empty() ? std::string_view("{}") : std::string_view(*raw));
    if (!data || !data->is_object()) return std::unexpected(app::http_error(400, "Expected a JSON object."));
    return std::move(*data);
}

std::expected<std::string, app::HttpError> str_field(const Json& data, std::string_view key, bool required = true) {
    const Json* v = data.find(key);
    if ((v == nullptr || v->is_null()) && !required) return std::string();
    std::size_t chars = 0;
    if (v != nullptr && v->is_string())
        for (const char c : v->str()) chars += (static_cast<unsigned char>(c) & 0xC0U) != 0x80U ? 1 : 0;
    if (v == nullptr || !v->is_string() || v->str().empty() || chars > 100)
        return std::unexpected(app::http_error(400, std::format("'{}' must be a short string.", key)));
    return v->str();
}

std::string cut(std::string_view s, std::size_t n) { return truncate_chars(s, n); }

}   // namespace

Status install_engines_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<Engines> eng) {
    app::Services* s = &svc;
    auto env = [](std::string_view n) -> std::optional<std::string> {
        const std::string name(n);
        const char* v = std::getenv(name.c_str());   // NOLINT(concurrency-mt-unsafe)
        return v ? std::optional<std::string>(v) : std::nullopt;
    };
    auto policy = [s, env]() { return engines_policy(s->config(), env); };
    auto gate = [policy]() -> std::optional<app::HttpError> {
        const Json p = policy();
        if (!p["can_change"].bool_or(false)) return app::http_error(403, p["reason"].str());
        return std::nullopt;
    };
    auto maint = [eng]() -> std::optional<app::HttpError> {
        if (!eng->maintainer()) return app::http_error(404, std::string(kMaintainerOff));
        return std::nullopt;
    };
    // llama.cpp ships with the app inside astrala-engine: nothing to install (the UI shows `reason`).
    auto llama_state = [eng]() {
        return Json::object({{"available", Json(eng->llama_available())}, {"pin", Json(std::string(kEngineLabel))},
                             {"can_install", Json(false)}, {"reason", Json(std::string(kEngineShipsWithApp))},
                             {"job", Json()}});
    };

    if (auto st = routes.get("/api/engines", [eng, policy, llama_state](Context&) -> HandlerResult {
            Json comps = eng->list();
            Json kinds = Json::array();
            for (const auto k : engine_kinds()) kinds.push_back(Json(k));
            const bool m = eng->maintainer();
            Json out = Json::object({{"kinds", std::move(kinds)}, {"policy", policy()}, {"maintainer", Json(m)},
                                     {"boot", Json::object({{"id", Json(eng->boot_id())}, {"started", Json(eng->started())}})},
                                     {"llama", llama_state()}});
            if (m) {
                out.set("components", std::move(comps));
                out.set("job", eng->public_job());
                out.set("runtimes", eng->runtimes());
            } else {   // the attribution list: nothing about other versions, nothing to change
                Json list = Json::array();
                for (std::size_t i = 0; i < comps.size(); ++i) {
                    const Json& c = comps[i];
                    Json d = Json::object();
                    for (const std::string_view k : {"id", "name", "purpose", "kind", "license", "repo", "core", "installed", "note"})
                        d.set(k, c[k]);
                    if (c["bundled"].bool_or(false)) d.set("bundled", Json(true));
                    list.push_back(std::move(d));
                }
                out.set("components", std::move(list));
            }
            return Reply(JsonReply{std::move(out), 200, {}});
        }); !st) return st;

    if (auto st = routes.get("/api/engines/setup-llama", [llama_state](Context&) -> HandlerResult {
            return Reply(JsonReply{llama_state(), 200, {}});
        }); !st) return st;

    if (auto st = routes.post("/api/engines/setup-llama", [s, eng, gate, llama_state](Context& ctx) -> HandlerResult {
            if (auto e = gate()) return std::unexpected(*e);
            const Json args = Json::object({{"tag", Json(std::string(kEngineLabel))}});
            if (!eng->llama_available()) {
                audit(*s, ctx, "setup-llama", args, false, std::string(kEngineShipsWithApp));
                return std::unexpected(app::http_error(409, std::string(kEngineShipsWithApp)));
            }
            audit(*s, ctx, "setup-llama", args, true, "already");
            Json r = llama_state();
            r.set("already", Json(true));
            return Reply(JsonReply{std::move(r), 200, {}});
        }); !st) return st;

    if (auto st = routes.post("/api/engines/check", [s, eng, maint](Context& ctx) -> HandlerResult {
            if (auto e = maint()) return std::unexpected(*e);
            auto data = body_of(ctx);
            if (!data) return std::unexpected(data.error());
            auto cid = str_field(*data, "id", false);
            if (!cid) return std::unexpected(cid.error());
            const bool force = (*data)["force"].is_bool() && (*data)["force"].bool_or(false);
            if (!cid->empty()) {
                const Component* c = find_component(*cid);
                if (c == nullptr || c->index.empty())
                    return std::unexpected(app::http_error(404, "Unknown component, or it has no version list."));
                (void)eng->check(*cid, force);
            } else {
                eng->check_all(force);
            }
            audit(*s, ctx, "check", Json::object({{"id", Json(cid->empty() ? std::string("all") : *cid)}}), true);
            return Reply(JsonReply{Json::object({{"components", eng->list()}}), 200, {}});
        }); !st) return st;

    if (auto st = routes.post("/api/engines/preview", [s, eng, maint, gate](Context& ctx) -> HandlerResult {
            if (auto e = maint()) return std::unexpected(*e);
            if (auto e = gate()) return std::unexpected(*e);
            auto data = body_of(ctx);
            if (!data) return std::unexpected(data.error());
            auto cid = str_field(*data, "id");
            if (!cid) return std::unexpected(cid.error());
            auto version = str_field(*data, "version");
            if (!version) return std::unexpected(version.error());
            auto out = eng->preview(*cid, *version);
            if (!out) {
                if (out.error().type == "KeyError") return std::unexpected(app::http_error(404, "Unknown component."));
                if (out.error().type == "ValueError") return std::unexpected(app::http_error(400, out.error().message));
                return std::unexpected(app::http_error(502, cut(out.error().message, 1500)));
            }
            audit(*s, ctx, "preview", Json::object({{"id", Json(*cid)}, {"version", Json(*version)}}), true);
            return Reply(JsonReply{std::move(*out), 200, {}});
        }); !st) return st;

    if (auto st = routes.post("/api/engines/install", [s, eng, maint, gate](Context& ctx) -> HandlerResult {
            if (auto e = maint()) return std::unexpected(*e);
            if (auto e = gate()) return std::unexpected(*e);
            auto data = body_of(ctx);
            if (!data) return std::unexpected(data.error());
            auto cid = str_field(*data, "id");
            if (!cid) return std::unexpected(cid.error());
            auto version = str_field(*data, "version");
            if (!version) return std::unexpected(version.error());
            const bool confirm = (*data)["confirm_core"].is_bool() && (*data)["confirm_core"].bool_or(false);
            const Json args = Json::object({{"id", Json(*cid)}, {"version", Json(*version)}});
            auto job = eng->start(*cid, *version, ctx.me().id, confirm);
            if (!job) {
                const auto& e = job.error();
                if (e.type == "KeyError") return std::unexpected(app::http_error(404, "Unknown component."));
                if (e.type == "PermissionError") {
                    audit(*s, ctx, "install", args, false, e.message);
                    return std::unexpected(app::http_error(409, e.message));
                }
                if (e.type == "ValueError") return std::unexpected(app::http_error(400, e.message));
                return std::unexpected(app::http_error(409, cut(e.message, 1500)));
            }
            audit(*s, ctx, "install", args, true, "started");
            return Reply(JsonReply{std::move(*job), 200, {}});
        }); !st) return st;

    if (auto st = routes.get("/api/engines/job", [eng, maint](Context&) -> HandlerResult {
            if (auto e = maint()) return std::unexpected(*e);
            return Reply(JsonReply{Json::object({{"job", eng->public_job()}}), 200, {}});
        }); !st) return st;

    if (auto st = routes.get("/api/engines/job/events", [s, eng, maint](Context& ctx) -> HandlerResult {
            if (auto e = maint()) return std::unexpected(*e);
            auto listener = std::make_shared<Engines::Listener>();
            eng->add_listener(listener);
            app::RunSpec spec;
            spec.request_id = s->runs().request_id("");
            spec.owner = ctx.me();
            spec.kind = "run";
            spec.body = [eng, listener](const app::EmitFn& emit, std::stop_token stop) -> Status {
                struct Detach {
                    std::shared_ptr<Engines> e;
                    std::shared_ptr<Engines::Listener> l;
                    ~Detach() { e->remove_listener(l); }
                } detach{eng, listener};
                if (!emit(Json::object({{"type", Json("job")}, {"job", eng->public_job()}}))) return {};
                if (!eng->busy()) return {};
                while (!stop.stop_requested()) {
                    std::unique_lock lock(listener->mutex);
                    listener->cv.wait_for(lock, stop, kKeepAlive, [&] { return !listener->events.empty(); });
                    while (!listener->events.empty()) {
                        Json ev = std::move(listener->events.front());
                        listener->events.pop_front();
                        lock.unlock();
                        const bool done = ev["type"].str() == "done";
                        if (!emit(std::move(ev)) || done) return {};
                        lock.lock();
                    }
                }
                return {};
            };
            auto run = s->runs().start(std::move(spec));
            if (!run) {
                eng->remove_listener(listener);
                return std::unexpected(app::to_http_error(run.error()));
            }
            return Reply(app::StreamReply{std::move(*run), {{"Cache-Control", "no-store"}}, true});
        }, app::RouteOptions{.stream = true}); !st) return st;

    if (auto st = routes.get("/api/engines/history", [eng, maint](Context&) -> HandlerResult {
            if (auto e = maint()) return std::unexpected(*e);
            return Reply(JsonReply{Json::object({{"history", eng->history(kHistoryLimit)}}), 200, {}});
        }); !st) return st;

    if (auto st = routes.post("/api/engines/runtime", [s, eng, maint, gate](Context& ctx) -> HandlerResult {
            if (auto e = maint()) return std::unexpected(*e);
            if (auto e = gate()) return std::unexpected(*e);
            auto data = body_of(ctx);
            if (!data) return std::unexpected(data.error());
            auto tag = str_field(*data, "tag");
            if (!tag) return std::unexpected(tag.error());
            const std::string before = "bundled";   // the only runtime: llama.cpp in astrala-engine
            if (auto r = eng->select_runtime(*tag); !r) {
                audit(*s, ctx, "runtime", Json::object({{"tag", Json(*tag)}}), false, r.error().message);
                return std::unexpected(app::http_error(400, r.error().message));
            }
            audit(*s, ctx, "runtime", Json::object({{"tag", Json(*tag)}}), true);
            db::NamedParams row{{"ts", db::Value(s->clock().now())}, {"user_id", db::Value(ctx.me().id)},
                                {"component", db::Value("llama-cpp")}, {"from_version", db::Value(before)},
                                {"to_version", db::Value(*tag)}, {"result", db::Value("selected")},
                                {"detail", db::Value("Active llama.cpp runtime changed; restart Astrala or reload the model.")}};
            (void)s->db().insert("engine_history", row);
            return Reply(JsonReply{Json::object({{"runtimes", eng->runtimes()}}), 200, {}});
        }); !st) return st;

    // One-time import of the user's own Hugging Face cache (platform::import_hf_cache): GET lists the repositories
    // Astrala can use (no MLX), POST {"confirm": true, "repos": [...]?} moves them into <data>/models/hub. Admin only
    // (route policy ^/api/engines); nothing happens unless the POST is made.
    if (auto st = routes.get("/api/engines/hf-import", [s](Context&) -> HandlerResult {
            const auto source = platform::legacy_hf_hub_dir();
            auto list = platform::list_importable(source, s->paths().hf_hub);
            if (!list) return std::unexpected(app::http_error(400, list.error().message));
            Json repos = Json::array();
            for (const auto& c : *list)
                repos.push_back(Json::object({{"folder", Json(c.folder)}, {"repo", Json(c.repo_id)}, {"kind", Json(c.kind)},
                                              {"bytes", Json(static_cast<std::int64_t>(std::min<std::uintmax_t>(c.bytes, INT64_MAX)))},
                                              {"already_present", Json(c.already_present)}}));
            return Reply(JsonReply{Json::object({{"source", Json(source.string())}, {"dest", Json(s->paths().hf_hub)},
                                                 {"repos", std::move(repos)}}), 200, {}});
        }); !st) return st;

    if (auto st = routes.post("/api/engines/hf-import", [s](Context& ctx) -> HandlerResult {
            auto raw = ctx.bytes(kImportBodyMax);
            if (!raw) {
                if (raw.error().status == 413) return std::unexpected(app::http_error(413, "Request too large."));
                return std::unexpected(raw.error());
            }
            auto data = Json::parse(raw->empty() ? std::string_view("{}") : std::string_view(*raw));
            if (!data || !data->is_object()) return std::unexpected(app::http_error(400, "Expected a JSON object."));
            if (!(*data)["confirm"].bool_or(false))
                return std::unexpected(app::http_error(400, "Set \"confirm\": true to move the listed repositories."));
            platform::ImportOptions opts;
            if (const Json* repos = data->find("repos"); repos != nullptr && !repos->is_null()) {
                if (!repos->is_array() || repos->size() > kImportReposMax)
                    return std::unexpected(app::http_error(400, "'repos' must be a list of repository names."));
                for (std::size_t i = 0; i < repos->size(); ++i) {
                    const Json& r = (*repos)[i];
                    if (!r.is_string() || r.str().empty() || r.str().size() > 300)
                        return std::unexpected(app::http_error(400, "'repos' must be a list of repository names."));
                    opts.only.push_back(r.str());
                }
                if (opts.only.empty()) return std::unexpected(app::http_error(400, "'repos' is empty."));
            }
            auto done = platform::import_hf_cache(platform::legacy_hf_hub_dir(), s->paths().hf_hub, opts);
            if (!done) {
                audit(*s, ctx, "hf_import", Json::object({{"repos", Json(static_cast<std::int64_t>(opts.only.size()))}}), false,
                      done.error().message);
                return std::unexpected(app::http_error(400, done.error().message));
            }
            Json results = Json::array();
            std::int64_t moved = 0;
            for (const auto& o : *done) {
                moved += o.moved ? 1 : 0;
                results.push_back(Json::object({{"folder", Json(o.folder)}, {"moved", Json(o.moved)}, {"method", Json(o.method)},
                                                {"error", o.error.empty() ? Json() : Json(o.error)}}));
            }
            audit(*s, ctx, "hf_import", Json::object({{"moved", Json(moved)}, {"listed", Json(static_cast<std::int64_t>(done->size()))}}),
                  true);
            return Reply(JsonReply{Json::object({{"results", std::move(results)}}), 200, {}});
        }); !st) return st;

    if (auto st = routes.post("/api/engines/restart", [s, eng, gate](Context& ctx) -> HandlerResult {
            if (auto e = gate()) return std::unexpected(*e);
            if (eng->busy()) return std::unexpected(app::http_error(409, "A change is still running."));
            // engines.request_restart: the server's handler stops gracefully and re-executes itself (same pid).
            if (auto r = s->request_restart(); !r) {
                audit(*s, ctx, "restart", Json::object(), false, r.error().message);
                return std::unexpected(app::http_error(409, r.error().message));
            }
            audit(*s, ctx, "restart", Json::object(), true);
            return Reply(JsonReply{Json::object({{"restarting", Json(true)}, {"boot", Json(eng->boot_id())}}), 200, {}});
        }); !st) return st;

    return routes.get("/api/engines/boot", [eng](Context&) -> HandlerResult {
        return Reply(JsonReply{Json::object({{"id", Json(eng->boot_id())}, {"started", Json(eng->started())}}), 200, {}});
    });
}

}   // namespace astrala::appmgmt
