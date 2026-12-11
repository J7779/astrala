// The C++ `svc`. CONTRACT header (lead): what every feature and handler gets from the server (server.Services in
// Python: cfg, db, auth, store, me(), and the server globals manager, agent, studio, knowledge, ...). WP-01
// implements Services; the interfaces it returns are implemented by the packages named below and plugged in at
// startup. Until a package is linked, its slot holds an implementation that fails every call with "unavailable"
// (503), so packages build and test in any order. See cpp/docs/ARCHITECTURE.md §2.
//
// Assumption about the db library (not written yet when this contract was made): astrala::db::Database is a
// thread-safe SQLite connection wrapper with execute/query/one/insert/script/kv_get/kv_set and transactions (the
// operations of astrala/db.py DB). It is only forward-declared here.
#pragma once

#include <chrono>
#include <cstdint>
#include <algorithm>
#include <format>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <typeindex>
#include <typeinfo>
#include <utility>
#include <vector>

#include "astrala/app/config.hpp"
#include "astrala/app/events.hpp"
#include "astrala/app/helper.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/app/provider.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::db {
class Database;   // assumption: defined by the db foundation library
}   // namespace astrala::db

namespace astrala::app {

class Context;

// astrala/paths.py. All absolute, resolved at startup.
struct Paths {
    std::string root;            // program resources: static/, resources/templates/, resources/agent_templates/, resources/*.json
    std::string data;            // platform::data_dir(): ASTRALA_DATA / ~/Library/Application Support/Astrala
    std::string workspace;       // ASTRALA_WORKSPACE / <root>/workspace
    std::string models;          // ASTRALA_MODELS / platform::models_dir()
    std::string uploads, agents, runtime, logs, lora, kb_files, icons, backups;
    std::string db_path, legacy_db_path, presets_path, config_path, chats_legacy;
    std::string hf_hub;          // platform::hf_hub_dir() = <data>/models/hub (never the user's HF cache)
};
// paths.env(name): ASTRALA_<name>, else ORRERY_<name>, else nullopt.
[[nodiscard]] std::optional<std::string> path_env(std::string_view name);

// data/config.json (astrala/store.py). Thread-safe; writes are atomic (0600) and keep unknown keys and their order.
class SettingsStore {
public:
    SettingsStore() = default;
    SettingsStore(const SettingsStore&) = delete;
    SettingsStore& operator=(const SettingsStore&) = delete;
    virtual ~SettingsStore() = default;

    [[nodiscard]] virtual Json settings() const = 0;                    // store.settings with defaults merged
    [[nodiscard]] virtual Json config() const = 0;                      // the whole file (providers, mcp, subagents, ...)
    // store.update_settings: merges, validates, saves; returns the new settings.
    [[nodiscard]] virtual Result<Json> update_settings(const Json& patch) = 0;
    // Replaces one top-level key of config.json (providers, mcp_servers, subagents, active model, ...).
    [[nodiscard]] virtual Status set_config(std::string_view key, Json value) = 0;
    // What a non-admin / the browser may see: secrets removed (store.public()).
    [[nodiscard]] virtual Json public_settings() const = 0;
    // Added 2026-12-09 (additive): re-read the file from disk, as Python's `store.__init__()` after a restore
    // (dataops._restore). A missing or unreadable file gives the defaults, as Store() does. Default: "unavailable".
    [[nodiscard]] virtual Status reload() { return fail("unavailable", "This settings store cannot reload.", 503); }
};

// The auth service (astrala/auth/service.py AuthService), implemented by WP-02.
class AuthService {
public:
    AuthService() = default;
    AuthService(const AuthService&) = delete;
    AuthService& operator=(const AuthService&) = delete;
    virtual ~AuthService() = default;

