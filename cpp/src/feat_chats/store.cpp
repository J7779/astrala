// ChatStore: the session operations of astrala/db.py (clean_org, put_session, _org_row, update_meta, session_row,
// session_owner, get_session, delete_session, _session_filter, list_sessions, _org_filter, count_sessions,
// session_facets) and server.py _my_chat / store.valid_id.
#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "chats_internal.hpp"

namespace astrala::feat_chats {

namespace {

using db::Value;

// The LIKE pattern of list_sessions/count_sessions: %q% with \ % _ escaped.
std::string like_pattern(std::string_view q) {
    std::string out = "%";
    for (const char c : q) {
        if (c == '\\' || c == '%' || c == '_') out += '\\';
        out += c;
    }
    out += '%';
    return out;
}

// Json scalar as a bound value (lists/dicts as their JSON text, which Python would refuse to bind).
Value bind_json(const Json& v) {
    if (auto r = db::to_value(v)) return std::move(*r);
    return Value(dumps(v));
}

// db._org_row.
Json org_row(const Json& r) {
    Json tags = Json::array();
    if (const Json* t = r.find("tags"); t != nullptr && t->is_string()) {
        if (auto parsed = Json::parse(t->str().empty() ? std::string_view("[]") : std::string_view(t->str())); parsed && parsed->is_array())
            tags = std::move(*parsed);
    }
    const Json& folder = r["folder"];
    return Json::object({{"pinned", r["pinned"].truthy()},
                         {"archived", r["archived"].truthy()},
                         {"folder", folder.truthy() ? folder : Json()},
                         {"tags", std::move(tags)},
                         {"keep", r["keep"].truthy()}});
}

void session_filter(std::vector<std::string>& where, std::vector<Value>& args, const ListQuery& q) {
    if (q.user) {
        where.emplace_back("s.user_id=?");
        args.emplace_back(*q.user);
    }
    if (q.channels == true) where.emplace_back("s.channel IS NOT NULL");
    else if (q.channels == false) where.emplace_back("s.channel IS NULL");
    if (q.channel && !q.channel->empty()) {
        where.emplace_back("s.channel=?");
        args.emplace_back(*q.channel);
    }
    if (q.end_user && !q.end_user->empty()) {
        where.emplace_back("s.end_user=?");
        args.emplace_back(*q.end_user);
    }
}

void org_filter(std::vector<std::string>& where, std::vector<Value>& args, const ListQuery& q) {
    if (q.archived) {
        where.emplace_back("s.archived=?");
        args.emplace_back(*q.archived ? 1 : 0);
    }
    if (q.pinned) {
        where.emplace_back("s.pinned=?");
        args.emplace_back(*q.pinned ? 1 : 0);
    }
    if (q.folder && !q.folder->empty()) {
        where.emplace_back("s.folder=?");
        args.emplace_back(*q.folder);
    }
    if (q.tag && !q.tag->empty()) {
        where.emplace_back("EXISTS (SELECT 1 FROM json_each(s.tags) j WHERE j.value=?)");
        args.emplace_back(*q.tag);
    }
}

std::string clause_of(const std::vector<std::string>& where) {
    if (where.empty()) return {};
    std::string out = "WHERE ";
    for (std::size_t i = 0; i < where.size(); ++i) {
        if (i != 0) out += " AND ";
        out += where[i];
    }
    return out;
}

// db._plain_text.
std::string plain_text(const Json& chat) {
    std::string out(chat["title"].is_string() ? chat["title"].str() : std::string());
    if (chat["title"].truthy() && !chat["title"].is_string()) out = py_str(chat["title"]);
    for (const Json& m : chat["messages"].items()) {
        const std::string_view role = m["role"].string_or("");
        if ((role == "user" || role == "assistant" || role == "summary") && m["content"].is_string()) {
            out += '\n';
            out += m["content"].str();
        }
    }
    return std::string(cp_prefix(out, kMaxPlainText));
}

// The snippet of list_sessions for a q match (positions in code points; lower-casing is ASCII-only).
std::optional<std::string> snippet(std::string_view text_value, std::string_view q) {
    const std::string lower = ascii_lower(text_value);
    const std::size_t byte_i = lower.find(ascii_lower(q));
    if (byte_i == std::string::npos) return std::nullopt;
    const std::size_t i = cp_len(text_value.substr(0, byte_i));
    const std::size_t qlen = cp_len(q);
    const std::size_t from = i > 60 ? i - 60 : 0;
    const std::string_view head = cp_prefix(text_value, from);
    std::string_view rest = text_value.substr(head.size());
    rest = cp_prefix(rest, i + qlen + 100 - from);
    std::string out = i > 60 ? "…" : "";
    for (const char c : rest) out += (c == '\n') ? ' ' : c;
    out += "…";
    return out;
}

}   // namespace

bool valid_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64) return false;
    for (const char c : id) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

