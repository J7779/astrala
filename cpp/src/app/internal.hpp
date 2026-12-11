// Private declarations of the astrala_app library (not installed; feature packages use the public headers).
#pragma once
#include <algorithm>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <typeindex>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/events.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/store_impl.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_dataops/redact.hpp"
#include "astrala/http/multipart.hpp"
#include "astrala/http/request.hpp"
#include "astrala/http/response.hpp"
#include "astrala/http/router.hpp"

namespace astrala::textlib {
class Regex;
}

namespace astrala::app {

// ---------------------------------------------------------------- pattern matching (one-file switch point)
// Python `re.search` over a path for the policy patterns. Backed by the textlib regex (WP-03); this is the only
// place the app library touches the regex engine.
class PathPattern {
public:
    [[nodiscard]] static Result<PathPattern> compile(std::string_view pattern);
    [[nodiscard]] bool search(std::string_view text) const;          // false also when the engine reports a limit
    [[nodiscard]] bool fullmatch(std::string_view text) const;

    PathPattern(PathPattern&&) noexcept;
    PathPattern& operator=(PathPattern&&) noexcept;
    ~PathPattern();

private:
    PathPattern();
    std::unique_ptr<textlib::Regex> regex_;
};

// ---------------------------------------------------------------- policy
[[nodiscard]] std::span<const PolicyRule> base_policy() noexcept;

class PolicyTableImpl final : public PolicyTable {
public:
    PolicyTableImpl();
    ~PolicyTableImpl() override;
    [[nodiscard]] Status append(const PolicyRule& rule) override;
    [[nodiscard]] std::optional<Role> explicit_role(std::string_view method, std::string_view path) const override;
    [[nodiscard]] Role required_role(std::string_view method, std::string_view path) const override;
    [[nodiscard]] std::vector<PolicyRule> rules() const override;

private:
    struct Entry;
    mutable std::shared_mutex mutex_;              // guards entries_ (appends only during startup)
    std::vector<std::unique_ptr<Entry>> entries_;
};

// ---------------------------------------------------------------- templates (web.py; textlib templates later)
// Renders astrala/templates/<name> with Jinja's autoescape, trim_blocks, lstrip_blocks and StrictUndefined, for the
// subset the core's pages use ({# #}, {{ v }}, {{ v|tojson }}, {% if v %}/{% else %}/{% endif %}, one level of
// {% extends %} with {% block %}). "invalid" for anything else; "not_found" for a missing variable or file.
[[nodiscard]] Result<std::string> render_page(std::string_view templates_dir, std::string_view name, const Json& context);
// Jinja's htmlsafe_json_dumps (|tojson).
[[nodiscard]] std::string html_safe_json(const Json& value);
// markupsafe.escape.
[[nodiscard]] std::string html_escape_jinja(std::string_view text);
// web._on_accent.
[[nodiscard]] std::string on_accent(std::string_view accent);
// web.ERROR_TEXT (title, message) for a status (500's for unknown ones).
[[nodiscard]] std::pair<std::string_view, std::string_view> error_text(int status) noexcept;

// ---------------------------------------------------------------- services
class StatusBoardImpl final : public StatusBoard {
public:
    void set(std::string_view key, Json value) override;
    [[nodiscard]] Json get(std::string_view key) const override;
    [[nodiscard]] Json snapshot() const override;

private:
    mutable std::mutex mutex_;   // guards map_
    Json map_ = Json::object();
};

class SystemClock final : public Clock {
public:
    [[nodiscard]] double now() const noexcept override;
};

class StderrLog final : public Log {
public:
    void write(LogLevel level, std::string_view logger, std::string_view message) noexcept override;
    // The dataops package's redactor (Python's RedactingFilter); null = base log's built-in redact only.
    void set_redactor(std::shared_ptr<const feat_dataops::Redactor> r) noexcept {
        std::lock_guard lock(mutex_);
        redactor_ = std::move(r);
    }
    [[nodiscard]] std::string redact(std::string_view text) const;
    [[nodiscard]] std::shared_ptr<const feat_dataops::Redactor> redactor() const noexcept {
        std::lock_guard lock(mutex_);
        return redactor_;
    }

private:
    mutable std::mutex mutex_;   // guards redactor_ (set once after features install; read by every log line)
    std::shared_ptr<const feat_dataops::Redactor> redactor_;
};

// Server-mode access lines (uvicorn.access), written by one background thread so a slow or stalled log sink can
// never stall a request: request threads only append to a bounded queue; when it is full the line is dropped and
// counted, and the writer reports "N access log lines dropped" once it catches up.
class AccessLog {
public:
    static constexpr std::size_t kCapacity = 4096;
    explicit AccessLog(const StderrLog& log);
    ~AccessLog();
    AccessLog(const AccessLog&) = delete;
    AccessLog& operator=(const AccessLog&) = delete;
    void write(std::string line) noexcept;       // never blocks on I/O
    [[nodiscard]] std::size_t queued() const noexcept;
    [[nodiscard]] std::size_t dropped_total() const noexcept { return dropped_total_.load(); }
    void pause_for_test(bool paused) noexcept;   // tests: simulate a stalled sink
    void flush_for_test() noexcept;              // tests: wait until the queue is written

private:
    void run(std::stop_token stop);
    const StderrLog& log_;
    mutable std::mutex mutex_;                   // guards queue_, dropped_, paused_
    std::condition_variable_any cv_;
    std::deque<std::string> queue_;
    std::size_t dropped_ = 0;
    bool paused_ = false;
    bool writing_ = false;                       // a batch is being written (flush_for_test waits for it)
    std::atomic<std::size_t> dropped_total_{0};
    std::jthread writer_;                        // last member: started after the state above exists
};

class DbAudit final : public Audit {
public:
    DbAudit(db::Database& db, const StderrLog& log) : db_(db), log_(log) {}
    void write(const AuditEntry& entry) noexcept override;
    // Writes that failed since start (tests assert it stays 0; production only logs them).
    [[nodiscard]] std::size_t failures() const noexcept { return failures_.load(); }

private:
    std::atomic<std::size_t> failures_{0};
    db::Database& db_;
    const StderrLog& log_;   // its redactor redacts the `detail` column
};

class BackgroundImpl final : public Background {
public:
    explicit BackgroundImpl(Log& log);
    ~BackgroundImpl() override;
    void every(std::string name, std::chrono::milliseconds interval, std::chrono::milliseconds first_delay,
               std::function<void(std::stop_token)> fn) override;
    [[nodiscard]] Status submit(std::string name, std::function<void(std::stop_token)> fn) override;
    void stop() noexcept;   // requests stop on every thread and joins them

private:
    struct Job {
        std::string name;
        std::function<void(std::stop_token)> fn;
    };
    void worker(std::stop_token stop);
    Log& log_;
    std::stop_source stop_;
    std::mutex mutex_;                         // guards jobs_, loops_, workers_, stopped_
    std::condition_variable_any cv_;
    std::deque<Job> jobs_;
    std::vector<std::jthread> loops_;
    std::vector<std::jthread> workers_;
    bool stopped_ = false;
};

class RunRegistryImpl final : public RunRegistry {
public:
    RunRegistryImpl(Log& log);
    ~RunRegistryImpl() override;
    [[nodiscard]] std::string request_id(std::string_view wanted) const override;
    [[nodiscard]] Result<std::unique_ptr<RunHandle>> start(RunSpec spec) override;
    bool stop(std::string_view request_id, const Principal& caller) override;
    void stop_all(std::chrono::milliseconds wait) noexcept override;
    [[nodiscard]] std::size_t active() const noexcept override;