    // Who is asking (session cookie, personal API key; local mode: the owner). Errors carry status 401/403.
    [[nodiscard]] virtual Result<std::optional<Principal>> authenticate(const Context& ctx) = 0;
    // Cheap check used by the body-limit layer before the body is read (server._credential_checks_out).
    [[nodiscard]] virtual bool credential_checks_out(const Context& ctx) = 0;
    [[nodiscard]] virtual Status check_csrf(const Context& ctx, const Principal& principal) = 0;
    [[nodiscard]] virtual std::string login_url(const Context& ctx) const = 0;
    // auth.describe(principal): what /api/me and the bootstrap show.
    [[nodiscard]] virtual Json describe(const Principal& principal) const = 0;
    // {"requests_min", "tokens_day", ...} for a principal (auth.quotas_for).
    [[nodiscard]] virtual Json quotas_for(const Principal& principal) const = 0;
    // Rate limiter (auth.limiter.hit / reserve / release): (ok, retry_after_seconds).
    [[nodiscard]] virtual std::pair<bool, double> hit(std::string_view bucket, std::int64_t limit, double window_seconds) = 0;
    [[nodiscard]] virtual Result<Json> api_key(std::string_view key_id) const = 0;      // users.get_api_key
    [[nodiscard]] virtual bool owner_claimed() const = 0;
    // `--create-admin`: claim the owner, promote, or create (server._create_admin). Returns the account.
    [[nodiscard]] virtual Result<Json> create_admin(std::string_view email, std::string_view password) = 0;
    // Expired sessions, attempt records, used invitations (auth.maintenance).
    [[nodiscard]] virtual Json maintenance() = 0;
    // Called after an account is disabled, set aside or deleted (users.on_account_off).
    virtual void on_account_off(std::function<void(std::string_view account_id)> callback) = 0;

    // Added 2026-12-09 (item 32): `principal` as it stands NOW, for an in-process call (Services::dispatch) made with
    // a principal object issued earlier: re-read from the user store as the session path does (account present and
    // not disabled, current role; a session principal's session still live; a key principal's key still valid).
    // nullopt = no longer valid. The default refuses: an implementation that cannot re-check an account must not let
    // a stored principal act.
    [[nodiscard]] virtual Result<std::optional<Principal>> refresh(const Principal& principal) {
        (void)principal;
        return fail("unavailable", "This sign-in cannot be confirmed for an in-process call.", 503);
    }

    // Added 2026-12-09 (additive): listeners for deleted accounts only (Python's on_account_off `deleted` flag).
    // They run in addition to the on_account_off listeners, after the account row is gone. Header-only, so an
    // implementation needs no symbol of astrala_app; it reports a deletion with account_deleted(id).
    void on_account_deleted(std::function<void(std::string_view account_id)> callback) {
        if (!callback) return;
        std::lock_guard lock(deleted_mutex_);
        deleted_listeners_.push_back(std::move(callback));
    }

protected:
    // For the implementation: call once per deleted account. Listener exceptions are swallowed (as Python logs and
    // continues), so one bad listener cannot stop the others.
    void account_deleted(std::string_view account_id) const noexcept {
        std::vector<std::function<void(std::string_view)>> listeners;
        {
            std::lock_guard lock(deleted_mutex_);
            listeners = deleted_listeners_;
        }
        for (const auto& fn : listeners) {
            try {
                fn(account_id);
            } catch (...) {
            }
        }
    }

private:
    mutable std::mutex deleted_mutex_;                                        // guards deleted_listeners_
    std::vector<std::function<void(std::string_view)>> deleted_listeners_;
};

// One audit write path (ARCHITECTURE §11). Never records secrets or bodies.
struct AuditEntry {
    std::string table;          // "audit_log" | "act_audit" | "mcpx_audit" | "selftools_audit" | ...
    Json row;                   // column -> value, the owning package's columns
};
class Audit {
public:
    Audit() = default;
    Audit(const Audit&) = delete;
    Audit& operator=(const Audit&) = delete;
    virtual ~Audit() = default;
    virtual void write(const AuditEntry& entry) noexcept = 0;
};

// Process log ("astrala.<logger>"), redacted, text or JSON lines (server.log_format).
enum class LogLevel : std::uint8_t { debug, info, warning, error };
class Log {
public:
    Log() = default;
    Log(const Log&) = delete;
    Log& operator=(const Log&) = delete;
    virtual ~Log() = default;
    virtual void write(LogLevel level, std::string_view logger, std::string_view message) noexcept = 0;
};

// Periodic tasks and background jobs (ARCHITECTURE §1.3). Bodies never throw; their stop token is requested at
// shutdown.
class Background {
public:
    Background() = default;
    Background(const Background&) = delete;
    Background& operator=(const Background&) = delete;
    virtual ~Background() = default;

