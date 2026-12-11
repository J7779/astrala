// Astrala as an MCP server (/v1/mcp). Python reference: astrala/mcp_server.py (Endpoint, TOOLS, settings_for,
// save_settings, audit, recent_audit, client_snippets, _err), server._v1_principal / _v1_record,
// astrala/features/apicompat.py (_principal_hook: per-key checks, used when no V1Gate is provided),
// astrala/knowledge.py format_context, astrala/usage.py tokens_used (replies rows and the usage ledger).
#include <algorithm>
#include <cmath>
#include <format>

#include "astrala/app/pipeline.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_mcp/jsonrpc.hpp"
#include "astrala/feat_mcp/mcp.hpp"
#include "astrala/feat_mcp/sanitize.hpp"
#include "astrala/textlib/glob.hpp"

namespace astrala::feat_mcp {
namespace {
// The stdio bridge for clients that only speak MCP over stdio (Claude Desktop): the C++ program astrala-mcp-stdio
// (cpp/src/tools/mcp_stdio, port of tools/astrala_mcp_stdio.py), shipped in the app bundle next to the server.
constexpr std::string_view kStdioBridgeCommand = "/Applications/Astrala.app/Contents/MacOS/astrala-mcp-stdio";

using app::HttpError;
using app::http_error;

constexpr std::string_view kProtocols[] = {"2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25"};
constexpr std::string_view kLatest = "2025-11-25";
constexpr std::string_view kSurface = "mcp";
constexpr std::string_view kAgentError = "The agent could not answer.";
constexpr std::string_view kQuotaUsedUp = "Your daily token quota is used up.";                                    // mcp_server._quota_ok
constexpr std::string_view kRunQuotaUsedUp = "Your daily token quota is used up. It resets over the next 24 hours.";  // server._prepare_run
constexpr std::string_view kQuotaUnknown = "Your daily token quota could not be checked. Try again later.";
constexpr std::string_view kKeyBudgetUnknown = "This API key's daily token limit cannot be checked in this build.";
constexpr double kQuotaWindow = 86400.0;   // usage.WINDOW
constexpr double kLedgerBucket = 3600.0;   // usage.BUCKET
constexpr std::string_view kDefaultTools[] = {"list_models", "chat", "list_agents", "ask_agent", "search_knowledge"};

double now_seconds() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

Json obj_schema(Json props, std::initializer_list<std::string_view> required) {
    Json req = Json::array();
    for (auto r : required) req.push_back(r);
    return Json::object({{"type", "object"}, {"properties", std::move(props)}, {"required", req}, {"additionalProperties", false}});
}

Json err_body(const Json& id, std::int64_t code, std::string_view message) {
    return Json::object({{"jsonrpc", "2.0"}, {"id", id}, {"error", Json::object({{"code", code}, {"message", message}})}});
}

app::Reply json_reply(Json body, int status = 200, std::vector<std::pair<std::string, std::string>> headers = {}) {
    return app::Reply(app::JsonReply{std::move(body), status, std::move(headers)});
}

// feat_auth safe_method: the methods that never change state (no CSRF token needed).
bool safe_method(std::string_view m) noexcept {
    auto ieq = [](std::string_view a, std::string_view b) {
        return a.size() == b.size() && std::ranges::equal(a, b, [](char x, char y) {
                   return (x >= 'a' && x <= 'z' ? static_cast<char>(x - 'a' + 'A') : x) == y;
               });
    };
    return ieq(m, "GET") || ieq(m, "HEAD") || ieq(m, "OPTIONS");
}

bool is_loopback(std::string_view ip) noexcept {
    const auto pct = ip.find('%');
    if (pct != std::string_view::npos) ip = ip.substr(0, pct);
    return ip.starts_with("127.") || ip == "::1" || ip.starts_with("::ffff:127.");
}

// GenerationStats as the replies row wants it (feat_providers' to_json lives in a library this one does not link).
Json stats_json(const app::GenerationStats& s) {
    auto opt = [](const auto& v) { return v ? Json(*v) : Json(); };
    return Json::object({{"prompt_tokens", opt(s.prompt_tokens)}, {"cached_tokens", opt(s.cached_tokens)},
                         {"output_tokens", opt(s.output_tokens)}, {"tps", opt(s.tps)}, {"ttft", opt(s.ttft)},
                         {"elapsed", opt(s.elapsed)}, {"finish_reason", s.finish_reason.empty() ? Json() : Json(s.finish_reason)}});
}

// A tool's own failure: the text goes to the client with isError (mcp_server.ToolError).
struct ToolError {
    std::string text;
};
template <class T>
using ToolResult = std::expected<T, ToolError>;

class Endpoint {
public:
    Endpoint(app::Context& ctx) : ctx_(ctx), svc_(ctx.services()) {}