    struct Run;

private:
    void reap_locked();
    Log& log_;
    mutable std::mutex mutex_;   // guards runs_; a Run's own state has its own lock
    std::vector<std::shared_ptr<Run>> runs_;
};

// Null implementations: every call fails with "unavailable" (503) or answers empty.
[[nodiscard]] std::shared_ptr<ModelManager> null_models();
[[nodiscard]] std::shared_ptr<AgentLoop> null_agent();
[[nodiscard]] std::shared_ptr<ToolRegistry> null_tools();
[[nodiscard]] std::shared_ptr<Studio> null_studio();
[[nodiscard]] std::shared_ptr<Embeddings> null_embeddings();
[[nodiscard]] std::shared_ptr<Knowledge> null_knowledge();
[[nodiscard]] std::shared_ptr<McpClients> null_mcp();
[[nodiscard]] std::shared_ptr<Publisher> null_publisher();
[[nodiscard]] std::shared_ptr<HelperHost> null_helpers();
// The auth service until WP-02 provides one: local mode = the implicit owner, server mode = nobody signed in.
[[nodiscard]] std::shared_ptr<AuthService> local_only_auth(const Config& config);

// Item 32: what Services::dispatch hands the pipeline, in http::Request::context() before Router::handle. Only
// dispatch puts it there: a request read from a socket starts with an empty context, so no header, cookie or query
// can make one.
struct InternalCall {
    Principal principal;   // already re-checked (AuthService::refresh)
    int depth = 1;         // 1 = called from outside any dispatch
    // Item 34: DispatchOptions::key_may_use_app_routes, already narrowed to an API-key principal.
    bool key_app_routes = false;
};
// The marker of an in-process request, or nullptr (read before the pipeline replaces the context).
[[nodiscard]] std::shared_ptr<const InternalCall> internal_call_of(http::Request& request) noexcept;

class ServicesImpl final : public Services {
public:
    ServicesImpl(Config config, Paths paths, db::Database db, std::unique_ptr<SettingsStore> settings);
    ~ServicesImpl() override;

