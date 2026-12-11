// The MCP package (features "mcp" and "mcpx"): URL servers (server.py MCP section + astrala/mcp_manager.py),
// stdio servers, pins, the hub the agent loop uses (astrala/mcpx.py), Astrala as an MCP server
// (astrala/mcp_server.py) and the mcpx routes (astrala/features/mcpx.py).
//
// Seams other packages fill with svc.provide<T>() (absent = the documented fallback):
//   SecretVault      (WP-12 vault)       absent: secret_env refused "Could not store the secret: ...", references
//                                         cannot be resolved ("Secrets are not available.")
//   ManagementTools  (WP-24 selftools)   absent: no astrala_* tools over /v1/mcp
//   V1Gate           (WP-10 apicompat)   absent: the per-key checks of apicompat._principal_hook are done here
//                                         (revoked/expired, surface, requests per minute); tokens_day is not checked
//   McpxExtras       (WP-16 devtools)    absent: interpreter/browser reported unavailable in /api/mcpx/state
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_mcp/client.hpp"

namespace astrala::db {
class Database;
}

namespace astrala::feat_mcp {

// ------------------------------------------------------------------------------------------------ constants
inline constexpr std::chrono::seconds kCallTimeout{180};          // mcp_manager.CALL_TIMEOUT
inline constexpr std::chrono::seconds kListTimeout{30};
inline constexpr std::chrono::seconds kExtrasListTimeout{15};      // resources / prompts listing
inline constexpr std::int64_t kDefaultTimeout = 120, kMaxTimeout = 900;                 // mcpx
inline constexpr std::int64_t kDefaultMaxOutput = 50'000, kMaxMaxOutput = 400'000;     // mcpx
inline constexpr std::chrono::milliseconds kPingEvery{10'000}, kPingTimeout{15'000};
inline constexpr double kBackoffMax = 60.0, kHealthyReset = 60.0;
inline constexpr int kMaxFailures = 8;
inline constexpr std::chrono::milliseconds kHaltWait{8'000};
inline constexpr std::size_t kMaxResultChars = 400'000;            // hard cap on any tool text before per-server caps
inline constexpr std::size_t kMaxListed = 200;                     // resources / prompts per server

// ------------------------------------------------------------------------------------------------ seams
// The secrets vault (astrala/vault.py): scope "user" (owner = account id) or "deployment" (owner "*").
class SecretVault {
public:
    SecretVault() = default;
    SecretVault(const SecretVault&) = delete;
    SecretVault& operator=(const SecretVault&) = delete;
    virtual ~SecretVault() = default;
    [[nodiscard]] virtual Status put(std::string_view scope, std::string_view owner, std::string_view name,
                                     std::string_view value, std::string_view actor) = 0;
    [[nodiscard]] virtual Result<std::string> get(std::string_view scope, std::string_view owner, std::string_view name,
                                                  std::string_view purpose) = 0;
    // vault.mask: every occurrence (and common encodings) of each value replaced. Default: the raw values of at
    // least kMaskFloor characters become "****".
    [[nodiscard]] virtual std::string mask(std::string_view text, const std::vector<std::string>& values) const;
};

// Who calls a management tool over /v1/mcp (selftools.Caller(svc, p, "mcp")). Round 6 AG-3 / AG-8: a call over MCP
// is unattended (nobody can answer an approval), carries the API key's id and model list, and the principal's
// via == api_key so key-only refusals (schedules, approvals, trigger changes) apply.
struct McpCaller {
    app::Principal principal;
    std::string channel = "mcp";
    bool unattended = true;
    std::string key_id;
    std::vector<std::string> key_models;     // empty = every model
};
// The management tools (WP-24, astrala/selftools.py) as /v1/mcp exposes them.
class ManagementTools {
public:
    ManagementTools() = default;
    ManagementTools(const ManagementTools&) = delete;
    ManagementTools& operator=(const ManagementTools&) = delete;
    virtual ~ManagementTools() = default;
    // selftools.mcp_tools(svc, p): MCP tool entries {name, description, inputSchema} this account switched on.
    [[nodiscard]] virtual Json mcp_tools(const app::Principal& principal) = 0;
    // name in selftools.CATALOGUE.
    [[nodiscard]] virtual bool known(std::string_view name) const = 0;
    // selftools.execute -> (ok, text).
    [[nodiscard]] virtual std::pair<bool, std::string> execute(const McpCaller& caller, std::string_view tool,
                                                               const Json& args, std::stop_token stop) = 0;
};

// The /v1 per-key checks and usage record (server.V1_HOOKS, astrala/features/apicompat.py).
class V1Gate {
public:
    V1Gate() = default;
    V1Gate(const V1Gate&) = delete;
    V1Gate& operator=(const V1Gate&) = delete;
    virtual ~V1Gate() = default;
    [[nodiscard]] virtual std::optional<app::HttpError> check(const app::Context& ctx, const app::Principal& p) = 0;
    virtual void record(const app::Principal& p, std::string_view model_id, const Json& stats, int n_calls) noexcept = 0;
};

// The interpreter / browser parts of /api/mcpx/state (WP-16).
class McpxExtras {
public:
    McpxExtras() = default;
    McpxExtras(const McpxExtras&) = delete;
    McpxExtras& operator=(const McpxExtras&) = delete;
    virtual ~McpxExtras() = default;
    [[nodiscard]] virtual Json interpreter() = 0;   // {"available", "why"}
    [[nodiscard]] virtual Json browser() = 0;       // {"available", "sandbox", "note"}
};

// ------------------------------------------------------------------------------------------------ pins
// mcpx.Pins: the first definition of each tool is pinned (sha256); a changed definition is withheld until approved.
class Pins {
public:
    explicit Pins(db::Database& db) : db_(db) {}
    // "ok" or "changed" (mcpx.Pins.check).
    [[nodiscard]] std::string check(std::string_view server, std::string_view tool, std::string_view hash,
                                    std::string_view description = {});
    [[nodiscard]] bool approve(std::string_view server, std::string_view tool);
    void forget(std::string_view server);
    [[nodiscard]] Json changed();
    void clear_memo();

private:
    db::Database& db_;
    std::mutex mu_;   // guards memo_
    std::map<std::pair<std::string, std::string>, std::pair<std::string, std::string>> memo_;
};

// ------------------------------------------------------------------------------------------------ servers
// A server as the hub sees it (a copy taken under the manager's lock).
struct ServerView {
    std::string name, transport, status, url;
    std::vector<ToolInfo> tools;
    std::shared_ptr<McpClient> client;     // null unless connected
};

// How servers are reached (tests replace the network seam).
struct ConnectOptions {
    bool server_mode = false;
    netclient::ClientOptions net;                       // resolver / test seam
    std::function<Result<std::vector<netclient::Header>>(const Json& headers)> resolve_headers;   // {{secret:NAME}} values
};

// URL servers (mcp_manager.MCPManager), persisted in config.json "mcp_servers".
class UrlManager {
public:
    UrlManager(app::SettingsStore& store, ConnectOptions options);
    ~UrlManager();
    UrlManager(const UrlManager&) = delete;
    UrlManager& operator=(const UrlManager&) = delete;
    void start();                                                   // reads config, connects the enabled ones
    [[nodiscard]] Json add(std::string_view name, std::string url, Json headers);   // returns public()
    void remove(std::string_view name);
    [[nodiscard]] bool contains(std::string_view name) const;
    void set_enabled(std::string_view name, bool enabled);
    void reconnect(std::string_view name);
    void shutdown();
    [[nodiscard]] Json list_public() const;
    [[nodiscard]] std::vector<ServerView> views() const;

    struct Server;
private:
    void persist();
    void spawn(Server& s);
    void halt(Server& s);
    void run(Server& s, std::stop_token stop);
    [[nodiscard]] std::shared_ptr<Server> find(std::string_view name) const;
    app::SettingsStore& store_;
    ConnectOptions opts_;
    mutable std::mutex mu_;                                   // guards servers_ and every Server's state
    std::vector<std::shared_ptr<Server>> servers_;           // insertion order (dict order in Python)
};

// stdio servers (mcpx.StdioManager), persisted in kv "mcpx.stdio".
struct StdioOptions {
    std::filesystem::path logs, runtime, data;      // paths.LOGS, paths.RUNTIME, paths.DATA
    std::function<Result<std::string>(std::string_view owner, std::string_view name, std::string_view why)> resolve_secret;
    int max_failures = kMaxFailures;
    double backoff_scale = 1.0;                     // tests shorten the backoff
    std::chrono::milliseconds ping_every = kPingEvery;
};
class StdioManager {
public:
    StdioManager(db::Database& db, StdioOptions options);
    ~StdioManager();
    StdioManager(const StdioManager&) = delete;
    StdioManager& operator=(const StdioManager&) = delete;
    std::atomic<bool> enabled{true};                // false: nothing may run (server mode without the switch)
    void load();
    void start_all();
    [[nodiscard]] Result<Json> add(const Json& cfg);    // validated; returns public()
    [[nodiscard]] bool remove(std::string_view name);
    [[nodiscard]] bool contains(std::string_view name) const;
    void set_enabled(std::string_view name, bool enabled);
    void restart(std::string_view name);
    void shutdown();
    [[nodiscard]] std::optional<Json> public_of(std::string_view name) const;
    [[nodiscard]] Json list_public() const;
    [[nodiscard]] std::vector<ServerView> views() const;
    [[nodiscard]] std::optional<Json> config_of(std::string_view name) const;
    [[nodiscard]] std::string read_log(std::string_view name, std::size_t max_bytes = 16'000) const;
    [[nodiscard]] std::filesystem::path log_path(std::string_view name) const;

    struct Server;
private:
    void persist();
    void spawn(Server& s);
    void halt(Server& s);
    void run(Server& s, std::stop_token stop);
    [[nodiscard]] std::shared_ptr<Server> find(std::string_view name) const;
    db::Database& db_;
    StdioOptions opts_;
    mutable std::mutex mu_;   // guards servers_ and every Server's state
    std::vector<std::shared_ptr<Server>> servers_;
};

// ------------------------------------------------------------------------------------------------ hub
// mcpx.Hub: URL + stdio servers behind app::McpClients, with pinning, sanitising, collision-free names, per-server
// timeouts and output caps, resources and prompts. Installed with svc.set_mcp.
class Hub final : public app::McpClients {
public:
    Hub(db::Database& db, UrlManager& urls, StdioManager& stdio, Pins& pins);
    [[nodiscard]] Json tool_schemas() const override;
    [[nodiscard]] Result<app::ToolResult> call(std::string_view tool_name, const Json& args, app::RunContext& run) override;
    // The same without a run (tests, internal use).
    [[nodiscard]] std::pair<std::string, bool> call_tool(std::string_view tool_name, const Json& args, std::stop_token stop);

    [[nodiscard]] std::vector<ServerView> all_servers() const;
    [[nodiscard]] bool has_server(std::string_view name) const;
    [[nodiscard]] Json options(std::string_view server) const;          // {"timeout", "max_output"}
    [[nodiscard]] Result<Json> set_options(std::string_view server, const Json& timeout, const Json& max_output);
    [[nodiscard]] Json info() const;                                     // full name -> {server, tool, flags, pin, transport, description}
    [[nodiscard]] Json list_resources(std::stop_token stop) const;
    [[nodiscard]] Result<Json> read_resource(std::string_view server, const Json& uri, std::stop_token stop) const;
    [[nodiscard]] Json list_prompts(std::stop_token stop) const;
    [[nodiscard]] Result<Json> get_prompt(std::string_view server, const Json& name, const Json& arguments,
                                          std::stop_token stop) const;
    [[nodiscard]] Pins& pins() noexcept { return pins_; }

private:
    struct Target {
        std::shared_ptr<McpClient> client;
        std::string server, tool;
    };
    Json rebuild() const;
    [[nodiscard]] Result<ServerView> connected(std::string_view server) const;
    db::Database& db_;
    UrlManager& urls_;
    StdioManager& stdio_;
    Pins& pins_;
    mutable std::mutex mu_;                          // guards map_ and info_
    mutable std::map<std::string, Target> map_;
    mutable Json info_ = Json::object();
};

// ------------------------------------------------------------------------------------------------ /v1/mcp
inline constexpr std::size_t kServeMaxBody = 1'000'000;    // mcp_server.MAX_BODY
inline constexpr std::size_t kServeMaxMessage = 32'000;    // mcp_server.MAX_MESSAGE
inline constexpr std::int64_t kServeRatePerMin = 30;
// mcp_server.settings_for / save_settings / recent_audit / client_snippets.
[[nodiscard]] Json serve_settings(db::Database& db, std::string_view user_id);
[[nodiscard]] Result<Json> save_serve_settings(db::Database& db, std::string_view user_id, const Json& enabled,
                                               const Json& tools);
[[nodiscard]] Json recent_audit(db::Database& db, std::string_view user_id, std::int64_t limit = 50);
[[nodiscard]] Json client_snippets(std::string_view base_url);
[[nodiscard]] Json serve_tools();   // name -> {description, inputSchema}, in mcp_server.TOOLS order
// POST /v1/mcp and GET /v1/mcp.
[[nodiscard]] app::HandlerResult serve_post(app::Context& ctx);
[[nodiscard]] app::HandlerResult serve_get(app::Context& ctx);

// ------------------------------------------------------------------------------------------------ package state
// Everything the two features share; provided with svc.provide<McpState>() by the "mcp" feature.
struct McpState {
    app::Services* svc = nullptr;
    std::unique_ptr<Pins> pins;
    std::unique_ptr<UrlManager> urls;
    std::unique_ptr<StdioManager> stdio;
    std::shared_ptr<Hub> hub;
};
// Files produced by tools (mcpx _store_file), for WP-16: copies `src` (or writes `data`) into <data>/mcpx-files/<id>
// (0600) and records it. Returns the 32-hex id.
[[nodiscard]] Result<std::string> store_file(app::Services& svc, std::string_view user, const std::filesystem::path* src,
                                             std::string_view name, std::string_view mime, std::string_view source,
                                             std::string_view data = {});

}   // namespace astrala::feat_mcp

// Feature registration (generated table): "mcp" (order 45) and "mcpx" (order 116).
[[nodiscard]] astrala::app::FeatureSet astrala_features_mcp();
