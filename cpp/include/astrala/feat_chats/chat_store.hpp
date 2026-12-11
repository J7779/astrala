// Conversations ("sessions" table) for every package: the session operations of astrala/db.py (put_session,
// get_session, session_owner, update_meta, session_row, delete_session, list_sessions, count_sessions,
// session_facets, clean_org) and server.py's _my_chat ownership rule.
//
// The chats feature provides one ChatStore through Services::provide<ChatStore>() during its install (order 35,
// before every feature module), so the agent loop (WP-06) and others find it with
//     auto chats = services.find<astrala::feat_chats::ChatStore>();
// Thread-safe: every call is one or a few statements on the shared Database (its mutex serialises them);
// update_meta holds the database mutex across its read-modify-write as Python's `with self._lock` does.
//
// Data compatibility: transcripts are written as json.dumps(chat, ensure_ascii=False) (Python's default separators),
// tags as json.dumps(list, ensure_ascii=False); rows written by the Python app are read unchanged.
#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::db {
class Database;
}

namespace astrala::feat_chats {

inline constexpr std::size_t kMaxFolder = 80;          // db.MAX_FOLDER (code points)
inline constexpr std::size_t kMaxTags = 12;            // db.MAX_TAGS
inline constexpr std::size_t kMaxTag = 40;             // db.MAX_TAG (code points)
inline constexpr std::size_t kMaxTitle = 300;          // sessions.title / meta title (code points)
inline constexpr std::size_t kMaxPlainText = 400'000;  // sessions.text (code points)
inline constexpr std::int64_t kMaxListLimit = 500;     // the routes clamp limit to [1, 500]

// store.valid_id: ^[A-Za-z0-9_-]{1,64}$ (conversation ids).
[[nodiscard]] bool valid_id(std::string_view id) noexcept;

// db.clean_org: the organisation fields present in `chat`, validated (absent keys are left out):
// pinned/archived/keep -> bool, folder -> stripped text (80) or null, tags -> unique stripped texts (40 each, 12).
[[nodiscard]] Json clean_org(const Json& chat);

// Filters of list_sessions / count_sessions (keyword arguments of the Python methods; nullopt = not filtered).
struct ListQuery {
    std::optional<std::string> agent;
    std::optional<std::string> q;             // already stripped; matched with LIKE on sessions.text
    std::int64_t limit = 200;
    std::int64_t offset = 0;
    bool detail = false;                      // reply / token / tool counts per row
    std::optional<std::string> user;          // the account (server mode); nullopt = every account
    std::optional<std::string> channel;
    std::optional<std::string> end_user;
    std::optional<bool> channels;             // true: published-agent conversations only; false: the owner's own
    std::optional<bool> archived;
    std::optional<std::string> folder;
    std::optional<std::string> tag;
    std::optional<bool> pinned;
    bool pinned_first = false;
    std::optional<std::vector<std::string>> ids;
};

class ChatStore {
public:
    // Uses `db` (which must outlive the store); the sessions table is the core schema's (db.py SCHEMA + migrations).
    explicit ChatStore(db::Database& db) : db_(&db), listeners_(std::make_shared<Listeners>()) {}

    // db.get_session: the stored conversation with "user_id" set from the row, or nullopt. With `user`, only if
    // that account owns it.
    [[nodiscard]] Result<std::optional<Json>> get(std::string_view id, const std::optional<std::string>& user = std::nullopt);
    // db.session_owner: the owning account id, or nullopt when there is no such conversation.
    [[nodiscard]] Result<std::optional<std::string>> owner(std::string_view id);
    // db.put_session: insert or update. The owner (user_id) never changes after creation. `now` = time.time().
    [[nodiscard]] Status put(std::string_view id, Json chat, bool touch = true);
    // db.update_meta: title / organisation fields without touching `updated` or the messages; the list row, or
    // nullopt when the conversation does not exist (or is not `user`'s).
    [[nodiscard]] Result<std::optional<Json>> update_meta(std::string_view id, const Json& patch,
                                                          const std::optional<std::string>& user = std::nullopt);
    // db.session_row: one list row (the shape of list()).
    [[nodiscard]] Result<std::optional<Json>> row(std::string_view id);
    // db.delete_session: false (nothing deleted) when `user` is given and does not own it. Checkpoints go with it.
    [[nodiscard]] Result<bool> remove(std::string_view id, const std::optional<std::string>& user = std::nullopt);
    // db.list_sessions: rows as JSON objects (title "New chat" when empty, organisation fields decoded, "snippet"
    // when q matched).
    [[nodiscard]] Result<Json> list(const ListQuery& query);
    // db.count_sessions (limit/offset/detail/ids/pinned_first ignored).
    [[nodiscard]] Result<std::int64_t> count(const ListQuery& query);
    // db.session_facets: {"folders": [{name, count}], "tags": [...], "archived": n, "pinned": n}.
    [[nodiscard]] Result<Json> facets(const std::optional<std::string>& user, std::optional<bool> channels = false);

    // server._my_chat: the caller's conversation, or 404 "No such chat" (also when it exists but belongs to another
    // account, and for an invalid id). Uses ctx.uid() (empty in local mode = any owner).
    [[nodiscard]] std::expected<Json, app::HttpError> mine(const app::Context& ctx, std::string_view id);

    // Deletion listeners (added 2026-12-09, for the audio-input package: Python's chat_delete runs
    // audioin.sweep(db, user, used_margin=0) right after the row is gone).
    // `owner` is the deleted row's user_id (nullopt when the row had none). Called after the row is deleted, on the
    // thread that deleted it, without any store or database lock held, once per conversation, for:
    //   - remove() when it deleted a row (DELETE /api/chats/{id});
    //   - POST /api/data/clear (scope all / agent / everyone), for each conversation the clear removed.
    // Retention deletes are the core's purge (app::RetentionPlan consumer); it does not call these listeners, and
    // Python does not sweep there either: the audio package's periodic sweep (audioin._loop) covers them.
    // Listeners must not throw and must not register further listeners from inside a call.
    using DeletedListener = std::function<void(std::string_view chat_id, const std::optional<std::string>& owner)>;
    void on_chat_deleted(DeletedListener listener);
    // Calls every listener for one deleted conversation (used by remove() and by the clear route).
    void notify_deleted(std::string_view chat_id, const std::optional<std::string>& owner) const;

private:
    struct Listeners {
        mutable std::mutex mutex;   // guards list
        std::vector<std::shared_ptr<const DeletedListener>> list;
    };
    db::Database* db_;
    std::shared_ptr<Listeners> listeners_;
};

// What PUT /api/chats/{id}/context needs from the model package (server._context_arg and _model_info_payload,
// modelinfo.clamp_context, ModelMeta). Provided by WP-04; absent = that route answers 503 after the ownership check.
class ModelContext {
public:
    ModelContext() = default;
    ModelContext(const ModelContext&) = delete;
    ModelContext& operator=(const ModelContext&) = delete;
    virtual ~ModelContext() = default;
    // _context_arg(model_id, value): nullopt = the model's default; HttpError 400 with Python's texts.
    [[nodiscard]] virtual std::expected<std::optional<std::int64_t>, app::HttpError> context_arg(std::string_view model_id,
                                                                                                const Json& value) = 0;
    // _model_info_payload(model_id, chat_id) for the caller.
    [[nodiscard]] virtual std::expected<Json, app::HttpError> info_payload(const app::Context& ctx, std::string_view model_id,
                                                                          std::string_view chat_id) = 0;
};

}   // namespace astrala::feat_chats