    [[nodiscard]] const Config& config() const noexcept override { return config_; }
    [[nodiscard]] const Paths& paths() const noexcept override { return paths_; }
    [[nodiscard]] db::Database& db() noexcept override { return db_; }
    [[nodiscard]] SettingsStore& settings() noexcept override { return *settings_; }
    [[nodiscard]] AuthService& auth() noexcept override;
    [[nodiscard]] PolicyTable& policy() noexcept override { return policy_; }
    [[nodiscard]] Log& log() noexcept override { return log_; }
    [[nodiscard]] Audit& audit() noexcept override { return audit_; }
    [[nodiscard]] const Clock& clock() const noexcept override { return clock_; }
    [[nodiscard]] Background& background() noexcept override { return background_; }
    [[nodiscard]] RunRegistry& runs() noexcept override { return runs_; }
    [[nodiscard]] HelperHost& helpers() noexcept override;
    [[nodiscard]] StatusBoard& status() noexcept override { return status_; }
    [[nodiscard]] std::string_view version() const noexcept override;

    [[nodiscard]] ModelManager& models() noexcept override;
    [[nodiscard]] AgentLoop& agent() noexcept override;
    [[nodiscard]] ToolRegistry& tools() noexcept override;
    [[nodiscard]] Studio& studio() noexcept override;
    [[nodiscard]] Embeddings& embeddings() noexcept override;
    [[nodiscard]] Knowledge& knowledge() noexcept override;
    [[nodiscard]] McpClients& mcp() noexcept override;
    [[nodiscard]] Publisher& publisher() noexcept override;

    [[nodiscard]] Status set_models(std::shared_ptr<ModelManager> impl) override;
    [[nodiscard]] Status set_agent(std::shared_ptr<AgentLoop> impl) override;
    [[nodiscard]] Status set_tools(std::shared_ptr<ToolRegistry> impl) override;
    [[nodiscard]] Status set_studio(std::shared_ptr<Studio> impl) override;
    [[nodiscard]] Status set_embeddings(std::shared_ptr<Embeddings> impl) override;
    [[nodiscard]] Status set_knowledge(std::shared_ptr<Knowledge> impl) override;
    [[nodiscard]] Status set_mcp(std::shared_ptr<McpClients> impl) override;
    [[nodiscard]] Status set_publisher(std::shared_ptr<Publisher> impl) override;
    [[nodiscard]] Status set_request_gate(RequestGate gate) override;
    [[nodiscard]] Status set_helpers(std::shared_ptr<HelperHost> impl) override;

    [[nodiscard]] const RequestGate* request_gate() const noexcept;
    void stop_background() noexcept { background_.stop(); }
    void set_redactor(std::shared_ptr<const feat_dataops::Redactor> r) noexcept { log_.set_redactor(std::move(r)); }
    // RouteOptions::too_large_message by route pattern (written while features install, read by the pipeline).
    void set_too_large_message(std::string pattern, std::string text) {
        std::lock_guard lock(too_large_mutex_);
        too_large_[std::move(pattern)] = std::move(text);
    }
    [[nodiscard]] std::string too_large_message(std::string_view pattern) const {
        std::lock_guard lock(too_large_mutex_);
        const auto it = too_large_.find(std::string(pattern));
        return it == too_large_.end() ? std::string() : it->second;
    }
    [[nodiscard]] std::size_t audit_failures() const noexcept { return audit_.failures(); }
    [[nodiscard]] AccessLog& access_log() noexcept { return access_; }
    [[nodiscard]] RunRegistryImpl& runs_impl() noexcept { return runs_; }
    // Whether a package plugged in its own implementation (for shutdown and status).
    [[nodiscard]] bool has_models() const noexcept { return models_plugged_; }