    // Runs `fn` every `interval` (first run after `first_delay`) on its own thread.
    virtual void every(std::string name, std::chrono::milliseconds interval, std::chrono::milliseconds first_delay,
                       std::function<void(std::stop_token)> fn) = 0;
    // Runs `fn` once on the bounded worker pool; "limit" when the pool queue is full.
    [[nodiscard]] virtual Status submit(std::string name, std::function<void(std::stop_token)> fn) = 0;
};

// Wall clock in seconds since the epoch as a double (time.time()); replaceable in tests.
class Clock {
public:
    Clock() = default;
    Clock(const Clock&) = delete;
    Clock& operator=(const Clock&) = delete;
    virtual ~Clock() = default;
    [[nodiscard]] virtual double now() const noexcept = 0;
};

// The status map behind GET /api/status and /api/admin/security (server.STATE + features.summary()).
class StatusBoard {
public:
    StatusBoard() = default;
    StatusBoard(const StatusBoard&) = delete;
    StatusBoard& operator=(const StatusBoard&) = delete;
    virtual ~StatusBoard() = default;
    virtual void set(std::string_view key, Json value) = 0;
    [[nodiscard]] virtual Json get(std::string_view key) const = 0;
    [[nodiscard]] virtual Json snapshot() const = 0;
};

// Agents (astrala/studio.py Studio + the agents table), implemented by WP-06.
class Studio {
public:
    Studio() = default;
    Studio(const Studio&) = delete;
    Studio& operator=(const Studio&) = delete;
    virtual ~Studio() = default;
    [[nodiscard]] virtual Result<Json> get(std::string_view agent_id) const = 0;       // "not_found" when absent
    [[nodiscard]] virtual Result<Json> list(const Principal& viewer) const = 0;
    [[nodiscard]] virtual Result<Json> save(const Principal& editor, Json agent) = 0;  // normalized, owner set
    [[nodiscard]] virtual Status remove(const Principal& editor, std::string_view agent_id) = 0;
    // Topic matching for a message (studio.match_topic): the topic and the trigger text, or null.
    [[nodiscard]] virtual Json match_topic(const Json& topics, std::string_view text) const = 0;
    // Called after an agent is deleted (server.AGENT_DELETED).
    virtual void on_deleted(std::function<void(std::string_view agent_id)> callback) = 0;
};

// Text embeddings (astrala/embeddings.py), implemented by WP-08. Vectors are L2-normalized float32.
class Embeddings {
public:
    Embeddings() = default;
    Embeddings(const Embeddings&) = delete;
    Embeddings& operator=(const Embeddings&) = delete;
    virtual ~Embeddings() = default;
    // model_id "builtin::<repo>" or "<provider>::<name>"; kind "query" | "passage" (prefixes per model family).
    [[nodiscard]] virtual Result<std::vector<std::vector<float>>> embed(std::string_view model_id,
                                                                        const std::vector<std::string>& texts,
                                                                        std::string_view kind, std::stop_token stop) = 0;
    [[nodiscard]] virtual Json available() const = 0;
};

// Knowledge bases (astrala/knowledge.py Knowledge + knowledgex), implemented by WP-08.
class Knowledge {
public:
    Knowledge() = default;
    Knowledge(const Knowledge&) = delete;
    Knowledge& operator=(const Knowledge&) = delete;
    virtual ~Knowledge() = default;
    // Retrieval for a run: numbered excerpts with source metadata (the "sources" event shape).
    [[nodiscard]] virtual Result<Json> search(const Json& knowledge_defs, std::string_view query, std::int64_t top_k,
                                              std::string_view mode, std::stop_token stop) = 0;
};

// MCP client connections (astrala/mcp_manager.py + mcpx), implemented by WP-11.
class McpClients {
public:
    McpClients() = default;
    McpClients(const McpClients&) = delete;
    McpClients& operator=(const McpClients&) = delete;
    virtual ~McpClients() = default;
    // OpenAI function schemas named "mcp__<server>__<tool>".
    [[nodiscard]] virtual Json tool_schemas() const = 0;
    [[nodiscard]] virtual Result<ToolResult> call(std::string_view tool_name, const Json& args, RunContext& run) = 0;
};

// Published agents (astrala/publish.py Publisher), implemented by WP-09.
class Publisher {
public:
    Publisher() = default;
    Publisher(const Publisher&) = delete;
    Publisher& operator=(const Publisher&) = delete;
    virtual ~Publisher() = default;
    // Validates a web key (wk_/ws_): the principal it acts as (via web_key, scope set) or an Error (401/403/429).
    [[nodiscard]] virtual Result<Principal> authenticate(std::string_view web_key) = 0;
};

// A gate run after authentication and before the router (ARCHITECTURE §4.2 step 9; the licence gate). Returning a
// reply refuses the request with it.
using RequestGate = std::function<std::optional<JsonReply>(const Context& ctx)>;
// Added 2026-12-09 (additive): a gate that may answer with any response (status, headers, body), e.g. the app
// lock's 303 to /lock. Consulted at the same step, after the JSON gate. Set with Services::set_response_gate.
using ResponseGate = std::function<std::optional<RawReply>(const Context& ctx)>;

// Added 2026-12-09 (additive): a refusal from a hook (status and the exact text the client sees).
struct Refusal {
    int status = 403;
    std::string message;
};
// Consulted before something expensive starts: an agent run, a generation (image/audio/video/3D), a model load.
// `kind` names it ("run", "generate", "load", ...); `info` carries what the package knows (model, user, ...).
using BeforeStartFn = std::function<std::optional<Refusal>(std::string_view kind, const Json& info)>;
// Consulted before an account takes a seat: created, re-enabled, invited and accepted, registered, first SSO sign-in.
// `account` = {"reason": "create"|"enable", "email": ..., "role": ...}; every way an account is made (admin create,
// register, invitation accept, first SSO sign-in) goes through feat_auth's Users::create, so reason is "create".
using BeforeSeatFn = std::function<std::optional<Refusal>(const Json& account)>;
// Sidebar badges for /api/appx/badges: an object {page: count} for this principal; nav_badges() adds them up.
using NavBadgeFn = std::function<Json(const Principal& principal)>;
inline constexpr std::int64_t kMaxNavBadge = 999;   // appx.badges: min(999, sum)

// Added 2026-12-09 (additive): how the server listens, read-only for features (never the access token).
struct ListenInfo {
    std::uint16_t port = 0;     // the main port actually bound (HTTPS port with built-in TLS); 0 = not listening
    std::string host;           // the effective bind host (--host, else server.host)
    bool host_given = false;    // --host was given on the command line
    bool server_mode = false;   // server.mode == "server"
    bool tls = false;           // built-in TLS serves the main port
};

// Added 2026-12-09 (item 32): Services::dispatch.
inline constexpr int kDispatchMaxDepth = 2;   // a dispatch may dispatch once more; a third level is refused (508)
struct DispatchOptions {
    std::chrono::milliseconds time_limit{std::chrono::seconds(60)};
    std::uint64_t max_reply_bytes = 8ULL * 1024 * 1024;
    // Added 2026-12-09 (item 34; additive, at the end). Python's selftools call_route runs a management tool's handler
    // directly, so a personal API key calling a management tool over /v1/mcp is not held to the HTTP rule "API keys
    // work on /v1 and /ollama only". When true AND the principal is an API key, that one rule is skipped for this
    // call; nothing else is (account and key re-check, role policy for the key's account role, licence, lock, caps,
    // the run rule, refused sign-in package writes, and handlers that refuse keys themselves: `via` stays api_key).
    // No effect for any other principal; a web key is refused whatever this says. Only the selftools package, after
    // its own key rules, should set it.
    bool key_may_use_app_routes = false;
};
struct DispatchReply {
    int status = 0;
    std::string content_type;
    std::vector<std::pair<std::string, std::string>> headers;   // names as the route set them
    std::string body;
    // The body parsed as JSON, or the body as a JSON string when it is not JSON (Python selftools _resp_json).
    [[nodiscard]] Json json() const {
        auto parsed = Json::parse(body);
        return parsed ? std::move(*parsed) : Json(body);
    }
};

class Services {
public:
    Services() = default;
    Services(const Services&) = delete;
    Services& operator=(const Services&) = delete;
    virtual ~Services() = default;

