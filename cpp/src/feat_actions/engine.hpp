// Private engine of feat_actions (port of astrala/actions.py and astrala/triggers.py): validation of connections,
// actions and triggers, request building, the guarded HTTP call, execution with masking, OpenAPI import, schedules,
// webhook signatures and limiters. Routes and agent tools live in routes.cpp / tools.cpp.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_actions/vault.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/netclient/guard.hpp"

namespace astrala::db {
class Database;
class Row;
}

namespace astrala::feat_actions {

// ------------------------------------------------------------------------------------------------ limits (actions.py)
inline constexpr std::size_t kMaxConnections = 50;          // MAX_CONNECTIONS
inline constexpr std::size_t kMaxActionsPerAgent = 100;     // MAX_ACTIONS_PER_AGENT
inline constexpr std::size_t kMaxParams = 40;               // MAX_PARAMS
inline constexpr int kMaxRedirects = 3;                     // MAX_REDIRECTS
inline constexpr std::size_t kMaxSpecBytes = 1u << 20;      // MAX_SPEC_BYTES
inline constexpr std::size_t kMaxRefExpansions = 2000;      // MAX_REF_EXPANSIONS
inline constexpr std::size_t kMaxOps = 300;                 // MAX_OPS
inline constexpr std::size_t kMaxRefNodes = 2'000'000;      // C++ only: nodes produced by $ref inlining (memory cap)
inline constexpr std::size_t kMaxBaseUrl = 2048;
inline constexpr std::size_t kMaxArgChars = 20'000;
inline constexpr std::size_t kTokenCacheMax = 500;          // _TOKENS
inline constexpr std::size_t kOauthMaxBytes = 64 * 1024;
inline constexpr std::size_t kMaxDocDepth = 64;             // _depth_ok limit
inline constexpr std::size_t kMaxDocNodes = 500'000;        // _depth_ok count
inline constexpr std::size_t kMaxJsonSpecDepth = 1000;      // json.loads RecursionError (C++: refused above this)
inline constexpr std::uint16_t kServerPorts[] = {80, 443, 8080, 8443};   // netguard.DEFAULT_PORTS

// An error whose message is safe to show (ActionError / TriggerError): code "action", status 400.
[[nodiscard]] Error action_error(std::string message);

// ------------------------------------------------------------------------------------------------ Python helpers
// repr() of a JSON value as Python prints the equivalent object ('text', 1, 1.5, True, None, [..], {..}).
[[nodiscard]] std::string py_repr(const Json& v);
// json.dumps key conversion of a dict key that came from a JSON value (True -> "true", 1 -> "1", None -> "null").
[[nodiscard]] std::string json_key(const Json& v);
// Python ==, as `in` uses it on JSON scalars (1 == 1.0 == True).
[[nodiscard]] bool py_equal(const Json& a, const Json& b) noexcept;

// ------------------------------------------------------------------------------------------------ validators
[[nodiscard]] bool valid_action_name(std::string_view s) noexcept;    // NAME_RE ^[a-z][a-z0-9_]{0,47}$
[[nodiscard]] bool valid_header_name(std::string_view s) noexcept;    // HEADER_RE
[[nodiscard]] bool valid_param_name(std::string_view s) noexcept;     // PARAM_RE
[[nodiscard]] bool forbidden_header(std::string_view lower) noexcept; // FORBIDDEN_HEADERS
[[nodiscard]] bool valid_id(std::string_view s) noexcept;             // features/actions.py ID_RE

// ------------------------------------------------------------------------------------------------ connections
[[nodiscard]] Result<std::string> check_base_url(std::string_view url, bool server_mode, bool allow_local);
[[nodiscard]] Result<Json> clean_connection(const Json& body, bool server_mode);
[[nodiscard]] std::vector<std::string> connection_refs(const Json& conn);
// A row of act_connections (as JSON with text auth/headers) -> what the browser sees.
[[nodiscard]] Json public_connection(const Json& row);
// (scheme, normalized host, port) of a URL (actions._origin).
struct UrlOrigin {
    std::string scheme, host;
    std::uint16_t port = 0;
    bool literal = false;
    friend bool operator==(const UrlOrigin& a, const UrlOrigin& b) { return a.scheme == b.scheme && a.host == b.host && a.port == b.port; }
};
[[nodiscard]] Result<UrlOrigin> url_origin(std::string_view url);

// ------------------------------------------------------------------------------------------------ actions
[[nodiscard]] Result<Json> clean_params(const Json& schema);
[[nodiscard]] Result<Json> clean_action(const Json& body);
[[nodiscard]] Json public_action(const Json& row);

struct Star {};
using PathSegment = std::variant<std::string, std::int64_t, Star>;
[[nodiscard]] Result<std::vector<PathSegment>> parse_path(std::string_view expr);
[[nodiscard]] Result<Json> extract(const Json& data, std::string_view expr);

[[nodiscard]] Result<Json> coerce_args(const Json& action, const Json& args);
using HeaderList = std::vector<std::pair<std::string, std::string>>;   // a Python dict: unique keys, insertion order
void header_set(HeaderList& h, std::string_view key, std::string value);
struct BuiltRequest {
    std::string method, url;
    HeaderList headers;
    std::optional<std::string> content;
};
[[nodiscard]] Result<BuiltRequest> build_request(const Json& action, const Json& conn, const Json& args);

// ------------------------------------------------------------------------------------------------ guarded HTTP
// The network of this process (tests replace the resolver and connect to loopback through the seam).
struct Net {
    std::shared_ptr<netclient::Resolver> resolver;   // nullptr = system resolver
    netclient::TestSeam test;
};
struct HttpOptions {
    bool allow_local = false;
    bool server_mode = true;
    double timeout = 20.0;
    std::size_t max_bytes = 1u << 20;
};
struct HttpResult {
    std::string url;
    int status = 0;
    HeaderList headers;           // lower-case names
    std::string body;
    bool truncated = false;
    bool redirect_refused = false;
    [[nodiscard]] std::string header(std::string_view name) const;
};
[[nodiscard]] Result<HttpResult> guarded_request(const Net& net, std::string_view method, std::string_view url,
                                                 const HeaderList& headers, const std::optional<std::string>& content,
                                                 const HttpOptions& options, std::stop_token stop = {});

// Resolves {{secret:NAME}} of one connection and remembers every value handed out (for masking). Wipes them.
class SecretResolver {
public:
    SecretResolver(Vault& vault, std::string scope, std::string owner, std::string actor, std::string purpose)
        : vault_(vault), scope_(std::move(scope)), owner_(std::move(owner)), actor_(std::move(actor)), purpose_(std::move(purpose)) {}
    SecretResolver(const SecretResolver&) = delete;
    SecretResolver& operator=(const SecretResolver&) = delete;
    ~SecretResolver();
    [[nodiscard]] Result<std::string> one(std::string_view tmpl);
    void remember(std::string_view raw);
    [[nodiscard]] std::string mask(std::string_view text) const;
    [[nodiscard]] bool unmasked() const noexcept { return unmasked_; }

private:
    Vault& vault_;
    std::string scope_, owner_, actor_, purpose_;
    std::vector<std::string> values_;
    bool unmasked_ = false;
};

// The OAuth2 client-credentials token cache (actions._TOKENS). Thread-safe.
class TokenCache {
public:
    struct Entry {
        std::string token;
        double expires = 0;
        std::string fingerprint;
    };
    [[nodiscard]] std::optional<Entry> get(std::string_view cid) const;
    void put(std::string cid, Entry e);
    void drop(std::string_view cid);
    void clear();

private:
    mutable std::mutex mu_;   // guards entries_ (insertion order = Python dict order)
    std::vector<std::pair<std::string, Entry>> entries_;
};
[[nodiscard]] TokenCache& token_cache();

// actions.execute: {"ok","status","duration","unmasked_secret","request","response","text"}; masked everywhere.
[[nodiscard]] Result<Json> execute(Vault& vault, const Net& net, const Json& conn, const Json& action, const Json& args,
                                   std::string_view actor, bool server_mode, std::stop_token stop = {});

// ------------------------------------------------------------------------------------------------ OpenAPI
[[nodiscard]] Result<Json> load_spec(const Json& text);
[[nodiscard]] Result<Json> operations(const Json& doc);
[[nodiscard]] std::string snake(std::string_view text);

// ------------------------------------------------------------------------------------------------ triggers (triggers.py)
inline constexpr long kMinInterval = 300;
inline constexpr std::size_t kMaxTriggersPerUser = 20, kMaxSchedulesPerUser = 10, kMaxPrompt = 8000;
inline constexpr std::size_t kWebhookMaxBytes = 64 * 1024;
inline constexpr std::size_t kWebhookPerMinute = 20, kWebhookFailsPerMinute = 30, kWebhookGlobalPerMinute = 1200;
inline constexpr long kSignatureWindow = 300;
inline constexpr std::size_t kRunsKept = 50, kOutputKept = 8000;
inline constexpr std::size_t kReplayLimit = 50'000;
inline constexpr std::size_t kLimiterKeys = 5000;

struct Schedule {
    bool every = false;
    long seconds = 0;
    std::array<std::vector<int>, 5> sets;   // sorted
    bool dom_star = false, dow_star = false;
};
[[nodiscard]] Result<Schedule> parse_schedule(std::string_view spec);
// The next fire strictly after `after` (local time seconds), or nullopt.
[[nodiscard]] std::optional<double> next_fire(const Schedule& s, double after);
[[nodiscard]] Result<double> next_run_ts(std::string_view spec, double after);
[[nodiscard]] std::string new_token();
[[nodiscard]] std::string token_hash(std::string_view token);
[[nodiscard]] std::string sign_body(std::string_view secret, std::string_view body, std::optional<std::string_view> timestamp);
[[nodiscard]] std::optional<std::string> verify_signature(std::string_view secret, std::string_view body,
                                                          std::optional<std::string_view> header,
                                                          std::optional<std::string_view> timestamp, double now);
[[nodiscard]] std::string signature_digest(std::string_view header);
[[nodiscard]] std::string payload_text(std::string_view raw, std::string_view content_type);
[[nodiscard]] Result<Json> clean_trigger(const Json& body, std::optional<std::string_view> kind);
[[nodiscard]] Result<std::string> clean_folder(const Json& path);
[[nodiscard]] std::string pack_preapproved(const Json& actions, const Json& tools);
[[nodiscard]] std::pair<std::vector<std::string>, std::vector<std::string>> split_preapproved(const Json& raw);
[[nodiscard]] Json public_trigger(const Json& row);
[[nodiscard]] Json public_run(const Json& row);
[[nodiscard]] Result<Json> folder_snapshot(const std::string& path, std::size_t limit = 500);
[[nodiscard]] Json folder_changes(const Json& old_snap, const Json& new_snap);

// A sliding one-minute window per key (triggers.RateLimiter). Thread-safe.
class RateLimiter {
public:
    explicit RateLimiter(std::size_t per_minute) : per_minute_(per_minute) {}
    [[nodiscard]] bool full(const std::string& key, double now);
    [[nodiscard]] bool allow(const std::string& key, double now);

private:
    std::size_t per_minute_;
    std::mutex mu_;   // guards hits_
    std::map<std::string, std::vector<double>> hits_;
};

// Signatures accepted recently (triggers.ReplayCache). Thread-safe; fails closed when full of live entries.
class ReplayCache {
public:
    explicit ReplayCache(long window = kSignatureWindow, std::size_t limit = kReplayLimit)
        : keep_(static_cast<double>(window * 2 + 5)), limit_(limit) {}
    [[nodiscard]] bool add(const std::string& key, double now);

private:
    double keep_;
    std::size_t limit_;
    std::mutex mu_;   // guards seen_
    std::map<std::string, double> seen_;
};

// ------------------------------------------------------------------------------------------------ rows
// A database row as JSON (BLOB columns become null; use the raw row for blobs).
[[nodiscard]] Json row_json(const db::Row& row);

}   // namespace astrala::feat_actions