    std::expected<app::Principal, HttpError> principal() {
        const auto& cfg = svc_.config();
        if (ctx_.listener() == "lan") return std::unexpected(http_error(404, "Not found"));
        if (!cfg.is_server() && !is_loopback(ctx_.client_ip()))
            return std::unexpected(http_error(403, "In local mode the MCP endpoint answers this machine only."));
        const app::Principal* p = ctx_.principal();
        if (p == nullptr)
            return std::unexpected(http_error(401, "Send a personal API key or a published agent's web key as a Bearer token."));
        const auto flags = app::request_flags(ctx_);
        if (flags.cross_origin || (flags.cross_site && p->via != app::Via::api_key))
            return std::unexpected(http_error(403, "Cross-origin request refused."));
        if (p->via == app::Via::session) {
            if (auto st = svc_.auth().check_csrf(ctx_, *p); !st) return std::unexpected(app::to_http_error(st.error()));
        }
        // Core item 31: a run has no session and so no CSRF token; it never changes state through this endpoint
        // (feat_auth check_csrf_parts gives the same answer). A run never arrives over HTTP; this says so here too.
        if (p->via == app::Via::run && !safe_method(ctx_.method()))
            return std::unexpected(http_error(403, "CSRF token missing or invalid."));
        if (auto gate = svc_.find<V1Gate>()) {
            if (auto e = gate->check(ctx_, *p)) return std::unexpected(*e);
        } else if (auto e = key_checks(*p)) {
            return std::unexpected(*e);
        }
        if (p->via != app::Via::api_key)
            return std::unexpected(http_error(401, "Send a personal API key as a Bearer token (Settings > API keys)."));
        const Json key = key_of(*p);
        if (key["surfaces"].truthy() && !contains(key["surfaces"], kSurface))
            return std::unexpected(http_error(403, "This API key may not use the mcp API."));
        return *p;
    }

