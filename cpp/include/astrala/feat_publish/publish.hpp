// WP-09 feat_publish: published agents — versions, web keys (channels), the public API, the hosted page and the
// widget. Python reference: astrala/publish.py (pure helpers, Publisher, the HTTP surface).
//
// Everything public is authenticated by a web key (`wk_<id>_<secret>`, stored as SHA-256, kind "api" only) or by a
// short-lived signed token (`wb_` page bootstrap, `ws_` end-user session) bound to one key, one agent and one end
// user. A signed-in session is never consulted on the public surface.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/events.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::app {
class Services;
}
namespace astrala::db {
class Database;
}

namespace astrala::feat_publish {

// ---------------------------------------------------------------------------------------------- limits (publish.py)
inline constexpr std::size_t kMaxMessageChars = 16'000;          // MAX_MESSAGE_CHARS (code points)
inline constexpr std::size_t kMaxMetadataBytes = 2048;           // MAX_METADATA_BYTES
inline constexpr std::size_t kMaxBodyBytes = 256 * 1024;         // MAX_BODY_MB = 0.25
inline constexpr std::size_t kMaxTurns = 200;                    // MAX_TURNS
inline constexpr std::size_t kMaxHistoryMessages = 400;          // MAX_HISTORY_MESSAGES
inline constexpr std::int64_t kMaxKeysPerAgent = 50;             // MAX_KEYS_PER_AGENT
inline constexpr std::size_t kMaxOrigins = 20;                   // MAX_ORIGINS
inline constexpr std::int64_t kMaxVersions = 50;                 // MAX_VERSIONS
inline constexpr std::int64_t kDefaultRatePerMin = 60;
inline constexpr std::int64_t kDefaultQuotaPerDay = 5000;
inline constexpr std::int64_t kDefaultQuotaTokensDay = 0;
inline constexpr std::int64_t kSessionIpPerMin = 20;             // one visitor (per key and address)
inline constexpr std::int64_t kSessionMintPerMin = 30;           // session tokens one address may obtain per minute
inline constexpr std::int64_t kFailLimit = 20;                   // failed key attempts per address ...
inline constexpr double kFailWindow = 300;                       // ... per 5 minutes
inline constexpr double kBootTtl = 12 * 3600;                    // the token embedded in a hosted page
inline constexpr double kSessionTtl = 12 * 3600;                 // the end-user session token
inline constexpr double kMaxTokenTtl = 12 * 3600;                // sign(): never longer
inline constexpr std::size_t kMaxSignedTokenBytes = 600;         // unsign(): longer tokens are refused unread
inline constexpr double kRetentionDays = 28;                     // db.RETENTION_DAYS
inline constexpr std::string_view kGenericError = "The agent could not complete this reply. Please try again.";

// A refusal with an HTTP status (PubError). The message is written for the caller and safe to show.
struct PubError {
    int status = 400;
    std::string message;
    std::string code;                                              // _CODES[status] unless given
    std::vector<std::pair<std::string, std::string>> headers;
};
template <class T>
using PubResult = std::expected<T, PubError>;
using PubStatus = std::expected<void, PubError>;
// PubError(status, message, code, headers) with Python's default code table.
[[nodiscard]] PubError pub_error(int status, std::string message, std::string code = {},
                                 std::vector<std::pair<std::string, std::string>> headers = {});

// ---------------------------------------------------------------------------------------------- pure helpers
// SLUG_RE: 3..48 of [a-z0-9-], alphanumeric at both ends, no "--".
[[nodiscard]] bool slug_ok(std::string_view slug) noexcept;
[[nodiscard]] bool slug_reserved(std::string_view slug) noexcept;     // RESERVED_SLUGS
[[nodiscard]] std::string slugify(std::string_view name);
// check_slug(value): str(value or "").strip().lower(), validated; 400 with Python's texts.
[[nodiscard]] PubResult<std::string> check_slug(const Json& value);
[[nodiscard]] bool accent_ok(std::string_view value) noexcept;        // ACCENT_RE ^#[0-9a-fA-F]{6}$
[[nodiscard]] bool key_id_ok(std::string_view value) noexcept;        // KEY_ID_RE
[[nodiscard]] bool conversation_id_ok(std::string_view value) noexcept;   // CONV_RE
[[nodiscard]] bool end_user_ok(std::string_view value) noexcept;      // END_USER_RE
[[nodiscard]] bool tool_name_ok(std::string_view value) noexcept;     // TOOL_NAME_RE
// BRANDING_DEFAULT (a fresh object, keys in Python order).
[[nodiscard]] Json branding_default();
// clean_branding(raw, old): unknown keys dropped, missing keys keep the old value; 400 texts as Python.
[[nodiscard]] PubResult<Json> clean_branding(const Json& raw, const Json& old);
// snapshot_of(agent): the agent without SNAPSHOT_SKIP keys and keys starting with "_".
[[nodiscard]] Json snapshot_of(const Json& agent);
// fingerprint(agent): sha256 of json.dumps(snapshot, sort_keys=True, ensure_ascii=False), knowledge bookkeeping dropped.
[[nodiscard]] std::string fingerprint(const Json& agent);
[[nodiscard]] PubResult<Json> clean_host_tools(const Json& raw);
// access.PUBLISHED_SAFE, sorted.
[[nodiscard]] const std::vector<std::string>& published_safe_tools();
// access.HOST_TOOLS, sorted.
[[nodiscard]] const std::vector<std::string>& host_tools_available();
// run_policy(snapshot, host_tools): {"all": false, "names": [...], "mcp": false, "custom", "auto_mode": false,
// "ssrf_guard": true, "no_approval": true, "preapproved": [...]} with sorted name lists.
[[nodiscard]] Json run_policy(const Json& snapshot, const Json& host_tools);
// norm_origin(value): canonical scheme://host[:port] or nullopt (urllib.parse.urlsplit semantics).
[[nodiscard]] std::optional<std::string> norm_origin(std::string_view value);
[[nodiscard]] PubResult<Json> clean_origins(const Json& raw);
// cors_decision(allowed, origin, same_origin): (may proceed, Access-Control-Allow-Origin value).
[[nodiscard]] std::pair<bool, std::optional<std::string>> cors_decision(const Json& allowed,
                                                                       std::optional<std::string_view> origin,
                                                                       bool same_origin);
[[nodiscard]] std::string hash_key(std::string_view token);         // sha256 hex
[[nodiscard]] std::string utc_day(double now);                      // YYYY-MM-DD (UTC)
[[nodiscard]] std::int64_t seconds_to_utc_midnight(double now) noexcept;
[[nodiscard]] Json public_sources(const Json& sources);
// web._on_accent: "#000000" or "#ffffff".
[[nodiscard]] std::string on_accent(std::string_view accent);
// snippets(base, slug, widget_key_id): the ready-to-copy integration code (no secret ever).
[[nodiscard]] Json snippets(std::string_view base, std::string_view slug, std::optional<std::string_view> widget_key);

// A verified caller (Access): which key, therefore which agent, and (optionally) which end user.
struct Access {
    Json key;                                     // web_keys row (allowed_origins parsed, enabled bool)
    Json pub;                                     // agent_publish row (branding, host_tools parsed)
    std::string via;                              // "key" | "session"
    std::optional<std::string> end_user;
    std::vector<std::pair<std::string, std::string>> cors;
    [[nodiscard]] const std::string& agent_id() const noexcept { return key["agent_id"].str(); }
    [[nodiscard]] const std::string& key_id() const noexcept { return key["id"].str(); }
};

// ---------------------------------------------------------------------------------------------- the store
// All state and decisions without HTTP (Python's Publisher). Thread-safe (the Database serialises statements; the
// in-process `busy` set and the secret cache have their own mutex). Database failures become PubError 500.
class PublishStore {
public:
    using ClockFn = std::function<double()>;
    PublishStore(db::Database& db, ClockFn clock);