    // ---- always present (WP-01 / WP-02)
    [[nodiscard]] virtual const Config& config() const noexcept = 0;
    [[nodiscard]] virtual const Paths& paths() const noexcept = 0;
    [[nodiscard]] virtual db::Database& db() noexcept = 0;
    [[nodiscard]] virtual SettingsStore& settings() noexcept = 0;
    [[nodiscard]] virtual AuthService& auth() noexcept = 0;
    [[nodiscard]] virtual PolicyTable& policy() noexcept = 0;
    [[nodiscard]] virtual Log& log() noexcept = 0;
    [[nodiscard]] virtual Audit& audit() noexcept = 0;
    [[nodiscard]] virtual const Clock& clock() const noexcept = 0;
    [[nodiscard]] virtual Background& background() noexcept = 0;
    [[nodiscard]] virtual RunRegistry& runs() noexcept = 0;
    [[nodiscard]] virtual HelperHost& helpers() noexcept = 0;                  // WP-25 plugs it in (set_helpers)
    [[nodiscard]] virtual StatusBoard& status() noexcept = 0;
    [[nodiscard]] virtual std::string_view version() const noexcept = 0;        // astrala.__version__

    // ---- core service slots (null implementation until the package plugs in its own during startup)
    [[nodiscard]] virtual ModelManager& models() noexcept = 0;      // WP-04
    [[nodiscard]] virtual AgentLoop& agent() noexcept = 0;          // WP-06
    [[nodiscard]] virtual ToolRegistry& tools() noexcept = 0;       // WP-06
    [[nodiscard]] virtual Studio& studio() noexcept = 0;            // WP-06
    [[nodiscard]] virtual Embeddings& embeddings() noexcept = 0;    // WP-08
    [[nodiscard]] virtual Knowledge& knowledge() noexcept = 0;      // WP-08
    [[nodiscard]] virtual McpClients& mcp() noexcept = 0;           // WP-11
    [[nodiscard]] virtual Publisher& publisher() noexcept = 0;      // WP-09