    app::HandlerResult handle() {
        auto pr = principal();
        if (!pr) return std::unexpected(pr.error());
        p_ = *pr;
        auto [ok, retry] = svc_.auth().hit(std::format("mcpx-serve:{}", p_.id), kServeRatePerMin, 60);
        if (!ok)
            return json_reply(Json::object({{"error", "Too many requests."}}), 429,
                              {{"Retry-After", std::to_string(static_cast<std::int64_t>(retry) + 1)}});
        auto raw = ctx_.bytes(kServeMaxBody + 1);
        if (!raw || raw->size() > kServeMaxBody) {
            if (!raw && raw.error().status != 413) return std::unexpected(raw.error());
            return json_reply(err_body(Json(), -32600, "Request too large."), 413);
        }
        Json::ParseOptions po;
        po.max_depth = 64;
        auto msg = Json::parse(raw->empty() ? std::string_view("null") : std::string_view(*raw), po);
        if (!msg) return json_reply(err_body(Json(), -32700, "Parse error."), 400);
        const Json* method_v = msg->find("method");
        if (!msg->is_object() || (*msg)["jsonrpc"] != Json("2.0") || (method_v != nullptr && !method_v->is_string()))
            return json_reply(err_body(Json(), -32600, "Send one JSON-RPC 2.0 message (batches are not supported)."), 400);
        if (!msg->contains("id")) return app::Reply(app::RawReply{202, "", {}, std::string()});
        const Json mid = (*msg)["id"];
        const std::string method = method_v != nullptr ? method_v->str() : std::string();
        const Json params = (*msg)["params"].is_object() ? (*msg)["params"] : Json::object();
        const Json conf = serve_settings(svc_.db(), p_.id);
        if (!conf["enabled"].truthy()) {
            audit(method, "", false, 0, "disabled");
            return json_reply(Json::object({{"error", "Astrala's MCP server is off for your account. Turn it on in Settings > MCP extras."}}), 403);
        }
        const auto t0 = std::chrono::steady_clock::now();
        auto ms = [&] {
            return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        };
        std::string tool;
        Json result;
        std::optional<std::pair<std::int64_t, std::string>> rpc_error;
        if (method == "initialize") {
            const std::string want = params["protocolVersion"].truthy() ? py_str(params["protocolVersion"]) : std::string();
            bool known = false;
            for (auto v : kProtocols) known = known || v == want;
            result = Json::object({{"protocolVersion", known ? want : std::string(kLatest)},
                                   {"capabilities", Json::object({{"tools", Json::object({{"listChanged", false}})}})},
                                   {"serverInfo", Json::object({{"name", "astrala"}, {"version", "1"}})},
                                   {"instructions", "Tools that use this person's local Astrala models, agents and knowledge bases."}});
        } else if (method == "ping") {
            result = Json::object();
        } else if (method == "tools/list") {
            Json tools = Json::array();
            const Json all = serve_tools();
            for (const auto& n : conf["tools"].items()) {
                Json t = all[n.str()];
                Json entry = Json::object({{"name", n}});
                for (const auto& [k, v] : t.members()) entry.set(k, v);
                tools.push_back(std::move(entry));
            }
            if (auto mgmt = svc_.find<ManagementTools>()) {
                const Json extra = mgmt->mcp_tools(p_);
                for (const auto& t : extra.items()) tools.push_back(t);
            }
            result = Json::object({{"tools", tools}});
        } else if (method == "tools/call") {
            tool = params["name"].truthy() ? py_str(params["name"]) : std::string();
            const Json args = params["arguments"].is_object() ? params["arguments"] : Json::object();
            if (tool.starts_with("astrala_")) {
                auto mgmt = svc_.find<ManagementTools>();
                if (!mgmt || !mgmt->known(tool)) {
                    rpc_error = {{-32602, std::format("Unknown or disabled tool: {}", py_prefix(tool, 60))}};
                } else {
                    McpCaller caller;
                    caller.principal = p_;
                    caller.key_id = p_.key ? p_.key->key_id : std::string();
                    for (const auto& m : key_of(p_)["models"].items())
                        if (m.is_string()) caller.key_models.push_back(m.str());
                    auto [ok2, text] = mgmt->execute(caller, tool, args, {});
                    result = Json::object({{"content", Json(Json::Array{Json::object({{"type", "text"}, {"text", text}})})},
                                           {"isError", !ok2}});
                }
            } else if (!contains(conf["tools"], tool)) {
                rpc_error = {{-32602, std::format("Unknown or disabled tool: {}", py_prefix(tool, 60))}};
            } else {
                auto text = call(tool, args);
                const bool is_err = !text.has_value();
                result = Json::object({{"content", Json(Json::Array{Json::object({{"type", "text"},
                                                                                {"text", is_err ? text.error().text : *text}})})},
                                       {"isError", is_err}});
            }
        } else {
            rpc_error = {{-32601, std::format("Method not found: {}", py_prefix(method, 60))}};
        }
        if (rpc_error) {
            audit(method, tool, false, ms(), rpc_error->second);
            return json_reply(err_body(mid, rpc_error->first, rpc_error->second));
        }
        const bool is_err = result.is_object() && result["isError"].truthy();
        if (method == "tools/call" || method == "tools/list" || method == "initialize") audit(method, tool, !is_err, ms());
        return json_reply(Json::object({{"jsonrpc", "2.0"}, {"id", mid}, {"result", result}}));
    }

private:
    static bool contains(const Json& list, std::string_view s) {
        for (const auto& v : list.items())
            if (v.is_string() && v.str() == s) return true;
        return false;
    }
    static std::string py_str(const Json& v) {
        if (v.is_string()) return v.str();
        if (v.is_null()) return "None";
        if (v.is_bool()) return v.bool_or(false) ? "True" : "False";
        return python_json_dumps(v);
    }
    Json key_of(const app::Principal& p) const {
        if (!p.key || p.key->key_id.empty()) return Json();
        auto k = svc_.auth().api_key(p.key->key_id);
        return k ? *k : Json();
    }
    // apicompat._principal_hook (per-key checks) when the API package has not provided its V1Gate.
    std::optional<HttpError> key_checks(const app::Principal& p) {
        if (!p.key || p.key->key_id.empty()) return std::nullopt;
        const Json key = key_of(p);
        const double now = now_seconds();
        if (!key.is_object() || key["disabled"].truthy() || (key["expires"].truthy() && key["expires"].double_or(0) <= now))
            return http_error(401, "This API key is revoked or expired.");
        if (key["surfaces"].truthy() && !contains(key["surfaces"], kSurface))
            return http_error(403, std::format("This API key may not use the {} API.", kSurface));
        if (key["rpm"].truthy()) {
            auto [ok, retry] = svc_.auth().hit(std::format("apikey:{}", key["id"].str()), key["rpm"].int_or(0), 60);
            if (!ok) {
                const auto wait = static_cast<std::int64_t>(retry) + 1;
                HttpError e = http_error(429, std::format("This API key's request limit is reached. Try again in {} s.", wait));
                e.headers.emplace_back("Retry-After", std::to_string(wait));
                return e;
            }
        }
        return std::nullopt;
    }
    void audit(std::string_view method, std::string_view tool, bool ok, std::int64_t ms, std::string_view detail = {}) {
        const std::string t = py_prefix(tool, 60);
        svc_.audit().write(app::AuditEntry{"mcpx_audit", Json::object({
            {"ts", now_seconds()}, {"user_id", p_.id}, {"key_id", p_.key ? Json(p_.key->key_id) : Json()},
            {"method", py_prefix(method, 60)}, {"tool", t.empty() ? Json() : Json(t)}, {"ok", ok ? 1 : 0}, {"ms", ms},
            {"detail", py_prefix(detail, 300)}})});
    }