    // ---- item 32 (dispatch.cpp)
    void set_router(std::shared_ptr<const http::Router> router);   // once, after the pipeline is installed
    void mark_feature_loaded(std::string name);
    [[nodiscard]] bool feature_loaded(std::string_view name) const override;
    void set_stream_route(std::string pattern);                     // RouteOptions::stream routes, by pattern
    [[nodiscard]] bool stream_route(std::string_view pattern) const;
    // Refuses new dispatches and joins every dispatch worker (Application::shutdown, before the router goes).
    void stop_dispatch() noexcept;

    // ---- item 35: requests from the network wait until the server's own listeners are declared (Application).
    void set_listeners_ready() noexcept;
    void set_listeners_failed() noexcept;
    // True once ready; false when registration failed or `limit` passed first.
    [[nodiscard]] bool wait_listeners_ready(std::chrono::milliseconds limit) const;

    // ---- item 33: a critical feature failed (the first one is kept); the pipeline and dispatch refuse then.
    void set_critical_failure(std::string feature);
    [[nodiscard]] bool degraded() const noexcept { return degraded_.load(std::memory_order_acquire); }
    [[nodiscard]] std::string critical_failure() const;   // "" when none
    [[nodiscard]] std::string critical_message() const;   // "Astrala could not start a required part: x. See the log."
    // Counts one refused request; returns the count to log when a line is due (the first, then at most every 10 s).
    [[nodiscard]] std::optional<std::int64_t> note_refusal() noexcept;

protected:
    [[nodiscard]] Result<DispatchReply> dispatch_impl(const Principal& as, std::string_view method, std::string_view path,
                                                      const Json& query, const Json& body,
                                                      const DispatchOptions& options) override;
    [[nodiscard]] Status provide_any(std::type_index type, std::shared_ptr<void> service) override;
    [[nodiscard]] std::shared_ptr<void> find_any(std::type_index type) const override;

private:
    template <class T>
    Status plug(std::shared_ptr<T>& slot, bool& plugged, std::shared_ptr<T> impl, std::string_view what);

    Config config_;
    Paths paths_;
    db::Database db_;
    std::unique_ptr<SettingsStore> settings_;
    PolicyTableImpl policy_;
    mutable std::mutex too_large_mutex_;   // guards too_large_
    std::map<std::string, std::string> too_large_;
    StderrLog log_;
    AccessLog access_{log_};
    DbAudit audit_;
    SystemClock clock_;
    StatusBoardImpl status_;
    RunRegistryImpl runs_;
    BackgroundImpl background_;

    // Slots are written during startup only (single thread) and read afterwards; no lock needed after startup,
    // but plugging takes mutex_ so a late plug from a startup hook is still ordered.
    std::mutex mutex_;
    std::shared_ptr<AuthService> auth_default_;
    std::atomic<AuthService*> auth_{nullptr};
    std::shared_ptr<ModelManager> models_;
    std::shared_ptr<AgentLoop> agent_;
    std::shared_ptr<ToolRegistry> tools_;
    std::shared_ptr<Studio> studio_;
    std::shared_ptr<Embeddings> embeddings_;
    std::shared_ptr<Knowledge> knowledge_;
    std::shared_ptr<McpClients> mcp_;
    std::shared_ptr<Publisher> publisher_;
    std::shared_ptr<HelperHost> helpers_;
    bool models_plugged_ = false, agent_plugged_ = false, tools_plugged_ = false, studio_plugged_ = false,
         embeddings_plugged_ = false, knowledge_plugged_ = false, mcp_plugged_ = false, publisher_plugged_ = false,
         helpers_plugged_ = false;
    std::optional<RequestGate> gate_;
    std::map<std::type_index, std::shared_ptr<void>> registry_;   // guarded by registry_mutex_
    mutable std::mutex registry_mutex_;