    // Plugging in (startup only; "conflict" when the slot was already filled by another package).
    [[nodiscard]] virtual Status set_models(std::shared_ptr<ModelManager> impl) = 0;
    [[nodiscard]] virtual Status set_agent(std::shared_ptr<AgentLoop> impl) = 0;
    [[nodiscard]] virtual Status set_tools(std::shared_ptr<ToolRegistry> impl) = 0;
    [[nodiscard]] virtual Status set_studio(std::shared_ptr<Studio> impl) = 0;
    [[nodiscard]] virtual Status set_embeddings(std::shared_ptr<Embeddings> impl) = 0;
    [[nodiscard]] virtual Status set_knowledge(std::shared_ptr<Knowledge> impl) = 0;
    [[nodiscard]] virtual Status set_mcp(std::shared_ptr<McpClients> impl) = 0;
    [[nodiscard]] virtual Status set_publisher(std::shared_ptr<Publisher> impl) = 0;
    [[nodiscard]] virtual Status set_request_gate(RequestGate gate) = 0;
    [[nodiscard]] virtual Status set_helpers(std::shared_ptr<HelperHost> impl) = 0;   // WP-25 (until then: "unavailable")

    // ---- added 2026-12-09 (item 32): in-process route calls and loaded features -----------------------------------
    // dispatch: run a registered route in-process as `as`, through the same pipeline code as an HTTP request (role
    // policy, API-key rules, licence and lock gates, body cap, one normalised path, router, response headers, access
    // line marked internal). Skipped, being network-origin checks: Host, HTTPS-behind-proxy, Origin / fetch metadata,
    // the --token shared token, the CSRF token (core.md "Item 32" gives the reason for each). Refused with an error
    // (never run): no principal (empty id), a web-key principal, an account that is no longer valid
    // (AuthService::refresh), a run principal with any method but GET, more than kDispatchMaxDepth nested calls,
    // a path that is not plain printable ASCII starting with '/' or that holds '?' / '#', a query that is not an
    // object of scalars, streaming routes, upload (streaming_body) routes, websocket upgrades, a reply over
    // options.max_reply_bytes, a call over options.time_limit (504; the handler itself is not interrupted and
    // finishes on its worker thread). HTTP answers of the route or the pipeline (401, 403, 404, 413, 422, ...)
    // come back as a DispatchReply with that status. Unreachable from the network: only code holding a Principal
    // can call it.
    [[nodiscard]] Result<DispatchReply> dispatch(const Principal& as, std::string_view method, std::string_view path,
                                                 const Json& query = Json::object(), const Json& body = Json(),
                                                 DispatchOptions options = {}) {
        return dispatch_impl(as, method, path, query, body, options);
    }
    // True when the feature `name` is installed and its install hook succeeded (Python features.LOADED).
    [[nodiscard]] virtual bool feature_loaded(std::string_view name) const {
        (void)name;
        return false;
    }