    bool key_allows_model(std::string_view model_id) const {
        const Json pats = key_of(p_)["models"];
        if (!pats.truthy()) return true;
        if (model_id.empty()) return false;
        const auto sep = model_id.find("::");
        const std::string_view bare = sep == std::string_view::npos ? model_id : model_id.substr(sep + 2);
        for (const auto& x : pats.items())
            if (x.is_string() && (textlib::fnmatchcase(model_id, x.str()) || textlib::fnmatchcase(bare, x.str()))) return true;
        return false;
    }
    ToolResult<std::string> model(const Json& wanted) {
        const std::string w = wanted.truthy() ? py_str(wanted) : std::string();
        std::string mid = w.empty() ? svc_.models().default_model() : svc_.models().resolve(w);
        if (mid.empty())
            return std::unexpected(ToolError{w.empty() ? std::string("No model is set up. Pick a default model in Astrala first.")
                                                       : std::format("Unknown model: {}", py_prefix(w, 80))});
        return mid;
    }
    // usage.tokens_used: the larger of the account's replies rows in the last 24 hours and the usage ledger's whole
    // hours inside that window. The ledger (usage_ledger, filled by a trigger on every replies INSERT; feat_providers
    // owns the schema) only grows, so deleting reply rows does not lower the count. An error is an error (the caller
    // fails closed), never 0.
    Result<std::int64_t> tokens_used() {
        const double now = now_seconds();
        auto row = svc_.db().one("SELECT COALESCE(SUM(COALESCE(prompt_tokens,0)+COALESCE(output_tokens,0)),0) AS n FROM replies "
                                 "WHERE user_id=? AND ts>?", {p_.id, now - kQuotaWindow});
        if (!row) return std::unexpected(row.error());
        std::int64_t used = *row ? (**row).int_or("n", 0) : 0;
        auto has = svc_.db().table_exists("usage_ledger");
        if (!has) return std::unexpected(has.error());
        if (*has) {
            const auto first = static_cast<long long>(std::floor((now - kQuotaWindow) / kLedgerBucket)) + 1;   // usage._first_bucket
            auto led = svc_.db().one("SELECT COALESCE(SUM(tokens), 0) AS n FROM usage_ledger WHERE user_id=? AND bucket>=?",
                                     {p_.id, first});
            if (!led) return std::unexpected(led.error());
            if (*led) used = std::max(used, (**led).int_or("n", 0));
        }
        return used;
    }
    // mcp_server._quota_ok: in server mode, the account's daily token quota (auth.quotas_for) against
    // usage.tokens_used. `refusal` is the text the caller gives (chat: mcp_server's; ask_agent: _prepare_run's).
    // A quota that cannot be counted refuses (fail closed).
    ToolResult<void> quota_ok(std::string_view refusal = kQuotaUsedUp) {
        if (!svc_.config().is_server()) return {};
        const Json q = svc_.auth().quotas_for(p_);
        if (!q["tokens_day"].truthy()) return {};
        auto used = tokens_used();
        if (!used) return std::unexpected(ToolError{std::string(kQuotaUnknown)});
        if (*used >= q["tokens_day"].int_or(0)) return std::unexpected(ToolError{std::string(refusal)});
        return {};
    }
    // The key's own daily token limit is checked for every /v1/mcp request by V1Gate::check (apicompat
    // _principal_hook: the key's api_requests in the last 24 hours), before any tool runs. Without a V1Gate nothing
    // counts a key's tokens, so a key with a limit may not reach a model at all (fail closed).
    ToolResult<void> key_budget_ok() {
        if (svc_.find<V1Gate>()) return {};
        if (key_of(p_)["tokens_day"].truthy()) return std::unexpected(ToolError{std::string(kKeyBudgetUnknown)});
        return {};
    }
    // server._v1_record: API calls count like any other reply (metrics and the account's token quota).
    void record(std::string_view model_id, const Json& stats) {
        auto val = [&](std::string_view k) -> db::Value {
            const Json& v = stats[k];
            if (v.is_int()) return db::Value(v.int_or(0));
            if (v.is_number()) return db::Value(v.double_or(0));
            if (v.is_string()) return db::Value(std::string(v.str()));
            return db::Value();
        };
        (void)svc_.db().insert("replies", {{"user_id", p_.id}, {"session_id", db::Value()}, {"ts", now_seconds()},
                                           {"agent_id", "api"}, {"agent_name", "API"}, {"model", std::string(model_id)},
                                           {"provider", std::string(model_id.substr(0, model_id.find("::")))},
                                           {"subagent", db::Value()}, {"step", 0}, {"prompt_tokens", val("prompt_tokens")},
                                           {"cached_tokens", val("cached_tokens")}, {"output_tokens", val("output_tokens")},
                                           {"tps", val("tps")}, {"ttft", val("ttft")}, {"elapsed", val("elapsed")},
                                           {"finish_reason", val("finish_reason")}, {"tool_calls", 0}});
        if (auto gate = svc_.find<V1Gate>()) gate->record(p_, model_id, stats, 0);
    }
    ToolResult<std::string> generate(const std::string& mid, Json messages, std::int64_t max_tokens) {
        if (auto q = quota_ok(); !q) return std::unexpected(q.error());
        if (auto k = key_budget_ok(); !k) return std::unexpected(k.error());
        if (!key_allows_model(mid)) return std::unexpected(ToolError{"This API key may not use that model."});
        std::string text, failure;
        Json stats = Json::object();
        app::ChatRequest req{std::move(messages), Json(), Json::object({{"max_tokens", max_tokens}})};
        app::StreamOptions so;
        so.user = p_.id;
        svc_.models().stream(mid, req, so, [&](const app::ProviderEvent& ev) {
            if (ev.kind == app::ProviderEvent::Kind::text) text += ev.text;
            else if (ev.kind == app::ProviderEvent::Kind::error) failure = ev.text;
            else if (ev.kind == app::ProviderEvent::Kind::done) stats = stats_json(ev.stats);
            return true;
        }, {});
        if (!failure.empty()) return std::unexpected(ToolError{std::format("The model failed: {}", py_prefix(failure, 300))});
        record(mid, stats);
        text = py_strip(text);
        return text.empty() ? std::string("[empty reply]") : text;
    }
    Json agents() {
        auto r = svc_.studio().list(p_);
        return r && r->is_array() ? *r : Json::array();
    }
    ToolResult<Json> agent(const Json& ref_v) {
        const std::string ref = py_strip(ref_v.truthy() ? py_str(ref_v) : std::string());
        auto lower = [](std::string_view in) {
            std::string s(in);
            for (char& c : s)
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            return s;
        };
        for (const auto& a : agents().items()) {
            if (a["id"].string_or("") == ref || lower(a["name"].string_or("")) == lower(ref)) {
                auto full = svc_.studio().get(a["id"].str());
                if (full && full->truthy() && (!svc_.config().is_server() || app::can_view_agent(*full, p_))) return *full;
            }
        }
        return std::unexpected(ToolError{std::format("No agent named '{}' that you can use.", py_prefix(ref, 80))});
    }
    ToolResult<std::string> ask_agent(const Json& a, const std::string& message) {
        auto mid = model(a["model"]);
        if (!mid) return std::unexpected(mid.error());
        if (!key_allows_model(*mid)) return std::unexpected(ToolError{"This API key may not use that agent's model."});
        // _prepare_run checks the account's quota (with its own text); checked here as well, so no agent loop can
        // start a model for an account over its quota.
        if (auto q = quota_ok(kRunQuotaUsedUp); !q) return std::unexpected(q.error());
        if (auto k = key_budget_ok(); !k) return std::unexpected(k.error());
        Json body =Json::object({{"agent_id", a["id"]}, {"model", *mid}, {"temporary", true},
                                  {"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", message}})})},
                                  {"settings", Json::object({{"tools_enabled", false}, {"max_tokens", 2048}})}});
        auto req = svc_.agent().prepare_for(p_, std::move(body));
        if (!req) {
            const Json& d = req.error().detail;
            return std::unexpected(ToolError{d.is_string() && !d.str().empty() ? d.str() : std::string("Refused.")});
        }
        // Nobody can answer an approval prompt here and nothing may act on the server: no tool at all.
        req->set("_policy", Json::object({{"all", false}, {"names", Json::array()}, {"mcp", false}, {"custom", false},
                                          {"auto_mode", false}, {"ssrf_guard", true}, {"no_approval", true},
                                          {"preapproved", Json::array()}}));
        std::string text;
        std::vector<std::string> errors;
        std::string used_model = *mid;
        std::int64_t pt = 0, ot = 0;
        const auto st = svc_.agent().run(*req, [&](app::Event ev) {
            if (!ev.is_object() || ev["parent"].truthy()) return true;
            const std::string_view kind = ev["type"].string_or("");
            if (kind == "text") text += ev["text"].string_or("");
            else if (kind == "error") errors.emplace_back(ev["message"].string_or(""));
            else if (kind == "context" && ev["model"].truthy()) used_model = ev["model"].string_or(used_model);
            else if (kind == "stats") {
                pt += ev["prompt_tokens"].int_or(0);
                ot += ev["output_tokens"].int_or(0);
            }
            return true;
        }, {});
        if (!st) errors.push_back(st.error().message);
        if (auto gate = svc_.find<V1Gate>())
            gate->record(p_, used_model, Json::object({{"model", used_model}, {"prompt_tokens", pt}, {"output_tokens", ot}}), 0);
        if (!key_allows_model(used_model)) return std::unexpected(ToolError{"This API key may not use that agent's model."});
        if (!errors.empty() && text.empty()) {
            const bool mine = !svc_.config().is_server() || app::can_edit_agent(a, p_);
            return std::unexpected(ToolError{mine ? std::format("The agent failed: {}", py_prefix(errors[0], 300)) : std::string(kAgentError)});
        }
        text = py_strip(text);
        return text.empty() ? std::string("[empty reply]") : text;
    }
    ToolResult<std::string> search_knowledge(const Json& a, const Json& args) {
        const std::string query = py_prefix(args["query"].truthy() ? py_str(args["query"]) : std::string(), 2000);
        if (py_strip(query).empty()) return std::unexpected(ToolError{"The query is empty."});
        if (svc_.config().is_server() && !app::can_edit_agent(a, p_))
            return std::unexpected(ToolError{"Raw knowledge excerpts are only available for agents you can edit. Use ask_agent instead."});
        const Json kbs = a["knowledge"].truthy() ? a["knowledge"] : Json::array();
        if (!kbs.truthy()) return std::unexpected(ToolError{"That agent has no knowledge base."});
        std::int64_t top_k = 5;
        if (args["top_k"].truthy()) top_k = std::clamp<std::int64_t>(args["top_k"].int_or(5), 1, 20);
        const bool limited = key_of(p_)["models"].truthy();
        // Stricter than Python (which checks no quota here): an account over its daily token quota, or a key whose
        // daily limit cannot be counted, gets keyword search only: no embedding, rerank or rewrite model runs.
        const bool no_models = !quota_ok().has_value() || !key_budget_ok().has_value();
        std::vector<Json> results;
        std::size_t n = 0;
        for (const auto& kb : kbs.items()) {
            if (n++ >= 5) break;
            Json def = kb;
            std::string method;
            if (no_models) {
                method = "bm25";
                if (def.is_object()) {
                    def.set("rerank", "off");
                    def.set("rewrite", false);
                    def.set("multi_query", 0);
                }
            } else if (limited && def.is_object()) {
                // A key limited to some models: every stage that would use another model is left out.
                if (def["retrieval"].string_or("hybrid") != "bm25" && !key_allows_model(def["embedding_model"].string_or("")))
                    method = "bm25";
                if (def["rerank"].string_or("off") != "off" && !key_allows_model(def["rerank_model"].string_or("")))
                    def.set("rerank", "off");
                if ((def["rewrite"].truthy() || def["multi_query"].truthy()) &&
                    !key_allows_model(svc_.models().resolve(def["rewrite_model"].string_or("")))) {
                    def.set("rewrite", false);
                    def.set("multi_query", 0);
                }
            } else if (limited) {
                method = "bm25";
            }
            auto res = svc_.knowledge().search(Json(Json::Array{def}), query, top_k, method, {});
            if (!res) continue;
            const Json list = res->is_array() ? *res : (*res)["results"];
            for (const auto& r : list.items()) results.push_back(r);
        }
        std::ranges::stable_sort(results, [](const Json& x, const Json& y) { return x["score"].double_or(0) > y["score"].double_or(0); });
        std::string out;
        for (std::size_t i = 0; i < results.size() && i < 20; ++i) {
            const Json& r = results[i];
            std::string where = r["title"].truthy() ? std::string(r["title"].string_or("source")) : std::string("source");
            if (r["locator"].truthy()) where += std::format(" - {}", r["locator"].string_or(""));
            if (!out.empty()) out += "\n\n";
            out += std::format("[{}] {}\n{}", i + 1, where, py_strip(r["text"].string_or("")));
        }
        return out.empty() ? std::string("No relevant excerpts were found.") : out;
    }
    ToolResult<std::string> call(const std::string& tool, const Json& args) {
        if (tool == "list_models") {
            auto models = svc_.models().list_models(false, {});
            std::string out;
            std::size_t n = 0;
            if (models)
                for (const auto& m : models->items()) {
                    if (m["embedding"].truthy() || !key_allows_model(m["id"].string_or(""))) continue;
                    if (n++ >= 200) break;
                    if (!out.empty()) out += "\n";
                    out += m["id"].string_or("");
                    if (m["label"].truthy()) out += std::format(" ({})", m["label"].string_or(""));
                }
            return out.empty() ? std::string("No models.") : out;
        }
        if (tool == "chat") {
            const std::string message = py_prefix(args["message"].truthy() ? py_str(args["message"]) : std::string(), kServeMaxMessage);
            if (py_strip(message).empty()) return std::unexpected(ToolError{"The message is empty."});
            (void)svc_.models().list_models(false, {});
            auto mid = model(args["model"]);
            if (!mid) return std::unexpected(mid.error());
            Json msgs = Json::array();
            if (args["system"].truthy())
                msgs.push_back(Json::object({{"role", "system"}, {"content", py_prefix(py_str(args["system"]), kServeMaxMessage)}}));
            msgs.push_back(Json::object({{"role", "user"}, {"content", message}}));
            std::int64_t mt = 2048;
            if (args["max_tokens"].truthy()) mt = args["max_tokens"].int_or(2048);
            return generate(*mid, std::move(msgs), std::clamp<std::int64_t>(mt, 1, 8192));
        }
        if (tool == "list_agents") {
            std::string out;
            std::size_t n = 0;
            for (const auto& a : agents().items()) {
                if (n++ >= 200) break;
                if (!out.empty()) out += "\n";
                out += std::format("{}: {}", a["id"].string_or(""), a["name"].string_or(""));
            }
            return out.empty() ? std::string("No agents.") : out;
        }
        if (tool == "ask_agent") {
            auto a = agent(args["agent"]);
            if (!a) return std::unexpected(a.error());
            const std::string message = py_prefix(args["message"].truthy() ? py_str(args["message"]) : std::string(), kServeMaxMessage);
            if (py_strip(message).empty()) return std::unexpected(ToolError{"The message is empty."});
            return ask_agent(*a, message);
        }
        if (tool == "search_knowledge") {
            auto a = agent(args["agent"]);
            if (!a) return std::unexpected(a.error());
            return search_knowledge(*a, args);
        }
        return std::unexpected(ToolError{"Unknown tool."});
    }

    app::Context& ctx_;
    app::Services& svc_;
    app::Principal p_;
};

}   // namespace

