// The web layer and scheduler of dataops: port of astrala/features/dataops.py (_admin, get_schedule, _interval,
// _options, _run_backup, _after_db, _restore, maintenance, install with its 12 routes) and the prune of
// astrala/usage.py that maintenance calls.
#include <format>
#include "routes.hpp"


#include <atomic>
#include <charconv>
#include <cmath>
#include <memory>
#include <mutex>

#include "astrala/app/context.hpp"
#include "astrala/app/errors.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/log.hpp"
#include "astrala/app/store_impl.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/db/schema.hpp"
#include "astrala/feat_dataops/redact.hpp"
#include "dataops.hpp"
#include "osfile.hpp"

namespace astrala::feat_dataops {

namespace {

using app::Context;
using app::HandlerResult;
using app::http_error;
using app::JsonReply;
using app::RawReply;
using app::Reply;

constexpr std::string_view kSchemaSql =
#include "schema.sql.inc"
    ;

// The module globals of features/dataops.py: _busy, JOB, RESTART. One per installed application.
struct State {
    std::atomic<bool> busy{false};   // _busy: one backup / restore at a time (released by whichever thread holds it)
    std::mutex mutex;                // guards job and restart
    Json job = Json::object();
    Json restart = Json::object({{"required", false}});

    [[nodiscard]] bool try_acquire() noexcept {
        bool expected = false;
        return busy.compare_exchange_strong(expected, true);
    }
    void release() noexcept { busy.store(false); }
    Json job_copy() {
        std::lock_guard lock(mutex);
        return job;
    }
};

// Holds _busy for a scope (released on every path).
class BusyGuard {
public:
    explicit BusyGuard(State& s) noexcept : s_(s), held_(s.try_acquire()) {}
    ~BusyGuard() {
        if (held_) s_.release();
    }
    BusyGuard(const BusyGuard&) = delete;
    BusyGuard& operator=(const BusyGuard&) = delete;
    [[nodiscard]] bool held() const noexcept { return held_; }

private:
    State& s_;
    bool held_;
};

Env env_of(app::Services& svc) {
    return Env{svc.paths().data, db::kCoreSchemaVersion, std::string(svc.version())};
}

std::optional<HandlerResult> admin_only(Context& ctx) {   // _admin
    if (ctx.services().config().is_server() && !ctx.me().is_admin()) {
        return HandlerResult(std::unexpected(http_error(403, "Only an administrator can do this.")));
    }
    return std::nullopt;
}

app::HttpError bad(const Error& e) {   // _bad for BackupError, else the general mapping
    if (e.code == "backup") return http_error(400, e.message);
    return app::to_http_error(e);
}

Json get_schedule(app::Services& svc) {
    Json out = Json::object({{"frequency", "off"}, {"keep", 7}, {"knowledge", true}, {"uploads", true}, {"images", false}, {"lora", false}});
    auto s = db::kv_get(svc.db(), kScheduleKey);
    if (s && s->is_object()) {
        for (const auto& [k, v] : s->members()) out.set(k, v);
    }
    return out;
}

std::int64_t frequency_seconds(const Json& f) {
    if (!f.is_string()) return -1;
    if (f.str() == "off") return 0;
    if (f.str() == "daily") return 86400;
    if (f.str() == "weekly") return 7 * 86400;
    return -1;
}

double interval(const Json& freq) {   // _interval
    const std::int64_t base = std::max<std::int64_t>(0, frequency_seconds(freq));
    if (base != 0) {
        if (auto o = app::path_env("DATAOPS_INTERVAL"); o && !o->empty()) {
            double d = 0;
            std::string_view s = *o;
            while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
            while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
            const auto r = std::from_chars(s.data(), s.data() + s.size(), d);
            if (r.ec == std::errc() && r.ptr == s.data() + s.size() && std::isfinite(d)) return std::max(1.0, d);
        }
    }
    return static_cast<double>(base);
}

Options options_from(const Json& body) {   // _options
    const Json& inc = body["include"].is_object() ? body["include"] : body;
    Options o;
    auto flag = [&](std::string_view k) { return inc.find(k) == nullptr || inc[k].truthy(); };
    o.knowledge = flag("knowledge");
    o.uploads = flag("uploads");
    o.images = flag("images");
    o.lora = flag("lora");
    return o;
}

std::size_t code_points(std::string_view s) {
    std::size_t n = 0;
    for (const char c : s) {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++n;
    }
    return n;
}

std::string error_text(const Error& e) {   // f"{type(e).__name__}: {e}" / str(e)
    return e.message;
}

// _run_backup: creates a backup in this thread, recording progress in JOB.
Result<Json> run_backup(State& state, const Options& opts, const Env& env) {
    std::string id = crypto::token_hex(6).value_or("000000000000");
    {
        std::lock_guard lock(state.mutex);
        state.job = Json::object({{"id", id}, {"kind", opts.kind}, {"state", "running"}, {"stage", "Starting"}, {"done", 0}, {"total", 0},
                                  {"started", py::now()}});
    }
    Progress pg;
    pg.cb = [&state](const Progress& p) {
        std::lock_guard lock(state.mutex);
        state.job.set("stage", p.stage);
        state.job.set("done", static_cast<std::int64_t>(p.done));
        state.job.set("total", static_cast<std::int64_t>(p.total));
    };
    auto out = create_backup(opts, env, &pg);
    std::lock_guard lock(state.mutex);
    if (out) {
        state.job.set("state", "done");
        state.job.set("result", *out);
        state.job.set("finished", py::now());
        state.job.set("stage", "Done");
    } else {
        state.job.set("state", "error");
        state.job.set("error", error_text(out.error()));
        state.job.set("finished", py::now());
    }
    return out;
}

// _after_db, after the swap: the core migration already ran on the staged copy (restore.cpp), so here every
// installed feature's schema is re-run (SchemaMaintenance::reapply_all, the start-up code path; Python ignores a
// module whose SCHEMA fails, so a failure is logged and the restore goes on) and every login session ends.
Result<Json> after_db(app::Services& svc) {
    if (auto r = db::apply_core_schema(svc.db()); !r) return std::unexpected(r.error());
    if (auto sm = svc.find<app::SchemaMaintenance>()) {
        if (auto s = sm->reapply_all(); !s) log::warning("dataops: re-applying a schema after the restore failed: {}", s.error().message);
    } else {
        (void)svc.db().script(kSchemaSql);
    }
    if (auto t = svc.db().table_exists("auth_sessions"); t && *t) {
        if (auto d = svc.db().execute("DELETE FROM auth_sessions"); !d) return std::unexpected(d.error());
    }
    return Json::array();
}

Result<Json> do_restore(app::Services& svc, State& state, std::string_view token, const Json& automations) {   // _restore
    const Env env = env_of(svc);
    auto st = load_staged(token, env.data);
    if (!st) return std::unexpected(st.error());
    const bool uploaded = st->source.starts_with("uploaded-") || (st->manifest["kind"].is_string() && st->manifest["kind"].str() == "uploaded");
    bool off = uploaded;
    if (automations.is_string() && (automations.str() == "off" || automations.str() == "keep")) off = automations.str() == "off";
    Options so;
    so.kind = "safety";
    so.include_secrets = true;
    so.confirm_plaintext_secrets = true;
    so.note = py::head("before restoring " + st->source, 200);
    auto safety = create_backup(so, env);
    if (!safety) return std::unexpected(safety.error());
    auto bdir = backups_dir(env.data);
    if (!bdir) return std::unexpected(bdir.error());
    const std::string sname = (*safety)["name"].str();
    ApplyHooks hooks{&svc.db(), [&]() -> Result<Json> { return after_db(svc); }};
    auto report = apply(*st, env, hooks, {*bdir / sname, *bdir / (sname + ".json")}, off);
    if (!report) return std::unexpected(report.error());
    if (!(*report)["migrated"].is_array()) report->set("migrated", Json::array());
    report->set("safety_backup", sname);
    // Reload what the server keeps in memory: svc.store.__init__(), then (Python's svc.presets.load() position) every
    // after-restore listener of the packages. Errors are logged and ignored, as in Python.
    if (auto r = svc.settings().reload(); !r) log::warning("dataops: settings reload after the restore failed: {}", r.error().message);
    if (const std::size_t failed = svc.run_after_restore(); failed != 0) {
        log::warning("dataops: {} after-restore listener(s) failed; the restore itself succeeded", failed);
    }
    {
        std::lock_guard lock(state.mutex);
        state.restart.set("required", true);
        state.restart.set("at", py::now());
        state.restart.set("source", st->source);
    }
    report->set("restart_required", true);
    return report;
}

std::string disposition(std::string_view filename) { return std::format("attachment; filename=\"{}\"", filename); }

Status add_routes(app::Routes& routes, app::Services& svc, const std::shared_ptr<State>& state) {
    app::Services* s = &svc;

    if (auto st = routes.get("/api/dataops/backups", [s, state](Context& ctx) -> HandlerResult {
            if (auto a = admin_only(ctx)) return std::move(*a);
            auto items = list_backups(s->paths().data);
            if (!items) return std::unexpected(bad(items.error()));
            std::int64_t total = 0;
            for (const Json& b : items->items()) total += b["size"].int_or(0);
            auto sstate = db::kv_get(s->db(), kStateKey);
            Json schedule_state = sstate && sstate->truthy() ? *sstate : Json::object();
            Json restart;
            {
                std::lock_guard lock(state->mutex);
                restart = state->restart;
            }
            return Reply(JsonReply{Json::object({{"backups", *items}, {"total_bytes", total}, {"schedule", get_schedule(*s)},
                                                 {"schedule_state", schedule_state}, {"job", state->job_copy()},
                                                 {"busy", state->busy.load()}, {"restart", restart},
                                                 {"parts", Json(Json::Array{Json("knowledge"), Json("uploads"), Json("images"), Json("lora")})}}),
                                   200, {}});
        }); !st) return st;

    if (auto st = routes.post("/api/dataops/backups", [s, state](Context& ctx) -> HandlerResult {
            if (auto a = admin_only(ctx)) return std::move(*a);
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Json& pw = (*body)["password"];
            std::string password;
            if (pw.truthy()) {
                if (!pw.is_string() || code_points(pw.str()) > kMaxPasswordChars) return std::unexpected(http_error(400, "Invalid password."));
                password = pw.str();
            }
            if (!password.empty() && code_points(password) < kMinPasswordChars) {
                return std::unexpected(http_error(400, "Use a password of at least 8 characters."));
            }
            const bool secrets = (*body)["include_secrets"].truthy();
            const Json& confirm = (*body)["confirm_plaintext_secrets"];
            const bool confirmed = confirm.is_bool() && confirm.bool_or(false);
            if (secrets && password.empty() && !confirmed) {
                return std::unexpected(http_error(400, "Secrets in an unencrypted backup need an explicit second confirmation."));
            }
            Options opts = options_from(*body);
            opts.include_secrets = secrets;
            opts.password = password;
            opts.kind = "manual";
            opts.note = py::head((*body)["note"].truthy() ? py::str((*body)["note"]) : "", kMaxNoteChars);
            opts.confirm_plaintext_secrets = confirmed;
            if (!state->try_acquire()) return std::unexpected(http_error(409, "Another backup or restore is running."));
            Json job = Json::object({{"state", "running"}, {"stage", "Starting"}, {"done", 0}, {"total", 0}, {"kind", "manual"}});
            {
                std::lock_guard lock(state->mutex);
                state->job = job;
            }
            const Env env = env_of(*s);
            auto submitted = s->background().submit("astrala-backup", [state, opts, env](std::stop_token) {
                (void)run_backup(*state, opts, env);
                state->release();
            });
            if (!submitted) {
                state->release();
                return std::unexpected(app::to_http_error(submitted.error()));
            }
            return Reply(JsonReply{Json::object({{"started", true}, {"job", job}}), 200, {}});
        }); !st) return st;

    if (auto st = routes.get("/api/dataops/job", [state](Context& ctx) -> HandlerResult {
            if (auto a = admin_only(ctx)) return std::move(*a);
            return Reply(JsonReply{state->job_copy(), 200, {}});
        }); !st) return st;

    if (auto st = routes.get("/api/dataops/backups/{name}", [s](Context& ctx) -> HandlerResult {
            if (auto a = admin_only(ctx)) return std::move(*a);
            auto p = backup_path(ctx.path_param("name"), s->paths().data);
            if (!p) return std::unexpected(http_error(404, p.error().message));
            return Reply(RawReply{200, "application/octet-stream", {{"Content-Disposition", disposition(p->filename().string())}},
                                  app::FileBody{p->string(), true}});
        }); !st) return st;

    if (auto st = routes.del("/api/dataops/backups/{name}", [s](Context& ctx) -> HandlerResult {
            if (auto a = admin_only(ctx)) return std::move(*a);
            if (auto d = delete_backup(ctx.path_param("name"), s->paths().data); !d) {
                if (d.error().code == "backup") return std::unexpected(http_error(404, d.error().message));
                return std::unexpected(app::to_http_error(d.error()));
            }
            return Reply(JsonReply{Json::object({{"ok", true}}), 200, {}});
        }); !st) return st;

    if (auto st = routes.put("/api/dataops/schedule", [s](Context& ctx) -> HandlerResult {
            if (auto a = admin_only(ctx)) return std::move(*a);
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Json freq = body->find("frequency") != nullptr ? (*body)["frequency"] : Json("off");
            if (frequency_seconds(freq) < 0) return std::unexpected(http_error(400, "frequency must be off, daily or weekly."));
            const Json keep_v = body->find("keep") != nullptr ? (*body)["keep"] : Json(7);
            auto keep = py::to_int(keep_v);
            if (!keep) return std::unexpected(http_error(400, "keep must be a number."));
            if (*keep < 1 || *keep > kMaxKeep) return std::unexpected(http_error(400, std::format("keep must be between 1 and {}.", kMaxKeep)));
            Json sched = get_schedule(*s);
            sched.set("frequency", freq);
            sched.set("keep", *keep);
            for (const std::string_view k : {"knowledge", "uploads", "images", "lora"}) {
                if (body->find(k) != nullptr) sched.set(k, (*body)[k].truthy());
            }
            if (auto w = db::kv_set(s->db(), kScheduleKey, sched); !w) return std::unexpected(app::to_http_error(w.error()));
            return Reply(JsonReply{sched, 200, {}});
        }); !st) return st;

    // The raw archive as the request body, streamed to a private temp file (0600) by the core while it is read
    // (RouteOptions::streaming_body): never held in memory; the caller's body cap (anonymous / signed-in / local)
    // applies while reading. Python writes `.upload-*` in backups/ and checks Limits.max_total_bytes (128 GiB),
    // which the request cap always reaches first. The temp file is renamed into backups/ or removed by the core.
    if (auto st = routes.post("/api/dataops/restore/upload", [s](Context& ctx) -> HandlerResult {
            if (auto a = admin_only(ctx)) return std::move(*a);
            auto bdir = backups_dir(s->paths().data);
            if (!bdir) return std::unexpected(app::to_http_error(bdir.error()));
            auto up = ctx.body_to_file();
            if (!up) return std::unexpected(up.error());
            if (up->size > static_cast<std::uint64_t>(Limits{}.max_total_bytes)) return std::unexpected(http_error(413, "Too large."));
            std::string head(16, '\0');
            {
                fs::Fd fd = osf::open_read(up->temp_path, true);
                if (!fd.valid()) return std::unexpected(http_error(500, "Internal Server Error"));
                const long n = osf::read(fd.get(), head.data(), head.size());
                head.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
            }
            std::string_view suffix;
            if (head.starts_with(kEncMagic)) suffix = ".zip.enc";
            else if (head.starts_with(std::string_view("PK\x03\x04", 4))) suffix = ".zip";
            else return std::unexpected(http_error(400, "This is not an Astrala backup (expected a .zip or .zip.enc file)."));
            const std::string name = std::format("uploaded-{}-{}{}", py::strftime_local("%Y%m%d-%H%M%S", py::now()),
                                                 crypto::token_hex(2).value_or("0000"), suffix);
            const stdfs::path dst = *bdir / name;
            if (!osf::rename(up->temp_path, dst)) {
                // another volume (runtime/ elsewhere): copy, then the core removes the temp file
                std::error_code ec;
                stdfs::copy_file(up->temp_path, dst, stdfs::copy_options::none, ec);
                if (ec) {
                    stdfs::remove(dst, ec);
                    return std::unexpected(http_error(500, "Internal Server Error"));
                }
            }
            osf::set_mode(dst, 0600);
            (void)fs::write_file_atomic(*bdir / (name + ".json"),
                                        py::dumps(Json::object({{"kind", "uploaded"}, {"created_at", py::now()}})), 0600);
            return Reply(JsonReply{Json::object({{"name", name}, {"size", static_cast<std::int64_t>(up->size)}}), 200, {}});
        }, app::RouteOptions{.streaming_body = true}); !st) return st;

    if (auto st = routes.post("/api/dataops/restore/inspect", [s, state](Context& ctx) -> HandlerResult {
            if (auto a = admin_only(ctx)) return std::move(*a);
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            BusyGuard busy(*state);
            if (!busy.held()) return std::unexpected(http_error(409, "Another backup or restore is running."));
            const Env env = env_of(*s);
            auto p = backup_path((*body)["name"].truthy() ? py::str((*body)["name"]) : "", env.data);
            if (!p) return std::unexpected(http_error(400, p.error().message));
            const Json& pw = (*body)["password"];
            auto st = stage(*p, pw.is_string() ? std::string_view(pw.str()) : std::string_view(), env);
            if (!st) return std::unexpected(bad(st.error()));
            auto pv = preview(*st, env);
            if (!pv) return std::unexpected(bad(pv.error()));
            return Reply(JsonReply{*pv, 200, {}});
        }); !st) return st;

    if (auto st = routes.post("/api/dataops/restore/apply", [s, state](Context& ctx) -> HandlerResult {
            if (auto a = admin_only(ctx)) return std::move(*a);
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Json& confirm = (*body)["confirm"];
            if (!(confirm.is_string() && confirm.str() == "RESTORE")) return std::unexpected(http_error(400, R"(Confirm with {"confirm": "RESTORE"}.)"));
            BusyGuard busy(*state);
            if (!busy.held()) return std::unexpected(http_error(409, "Another backup or restore is running."));
            const std::string token = (*body)["token"].truthy() ? py::str((*body)["token"]) : "";
            auto r = do_restore(*s, *state, token, (*body)["automations"]);
            if (!r) return std::unexpected(bad(r.error()));
            return Reply(JsonReply{*r, 200, {}});
        }); !st) return st;

    if (auto st = routes.post("/api/dataops/restore/cancel", [s](Context& ctx) -> HandlerResult {
            if (auto a = admin_only(ctx)) return std::move(*a);
            return Reply(JsonReply{Json::object({{"cleared", clear_staging(s->paths().data)}}), 200, {}});
        }); !st) return st;

    if (auto st = routes.get("/api/dataops/me/export", [s](Context& ctx) -> HandlerResult {
            auto redact_q = ctx.query_int("redact");
            if (!redact_q) return std::unexpected(redact_q.error());
            const bool redact_secrets = redact_q->value_or(1) != 0;
            const app::Principal& p = ctx.me();
            auto out = export_user(s->paths().db_path, p.id, redact_secrets, s->paths().uploads, s->version());
            if (!out) return std::unexpected(app::to_http_error(out.error()));
            std::string safe;
            std::size_t n = 0;
            for (std::size_t i = 0; i < p.id.size() && n < 40; ++n) {
                const auto c = static_cast<unsigned char>(p.id[i]);
                const std::size_t len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
                const bool ok = len == 1 && ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-');
                safe.push_back(ok ? static_cast<char>(c) : '-');
                i += std::min(len, p.id.size() - i);
            }
            return Reply(RawReply{200, "application/zip", {{"Content-Disposition", disposition(std::format("astrala-my-data-{}.zip", safe))}},
                                  std::move(out->first)});
        }); !st) return st;

    if (auto st = routes.post("/api/dataops/me/delete", [s](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const app::Principal me = ctx.me();
            const Json& confirm = (*body)["confirm"];
            if (!(confirm.is_string() && confirm.str() == "DELETE")) return std::unexpected(http_error(400, R"(Confirm with {"confirm": "DELETE"}.)"));
            std::vector<std::string> agents;
            if (auto rows = s->db().query("SELECT id FROM agents WHERE owner_id=?", {db::Value(me.id)})) {
                for (const auto& r : *rows) agents.emplace_back(r.text_or("id", ""));
            }
            for (const auto& aid : agents) (void)s->studio().remove(me, aid);   // the studio deletes and calls its hooks
            auto counts = delete_user_data(s->db(), me.id, s->paths().data, &s->audit());
            if (!counts) return std::unexpected(app::to_http_error(counts.error()));
            counts->set("agents", static_cast<std::int64_t>(agents.size()));
            return Reply(JsonReply{Json::object({{"ok", true}, {"deleted", *counts}}), 200, {}});
        }); !st) return st;
    return {};
}

}   // namespace

Status install(app::Routes& routes, app::Services& svc) {
    auto state = std::make_shared<State>();
    if (auto p = svc.provide<State>(state); !p) return p;
    if (auto p = svc.provide<Redactor>(std::make_shared<Redactor>()); !p) return p;
    return add_routes(routes, svc, state);
}

Json maintenance(app::Services& svc) {
    const Env env = env_of(svc);
    (void)clear_staging(env.data, 86400);
    {   // usage.prune(svc.db)
        auto& d = svc.db();
        if (auto t = d.one("SELECT 1 AS x FROM sqlite_master WHERE type='trigger' AND name='usage_ledger_replies'"); t && !*t) (void)d.script(kSchemaSql);
        const auto cutoff = static_cast<std::int64_t>(std::floor((py::now() - static_cast<double>(kUsageKeepDays * 86400)) / static_cast<double>(kUsageBucket)));
        (void)d.execute("DELETE FROM usage_ledger WHERE bucket<?", {db::Value(cutoff)});
    }
    const Json sched = get_schedule(svc);
    const double every = interval(sched["frequency"]);
    if (every == 0) return Json::object({{"scheduled", "off"}});
    Json state = Json::object();
    if (auto s = db::kv_get(svc.db(), kStateKey); s && s->is_object()) state = *s;
    const double last = state["last_run"].truthy() ? state["last_run"].double_or(0) : 0;
    if (py::now() - last < every - std::min(3600.0, every * 0.04)) return Json::object({{"scheduled", "not due"}});
    auto shared = svc.find<State>();
    if (!shared) return Json::object({{"scheduled", "busy"}});
    BusyGuard busy(*shared);
    if (!busy.held()) return Json::object({{"scheduled", "busy"}});
    state.set("last_run", py::now());
    Options o;
    o.kind = "scheduled";
    o.knowledge = sched["knowledge"].truthy();
    o.uploads = sched["uploads"].truthy();
    o.images = sched["images"].truthy();
    o.lora = sched["lora"].truthy();
    auto out = run_backup(*shared, o, env);
    Result<std::vector<std::string>> removed = out ? rotate("scheduled", std::max<std::int64_t>(1, sched["keep"].truthy() ? py::to_int(sched["keep"]).value_or(1) : 1), env.data)
                                                   : Result<std::vector<std::string>>(std::unexpected(out.error()));
    if (out && removed) {
        state.set("last_ok", py::now());
        state.set("last_name", (*out)["name"]);
        state.set("last_error", Json());
        state.set("rotated", static_cast<std::int64_t>(removed->size()));
    } else {
        const Error& e = out ? removed.error() : out.error();
        state.set("last_error", std::format("{}: {}", e.code == "backup" ? "BackupError" : "OSError", e.message));
        state.set("last_error_at", py::now());
    }
    (void)db::kv_set(svc.db(), kStateKey, state);
    return Json::object({{"scheduled", state["last_name"]}, {"error", state["last_error"]}});
}

}   // namespace astrala::feat_dataops