    [[nodiscard]] double now() const { return clock_(); }
    [[nodiscard]] db::Database& db() noexcept { return db_; }

    // ---- publish state
    [[nodiscard]] PubResult<std::optional<Json>> row(std::string_view agent_id);
    [[nodiscard]] PubResult<std::optional<Json>> by_slug(std::string_view slug);
    [[nodiscard]] PubResult<std::string> free_slug(std::string_view wanted, std::string_view agent_id);
    [[nodiscard]] PubResult<Json> versions(std::string_view agent_id);
    [[nodiscard]] PubResult<std::optional<Json>> snapshot(std::string_view agent_id, const Json& version);
    // (row, live snapshot) when published and enabled.
    [[nodiscard]] PubResult<std::optional<std::pair<Json, Json>>> live(std::string_view agent_id);
    [[nodiscard]] PubResult<Json> publish(const Json& agent, std::string_view note, std::optional<std::string> by);
    [[nodiscard]] PubResult<Json> rollback(std::string_view agent_id, const Json& version);
    // Account disabled (deleted=false) or deleted: its agents go offline; after a deletion its keys are disabled.
    [[nodiscard]] std::int64_t owner_gone(std::string_view user_id, bool deleted);
    [[nodiscard]] PubResult<Json> unpublish(std::string_view agent_id);
    [[nodiscard]] PubResult<Json> set_settings(std::string_view agent_id, const Json& body);
    [[nodiscard]] PubResult<Json> set_host_tools(std::string_view agent_id, const Json& tools);
    [[nodiscard]] PubResult<bool> is_dirty(const Json& agent, const std::optional<Json>& row);