Json serve_tools() {
    auto str_prop = [](std::string_view desc) {
        Json o = Json::object({{"type", "string"}});
        if (!desc.empty()) o.set("description", desc);
        return o;
    };
    Json t = Json::object();
    t.set("list_models", Json::object({{"description", "List the language models available in Astrala."},
                                       {"inputSchema", obj_schema(Json::object(), {})}}));
    t.set("chat", Json::object({{"description", "Send one message to a local model in Astrala and get its reply (no tools, no history)."},
                                {"inputSchema", obj_schema(Json::object({{"message", str_prop("The message.")},
                                                                         {"model", str_prop("Model id from list_models (default: Astrala's default).")},
                                                                         {"system", str_prop("Optional system prompt.")},
                                                                         {"max_tokens", Json::object({{"type", "integer"}, {"minimum", 1}, {"maximum", 8192}})}}),
                                                           {"message"})}}));
    t.set("list_agents", Json::object({{"description", "List the Astrala agents you can use."},
                                       {"inputSchema", obj_schema(Json::object(), {})}}));
    t.set("ask_agent", Json::object({{"description", "Ask one of your Astrala agents (its instructions and model; it does not run tools here)."},
                                     {"inputSchema", obj_schema(Json::object({{"agent", str_prop("Agent id or name from list_agents.")},
                                                                              {"message", str_prop("")}}),
                                                                {"agent", "message"})}}));
    t.set("search_knowledge", Json::object({{"description", "Search the knowledge bases of one of your Astrala agents; returns numbered excerpts."},
                                            {"inputSchema", obj_schema(Json::object({{"agent", str_prop("Agent id or name.")},
                                                                                     {"query", str_prop("")},
                                                                                     {"top_k", Json::object({{"type", "integer"}, {"minimum", 1}, {"maximum", 20}})}}),
                                                                       {"agent", "query"})}}));
    return t;
}