    // ---- typed registry for services one feature offers another (replaces "any server.py global by attribute")
    template <class T>
    [[nodiscard]] Status provide(std::shared_ptr<T> service) { return provide_any(std::type_index(typeid(T)), std::move(service)); }
    template <class T>
    [[nodiscard]] std::shared_ptr<T> find() const { return std::static_pointer_cast<T>(find_any(std::type_index(typeid(T)))); }

    // ---- added 2026-12-09 (additive, header-only hook registries; register during install/startup)
    // Response gate (see ResponseGate). A second one is "conflict".
    [[nodiscard]] Status set_response_gate(ResponseGate gate) {
        std::lock_guard lock(hooks_mutex_);
        if (response_gate_) return fail("conflict", "the response gate was already set by another package", 409);
        response_gate_ = std::move(gate);
        return {};
    }
    [[nodiscard]] std::optional<RawReply> check_response_gate(const Context& ctx) const {
        ResponseGate gate;
        {
            std::lock_guard lock(hooks_mutex_);
            gate = response_gate_;
        }
        return gate ? gate(ctx) : std::nullopt;
    }
    // Before-start hooks: every package that starts a run, a generation or a model load calls check_before_start
    // first and answers the refusal as an HTTP error; the licence package registers with add_before_start.
    void add_before_start(BeforeStartFn fn) {
        std::lock_guard lock(hooks_mutex_);
        if (fn) before_start_.push_back(std::move(fn));
    }
    [[nodiscard]] std::optional<Refusal> check_before_start(std::string_view kind, const Json& info) const {
        for (const auto& fn : copy_of(before_start_)) {
            if (auto r = fn(kind, info)) return r;
        }
        return std::nullopt;
    }
    // Seat hooks: the auth package calls check_before_seat before an account takes a seat.
    void add_before_seat(BeforeSeatFn fn) {
        std::lock_guard lock(hooks_mutex_);
        if (fn) before_seat_.push_back(std::move(fn));
    }
    [[nodiscard]] std::optional<Refusal> check_before_seat(const Json& account) const {
        for (const auto& fn : copy_of(before_seat_)) {
            if (auto r = fn(account)) return r;
        }
        return std::nullopt;
    }
    // Sidebar badges: providers registered by name. nav_badges() adds the counts of every provider per page, as
    // appx.badges: only positive whole numbers (not booleans) count, each sum is capped at kMaxNavBadge, and a
    // provider that throws is skipped. Which pages exist (NAV_PAGES) is the route's filter (feat_appmgmt).
    void add_nav_badges(std::string name, NavBadgeFn fn) {
        std::lock_guard lock(hooks_mutex_);
        if (fn) badges_.emplace_back(std::move(name), std::move(fn));
    }
    [[nodiscard]] Json nav_badges(const Principal& principal) const {
        std::vector<std::pair<std::string, NavBadgeFn>> providers;
        {
            std::lock_guard lock(hooks_mutex_);
            providers = badges_;
        }
        Json out = Json::object();
        for (const auto& [name, fn] : providers) {
            Json part;
            try {
                part = fn(principal);
            } catch (...) {
                continue;   // Python: except Exception: continue
            }
            if (!part.is_object()) continue;
            for (const auto& [page, n] : part.members()) {
                if (n.is_bool() || !n.is_int() || n.int_or(0) <= 0) continue;
                const std::int64_t before = out.contains(page) ? out[page].int_or(0) : 0;
                out.set(page, std::min<std::int64_t>(kMaxNavBadge, before + std::min<std::int64_t>(n.int_or(0), kMaxNavBadge)));
            }
        }
        return out;
    }
    // After-restore listeners (added 2026-12-09): the restore route calls run_after_restore() after the settings
    // reload; packages re-read what they keep in memory (Python: svc.presets.load()). Every listener runs in
    // registration order; one that fails or throws is logged ("astrala.dataops") and skipped. Returns the number of
    // listeners that failed.
    void add_after_restore(std::string name, std::function<Status()> fn) {
        std::lock_guard lock(hooks_mutex_);
        if (fn) after_restore_.emplace_back(std::move(name), std::move(fn));
    }
    std::size_t run_after_restore() {
        std::vector<std::pair<std::string, std::function<Status()>>> listeners;
        {
            std::lock_guard lock(hooks_mutex_);
            listeners = after_restore_;
        }
        std::size_t failed = 0;
        for (const auto& [name, fn] : listeners) {
            std::string problem;
            try {
                if (auto st = fn(); !st) problem = st.error().message;
            } catch (const std::exception& e) {
                problem = e.what();
            } catch (...) {
                problem = "unknown error";
            }
            if (!problem.empty()) {
                ++failed;
                log().write(LogLevel::warning, "astrala.dataops", std::format("after restore: {} failed: {}", name, problem));
            }
        }
        return failed;
    }
    // Listen facts (set by the core when it starts listening, and by astrala-server for built-in TLS).
    void set_listen_info(ListenInfo info) {
        std::lock_guard lock(hooks_mutex_);
        listen_ = std::move(info);
    }
    [[nodiscard]] ListenInfo listen_info() const {
        std::lock_guard lock(hooks_mutex_);
        return listen_;
    }
    // Restart (engines.request_restart): graceful stop, then exec of the same binary with the same arguments.
    // The server's main() installs the handler; without one (tests, --routes) the request is refused with
    // Python's text.
    void set_restart_handler(std::function<Status()> handler) {
        std::lock_guard lock(hooks_mutex_);
        restart_ = std::move(handler);
    }
    [[nodiscard]] Status request_restart() const {
        std::function<Status()> handler;
        {
            std::lock_guard lock(hooks_mutex_);
            handler = restart_;
        }
        if (!handler) return fail("conflict", "This launch mode cannot restart itself; restart Astrala by hand.", 409);
        return handler();
    }

protected:
    [[nodiscard]] virtual Result<DispatchReply> dispatch_impl(const Principal& as, std::string_view method,
                                                             std::string_view path, const Json& query, const Json& body,
                                                             const DispatchOptions& options) {
        (void)as, (void)method, (void)path, (void)query, (void)body, (void)options;
        return fail("unavailable", "In-process calls are not available here.", 503);
    }
    [[nodiscard]] virtual Status provide_any(std::type_index type, std::shared_ptr<void> service) = 0;
    [[nodiscard]] virtual std::shared_ptr<void> find_any(std::type_index type) const = 0;

private:
    template <class F>
    [[nodiscard]] std::vector<F> copy_of(const std::vector<F>& v) const {
        std::lock_guard lock(hooks_mutex_);
        return v;
    }
    mutable std::mutex hooks_mutex_;   // guards the hook registries below
    ResponseGate response_gate_;
    std::vector<BeforeStartFn> before_start_;
    std::vector<BeforeSeatFn> before_seat_;
    std::vector<std::pair<std::string, NavBadgeFn>> badges_;
    std::function<Status()> restart_;
    ListenInfo listen_;
    std::vector<std::pair<std::string, std::function<Status()>>> after_restore_;
};

}   // namespace astrala::app