    // Item 32. Invariant: router_, loaded_, stream_routes_, workers_ and dispatch_stopped_ are read and written only
    // under dispatch_mutex_; a worker never takes it (it reports through its own DispatchJob), so joining a worker
    // while holding no lock cannot deadlock.
    struct DispatchJob;
    mutable std::mutex dispatch_mutex_;
    std::shared_ptr<const http::Router> router_;
    std::vector<std::string> loaded_;
    std::vector<std::string> stream_routes_;
    bool dispatch_stopped_ = false;
    std::string critical_failure_;          // item 33, guarded by dispatch_mutex_
    std::atomic<bool> degraded_{false};     // item 33: set once, never cleared
    mutable std::mutex listeners_mutex_;               // item 35: guards listeners_state_
    mutable std::condition_variable listeners_cv_;
    int listeners_state_ = 0;                          // 0 pending, 1 ready, -1 failed
    std::atomic<std::int64_t> refused_{0};            // item 33: refusals since the last log line
    std::atomic<std::int64_t> refusal_logged_at_{-1}; // steady-clock seconds of the last line; -1 = none yet
    std::vector<std::pair<std::shared_ptr<DispatchJob>, std::jthread>> workers_;   // declared last: joined first
};

// ---------------------------------------------------------------- per-request context
struct RequestState;   // pipeline.cpp

class ContextImpl final : public Context {
public:
    ContextImpl(http::Request& request, Services& services);
    ~ContextImpl() override;

    [[nodiscard]] std::string_view method() const noexcept override;
    [[nodiscard]] std::string_view path() const noexcept override;
    [[nodiscard]] std::string_view raw_query() const noexcept override;
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const noexcept override;
    [[nodiscard]] std::optional<std::string_view> cookie(std::string_view name) const noexcept override;
    [[nodiscard]] std::string_view client_ip() const noexcept override { return client_ip_; }
    [[nodiscard]] bool is_https() const noexcept override { return is_https_; }
    [[nodiscard]] std::string_view listener() const noexcept override;
    [[nodiscard]] const http::Request& raw() const noexcept override { return *request_; }

    [[nodiscard]] std::string_view path_param(std::string_view name) const noexcept override;
    [[nodiscard]] std::optional<std::string_view> query(std::string_view name) const noexcept override;
    [[nodiscard]] std::expected<std::optional<std::int64_t>, HttpError> query_int(std::string_view name) const override;
    [[nodiscard]] std::expected<std::optional<double>, HttpError> query_float(std::string_view name) const override;
    [[nodiscard]] std::expected<std::optional<bool>, HttpError> query_bool(std::string_view name) const override;
    [[nodiscard]] std::expected<std::int64_t, HttpError> path_int(std::string_view name) const override;

    [[nodiscard]] std::expected<Json, HttpError> json_object() override;
    [[nodiscard]] std::expected<Json, HttpError> json_any() override;
    [[nodiscard]] std::expected<std::string, HttpError> bytes(std::size_t limit) override;
    [[nodiscard]] std::expected<Form, HttpError> form(std::span<const std::string_view> required_files,
                                                      std::size_t limit) override;
    [[nodiscard]] std::expected<UploadedFile, HttpError> body_to_file() override;

    [[nodiscard]] const Principal* principal() const noexcept override { return principal_ ? &*principal_ : nullptr; }
    [[nodiscard]] const Principal& me() const noexcept override;
    [[nodiscard]] std::string_view uid() const noexcept override;

    [[nodiscard]] std::string_view csp_nonce() const noexcept override;
    void set_frame_ancestors(std::string value) override { frame_ancestors_ = std::move(value); }
    void add_response_header(std::string name, std::string value) override;
    [[nodiscard]] Services& services() const noexcept override { return services_; }