Json serve_settings(db::Database& db, std::string_view user_id) {
    auto row = db.one("SELECT enabled, tools FROM mcpx_serve WHERE user_id=?", {user_id});
    Json tools = Json::array();
    for (auto t : kDefaultTools) tools.push_back(t);
    bool enabled = false;
    if (row && *row) {
        enabled = (**row).truthy("enabled");
        const std::string_view text = (**row).text_or("tools", "");
        if (!text.empty()) {
            auto parsed = Json::parse(text);
            if (parsed && parsed->is_array()) {
                const Json all = serve_tools();
                Json kept = Json::array();
                for (const auto& t : parsed->items())
                    if (t.is_string() && all.contains(t.str())) kept.push_back(t);
                tools = kept;
            }
        }
    }
    return Json::object({{"enabled", enabled}, {"tools", tools}});
}

Result<Json> save_serve_settings(db::Database& db, std::string_view user_id, const Json& enabled, const Json& tools) {
    Json cur = serve_settings(db, user_id);
    if (!enabled.is_null()) cur.set("enabled", enabled.truthy());
    if (!tools.is_null()) {
        bool ok = tools.is_array();
        for (const auto& t : tools.items()) ok = ok && t.is_string();
        if (!ok) return fail("invalid", "'tools' must be a list of tool names.", 400);
        Json kept = Json::array();
        for (const auto& [name, _] : serve_tools().members())
            for (const auto& t : tools.items())
                if (t.str() == name) {
                    kept.push_back(name);
                    break;
                }
        cur.set("tools", kept);
    }
    PythonDumpOptions o;   // json.dumps default (", " separators) as Python stores it
    auto r = db.execute("INSERT INTO mcpx_serve (user_id, enabled, tools, updated) VALUES (?,?,?,?) ON CONFLICT(user_id) DO UPDATE "
                        "SET enabled=excluded.enabled, tools=excluded.tools, updated=excluded.updated",
                        {user_id, cur["enabled"].truthy() ? 1 : 0, python_json_dumps(cur["tools"], o), now_seconds()});
    if (!r) return std::unexpected(r.error());
    return cur;
}