    // ---- keys
    [[nodiscard]] PubResult<std::optional<Json>> key_row(std::string_view key_id);
    [[nodiscard]] PubResult<Json> public_key(const Json& key);
    [[nodiscard]] PubResult<Json> keys(std::string_view agent_id);
    // (public key, secret): the secret exists only in this return value and only for kind "api".
    [[nodiscard]] PubResult<std::pair<Json, std::optional<std::string>>> create_key(std::string_view agent_id,
                                                                                     const Json& body,
                                                                                     std::optional<std::string> by);
    [[nodiscard]] PubResult<Json> update_key(std::string_view agent_id, std::string_view key_id, const Json& body);
    [[nodiscard]] PubResult<std::pair<Json, std::optional<std::string>>> rotate_key(std::string_view agent_id,
                                                                                     std::string_view key_id);
    [[nodiscard]] PubStatus delete_key(std::string_view agent_id, std::string_view key_id);
    [[nodiscard]] PubResult<std::optional<Json>> first_key(std::string_view agent_id, std::string_view kind);

    // ---- verification
    [[nodiscard]] PubResult<Json> usable(const std::optional<Json>& key);
    [[nodiscard]] PubResult<Access> verify_key(std::string_view token);
    [[nodiscard]] PubResult<std::string> secret();
    [[nodiscard]] PubResult<std::pair<std::string, std::int64_t>> sign(std::string_view purpose, const Json& key, double ttl,
                                                                       std::optional<std::string_view> end_user = std::nullopt);
    [[nodiscard]] PubResult<std::pair<Json, Json>> unsign(std::string_view token, std::string_view purpose);
    [[nodiscard]] PubResult<Access> verify_session(std::string_view token);
    [[nodiscard]] PubResult<Access> authenticate(std::optional<std::string_view> token);