    // pipeline side
    void set_principal(std::optional<Principal> p) { principal_ = std::move(p); }
    RequestFlags flags;   // set by the pipeline before the handler runs
    std::shared_ptr<const InternalCall> internal;   // item 32: set for an in-process call (flags.internal too)
    const std::string* access_token = nullptr;
    std::string too_large_text;   // set by the pipeline when the route's own cap binds and it has a 413 text
    [[nodiscard]] HttpError too_large() const;   // the 413 for a body over the cap (route text or the generic one)   // --token mode only: the server's token (Runtime outlives requests)
    void set_request(http::Request& request) noexcept { request_ = &request; }
    [[nodiscard]] const std::string& frame_ancestors() const noexcept { return frame_ancestors_; }
    [[nodiscard]] const std::vector<std::pair<std::string, std::string>>& extra_headers() const noexcept { return extra_headers_; }

private:
    [[nodiscard]] std::expected<std::optional<std::string_view>, HttpError> body_text();
    http::Request* request_;
    Services& services_;
    std::string client_ip_;
    bool is_https_ = false;
    std::optional<Principal> principal_;
    mutable std::string nonce_;
    std::string frame_ancestors_ = "'none'";
    std::vector<std::pair<std::string, std::string>> extra_headers_;
    std::optional<http::Form> form_;   // keeps spooled upload files alive until the request ends
    std::optional<http::SavedBody> saved_body_;   // body_to_file(): removed when the request ends
};

// The context of the request being handled (set by the pipeline); nullptr outside the pipeline.
[[nodiscard]] ContextImpl* context_of(http::Request& request) noexcept;

// ---------------------------------------------------------------- replies
// HandlerResult -> http::Response (JSON compact, raw, file, SSE from a run). `ctx` adds response headers.
[[nodiscard]] http::Response to_http_response(HandlerResult result, ContextImpl* ctx, bool stream_allowed);
// Raw-stream frame for an sse_raw / sse_comment event; nullopt for any other event (not written in raw mode).
[[nodiscard]] std::optional<std::string> raw_stream_frame(const Event& event);
// Copies a reply's header list: the first occurrence of a name replaces, repeats are added (several Set-Cookie).
void apply_reply_headers(http::Response& response, std::span<const std::pair<std::string, std::string>> headers);
[[nodiscard]] http::Response http_error_response(const HttpError& error);
// A JSON body as FastAPI sends it.
[[nodiscard]] http::Response json_response(const Json& body, int status = 200);

// ---------------------------------------------------------------- runtime knobs shared by pipeline and routes
struct Runtime {
    ServerArgs args;
    std::atomic<bool> ready{false};
    FeatureReport features;
    std::mutex features_mutex;   // guards features after startup (hooks may record errors)
};

// Test-only trace of one guarded request: the string the policy lookup used, the role it required, and what the
// router then matched (pattern empty = no handler ran) on which string with which parameters. Unset in production.
struct GuardTrace {
    std::string policy_path;
    Role need = Role::admin;
    std::string route_pattern;
    std::string router_path;
    http::Params params;
    int status = 0;
};
void set_guard_trace(std::function<void(const GuardTrace&)> fn);

// Installs the guard middleware, the error renderer and the core routes on `router`.
void install_pipeline(http::Router& router, ServicesImpl& services, Runtime& runtime);
// Item 33: Feature::critical, plus the core's own choices ("auth" in server mode, "license"). app.cpp.
[[nodiscard]] bool core_critical(const Feature& f, const Config& config) noexcept;
[[nodiscard]] Status install_core_routes(http::Router& router, Routes& routes, ServicesImpl& services, Runtime& runtime);
// _deny: HTML error page for browser GETs outside /api/ /v1/ /ollama/, else {"error","detail"}.
[[nodiscard]] http::Response deny(const http::Request& request, Services& services, int status, std::string_view message);
// web.error_response: the HTML error page with its own nonce CSP and no-store.
[[nodiscard]] http::Response error_page(const http::Request& request, Services& services, int status,
                                        std::string_view message = {});
// web.html_response: renders a page with a fresh nonce, the security headers and no-store.
[[nodiscard]] http::Response html_page(const http::Request& request, Services& services, std::string_view name, int status,
                                       Json context, std::string_view nonce = {});
// config.from_dict for tests and load_config.
[[nodiscard]] Result<Config> config_from_json(Json data, std::string path);

// The Routes facade a feature's install() receives: FastAPI templates onto the http router, tagged with the
// feature name, handlers wrapped with the Context.
class RoutesImpl final : public Routes {
public:
    RoutesImpl(http::Router& router, ServicesImpl& services, std::string feature);
    [[nodiscard]] Status add(MethodSet methods, std::string_view path_template, Handler handler,
                             RouteOptions options = {}) override;

private:
    http::Router& router_;
    ServicesImpl& services_;
    std::string feature_;
};

// Python-style repr of a string for configuration messages ('text').
[[nodiscard]] std::string py_repr(std::string_view text);

}   // namespace astrala::app