Json recent_audit(db::Database& db, std::string_view user_id, std::int64_t limit) {
    auto rows = db.query("SELECT ts, method, tool, ok, ms, detail FROM mcpx_audit WHERE user_id=? ORDER BY id DESC LIMIT ?",
                         {user_id, limit});
    if (!rows) return Json::array();
    auto j = db::to_json(std::span<const db::Row>(*rows));
    return j ? *j : Json::array();
}

Json client_snippets(std::string_view base_url) {
    std::string base(base_url);
    while (base.ends_with('/')) base.pop_back();
    const std::string url = base + "/v1/mcp";
    PythonDumpOptions o;
    o.indent = 2;
    auto obj = [](std::initializer_list<Json::Member> m) { return Json::object(m); };
    const Json desktop = obj({{"mcpServers", obj({{"astrala", obj({{"command", std::string(kStdioBridgeCommand)},
                                                                    {"args", Json::array()},
                                                                    {"env", obj({{"ASTRALA_URL", base}, {"ASTRALA_API_KEY", "ak_YOUR_KEY"}})}})}})}});
    const Json cursor = obj({{"mcpServers", obj({{"astrala", obj({{"url", url},
                                                                   {"headers", obj({{"Authorization", "Bearer ak_YOUR_KEY"}})}})}})}});
    const Json vscode = obj({{"servers", obj({{"astrala", obj({{"type", "http"}, {"url", url},
                                                                {"headers", obj({{"Authorization", "Bearer ${input:astrala-key}"}})}})}})},
                             {"inputs", Json(Json::Array{obj({{"id", "astrala-key"}, {"type", "promptString"},
                                                              {"description", "Astrala API key"}, {"password", true}})})}});
    return obj({{"url", url},
                {"claude_code", std::format("claude mcp add --transport http astrala {} --header \"Authorization: Bearer ak_YOUR_KEY\"", url)},
                {"claude_desktop", python_json_dumps(desktop, o)},
                {"cursor", python_json_dumps(cursor, o)},
                {"vscode", python_json_dumps(vscode, o)}});
}

app::HandlerResult serve_post(app::Context& ctx) { return Endpoint(ctx).handle(); }

app::HandlerResult serve_get(app::Context& ctx) {
    auto p = Endpoint(ctx).principal();
    if (!p) return std::unexpected(p.error());
    return app::Reply(app::JsonReply{Json::object({{"error", "This server sends no stream; POST JSON-RPC messages."}}), 405,
                                     {{"Allow", "POST"}}});
}

}   // namespace astrala::feat_mcp
