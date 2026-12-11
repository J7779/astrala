// The /v1 gate, per-key limits, usage recording, the request log and model choice.
// Python matched: server.py (_v1_principal, _v1_record, _prepare_run's quota part, _context_arg),
// astrala/features/apicompat.py (_principal_hook, _record_hook, _tokens_used, _short_error, _from_nobody, prune,
// _write_log, apicompat_log, aliases, resolve_model, check_model, build_params, events, read_json, prepare),
// astrala/store.py (save_data_url), astrala/presets.py (sampling).
#include <algorithm>
#include <cmath>
#include <format>

#include "astrala/app/pipeline.hpp"
#include "astrala/base/clock.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "astrala/feat_providers/manager.hpp"
#include "astrala/feat_providers/usage.hpp"
#include "astrala/media/image.hpp"
#include "apicompat_internal.hpp"
#include "astrala/feat_auth/auth.hpp"

namespace astrala::feat_apicompat {

namespace fp = feat_providers;
using app::HttpError;
using app::http_error;

namespace {

double now_s() { return clock::now_unix(); }

HttpError with_retry(int status, std::string message, std::int64_t wait) {
    HttpError e = http_error(status, std::move(message));
    e.headers.emplace_back("Retry-After", std::to_string(wait));
    return e;
}

std::int64_t retry_seconds(double retry) {
    if (!(retry > 0)) return 1;
    return retry >= 9.0e18 ? std::numeric_limits<std::int64_t>::max() : static_cast<std::int64_t>(retry) + 1;
}

db::Value opt_int(const std::optional<std::int64_t>& v) { return v ? db::Value(static_cast<long long>(*v)) : db::Value(); }
db::Value opt_real(const std::optional<double>& v) { return v ? db::Value(*v) : db::Value(); }

std::string truncate_chars(std::string_view s, std::size_t n) {
    const std::u32string u = to_u32(s);
    return u.size() <= n ? std::string(s) : from_u32(std::u32string_view(u).substr(0, n));
}

std::atomic<std::int64_t> g_writes{0};   // log writes since start (PRUNE_EVERY)

// ---- the Models seam over the providers package
class RealModels final : public Models {
public:
    explicit RealModels(app::Services& svc) : svc_(svc) {}
    Json list_models() override {
        auto r = svc_.models().list_models(false, {});
        return r && r->is_array() ? *r : Json::array();
    }
    std::string resolve(std::string_view wanted) override { return svc_.models().resolve(wanted); }
    std::string default_or_active() override {
        std::string d = svc_.models().default_model();
        if (d.empty()) {
            if (auto pm = svc_.find<fp::ProviderManager>()) d = pm->active();
        }
        return d;
    }
    bool has_provider(std::string_view id) override { return svc_.models().provider(id) != nullptr; }
    std::optional<Json> model_entry(std::string_view id) override {
        if (auto pm = svc_.find<fp::ProviderManager>()) return pm->model_entry(id);
        for (const auto& m : list_models().items()) {
            if (m["id"].string_or("") == id) return m;
        }
        return std::nullopt;
    }
    bool supports_vision(std::string_view id) override { return svc_.models().supports_vision(id); }
    std::optional<std::int64_t> context_size(std::string_view id) override { return svc_.models().context_size(id); }
    Json loaded_public() override {
        if (auto pm = svc_.find<fp::ProviderManager>()) {
            Json l = pm->loaded_public();
            if (l.is_array()) return l;
        }
        return Json::array();
    }
    Json sampling(std::string_view model_id) override {
        std::shared_ptr<fp::PresetStore> store = svc_.find<fp::PresetStore>();
        if (!store) store = fp::ini_presets(svc_.paths().presets_path);
        const auto values = store->effective(model_id);
        static constexpr std::pair<std::string_view, std::string_view> kKeys[] = {
            {"temp", "temperature"}, {"top-p", "top_p"}, {"top-k", "top_k"}, {"min-p", "min_p"},
            {"repeat-penalty", "repeat_penalty"}, {"presence-penalty", "presence_penalty"},
            {"frequency-penalty", "frequency_penalty"}, {"seed", "seed"}};
        Json out = Json::object();
        for (const auto& [key, param] : kKeys) {
            auto it = values.find(std::string(key));
            if (it == values.end()) continue;
            const std::string_view v = text::trim(it->second);
            if (param == "top_k" || param == "seed") {
                if (auto n = text::parse_int<std::int64_t>(v)) out.set(param, *n);
            } else if (auto d = text::parse_double(v)) {
                out.set(param, *d);
            }
        }
        if (auto it = values.find("astrala-max-tokens"); it != values.end() && !it->second.empty()) {
            if (auto n = text::parse_int<std::int64_t>(text::trim(it->second))) out.set("max_tokens", *n);
        }
        if (auto it = values.find("astrala-reasoning"); it != values.end()) {
            const std::string& r = it->second;
            if (r == "off" || r == "low" || r == "high" || r == "xhigh") out.set("reasoning", r);
        }
        return out;
    }
    std::expected<std::optional<std::int64_t>, HttpError> context_arg(std::string_view model_id, const Json& value) override {
        if (!value.truthy() || (value.is_string() && value.str() == "0")) return std::optional<std::int64_t>();
        if (auto mc = svc_.find<feat_chats::ModelContext>()) return mc->context_arg(model_id, value);
        // No model package to clamp with: the number is checked as Python's int() would.
        if (value.is_int()) return std::optional<std::int64_t>(value.int_or(0));
        if (value.is_number()) return std::optional<std::int64_t>(static_cast<std::int64_t>(value.double_or(0)));
        if (value.is_string()) {
            if (auto n = text::parse_int<std::int64_t>(text::trim(value.str()))) return std::optional<std::int64_t>(*n);
        }
        return std::unexpected(http_error(400, "context must be a number of tokens"));
    }
    void stream(std::string_view model_id, const app::ChatRequest& request, const app::StreamOptions& options,
                const app::ProviderSink& sink, std::stop_token stop) override {
        svc_.models().stream(model_id, request, options, sink, stop);
    }
    Result<std::vector<std::vector<float>>> embed(std::string_view model_id, const std::vector<std::string>& texts,
                                                  std::stop_token stop) override {
        return svc_.models().embed(model_id, texts, stop);
    }

private:
    app::Services& svc_;
};

// --token mode (local mode opened with --host/--token): the pipeline lets /v1 through for published agents' web
// keys, but the owner's API needs the access token (server._v1_principal, apicompat._legacy_token_check).
std::optional<HttpError> token_refusal(const app::Context& ctx) {
    const app::RequestFlags f = app::request_flags(ctx);
    if (f.token_mode && !f.token_ok) return http_error(401, "Send the access token as a Bearer token.");
    return std::nullopt;
}

}   // namespace

std::shared_ptr<Models> models_of(app::Services& svc) {
    if (auto m = svc.find<Models>()) return m;
    return std::make_shared<RealModels>(svc);
}

// ------------------------------------------------------------------------------------------------ tokens / prune
Result<std::pair<std::int64_t, std::optional<double>>> tokens_used(db::Database& db, std::string_view key_id, double since) {
    auto row = db.one("SELECT COALESCE(SUM(COALESCE(prompt_tokens,0)+COALESCE(output_tokens,0)),0) AS n, MIN(ts) AS t0 "
                      "FROM api_requests WHERE key_id=? AND ts>?",
                      {db::Value(std::string(key_id)), db::Value(since)});
    if (!row) return std::unexpected(row.error());
    if (!*row) return std::pair<std::int64_t, std::optional<double>>{0, std::nullopt};
    auto j = db::to_json(**row, db::BlobPolicy::null);
    if (!j) return std::unexpected(j.error());
    const Json& t0 = (*j)["t0"];
    return std::pair<std::int64_t, std::optional<double>>{(*j)["n"].int_or(0),
                                                          t0.is_number() ? std::optional<double>(t0.double_or(0)) : std::nullopt};
}

Result<std::int64_t> prune_log(db::Database& db, std::int64_t keep) {
    auto r = db.execute("DELETE FROM api_requests WHERE id <= (SELECT id FROM api_requests ORDER BY id DESC LIMIT 1 OFFSET ?)",
                        {db::Value(static_cast<long long>(std::max<std::int64_t>(keep, 0)))});
    if (!r) return std::unexpected(r.error());
    return std::max<std::int64_t>(r->rowcount, 0);
}

// ------------------------------------------------------------------------------------------------ the gate
std::expected<void, HttpError> check_model(const Json& key, std::string_view model_id) {
    if (!shapes::model_allowed(key, model_id)) return std::unexpected(http_error(403, "This API key may not use this model."));
    return {};
}

std::expected<V1Caller, HttpError> v1_principal(app::Context& ctx, const Json* body) {
    app::Services& svc = ctx.services();
    const app::Principal* p = ctx.principal();
    if (p == nullptr) return std::unexpected(http_error(401, "Send a personal API key or a published agent's web key as a Bearer token."));
    const app::RequestFlags flags = app::request_flags(ctx);
    if (auto e = token_refusal(ctx)) return std::unexpected(*e);
    if (flags.cross_origin || (flags.cross_site && p->via != app::Via::api_key))
        return std::unexpected(http_error(403, "Cross-origin request refused."));
    if (p->via == app::Via::session) {
        if (auto st = svc.auth().check_csrf(ctx, *p); !st) return std::unexpected(app::to_http_error(st.error()));
    }
    // Core item 31 (2026-12-09): a run has no session and so no CSRF token; as feat_auth's check_csrf_parts, it is
    // refused for every state-changing method. A run never arrives over HTTP; this gate says so explicitly.
    if (p->via == app::Via::run && ctx.method() != "GET" && ctx.method() != "HEAD" && ctx.method() != "OPTIONS")
        return std::unexpected(http_error(403, "CSRF token missing or invalid."));
    V1Caller out{*p, Json()};
    auto key = key_hook(ctx, *p, body);
    if (!key) return std::unexpected(key.error());
    out.key = std::move(*key);
    return out;
}

// apicompat._principal_hook: the per-key checks (revoked/expired, surface, rpm, tokens_day, model on
// /v1/chat/completions). The key's info, or null for a principal without a key.
std::expected<Json, HttpError> key_hook(const app::Context& ctx, const app::Principal& pr, const Json* body) {
    app::Services& svc = ctx.services();
    if (auto e = token_refusal(ctx)) return std::unexpected(*e);
    const app::Principal* p = &pr;
    if (p->via == app::Via::api_key && p->key && !p->key->key_id.empty()) {
        auto info = svc.auth().api_key(p->key->key_id);
        if (!info) return std::unexpected(http_error(500, "Internal Server Error"));
        const Json& key = *info;
        const double now = now_s();
        if (!key.is_object() || key["disabled"].truthy() || (key["expires"].truthy() && key["expires"].double_or(0) <= now))
            return std::unexpected(http_error(401, "This API key is revoked or expired."));
        const std::string_view surface = shapes::surface_of(ctx.path());
        if (key["surfaces"].truthy()) {
            bool ok = false;
            for (const auto& s : key["surfaces"].items()) ok = ok || (s.is_string() && s.str() == surface);
            if (!ok) return std::unexpected(http_error(403, std::format("This API key may not use the {} API.",
                                                                        surface.empty() ? std::string_view("None") : surface)));
        }
        if (key["rpm"].truthy()) {
            const auto [ok, retry] = svc.auth().hit("apikey:" + key["id"].str(), key["rpm"].int_or(0), 60);
            if (!ok) {
                const std::int64_t wait = retry_seconds(retry);
                return std::unexpected(with_retry(429, std::format("This API key's request limit is reached. Try again in {} s.", wait), wait));
            }
        }
        if (key["tokens_day"].truthy()) {
            auto used = tokens_used(svc.db(), key["id"].str(), now - 86400);
            if (!used) return std::unexpected(http_error(500, "Internal Server Error"));
            if (used->first >= key["tokens_day"].int_or(0)) {
                const double t0 = used->second.value_or(now);
                const double left = t0 + 86400 - now;
                const std::int64_t wait = std::max<std::int64_t>(static_cast<std::int64_t>(left) + 1, 1);
                return std::unexpected(with_retry(429, "This API key's daily token limit is used up.", wait));
            }
        }
        if (key["models"].truthy() && ctx.path() == "/v1/chat/completions") {
            std::string resolved;
            if (body != nullptr && body->is_object()) {
                auto m = models_of(svc);
                const Json& wanted = (*body)["model"];
                resolved = wanted.truthy() && wanted.is_string() ? m->resolve(wanted.str()) : m->default_or_active();
            }
            if (!shapes::model_allowed(key, resolved)) return std::unexpected(http_error(403, "This API key may not use this model."));
        }
        return key;
    }
    return Json();
}

// Usage of a /v1 route this package does not serve (/v1/mcp): one api_requests row for the request's tokens and the
// key's counters, as the apicompat_log middleware writes for every /v1 request (the replies row is the caller's).
void record_foreign(app::Services& svc, const app::Principal& p, std::string_view surface, std::string_view path,
                    std::string_view model_id, std::optional<std::int64_t> pt, std::optional<std::int64_t> ot) noexcept {
    try {
        const std::string key_id = p.via == app::Via::api_key && p.key ? p.key->key_id : std::string();
        db::NamedParams row = {
            {"ts", db::Value(now_s())},
            {"user_id", db::Value(p.id)},
            {"key_id", key_id.empty() ? db::Value() : db::Value(key_id)},
            {"surface", db::Value(std::string(surface))},
            {"method", db::Value(std::string("POST"))},
            {"path", db::Value(truncate_chars(path, 200))},
            {"model", model_id.empty() ? db::Value() : db::Value(std::string(model_id))},
            {"status", db::Value(200LL)},
            {"prompt_tokens", opt_int(pt)},
            {"output_tokens", opt_int(ot)},
            {"duration_ms", db::Value()},
            {"stream", db::Value(0LL)},
            {"error", db::Value()},
            {"user_agent", db::Value()},
        };
        if (!svc.db().insert("api_requests", row)) return;
        if (!key_id.empty()) {
            if (auto core = svc.find<feat_auth::AuthCore>())
                (void)core->users().count_api_key_use(key_id, pt.value_or(0) + ot.value_or(0), false);
        }
        if (++g_writes % kPruneEvery == 0) (void)prune_log(svc.db());
    } catch (...) {
    }
}

std::expected<void, HttpError> account_quota(app::Context& ctx, const app::Principal& p) {
    app::Services& svc = ctx.services();
    if (!svc.config().is_server()) return {};
    const Json q = svc.auth().quotas_for(p);
    if (q["requests_min"].truthy()) {
        const auto [ok, retry] = svc.auth().hit("chat:" + p.id, q["requests_min"].int_or(0), 60);
        if (!ok) {
            const std::int64_t wait = retry_seconds(retry);
            return std::unexpected(with_retry(429, std::format("Too many requests. Try again in {} s.", wait), wait));
        }
    }
    if (q["tokens_day"].truthy()) {
        auto used = fp::usage_tokens_used(svc.db(), p.id);
        if (!used) return std::unexpected(http_error(500, "Internal Server Error"));
        if (*used >= q["tokens_day"].int_or(0))
            return std::unexpected(http_error(429, "Your daily token quota is used up. It resets over the next 24 hours."));
    }
    return {};
}

void record(app::Services& svc, const app::Principal& p, std::string_view model_id, const app::GenerationStats& s,
            std::int64_t n_calls, LogInfo* info) noexcept {
    try {
        const std::string model(model_id);
        const std::string provider = model.substr(0, model.find("::"));
        (void)svc.db().execute(
            "INSERT INTO replies (user_id, session_id, ts, agent_id, agent_name, model, provider, subagent, step, "
            "prompt_tokens, cached_tokens, output_tokens, tps, ttft, elapsed, finish_reason, tool_calls) "
            "VALUES (?,NULL,?,'api','API',?,?,NULL,0,?,?,?,?,?,?,?,?)",
            {db::Value(p.id), db::Value(now_s()), db::Value(model), db::Value(provider), opt_int(s.prompt_tokens),
             opt_int(s.cached_tokens), opt_int(s.output_tokens), opt_real(s.tps), opt_real(s.ttft), opt_real(s.elapsed),
             s.finish_reason.empty() ? db::Value() : db::Value(s.finish_reason), db::Value(static_cast<long long>(n_calls))});
        if (info != nullptr) {
            info->model = model;
            info->pt = s.prompt_tokens.value_or(0);
            info->ot = s.output_tokens.value_or(0);
        }
    } catch (...) {
    }
}

void v1_record(app::Services& svc, const app::Principal& p, std::string_view model_id, const app::GenerationStats& stats,
               std::int64_t n_calls) noexcept {
    record(svc, p, model_id, stats, n_calls, nullptr);
}

// ------------------------------------------------------------------------------------------------ request log
// Python's repr() of a JSON value (str() of a list or dict): single-quoted strings unless they hold a ' and no ",
// True/False/None, ", " and ": " separators.
std::string py_repr(const Json& v) {
    if (v.is_string()) {
        const std::string& t = v.str();
        const char q = t.find('\'') != std::string::npos && t.find('"') == std::string::npos ? '"' : '\'';
        std::string out(1, q);
        for (const char c : t) {
            const auto u = static_cast<unsigned char>(c);
            if (c == q || c == '\\') {
                out += '\\';
                out += c;
            } else if (c == '\n') out += "\\n";
            else if (c == '\r') out += "\\r";
            else if (c == '\t') out += "\\t";
            else if (u < 0x20 || u == 0x7f) out += std::format("\\x{:02x}", u);
            else out += c;
        }
        return out + q;
    }
    if (v.is_array()) {
        std::string out = "[";
        bool first = true;
        for (const auto& x : v.items()) {
            if (!first) out += ", ";
            first = false;
            out += py_repr(x);
        }
        return out + "]";
    }
    if (v.is_object()) {
        std::string out = "{";
        bool first = true;
        for (const auto& [k, x] : v.members()) {
            if (!first) out += ", ";
            first = false;
            out += py_repr(Json(k)) + ": " + py_repr(x);
        }
        return out + "}";
    }
    return py_str(v);
}

std::string short_error(std::string_view raw) {
    auto obj = Json::parse(raw);
    if (!obj) {
        const std::string head = text::repair_utf8(raw.substr(0, std::min<std::size_t>(raw.size(), kLogErrorChars)));
        return head;
    }
    Json msg;
    if (obj->is_object()) msg = (*obj)["detail"].truthy() ? (*obj)["detail"] : (*obj)["error"];
    if (msg.is_object()) msg = msg["message"];
    if (!msg.truthy()) return "";
    return truncate_chars(msg.is_string() ? msg.str() : py_repr(msg), kLogErrorChars);
}

LogSnapshot log_snapshot(app::Context& ctx, std::string_view surface, double t0) {
    LogSnapshot s;
    const app::Principal* p = ctx.principal();
    s.has_principal = p != nullptr;
    if (p != nullptr) {
        s.user_id = p->id;
        if (p->via == app::Via::api_key && p->key) s.key_id = p->key->key_id;
    }
    s.cross_origin = app::request_flags(ctx).cross_origin;
    s.surface = std::string(surface);
    s.method = std::string(ctx.method().substr(0, 8));
    s.path = truncate_chars(ctx.path(), 200);
    s.user_agent = truncate_chars(ctx.header("user-agent").value_or(""), kLogUserAgentChars);
    s.t0 = t0;
    return s;
}

void write_log_row(app::Services& svc, const LogSnapshot& s, const LogInfo& info, int status) noexcept {
    try {
        // A refused request from nobody (no principal, or a foreign Origin) is not the owner's API traffic.
        if (status >= 400 && status < 500 && (!s.has_principal || s.cross_origin)) return;
        const bool show_error = status >= 400 || !info.error.empty();
        db::NamedParams row = {
            {"ts", db::Value(s.t0)},
            {"user_id", s.has_principal ? db::Value(s.user_id) : db::Value()},
            {"key_id", s.key_id.empty() ? db::Value() : db::Value(s.key_id)},
            {"surface", db::Value(s.surface)},
            {"method", db::Value(s.method)},
            {"path", db::Value(s.path)},
            {"model", info.model.empty() ? db::Value() : db::Value(info.model)},
            {"status", db::Value(static_cast<long long>(status))},
            {"prompt_tokens", opt_int(info.pt)},
            {"output_tokens", opt_int(info.ot)},
            {"duration_ms", db::Value(static_cast<long long>((now_s() - s.t0) * 1000))},
            {"stream", db::Value(static_cast<long long>(info.stream ? 1 : 0))},
            {"error", show_error && !info.error.empty() ? db::Value(info.error) : db::Value()},
            {"user_agent", s.user_agent.empty() ? db::Value() : db::Value(s.user_agent)},
        };
        if (!svc.db().insert("api_requests", row)) return;
        if (!s.key_id.empty() && status < 400) {
            if (auto core = svc.find<feat_auth::AuthCore>())
                (void)core->users().count_api_key_use(s.key_id, info.pt.value_or(0) + info.ot.value_or(0));
        }
        if (++g_writes % kPruneEvery == 0) (void)prune_log(svc.db());
    } catch (...) {
    }
}

void write_log(app::Context& ctx, std::string_view surface, const LogInfo& info, int status, double t0) noexcept {
    write_log_row(ctx.services(), log_snapshot(ctx, surface, t0), info, status);
}

namespace {
// One run per stream; `body` gets the run's emit function and stop token. The log row is written once at its end.
using RunBody = std::function<void(const app::EmitFn& emit, std::stop_token stop, LogInfo& info)>;

app::HandlerResult start_run(app::Context& ctx, const app::Principal& owner, LogInfo info, RunBody body, std::string content_type) {
    app::Services* svc = &ctx.services();
    const std::string_view surface = shapes::surface_of(ctx.path());
    auto snap = std::make_shared<LogSnapshot>(log_snapshot(ctx, surface, info.t0 > 0 ? info.t0 : now_s()));
    info.stream = true;
    app::RunSpec spec;
    spec.request_id = svc->runs().request_id("");
    spec.owner = owner;
    spec.kind = "chat";
    spec.body = [svc, snap, info, body = std::move(body)](const app::EmitFn& emit, std::stop_token stop) mutable -> Status {
        body(emit, stop, info);
        // One row for the stream whether it finished, failed or was abandoned (Python writes it when the body ends).
        write_log_row(*svc, *snap, info, 200);
        return {};
    };
    auto run = svc->runs().start(std::move(spec));
    if (!run) return std::unexpected(app::to_http_error(run.error()));
    app::StreamReply reply;
    reply.run = std::move(*run);
    reply.raw = true;
    reply.content_type = std::move(content_type);
    return reply;
}
}   // namespace

app::HandlerResult start_stream(app::Context& ctx, const app::Principal& owner, LogInfo info, StreamBody body) {
    return start_run(ctx, owner, std::move(info), [body = std::move(body)](const app::EmitFn& emit, std::stop_token stop, LogInfo& li) {
        FrameFn frame = [&](std::string_view data, std::string_view event) -> bool {
            if (stop.stop_requested()) return false;
            return emit(app::sse_raw_event(data, event));
        };
        body(frame, stop, li);
    }, {});
}

std::optional<std::string> ndjson_line(const Json& obj, bool ensure_ascii) {
    std::string line = dumps(obj, ensure_ascii);
    // The serialiser escapes CR and LF inside strings and writes no line breaks of its own (compact form); checked
    // here in every build type, since the core's own check is compiled out in Release.
    if (line.find_first_of("\r\n") != std::string::npos) return std::nullopt;
    line += '\n';
    return line;
}

app::HandlerResult start_ndjson_stream(app::Context& ctx, const app::Principal& owner, LogInfo info, NdjsonBody body) {
    return start_run(ctx, owner, std::move(info), [body = std::move(body)](const app::EmitFn& emit, std::stop_token stop, LogInfo& li) {
        LineFn line = [&](const Json& obj, bool ensure_ascii) -> bool {
            if (stop.stop_requested()) return false;
            auto text = ndjson_line(obj, ensure_ascii);
            if (!text) return false;   // never written: the stream ends here
            return emit(app::stream_bytes_event(*text));
        };
        body(line, stop, li);
    }, std::string(kNdjsonType));
}

app::HandlerResult logged(app::Context& ctx, const std::function<app::HandlerResult(LogInfo&)>& fn) {
    const std::string_view surface = shapes::surface_of(ctx.path());
    if (surface.empty() || ctx.method() == "OPTIONS") {
        LogInfo ignored;
        return fn(ignored);
    }
    LogInfo info;
    const double t0 = now_s();
    info.t0 = t0;
    app::HandlerResult r = [&]() -> app::HandlerResult {
        try {
            return fn(info);
        } catch (...) {
            write_log(ctx, surface, info, 500, t0);
            throw;
        }
    }();
    int status = 200;
    if (!r) {
        status = r.error().status;
        if (info.error.empty()) {
            const Json& d = r.error().detail;
            info.error = short_error(python_json_dumps(Json::object({{"detail", d}})));
        }
    } else if (auto* j = std::get_if<app::JsonReply>(&*r)) {
        status = j->status;
        if (status >= 400 && info.error.empty()) info.error = short_error(python_json_dumps(j->body));
    } else if (auto* raw = std::get_if<app::RawReply>(&*r)) {
        status = raw->status;
        info.stream = info.stream || raw->content_type.starts_with("text/event-stream") ||
                      raw->content_type.starts_with("application/x-ndjson");
        if (status >= 400 && info.error.empty()) {
            if (const auto* b = std::get_if<std::string>(&raw->body)) info.error = short_error(b->substr(0, 2048));
        }
    } else {
        return r;   // a stream writes its own row when it ends (start_stream)
    }
    write_log(ctx, surface, info, status, t0);
    return r;
}

// ------------------------------------------------------------------------------------------------ model choice
Json aliases(app::Services& svc) {
    auto v = db::kv_get(svc.db(), kAliasesKv, Json());
    if (v && v->is_object()) return *v;
    const Json s = svc.settings().settings()["api_model_aliases"];
    return s.is_object() ? s : Json::object();
}

std::string resolve_model(app::Services& svc, Models& m, const Json& wanted_in) {
    (void)m.list_models();
    const std::string wanted = wanted_in.is_string() ? wanted_in.str() : std::string();
    auto provider_ok = [&](const std::string& id) { return !id.empty() && m.has_provider(id.substr(0, id.find("::"))); };
    if (!wanted.empty()) {
        const std::string hit = m.resolve(wanted);
        if (provider_ok(hit) && (m.model_entry(hit) || wanted.find("::") != std::string::npos)) return hit;
        for (const auto& [pat, target] : aliases(svc).members()) {
            if (target.is_string() && shapes::fnmatch_case(wanted, pat)) {
                const std::string h = m.resolve(target.str());
                if (provider_ok(h)) return h;
            }
        }
    }
    const std::string d = m.default_or_active();
    return provider_ok(d) ? d : std::string();
}

Json build_params(app::Services& svc, Models& m, std::string_view model_id, const Json& extra) {
    const Json s = svc.settings().settings();
    const Json preset = m.sampling(model_id);
    auto pick = [&](std::string_view k) -> Json {
        if (extra.contains(k)) return extra[k];
        if (preset.contains(k)) return preset[k];
        return s[k];
    };
    Json params = Json::object({{"temperature", pick("temperature")}, {"top_p", pick("top_p")}, {"top_k", pick("top_k")}});
    Json mt = extra["max_tokens"];
    if (!mt.truthy()) mt = preset["max_tokens"];
    if (!mt.truthy()) mt = s["max_tokens"];
    params.set("max_tokens", mt);
    Json reasoning = extra["reasoning"];
    if (!reasoning.truthy()) {
        const Json& r = preset.contains("reasoning") ? preset["reasoning"] : s["reasoning"];
        reasoning = shapes::openai_effort(py_str(r));
    }
    params.set("reasoning", reasoning);
    for (std::string_view k : {"min_p", "repeat_penalty", "presence_penalty", "frequency_penalty", "seed"}) {
        const bool e = extra.contains(k) && !extra[k].is_null();
        const bool p = preset.contains(k) && !preset[k].is_null();
        if (e || p) params.set(k, extra.contains(k) ? extra[k] : preset[k]);
    }
    return params;
}

std::expected<Json, HttpError> read_json(app::Context& ctx) {
    auto raw = ctx.bytes(kMaxBody);
    if (!raw) return std::unexpected(raw.error());
    auto body = Json::parse(raw->empty() ? std::string_view("{}") : std::string_view(*raw));
    if (!body) return std::unexpected(http_error(400, "The request body is not valid JSON."));
    if (!body->is_object()) return std::unexpected(http_error(400, "The request body must be a JSON object."));
    return std::move(*body);
}

std::expected<std::pair<V1Caller, std::string>, HttpError> prepare(app::Context& ctx, Models& m, const Json& body,
                                                                  const Json& wanted) {
    auto caller = v1_principal(ctx, &body);
    if (!caller) return std::unexpected(caller.error());
    if (auto q = account_quota(ctx, caller->principal); !q) return std::unexpected(q.error());
    std::string model_id = resolve_model(ctx.services(), m, wanted);
    if (model_id.empty()) return std::unexpected(http_error(503, "No model is selected on this server."));
    if (auto ok = check_model(caller->key, model_id); !ok) return std::unexpected(ok.error());
    return std::pair<V1Caller, std::string>{std::move(*caller), std::move(model_id)};
}

void run_events(app::Services& svc, Models& m, const app::Principal& p, std::string_view model_id, app::ChatRequest request,
                std::optional<std::int64_t> context, const std::function<void(const app::ProviderEvent&)>& on,
                const std::function<bool()>& stopped, LogInfo* info, std::stop_token stop) {
    std::int64_t n = 0;
    std::size_t chars = 0;   // text and reasoning produced so far (usage of an abandoned stream)
    bool done = false, halted = false;
    app::StreamOptions opts;
    opts.user = p.id;
    opts.context = context;
    m.stream(model_id, request, opts, [&](const app::ProviderEvent& ev) -> bool {
        if (halted || done) return false;
        if (ev.kind == app::ProviderEvent::Kind::tool_call) ++n;
        else if (ev.kind == app::ProviderEvent::Kind::text || ev.kind == app::ProviderEvent::Kind::reasoning)
            chars += ev.text.size();
        else if (ev.kind == app::ProviderEvent::Kind::done) {
            done = true;
            record(svc, p, model_id, ev.stats, n, info);   // the provider's usage (also when it stopped early)
        }
        on(ev);
        if ((stopped && stopped()) || stop.stop_requested()) halted = true;
        return !halted;
    }, stop);
    if (!done && (halted || stop.stop_requested())) {
        // Stopped before the provider reported usage (a stop sequence, an error, or the client went away): the output
        // so far is charged at about 4 bytes per token, so a key cannot generate for free by disconnecting.
        app::GenerationStats s;
        s.finish_reason = "stop";
        if (chars > 0) s.output_tokens = static_cast<std::int64_t>((chars + 3) / 4);
        s.cancelled = stop.stop_requested();
        record(svc, p, model_id, s, n, info);
    }
}

// ------------------------------------------------------------------------------------------------ replies, images
app::Reply json_reply(Json body, int status, std::vector<std::pair<std::string, std::string>> headers) {
    return app::JsonReply{std::move(body), status, std::move(headers)};
}

std::optional<std::string> save_data_url(std::string_view uploads_dir, std::string_view data_url) {
    static constexpr std::string_view kKinds[] = {"png", "jpeg", "jpg", "webp", "gif"};
    if (!data_url.starts_with("data:image/")) return std::nullopt;
    const std::string_view rest = data_url.substr(11);
    const auto semi = rest.find(";base64,");
    if (semi == std::string_view::npos || std::ranges::find(kKinds, rest.substr(0, semi)) == std::end(kKinds)) return std::nullopt;
    const std::string_view b64 = rest.substr(semi + 8);
    if (b64.empty() || b64.size() > media::kImageMaxBytes * 4 / 3 + 16) return std::nullopt;
    std::string clean;   // b64decode(validate=False) drops characters outside the alphabet
    clean.reserve(b64.size());
    for (char c : b64) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=') clean += c;
    }
    auto raw = encoding::base64_decode(clean, encoding::Padding::optional);
    if (!raw) return std::nullopt;
    const std::vector<std::uint8_t> bytes(raw->begin(), raw->end());
    const auto kind = media::sniff_image_store(bytes);
    if (!kind || raw->size() > media::kImageMaxBytes) return std::nullopt;
    const std::string ext = *kind == "jpeg" ? std::string("jpg") : std::string(*kind);
    const auto digest = crypto::sha1(crypto::as_bytes(std::string_view(*raw)));
    std::string hex;
    for (std::byte b : digest) hex += std::format("{:02x}", std::to_integer<unsigned>(b));
    const std::string path = std::format("{}/{}.{}", uploads_dir, hex, ext);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (!fs::create_directories(uploads_dir)) return std::nullopt;
        if (!fs::write_file_atomic(path, *raw, 0600)) return std::nullopt;
    }
    return path;
}

shapes::SaveImage image_saver(app::Services& svc) {
    std::string dir = svc.paths().uploads;
    return [dir](std::string_view url) { return save_data_url(dir, url); };
}

Json maintenance_log(app::Services& svc) {
    std::int64_t n = 0;
    if (auto r = svc.db().execute("DELETE FROM api_requests WHERE ts<?", {db::Value(now_s() - kRetentionDays * 86400)}); r)
        n += std::max<std::int64_t>(r->rowcount, 0);
    if (auto p = prune_log(svc.db()); p) n += *p;
    return Json::object({{"api_requests_deleted", n}});
}

}   // namespace astrala::feat_apicompat