    // ---- limits and quotas (rate_events, the auth limiter's table and statements)
    [[nodiscard]] double retry_after(std::string_view bucket, std::int64_t limit, double window);
    [[nodiscard]] std::pair<bool, double> hit(std::string_view bucket, std::int64_t limit, double window);
    [[nodiscard]] double fail_blocked(std::string_view ip);
    void record_failure(std::string_view ip);
    [[nodiscard]] PubStatus check_rate(const Access& access, std::string_view ip);
    [[nodiscard]] std::int64_t requests_today(std::string_view key_id, std::optional<double> now = std::nullopt);
    [[nodiscard]] std::int64_t tokens_today(std::string_view key_id, std::optional<double> now = std::nullopt);
    [[nodiscard]] PubStatus charge(const Access& access);
    void touch(std::string_view key_id);
    void maybe_purge();
    // Retention: feedback older than the cutoff and web_key_usage of earlier days.
    [[nodiscard]] Json purge(double cutoff);

    // ---- conversations (the sessions table, as db.get_session / put_session(touch=False))
    [[nodiscard]] static std::string new_conversation_id();
    [[nodiscard]] PubResult<std::optional<Json>> get_session(std::string_view id);
    [[nodiscard]] PubResult<Json> conversation(const Access& access, const Json& cid);
    // After a turn: ids for new assistant messages, the scripted-topic state; returns the reply's id.
    [[nodiscard]] PubResult<std::optional<std::string>> finalize(std::string_view cid, const std::optional<Json>& topic_state);
    [[nodiscard]] static Json public_transcript(const Json& chat, bool show_thinking, bool show_sources);
    [[nodiscard]] PubResult<Json> add_feedback(const Access& access, const Json& body);
    // The in-process "reply in progress" set.
    [[nodiscard]] bool busy_add(std::string_view cid);   // false when already busy
    void busy_remove(std::string_view cid);
    [[nodiscard]] bool is_busy(std::string_view cid);

    // ---- icons, deletion, builder overview
    [[nodiscard]] std::optional<std::string> icon_ref(std::string_view agent_id);
    void set_icon_ref(std::string_view agent_id, std::optional<std::string_view> ref);
    void delete_agent(std::string_view agent_id, std::string_view icons_folder);
    [[nodiscard]] PubResult<Json> clear_sessions(std::string_view agent_id, std::optional<std::string_view> channel,
                                                 std::optional<std::string_view> end_user);
    [[nodiscard]] PubResult<std::optional<Json>> session_detail(std::string_view agent_id, std::string_view sid);
    [[nodiscard]] PubResult<Json> overview(std::string_view agent_id, double days, std::optional<std::string_view> channel,
                                           std::optional<std::string_view> end_user, bool has_knowledge);

private:
    [[nodiscard]] PubResult<Json> ensure_row(std::string_view agent_id);
    [[nodiscard]] PubResult<Json> key_fields(const Json& body, bool has_old);
    [[nodiscard]] PubResult<std::string> mac(std::string_view purpose, std::string_view body, const Json& key);
    [[nodiscard]] PubResult<Json> own_key(std::string_view agent_id, std::string_view key_id);

    db::Database& db_;
    ClockFn clock_;
    std::mutex mu_;                       // guards secret_, last_purge_, busy_, last_prune_
    std::string secret_;                  // raw bytes of kv publish_secret (hex-decoded), empty until loaded
    double last_purge_ = 0;
    double last_prune_ = 0;
    std::set<std::string, std::less<>> busy_;
};

// ---------------------------------------------------------------------------------------------- running a turn
// The seam between the public API and the agent loop. Default (when nothing is provided): WP-06's
// feat_agent::start_run with RunOptions{kind "pub", unattended, policy_override = run_policy, agent_snapshot, channel}
// when that library is linked, else 503. Tests provide their own with svc.provide<PubRunner>().
class PubRunner {
public:
    PubRunner() = default;
    PubRunner(const PubRunner&) = delete;
    PubRunner& operator=(const PubRunner&) = delete;
    virtual ~PubRunner() = default;
    // `body`: {"messages","agent_id","session_id","settings","topic_state"}; `snapshot` is the live snapshot with "id";
    // `policy` the run_policy JSON; `channel` {"key_id","key_name","kind","end_user","origin","metadata"}.
    [[nodiscard]] virtual std::expected<std::unique_ptr<app::RunHandle>, app::HttpError>
    start(app::Services& svc, const app::Principal& owner, Json body, Json snapshot, Json policy, Json channel) = 0;
};
// The default runner (feat_agent when linked).
[[nodiscard]] std::shared_ptr<PubRunner> default_runner();

// ---------------------------------------------------------------------------------------------- HTTP surface
// The public handlers, usable on the main listener (app routes) and on the LAN listener (lanserve). They read the
// request only through Context (header, client_ip, bytes, path_param, query) and never consult a principal.
class PublishApi {
public:
    PublishApi(app::Services& svc, std::shared_ptr<PublishStore> store);
    [[nodiscard]] PublishStore& store() noexcept { return *store_; }