Json clean_org(const Json& chat) {
    Json out = Json::object();
    for (const std::string_view k : {"pinned", "archived", "keep"}) {
        if (const Json* v = chat.find(k)) out.set(k, v->truthy());
    }
    if (const Json* f = chat.find("folder")) {
        const std::string raw = f->truthy() ? py_str(*f) : std::string();
        const std::string_view folder = cp_prefix(py_strip(raw), kMaxFolder);
        out.set("folder", folder.empty() ? Json() : Json(std::string(folder)));
    }
    if (const Json* t = chat.find("tags")) {
        Json tags = Json::array();
        std::vector<std::string> seen;
        for (const Json& item : t->items()) {     // a non-list counts as []
            const std::string raw = item.truthy() ? py_str(item) : std::string();
            const std::string tag(cp_prefix(py_strip(raw), kMaxTag));
            if (tag.empty() || std::ranges::find(seen, tag) != seen.end()) continue;
            seen.push_back(tag);
        }
        for (std::size_t i = 0; i < seen.size() && i < kMaxTags; ++i) tags.push_back(seen[i]);
        out.set("tags", std::move(tags));
    }
    return out;
}

Result<std::optional<Json>> ChatStore::get(std::string_view id, const std::optional<std::string>& user) {
    auto row = user ? db_->one("SELECT transcript, user_id FROM sessions WHERE id=? AND user_id=?", {Value(id), Value(*user)})
                    : db_->one("SELECT transcript, user_id FROM sessions WHERE id=?", {Value(id)});
    if (!row) return std::unexpected(row.error());
    if (!*row) return std::optional<Json>();
    auto chat = Json::parse((*row)->text_or("transcript", "{}"));
    if (!chat) return std::unexpected(chat.error());
    if (!chat->is_object()) return fail("corrupt", "transcript is not an object", 500);
    auto uid = db::to_json((**row)["user_id"]);
    chat->set("user_id", uid ? std::move(*uid) : Json());
    return std::optional<Json>(std::move(*chat));
}

Result<std::optional<std::string>> ChatStore::owner(std::string_view id) {
    auto row = db_->one("SELECT user_id FROM sessions WHERE id=?", {Value(id)});
    if (!row) return std::unexpected(row.error());
    if (!*row) return std::optional<std::string>();
    return std::optional<std::string>(std::string((*row)->text_or("user_id", "")));
}