    [[nodiscard]] app::HandlerResult pub_session(app::Context& ctx);
    [[nodiscard]] app::HandlerResult pub_agent(app::Context& ctx);
    [[nodiscard]] app::HandlerResult pub_chat(app::Context& ctx);
    [[nodiscard]] app::HandlerResult pub_conversation(app::Context& ctx);
    [[nodiscard]] app::HandlerResult pub_feedback(app::Context& ctx);
    [[nodiscard]] app::HandlerResult preflight(app::Context& ctx);
    [[nodiscard]] app::HandlerResult hosted_page(app::Context& ctx);
    [[nodiscard]] app::HandlerResult embed_page(app::Context& ctx);
    [[nodiscard]] app::HandlerResult icon_file(app::Context& ctx);
    // The /v1 hooks (publish.py hook_chat / hook_models) for WP-10's /v1 routes: nullopt when the request carries no
    // web key (the caller then handles it as a personal-key request). `body` is the parsed JSON object.
    // "stream": true answers a raw StreamReply (OpenAI chunk frames, ": ping" while idle, "data: [DONE]" last); the
    // caller returns it as is. Stopping the stream (client gone) stops the turn and the agent run.
    [[nodiscard]] std::optional<app::HandlerResult> v1_chat(app::Context& ctx, const Json& body);
    [[nodiscard]] std::optional<app::HandlerResult> v1_models(app::Context& ctx);
    // True when the request's token looks like a web key / web session (publish.web_token).
    [[nodiscard]] static bool has_web_token(const app::Context& ctx);

    // Builder routes (all behind editable(): 404 "No such agent" to anyone who may not edit the agent).
    [[nodiscard]] app::HandlerResult publish_state(app::Context& ctx);
    [[nodiscard]] app::HandlerResult publish_now(app::Context& ctx);
    [[nodiscard]] app::HandlerResult publish_rollback(app::Context& ctx);
    [[nodiscard]] app::HandlerResult publish_unpublish(app::Context& ctx);
    [[nodiscard]] app::HandlerResult publish_settings(app::Context& ctx);
    [[nodiscard]] app::HandlerResult publish_host_tools(app::Context& ctx);
    [[nodiscard]] app::HandlerResult keys_list(app::Context& ctx);
    [[nodiscard]] app::HandlerResult keys_create(app::Context& ctx);
    [[nodiscard]] app::HandlerResult keys_update(app::Context& ctx);
    [[nodiscard]] app::HandlerResult keys_delete(app::Context& ctx);
    [[nodiscard]] app::HandlerResult keys_rotate(app::Context& ctx);
    [[nodiscard]] app::HandlerResult icon_upload(app::Context& ctx);
    [[nodiscard]] app::HandlerResult icon_delete(app::Context& ctx);
    [[nodiscard]] app::HandlerResult publish_overview(app::Context& ctx);
    [[nodiscard]] app::HandlerResult publish_session(app::Context& ctx);
    [[nodiscard]] app::HandlerResult publish_sessions_clear(app::Context& ctx);

    struct Impl;

private:
    app::Services& svc_;
    std::shared_ptr<PublishStore> store_;
    std::shared_ptr<Impl> impl_;
};

}   // namespace astrala::feat_publish