Status ChatStore::put(std::string_view id, Json chat, bool touch) {
    const double now = now_unix();
    if (!chat.is_object()) chat = Json::object();
    chat.set("id", std::string(id));
    if (touch) chat.set("updated", now);
    else if (!chat.contains("updated")) chat.set("updated", now);
    const Json now_json(now);
    Json created = get_or(chat, "created", now_json);
    chat.set("created", created);
    // Organisation fields: what the chat carries wins; a chat saved without them keeps what the row had.
    Json org = clean_org(chat);
    if (org.size() < 5) {
        auto old = db_->one("SELECT pinned, archived, folder, tags, keep FROM sessions WHERE id=?", {Value(id)});
        if (!old) return std::unexpected(old.error());
        Json prev = Json::object({{"pinned", false}, {"archived", false}, {"folder", Json()}, {"tags", Json::array()}, {"keep", false}});
        if (*old) {
            auto j = db::to_json(**old, db::BlobPolicy::null);
            if (!j) return std::unexpected(j.error());
            prev = org_row(*j);
        }
        for (const auto& [k, v] : org.members()) prev.set(k, v);
        org = std::move(prev);
    }
    for (const auto& [k, v] : org.members()) chat.set(k, v);
    const Json& messages = chat["messages"];
    std::int64_t count = 0;
    for (const Json& m : messages.items()) {
        const std::string_view role = m["role"].string_or("");
        if (role == "user" || role == "assistant") ++count;
    }
    const Json& ch = chat["channel"].is_object() ? chat["channel"] : Json::object();
    const Json& title = chat["title"];
    const std::string title_text = title.truthy() ? (title.is_string() ? title.str() : py_str(title)) : std::string();
    const Json& model = chat["model"];
    Value provider;
    if (model.truthy()) {
        const std::string m = model.is_string() ? model.str() : py_str(model);
        const std::string head = m.substr(0, m.find("::"));
        if (!head.empty()) provider = Value(head);
    }
    const Json& user = chat["user_id"];
    const std::string user_id = user.truthy() ? py_str(user) : std::string("owner");
    const Json& folder = org["folder"];
    const std::vector<Value> row = {
        Value(id), Value(std::string(cp_prefix(title_text, kMaxTitle))),
        chat["agent_id"].truthy() ? bind_json(chat["agent_id"]) : Value("default"), bind_json(chat["agent_name"]),
        bind_json(model), provider, bind_json(created), bind_json(chat["updated"]), Value(static_cast<long long>(count)),
        Value(dumps(chat)), Value(plain_text(chat)), Value(user_id), bind_json(ch["key_id"]), bind_json(ch["end_user"]),
        bind_json(ch["origin"]), Value(org["pinned"].truthy() ? 1 : 0), Value(org["archived"].truthy() ? 1 : 0),
        folder.is_null() ? Value() : Value(folder.str()), Value(dumps(org["tags"])), Value(org["keep"].truthy() ? 1 : 0),
    };
    // The owner of a conversation never changes after it is created (user_id is not in the UPDATE list).
    auto r = db_->execute(
        "INSERT INTO sessions (id,title,agent_id,agent_name,model,provider,created,updated,message_count,transcript,text,"
        "user_id,channel,end_user,origin,pinned,archived,folder,tags,keep) "
        "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) ON CONFLICT(id) DO UPDATE SET title=excluded.title, agent_id=excluded.agent_id, "
        "agent_name=excluded.agent_name, model=excluded.model, provider=excluded.provider, updated=excluded.updated, "
        "message_count=excluded.message_count, transcript=excluded.transcript, text=excluded.text, "
        "pinned=excluded.pinned, archived=excluded.archived, folder=excluded.folder, tags=excluded.tags, keep=excluded.keep",
        row);
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<std::optional<Json>> ChatStore::update_meta(std::string_view id, const Json& patch, const std::optional<std::string>& user) {
    {
        auto lock = db_->hold();   // Python: with self._lock (read-modify-write of one conversation)
        auto got = get(id, user);
        if (!got) return std::unexpected(got.error());
        if (!*got) return std::optional<Json>();
        Json chat = std::move(**got);
        for (const auto& [k, v] : clean_org(patch).members()) chat.set(k, v);
        auto upd = db_->one("SELECT updated FROM sessions WHERE id=?", {Value(id)});
        if (!upd) return std::unexpected(upd.error());
        if (*upd) {
            auto u = db::to_json((**upd)["updated"]);
            chat.set("updated", u ? std::move(*u) : Json());
        }
        if (patch.contains("title")) {
            const Json& t = patch["title"];
            const std::string raw = t.truthy() ? py_str(t) : std::string();
            const std::string_view title = cp_prefix(py_strip(raw), kMaxTitle);
            if (!title.empty()) chat.set("title", std::string(title));
            else if (!chat["title"].truthy()) chat.set("title", "New chat");
        }
        if (auto st = put(id, std::move(chat), false); !st) return std::unexpected(st.error());
    }
    return row(id);
}

Result<std::optional<Json>> ChatStore::row(std::string_view id) {
    ListQuery q;
    q.ids = std::vector<std::string>{std::string(id)};
    q.limit = 1;
    auto rows = list(q);
    if (!rows) return std::unexpected(rows.error());
    if (rows->items().empty()) return std::optional<Json>();
    return std::optional<Json>(rows->items().front());
}

Result<bool> ChatStore::remove(std::string_view id, const std::optional<std::string>& user) {
    auto o = owner(id);
    if (!o) return std::unexpected(o.error());
    if (user && *o != *user) return false;
    auto r = db_->execute("DELETE FROM sessions WHERE id=?", {Value(id)});
    if (!r) return std::unexpected(r.error());
    if (auto c = db_->execute("DELETE FROM checkpoints WHERE session_id=?", {Value(id)}); !c) return std::unexpected(c.error());
    if (r->rowcount > 0) notify_deleted(id, *o);
    return true;
}

void ChatStore::on_chat_deleted(DeletedListener listener) {
    if (!listener) return;
    std::scoped_lock lock(listeners_->mutex);
    listeners_->list.push_back(std::make_shared<const DeletedListener>(std::move(listener)));
}

void ChatStore::notify_deleted(std::string_view chat_id, const std::optional<std::string>& owner) const {
    std::vector<std::shared_ptr<const DeletedListener>> copy;
    {
        std::scoped_lock lock(listeners_->mutex);
        copy = listeners_->list;
    }
    for (const auto& l : copy) (*l)(chat_id, owner);
}

Result<Json> ChatStore::list(const ListQuery& q) {
    std::vector<std::string> where;
    std::vector<Value> args;
    session_filter(where, args, q);
    org_filter(where, args, q);
    if (q.ids) {
        if (q.ids->empty()) where.emplace_back("0");
        else {
            std::string marks;
            for (std::size_t i = 0; i < q.ids->size(); ++i) marks += i == 0 ? "?" : ",?";
            where.push_back("s.id IN (" + marks + ")");
            for (const auto& i : *q.ids) args.emplace_back(i);
        }
    }
    if (q.agent && !q.agent->empty()) {
        where.emplace_back("s.agent_id=?");
        args.emplace_back(*q.agent);
    }
    const bool search = q.q && !q.q->empty();
    if (search) {
        where.emplace_back("s.text LIKE ? ESCAPE '\\'");
        args.emplace_back(like_pattern(*q.q));
    }
    std::string cols = "s.id, s.title, s.agent_id, s.agent_name, s.model, s.created, s.updated, s.message_count, s.channel, s.end_user, "
                       "s.origin, s.pinned, s.archived, s.folder, s.tags, s.keep";
    if (search) cols += ", s.text";
    if (q.detail)
        cols += ", (SELECT COUNT(*) FROM replies r WHERE r.session_id=s.id) AS replies"
                ", (SELECT COALESCE(SUM(r.output_tokens),0) FROM replies r WHERE r.session_id=s.id) AS output_tokens"
                ", (SELECT COALESCE(SUM(r.prompt_tokens),0) FROM replies r WHERE r.session_id=s.id) AS prompt_tokens"
                ", (SELECT COUNT(*) FROM tool_events t WHERE t.session_id=s.id) AS tool_calls";
    const std::string order = q.pinned_first ? "s.pinned DESC, s.updated DESC" : "s.updated DESC";
    args.emplace_back(static_cast<long long>(q.limit));
    args.emplace_back(static_cast<long long>(q.offset));
    auto rows = db_->query("SELECT " + cols + " FROM sessions s " + clause_of(where) + " ORDER BY " + order + " LIMIT ? OFFSET ?", args);
    if (!rows) return std::unexpected(rows.error());
    Json out = Json::array();
    for (const auto& row : *rows) {
        auto r = db::to_json(row, db::BlobPolicy::null);
        if (!r) return std::unexpected(r.error());
        if (!(*r)["title"].truthy()) r->set("title", "New chat");
        for (const auto& [k, v] : org_row(*r).members()) r->set(k, v);
        if (search) {
            const std::string text_value = (*r)["text"].is_string() ? (*r)["text"].str() : std::string();
            r->erase("text");
            if (auto s = snippet(text_value, *q.q)) r->set("snippet", std::move(*s));
        }
        out.push_back(std::move(*r));
    }
    return out;
}

Result<std::int64_t> ChatStore::count(const ListQuery& q) {
    std::vector<std::string> where;
    std::vector<Value> args;
    session_filter(where, args, q);
    org_filter(where, args, q);
    if (q.q && !q.q->empty()) {
        where.emplace_back("s.text LIKE ? ESCAPE '\\'");
        args.emplace_back(like_pattern(*q.q));
    }
    if (q.agent && !q.agent->empty()) {
        where.emplace_back("s.agent_id=?");
        args.emplace_back(*q.agent);
    }
    auto row = db_->one("SELECT COUNT(*) n FROM sessions s " + clause_of(where), args);
    if (!row) return std::unexpected(row.error());
    return *row ? (*row)->int_or("n", 0) : 0;
}

Result<Json> ChatStore::facets(const std::optional<std::string>& user, std::optional<bool> channels) {
    ListQuery q;
    q.user = user;
    q.channels = channels;
    std::vector<std::string> where;
    std::vector<Value> args;
    session_filter(where, args, q);
    const std::string clause = clause_of(where);
    const std::string and_ = where.empty() ? "WHERE " : " AND ";
    auto folders = db_->query("SELECT s.folder name, COUNT(*) count FROM sessions s " + clause + and_ +
                                  "s.folder IS NOT NULL GROUP BY s.folder ORDER BY s.folder COLLATE NOCASE", args);
    if (!folders) return std::unexpected(folders.error());
    auto tags = db_->query("SELECT j.value name, COUNT(*) count FROM sessions s, json_each(s.tags) j " + clause +
                               " GROUP BY j.value ORDER BY j.value COLLATE NOCASE", args);
    if (!tags) return std::unexpected(tags.error());
    auto tot = db_->one("SELECT COALESCE(SUM(s.archived),0) archived, COALESCE(SUM(s.pinned),0) pinned FROM sessions s " + clause, args);
    if (!tot) return std::unexpected(tot.error());
    auto fj = db::to_json(*folders, db::BlobPolicy::null);
    auto tj = db::to_json(*tags, db::BlobPolicy::null);
    if (!fj) return std::unexpected(fj.error());
    if (!tj) return std::unexpected(tj.error());
    return Json::object({{"folders", std::move(*fj)}, {"tags", std::move(*tj)},
                         {"archived", *tot ? (*tot)->int_or("archived", 0) : 0},
                         {"pinned", *tot ? (*tot)->int_or("pinned", 0) : 0}});
}

std::expected<Json, app::HttpError> ChatStore::mine(const app::Context& ctx, std::string_view id) {
    if (!valid_id(id)) return std::unexpected(app::http_error(404, "No such chat"));
    std::optional<std::string> user;
    if (!ctx.uid().empty()) user = std::string(ctx.uid());
    auto chat = get(id, user);
    if (!chat) return std::unexpected(app::to_http_error(chat.error()));
    if (!*chat) return std::unexpected(app::http_error(404, "No such chat"));
    return std::move(**chat);
}

}   // namespace astrala::feat_chats
