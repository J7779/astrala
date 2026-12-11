// Python matched: astrala/publish.py install() (gate, fail, public_api, json_body, end_user_of, metadata_of,
// branding_of, build_request, turn_events, collect, begin_conversation, user_message, preflight, the /api/pub routes,
// the /v1 hooks, page/hosted_page/embed_page/icon_file, editable/guard/state and the /api/publish builder routes).
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <format>
#include <thread>

#include "astrala/app/errors.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_publish/icons.hpp"
#include "astrala/http/request.hpp"
#include "astrala/textlib/template.hpp"
#include "internal.hpp"

namespace astrala::feat_publish {

using namespace detail;
using app::HandlerResult;
using app::JsonReply;
using app::RawReply;
using app::Reply;

namespace {

using Headers = std::vector<std::pair<std::string, std::string>>;

// ------------------------------------------------------------------------------------------------ the event queue

// Bounded queue between the pump thread and the response (app::EventQueue).
class Queue final : public app::EventQueue {
public:
    bool push(app::Event event) override {
        std::unique_lock lock(mu_);
        if (!cv_.wait_for(lock, app::kEmitBlockLimit, [this] { return closed_ || items_.size() < app::kEventQueueCapacity; })) return false;
        if (closed_) return false;
        items_.push_back(std::move(event));
        cv_.notify_all();
        return true;
    }
    std::optional<app::Event> pop(std::chrono::milliseconds wait, std::stop_token stop) override {
        std::unique_lock lock(mu_);
        cv_.wait_for(lock, stop, wait, [this] { return closed_ || !items_.empty(); });
        if (items_.empty()) return std::nullopt;
        app::Event e = std::move(items_.front());
        items_.pop_front();
        cv_.notify_all();
        return e;
    }
    void close() noexcept override {
        std::lock_guard lock(mu_);
        closed_ = true;
        cv_.notify_all();
    }

private:
    std::mutex mu_;                       // guards items_, closed_
    std::condition_variable_any cv_;
    std::deque<app::Event> items_;
    bool closed_ = false;
};

// turn_events(): runs one turn and publishes only what a public caller may see; the last event is "done".
class PubStream final : public app::RunHandle {
public:
    PubStream(std::shared_ptr<PublishStore> store, std::string cid, std::unique_ptr<app::RunHandle> inner, bool show_thinking,
              bool show_sources, bool stateful)
        : store_(std::move(store)), cid_(std::move(cid)) {
        thread_ = std::jthread([this, inner = std::shared_ptr<app::RunHandle>(std::move(inner)), show_thinking, show_sources,
                                stateful](std::stop_token st) mutable { pump(st, std::move(inner), show_thinking, show_sources, stateful); });
    }
    ~PubStream() override {
        thread_.request_stop();
        if (thread_.joinable()) thread_.join();
    }
    const std::string& request_id() const noexcept override { return cid_; }
    app::EventQueue& events() noexcept override { return queue_; }
    void request_stop() noexcept override { thread_.request_stop(); }

private:
    void pump(std::stop_token st, std::shared_ptr<app::RunHandle> inner, bool show_thinking, bool show_sources, bool stateful) {
        std::optional<Json> topic;
        std::int64_t prompt = 0, completion = 0;
        bool finished = false;
        (void)queue_.push(Json::object({{"type", "start"}, {"conversation_id", cid_}}));
        while (!st.stop_requested()) {
            auto ev = inner->events().pop(std::chrono::milliseconds(200), st);
            if (!ev) continue;
            const std::string kind = (*ev)["type"].is_string() ? (*ev)["type"].str() : std::string();
            if (kind == "done") {
                finished = true;
                break;
            }
            if (kind == "topic_state" && !(*ev)["parent"].truthy()) topic = (*ev)["state"];
            if ((*ev)["parent"].truthy()) continue;   // what a subagent does stays inside
            std::optional<Json> out;
            if (kind == "text") out = Json::object({{"type", "text"}, {"text", (*ev)["text"].truthy() ? (*ev)["text"] : Json("")}});
            else if (kind == "thinking" && show_thinking)
                out = Json::object({{"type", "thinking"}, {"text", (*ev)["text"].truthy() ? (*ev)["text"] : Json("")}});
            else if (kind == "sources" && show_sources) out = Json::object({{"type", "sources"}, {"sources", public_sources((*ev)["sources"])}});
            else if (kind == "tool_call") out = Json::object({{"type", "activity"}, {"name", (*ev)["name"].truthy() ? py_str((*ev)["name"]) : std::string()}});
            else if (kind == "queued" || kind == "loading" || kind == "ready") out = Json::object({{"type", "status"}, {"status", kind}});
            else if (kind == "stats") {
                prompt += (*ev)["prompt_tokens"].int_or(0);
                completion += (*ev)["output_tokens"].int_or(0);
            } else if (kind == "error") {
                out = Json::object({{"type", "error"}, {"message", kGenericError}});   // details stay in the builder's transcript
            }
            if (out && !queue_.push(std::move(*out))) break;
        }
        if (finished) {
            auto mid = store_->finalize(cid_, stateful ? topic : std::nullopt);
            Json done = Json::object({{"type", "done"}, {"conversation_id", cid_},
                                      {"message_id", mid && *mid ? Json(**mid) : Json()},
                                      {"usage", Json::object({{"prompt_tokens", prompt}, {"completion_tokens", completion},
                                                              {"total_tokens", prompt + completion}})}});
            (void)queue_.push(std::move(done));
        } else {
            inner->request_stop();
        }
        inner.reset();
        store_->busy_remove(cid_);
        queue_.close();
    }

    std::shared_ptr<PublishStore> store_;
    std::string cid_;
    Queue queue_;
    std::jthread thread_;   // last: joined first
};

// collect(): drains a stream into {text, sources, error, done}.
struct Collected {
    std::string text;
    Json sources = Json::array();
    std::optional<std::string> error;
    Json done = Json::object();
};
Collected collect(app::RunHandle& run) {
    Collected out;
    std::stop_source never;
    for (;;) {
        auto ev = run.events().pop(std::chrono::milliseconds(1000), never.get_token());
        if (!ev) continue;
        const std::string kind = (*ev)["type"].str();
        if (kind == "text") out.text += (*ev)["text"].str();
        else if (kind == "sources")
            for (const Json& s : (*ev)["sources"].items()) out.sources.push_back(s);
        else if (kind == "error") out.error = (*ev)["message"].str();
        else if (kind == "done") {
            out.done = std::move(*ev);
            return out;
        }
    }
}

// v1_chat with "stream": true: OpenAI chunk frames written raw (StreamReply::raw), then "data: [DONE]". Wraps the
// public turn stream (PubStream), so every limit and counter is the non-streaming path's. Stopping this handle (the
// client went away, the server stops) stops the turn and with it the agent run.
class OpenAiStream final : public app::RunHandle {
public:
    OpenAiStream(std::unique_ptr<app::RunHandle> inner, std::string oid, std::int64_t created, std::string model)
        : inner_(std::move(inner)), oid_(std::move(oid)), created_(created), model_(std::move(model)) {
        thread_ = std::jthread([this](std::stop_token st) { pump(st); });
    }
    ~OpenAiStream() override {
        thread_.request_stop();
        if (thread_.joinable()) thread_.join();
    }
    const std::string& request_id() const noexcept override { return oid_; }
    app::EventQueue& events() noexcept override { return queue_; }
    void request_stop() noexcept override { thread_.request_stop(); }

private:
    std::string chunk(Json delta, Json finish = Json(), std::optional<Json> usage = std::nullopt) const {
        Json o = Json::object({{"id", oid_}, {"object", "chat.completion.chunk"}, {"created", created_}, {"model", model_},
                               {"choices", arr({Json::object({{"index", 0}, {"delta", std::move(delta)}, {"finish_reason", std::move(finish)}})})}});
        if (usage) o.set("usage", *usage);
        return python_json_dumps(o, {.ensure_ascii = false});
    }
    void pump(std::stop_token st) {
        bool ok = queue_.push(app::sse_raw_event(chunk(Json::object({{"role", "assistant"}, {"content", ""}}))));
        bool finished = false;
        while (ok && !st.stop_requested()) {
            auto ev = inner_->events().pop(std::chrono::milliseconds(200), st);
            if (!ev) continue;
            const std::string kind = (*ev)["type"].is_string() ? (*ev)["type"].str() : std::string();
            if (kind == "text" && (*ev)["text"].is_string() && !(*ev)["text"].str().empty()) {
                ok = queue_.push(app::sse_raw_event(chunk(Json::object({{"content", (*ev)["text"]}}))));
            } else if (kind == "error") {
                Json e = Json::object({{"error", Json::object({{"message", (*ev)["message"]}, {"type", "server_error"}, {"code", "agent_error"}})}});
                ok = queue_.push(app::sse_raw_event(python_json_dumps(e)));
            } else if (kind == "done") {
                ok = queue_.push(app::sse_raw_event(chunk(Json::object(), Json("stop"), (*ev)["usage"])));
                finished = true;
                break;
            }
        }
        if (finished && ok) (void)queue_.push(app::sse_raw_event("[DONE]"));
        if (!finished) inner_->request_stop();   // client gone or server stopping: the turn and the agent run stop
        inner_.reset();                           // joins the turn (busy mark released)
        (void)queue_.push(Json::object({{"type", "done"}}));
        queue_.close();
    }

    std::unique_ptr<app::RunHandle> inner_;
    std::string oid_;
    std::int64_t created_;
    std::string model_;
    Queue queue_;
    std::jthread thread_;   // last: joined first
};

// ------------------------------------------------------------------------------------------------ request helpers

std::optional<std::string> token_of(const app::Context& ctx) {
    const std::string_view auth = ctx.header("authorization").value_or("");
    const auto sp = auth.find(' ');
    const std::string_view scheme = auth.substr(0, sp), cred = sp == std::string_view::npos ? std::string_view() : auth.substr(sp + 1);
    if (text::iequals(scheme, "bearer") && !py_strip(cred).empty()) return std::string(py_strip(cred));
    const std::string_view k = py_strip(ctx.header("x-astrala-key").value_or(""));
    if (!k.empty()) return std::string(k);
    return std::nullopt;
}

std::pair<std::string, std::string> scheme_host(const app::Context& ctx) {
    if (ctx.listener() == "lan") return {"http", lower(ctx.header("host").value_or(""))};   // forwarded headers never count here
    return app::security::request_scheme_host(ctx.raw(), ctx.services().config());
}

std::string base_url(const app::Context& ctx) {
    const std::string& pu = ctx.services().config().server.public_url;
    if (!pu.empty()) return std::string(text::trim_chars(pu, "/").data() == pu.data() ? std::string_view(pu).substr(0, pu.find_last_not_of('/') + 1) : pu);
    auto [scheme, host] = scheme_host(ctx);
    return std::format("{}://{}", scheme, host);
}

bool is_same_origin(const app::Context& ctx) {
    const auto origin = ctx.header("origin");
    const auto canon = origin ? norm_origin(*origin) : std::nullopt;
    if (!canon) return false;
    const std::string& pu = ctx.services().config().server.public_url;
    if (!pu.empty() && canon == norm_origin(pu)) return true;
    const std::string scheme = canon->substr(0, canon->find(':'));
    auto [_, host] = scheme_host(ctx);
    const auto mine = norm_origin(std::format("{}://{}", scheme, host));   // scheme as the browser saw it
    return mine && *mine == *canon;
}

Headers cors_headers(const std::optional<std::string>& allow) {
    if (!allow) return {};
    return {{"Access-Control-Allow-Origin", *allow}, {"Vary", "Origin"}, {"Access-Control-Expose-Headers", "X-Conversation-Id, Retry-After"}};
}

HandlerResult fail(const PubError& e, const Headers& cors, bool openai) {
    Json body = openai ? Json::object({{"error", Json::object({{"message", e.message},
                                                               {"type", e.status < 500 ? "invalid_request_error" : "server_error"},
                                                               {"code", e.code}})}})
                       : Json::object({{"error", e.message}, {"detail", e.message}, {"code", e.code}});
    Headers h = cors;
    for (const auto& [k, v] : e.headers) {
        auto it = std::ranges::find_if(h, [&k](const auto& p) { return text::iequals(p.first, k); });
        if (it != h.end()) it->second = v;
        else h.emplace_back(k, v);
    }
    return Reply(JsonReply{std::move(body), e.status, std::move(h)});
}

app::HttpError guard_error(const PubError& e) { return app::http_error(e.status, e.message); }

PubResult<Json> json_body(app::Context& ctx) {
    auto raw = ctx.bytes(kMaxBodyBytes);
    if (!raw) return std::unexpected(pub_error(raw.error().status, "The request is too large (the limit is 256 KB)."));
    auto body = Json::parse(raw->empty() ? std::string_view("{}") : std::string_view(*raw));
    if (!body) return std::unexpected(pub_error(400, "The request body is not valid JSON."));
    if (!body->is_object()) return std::unexpected(pub_error(400, "Send a JSON object."));
    return std::move(*body);
}

PubStatus end_user_of(Access& access, const Json& value) {
    if (access.via == "session" || value.is_null() || (value.is_string() && value.str().empty())) return {};
    if (!value.is_string() || !end_user_ok(value.str())) return std::unexpected(pub_error(400, "user must be up to 128 letters, digits or . _ - @ : +"));
    access.end_user = value.str();
    return {};
}

PubResult<Json> metadata_of(const Json& value) {
    if (value.is_null()) return Json::object();
    if (!value.is_object() || dumps(value).size() > kMaxMetadataBytes) return std::unexpected(pub_error(400, "metadata must be an object of at most 2 KB."));
    return value;
}

PubResult<Json> user_message(const Json& text_v, double now) {
    if (!text_v.is_string() || py_strip(text_v.str()).empty()) return std::unexpected(pub_error(400, "message must be a non-empty text."));
    if (cp_len(text_v.str()) > kMaxMessageChars)
        return std::unexpected(pub_error(413, std::format("The message is too long (the limit is {} characters).", kMaxMessageChars)));
    return Json::object({{"role", "user"}, {"content", text_v}, {"ts", now}});
}

Json branding_of(const Json& row, const Json& snap, const std::optional<Json>& agent) {
    const Json& b = row["branding"];
    const Json icon = agent ? (*agent)["icon_image"] : Json();
    const std::string color = snap["color"].truthy() ? py_str(snap["color"]) : std::string();
    Json starters = Json::array();
    if (!b["starters"].is_null()) {
        starters = b["starters"];
    } else {
        for (const Json& s : snap["starters"].items())
            if (starters.size() < 6) starters.push_back(s);
    }
    const std::optional<std::string> small = icon.is_string() && icons::ref_ok(icon.str()) ? icons::small_ref(icon.str()) : std::nullopt;
    return Json::object({{"name", b["name"].truthy() ? b["name"] : (snap["name"].truthy() ? snap["name"] : Json("Agent"))},
                         {"description", snap["description"].truthy() ? snap["description"] : Json("")},
                         {"greeting", b["greeting"]},
                         {"placeholder", b["placeholder"].truthy() ? b["placeholder"] : Json("Type a message")},
                         {"accent", b["accent"].truthy() ? b["accent"] : (accent_ok(color) ? Json(color) : Json(""))},
                         {"starters", std::move(starters)},
                         {"icon", small ? Json(*small) : Json()},
                         {"show_sources", b["show_sources"]},
                         {"show_thinking", b["show_thinking"]}});
}

}   // namespace

// ------------------------------------------------------------------------------------------------ PublishApi

struct PublishApi::Impl {
    std::mutex mu;                                  // guards templates
    std::optional<textlib::Templates> templates;
    std::shared_ptr<PubRunner> fallback_runner = default_runner();

    Result<std::string> render(app::Services& svc, std::string_view name, Json ctx) {
        const textlib::Templates* t = nullptr;
        {
            std::lock_guard lock(mu);
            if (!templates) {
                auto loaded = textlib::Templates::load_directory(svc.paths().root + "/resources/templates");
                if (!loaded) return std::unexpected(loaded.error());
                templates = std::move(*loaded);
            }
            t = &*templates;
        }
        const auto& b = svc.config().branding;
        Json full = Json::object({{"app_name", b.app_name.empty() ? std::string("Astrala") : b.app_name}, {"logo", b.logo},
                                  {"accent", b.accent}, {"on_accent", b.accent.empty() ? std::string() : on_accent(b.accent)},
                                  {"nonce", ""}, {"title", ""}});
        for (const auto& [k, v] : ctx.members()) full.set(k, v);
        return t->render(name, full);
    }
};

PublishApi::PublishApi(app::Services& svc, std::shared_ptr<PublishStore> store)
    : svc_(svc), store_(std::move(store)), impl_(std::make_shared<Impl>()) {}

namespace {

// gate(): authenticate a public request, apply the key's origin list and rate limit.
PubResult<Access> gate(PublishStore& pub, app::Context& ctx) {
    const std::string ip(ctx.client_ip());
    if (const double wait = pub.fail_blocked(ip); wait > 0)
        return std::unexpected(pub_error(429, "Too many failed attempts. Try again later.", {},
                                         {{"Retry-After", std::to_string(static_cast<std::int64_t>(wait) + 1)}}));
    const auto token = token_of(ctx);
    auto access = pub.authenticate(token ? std::optional<std::string_view>(*token) : std::nullopt);
    if (!access) {
        if (access.error().status == 401) pub.record_failure(ip);
        return access;
    }
    const auto origin = ctx.header("origin");
    auto [ok, allow] = cors_decision(access->key["allowed_origins"], origin, is_same_origin(ctx));
    if (!ok) return std::unexpected(pub_error(403, "This key may not be used from this website.", "origin_not_allowed"));
    access->cors = cors_headers(allow);
    if (auto st = pub.check_rate(*access, ip); !st) {
        PubError e = st.error();
        for (const auto& h : access->cors) e.headers.insert(e.headers.begin(), h);
        return std::unexpected(std::move(e));
    }
    pub.touch(access->key_id());
    pub.maybe_purge();
    return access;
}

// The owner an agent runs as (the draft's owner_id; local mode: the implicit owner).
PubResult<app::Principal> owner_of(app::Services& svc, PublishStore& pub, const Json& draft) {
    const std::string owner_id = draft["owner_id"].truthy() ? py_str(draft["owner_id"]) : std::string("owner");
    if (!svc.config().is_server()) {
        app::Principal p = app::local_owner();
        p.id = owner_id;
        return p;
    }
    auto row = one(pub.db(), "SELECT * FROM users WHERE id=?", {db::Value(owner_id)});
    if (!row || !*row || (**row)["disabled"].truthy()) return std::unexpected(pub_error(404, "This agent is not published.", "not_published"));
    app::Principal p;
    p.id = owner_id;
    p.email = (**row)["email"].is_string() ? (**row)["email"].str() : std::string();
    p.name = (**row)["name"].is_string() ? (**row)["name"].str() : std::string();
    p.role = app::parse_role((**row)["role"].is_string() ? (**row)["role"].str() : std::string("user")).value_or(app::Role::user);
    p.via = app::Via::session;
    return p;
}

}   // namespace

// The turn of one conversation: build_request + turn_events. Returns the stream (busy already marked).
static PubResult<std::unique_ptr<PubStream>> start_turn(app::Services& svc, const std::shared_ptr<PublishStore>& store,
                                                       const std::shared_ptr<PubRunner>& fallback, const Access& access,
                                                       Json messages, const std::string& cid, app::Context& ctx, const Json& metadata,
                                                       const Json& settings, const Json& topic_state, bool stateful) {
    auto live = store->live(access.agent_id());
    if (!live) return std::unexpected(live.error());
    auto draft = svc.studio().get(access.agent_id());
    if (!*live || !draft) return std::unexpected(pub_error(404, "This agent is not published.", "not_published"));
    auto owner = owner_of(svc, *store, *draft);
    if (!owner) return std::unexpected(owner.error());
    const auto& [row, snap] = **live;
    Json snapshot = snap;
    snapshot.set("id", access.agent_id());
    const auto origin = ctx.header("origin");
    const auto canon = origin ? norm_origin(*origin) : std::nullopt;
    Json channel = Json::object({{"key_id", access.key_id()}, {"key_name", access.key["name"]}, {"kind", access.key["kind"]},
                                 {"end_user", access.end_user ? Json(*access.end_user) : Json()},
                                 {"origin", canon ? Json(*canon) : Json()}, {"metadata", metadata}});
    Json body = Json::object({{"messages", std::move(messages)}, {"agent_id", access.agent_id()}, {"session_id", cid},
                              {"settings", settings}, {"topic_state", topic_state}});
    if (!store->busy_add(cid)) return std::unexpected(pub_error(409, "A reply is still being written in this conversation.", "busy"));
    auto runner = svc.find<PubRunner>();
    if (!runner) runner = fallback;
    auto inner = runner ? runner->start(svc, *owner, std::move(body), std::move(snapshot), run_policy(snap, row["host_tools"]), std::move(channel))
                        : std::unexpected(app::http_error(503, "The agent loop is not available in this build."));
    if (!inner) {
        store->busy_remove(cid);
        if (inner.error().status == 404) return std::unexpected(pub_error(404, "This agent is not published.", "not_published"));
        const std::string msg = inner.error().detail.is_string() ? inner.error().detail.str() : std::string(kGenericError);
        return std::unexpected(pub_error(inner.error().status, msg));
    }
    return std::make_unique<PubStream>(store, cid, std::move(*inner), row["branding"]["show_thinking"].truthy(),
                                       row["branding"]["show_sources"].truthy(), stateful);
}

// begin_conversation(): (id, transcript so far, topic state).
static PubResult<std::tuple<std::string, Json, Json>> begin_conversation(PublishStore& store, const Access& access, const Json& cid) {
    if (cid.is_null() || (cid.is_string() && (cid.str().empty() || cid.str() == "new")))
        return std::tuple<std::string, Json, Json>(PublishStore::new_conversation_id(), Json::array(), Json());
    auto chat = store.conversation(access, cid);
    if (!chat) return std::unexpected(chat.error());
    const auto users = std::ranges::count_if((*chat)["messages"].items(), [](const Json& m) { return m["role"].is_string() && m["role"].str() == "user"; });
    if (std::cmp_greater_equal(users, kMaxTurns))
        return std::unexpected(pub_error(409, std::format("This conversation has reached {} turns. Start a new one.", kMaxTurns), "conversation_full"));
    if (store.is_busy(cid.str())) return std::unexpected(pub_error(409, "A reply is still being written in this conversation.", "busy"));
    Json msgs = (*chat)["messages"].is_array() ? (*chat)["messages"] : Json::array();
    return std::tuple<std::string, Json, Json>(cid.str(), std::move(msgs), (*chat)["topic_state"]);
}

// ------------------------------------------------------------------------------------------------ public API

HandlerResult PublishApi::pub_session(app::Context& ctx) {
    const auto run = [&]() -> PubResult<Json> {
        const std::string ip(ctx.client_ip());
        if (ctx.header("origin") && !is_same_origin(ctx))
            return std::unexpected(pub_error(403, "This key may not be used from this website.", "origin_not_allowed"));
        if (auto [ok, wait] = store_->hit(std::format("wkmint:{}", ip), kSessionMintPerMin, 60); !ok)
            return std::unexpected(pub_error(429, "Too many requests. Please slow down.", {},
                                             {{"Retry-After", std::to_string(static_cast<std::int64_t>(wait) + 1)}}));
        const auto token = token_of(ctx);
        auto kp = store_->unsign(token.value_or(""), "wb");
        if (!kp) return std::unexpected(kp.error());
        if (auto u = store_->usable(kp->first); !u) return std::unexpected(u.error());
        auto body = json_body(ctx);
        if (!body) return std::unexpected(body.error());
        const Json& eu = (*body)["end_user"];
        std::string end_user;
        if (eu.is_string() && eu.size() >= 16 && eu.size() <= 64 &&
            std::ranges::all_of(eu.str(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'; }))
            end_user = eu.str();
        else
            end_user = ids::token_urlsafe(16);
        auto signed_ = store_->sign("ws", kp->first, kSessionTtl, end_user);
        if (!signed_) return std::unexpected(signed_.error());
        return Json::object({{"token", signed_->first}, {"expires", signed_->second}, {"end_user", end_user}});
    };
    auto r = run();
    if (!r) return fail(r.error(), {}, false);
    return Reply(JsonReply{std::move(*r), 200, {{"Cache-Control", "no-store"}}});
}

HandlerResult PublishApi::pub_agent(app::Context& ctx) {
    auto access = gate(*store_, ctx);
    if (!access) return fail(access.error(), {}, false);
    auto live = store_->live(access->agent_id());
    if (!live) return fail(live.error(), access->cors, false);
    if (!*live) return fail(pub_error(404, "This agent is not published.", "not_published"), access->cors, false);
    auto draft = svc_.studio().get(access->agent_id());
    Json info = branding_of((*live)->first, (*live)->second, draft ? std::optional<Json>(*draft) : std::nullopt);
    Json out = Json::object({{"slug", (*live)->first["slug"]}});
    for (std::string_view k : {"name", "description", "greeting", "starters", "placeholder", "icon", "accent"}) out.set(k, info[k]);
    out.set("icon", info["icon"].truthy() ? Json(base_url(ctx) + info["icon"].str()) : Json());
    return Reply(JsonReply{std::move(out), 200, access->cors});
}

HandlerResult PublishApi::pub_chat(app::Context& ctx) {
    auto access = gate(*store_, ctx);
    if (!access) return fail(access.error(), {}, false);
    const Headers& cors = access->cors;
    auto body = json_body(ctx);
    if (!body) return fail(body.error(), cors, false);
    if (auto st = end_user_of(*access, (*body)["user"]); !st) return fail(st.error(), cors, false);
    auto metadata = metadata_of((*body)["metadata"]);
    if (!metadata) return fail(metadata.error(), cors, false);
    auto message = user_message((*body)["message"], store_->now());
    if (!message) return fail(message.error(), cors, false);
    auto conv = begin_conversation(*store_, *access, (*body)["conversation_id"]);
    if (!conv) return fail(conv.error(), cors, false);
    auto& [cid, history, topic_state] = *conv;
    if (auto st = store_->charge(*access); !st) return fail(st.error(), cors, false);
    history.push_back(std::move(*message));
    auto stream = start_turn(svc_, store_, impl_->fallback_runner, *access, std::move(history), cid, ctx, *metadata, Json::object(),
                             topic_state, true);
    if (!stream) return fail(stream.error(), cors, false);
    const Json* want = body->find("stream");
    if (want == nullptr || want->truthy()) {
        Headers h = {{"X-Conversation-Id", cid}};
        h.insert(h.end(), cors.begin(), cors.end());
        return Reply(app::StreamReply{std::move(*stream), std::move(h), true});
    }
    Collected got = collect(**stream);
    if (got.error && py_strip(got.text).empty())
        return Reply(JsonReply{Json::object({{"error", *got.error}, {"detail", *got.error}, {"code", "agent_error"}, {"conversation_id", cid}}), 502, cors});
    Headers h = {{"X-Conversation-Id", cid}};
    h.insert(h.end(), cors.begin(), cors.end());
    return Reply(JsonReply{Json::object({{"conversation_id", cid}, {"message_id", got.done["message_id"]},
                                         {"reply", std::string(py_strip(got.text))}, {"sources", got.sources},
                                         {"usage", got.done["usage"].truthy() ? got.done["usage"] : Json::object()}}),
                           200, std::move(h)});
}

HandlerResult PublishApi::pub_conversation(app::Context& ctx) {
    auto access = gate(*store_, ctx);
    if (!access) return fail(access.error(), {}, false);
    const auto user = ctx.query("user");
    if (auto st = end_user_of(*access, user ? Json(std::string(*user)) : Json()); !st) return fail(st.error(), access->cors, false);
    const std::string cid(ctx.path_param("cid"));
    auto chat = store_->conversation(*access, Json(cid));
    if (!chat) return fail(chat.error(), access->cors, false);
    const Json& b = access->pub["branding"];
    const std::array<db::Value, 1> p{db::Value(cid)};
    auto fb = all(store_->db(), "SELECT message_id, rating FROM feedback WHERE session_id=?", p);
    Json messages = PublishStore::public_transcript(*chat, b["show_thinking"].truthy(), b["show_sources"].truthy());
    if (fb && messages.mutable_items() != nullptr) {
        for (Json& m : *messages.mutable_items())
            for (const Json& f : fb->items())
                if (m["id"].is_string() && f["message_id"].is_string() && m["id"].str() == f["message_id"].str()) m.set("rating", f["rating"]);
    }
    return Reply(JsonReply{Json::object({{"conversation_id", cid}, {"created", (*chat)["created"]}, {"updated", (*chat)["updated"]},
                                         {"messages", std::move(messages)}}),
                           200, access->cors});
}

HandlerResult PublishApi::pub_feedback(app::Context& ctx) {
    auto access = gate(*store_, ctx);
    if (!access) return fail(access.error(), {}, false);
    auto body = json_body(ctx);
    if (!body) return fail(body.error(), access->cors, false);
    if (auto st = end_user_of(*access, (*body)["user"]); !st) return fail(st.error(), access->cors, false);
    auto r = store_->add_feedback(*access, *body);
    if (!r) return fail(r.error(), access->cors, false);
    return Reply(JsonReply{std::move(*r), 200, access->cors});
}

HandlerResult PublishApi::preflight(app::Context& ctx) {
    const auto origin = ctx.header("origin");
    const auto canon = origin ? norm_origin(*origin) : std::nullopt;
    bool allowed = false;
    if (canon) {
        auto rows = all(store_->db(), "SELECT allowed_origins FROM web_keys WHERE enabled=1 AND allowed_origins<>'[]'", {});
        if (rows) {
            for (const Json& r : rows->items()) {
                auto listed = Json::parse(r["allowed_origins"].str());
                if (!listed || !listed->is_array()) continue;
                for (const Json& o : listed->items())
                    if (o.is_string() && (o.str() == "*" || o.str() == *canon)) allowed = true;
                if (allowed) break;
            }
        }
    }
    if (!allowed)
        return Reply(JsonReply{Json::object({{"error", "This website is not allowed to call this API."}, {"code", "origin_not_allowed"}}), 403, {}});
    std::vector<std::string> asked;
    for (std::string_view h : text::split(ctx.header("access-control-request-headers").value_or(""), ',')) {
        const std::string t = lower(py_strip(h));
        if (!t.empty()) asked.push_back(t);
    }
    std::vector<std::string> names = {"accept", "authorization", "content-type", "user-agent", "x-astrala-key", "x-conversation-id"};
    std::size_t extra = 0;
    for (const auto& h : asked) {
        if (extra >= 20) break;
        if (h.starts_with("x-stainless-") && h.size() <= 60 &&
            std::ranges::all_of(h, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; })) {
            names.push_back(h);
            ++extra;
        }
    }
    RawReply raw;
    raw.status = 204;
    raw.headers = {{"Access-Control-Allow-Origin", std::string(py_strip(*origin))}, {"Vary", "Origin"},
                   {"Access-Control-Allow-Methods", "GET, POST, OPTIONS"}, {"Access-Control-Allow-Headers", text::join(names, ", ")},
                   {"Access-Control-Max-Age", "600"}};
    raw.body = std::string();
    return Reply(std::move(raw));
}

// ------------------------------------------------------------------------------------------------ /v1 hooks

bool PublishApi::has_web_token(const app::Context& ctx) {
    const auto token = token_of(ctx);
    return token && (token->starts_with("wk_") || token->starts_with("ws_") || ctx.header("x-astrala-key").has_value());
}

std::optional<HandlerResult> PublishApi::v1_chat(app::Context& ctx, const Json& body) {
    if (!has_web_token(ctx)) return std::nullopt;
    auto access = gate(*store_, ctx);
    if (!access) return fail(access.error(), {}, true);
    const Headers& cors = access->cors;
    if (auto cl = ctx.header("content-length"); cl) {
        auto n = text::parse_int<std::int64_t>(text::trim(*cl));
        if (n && *n > static_cast<std::int64_t>(kMaxBodyBytes)) return fail(pub_error(413, "The request is too large (the limit is 256 KB)."), cors, true);
    }
    const std::string slug = access->pub["slug"].str();
    const Json& model = body["model"];
    if (!(model.is_null() || (model.is_string() && (model.str().empty() || model.str() == slug))))
        return fail(pub_error(404, std::format("This key serves the model '{}'.", slug), "model_not_found"), cors, true);
    if (auto st = end_user_of(*access, body["user"]); !st) return fail(st.error(), cors, true);
    const Json& raw = body["messages"];
    if (!raw.is_array() || raw.size() == 0) return fail(pub_error(400, "messages must be a non-empty list."), cors, true);
    if (raw.size() > kMaxHistoryMessages)
        return fail(pub_error(413, std::format("Too many messages (the limit is {}).", kMaxHistoryMessages)), cors, true);
    Json history = Json::array();
    std::size_t users = 0;
    for (const Json& m : raw.items()) {
        // Only user and assistant turns: a "system" message cannot replace or extend the agent's instructions.
        if (!m.is_object() || !m["role"].is_string() || (m["role"].str() != "user" && m["role"].str() != "assistant")) continue;
        Json content = m["content"];
        if (content.is_array()) {
            std::string joined;
            for (const Json& p : content.items())
                if (p.is_object() && p["type"].is_string() && p["type"].str() == "text") joined += p["text"].truthy() ? py_str(p["text"]) : std::string();
            content = Json(joined);
        }
        if (!content.is_string() || py_strip(content.str()).empty()) continue;
        if (cp_len(content.str()) > kMaxMessageChars)
            return fail(pub_error(413, std::format("A message is too long (the limit is {} characters).", kMaxMessageChars)), cors, true);
        if (m["role"].str() == "user") ++users;
        history.push_back(Json::object({{"role", m["role"]}, {"content", std::move(content)}}));
    }
    if (history.size() == 0 || history.items().back()["role"].str() != "user")
        return fail(pub_error(400, "The last message must be a user message."), cors, true);
    if (users > kMaxTurns) return fail(pub_error(413, std::format("Too many turns (the limit is {}).", kMaxTurns)), cors, true);
    const auto wanted = ctx.header("x-conversation-id");
    std::string cid;
    Json messages, topic_state;
    auto last = user_message(history.items().back()["content"], store_->now());
    if (!last) return fail(last.error(), cors, true);
    if (wanted) {   // server-side state: only the newest user message is taken from the request
        auto conv = begin_conversation(*store_, *access, Json(std::string(py_strip(*wanted))));
        if (!conv) return fail(conv.error(), cors, true);
        cid = std::get<0>(*conv);
        messages = std::move(std::get<1>(*conv));
        topic_state = std::get<2>(*conv);
    } else {
        cid = PublishStore::new_conversation_id();
        messages = Json::array();
        for (std::size_t i = 0; i + 1 < history.size(); ++i) messages.push_back(history.items()[i]);
    }
    messages.push_back(std::move(*last));
    if (auto st = store_->charge(*access); !st) return fail(st.error(), cors, true);
    Json settings = Json::object();
    for (const auto& [key, low, high] : {std::tuple<std::string_view, double, double>{"temperature", 0.0, 2.0}, {"top_p", 0.0, 1.0}}) {
        const Json& v = body[key];
        if (v.is_number() && !v.is_bool() && v.double_or(-1) >= low && v.double_or(-1) <= high) settings.set(key, v.double_or(0));
    }
    const Json mt = body["max_completion_tokens"].truthy() ? body["max_completion_tokens"] : body["max_tokens"];
    if (mt.is_int() && !mt.is_bool() && mt.int_or(0) >= 1 && mt.int_or(0) <= 8192) settings.set("max_tokens", mt);
    auto stream = start_turn(svc_, store_, impl_->fallback_runner, *access, std::move(messages), cid, ctx, Json::object(), settings,
                             topic_state, wanted.has_value());
    if (!stream) return fail(stream.error(), cors, true);
    const std::string oid = "chatcmpl-" + ids::token_hex(12);
    const auto created = static_cast<std::int64_t>(store_->now());
    if (body["stream"].truthy()) {
        Headers sh = {{"Cache-Control", "no-cache"}, {"X-Accel-Buffering", "no"}, {"X-Conversation-Id", cid}};
        sh.insert(sh.end(), cors.begin(), cors.end());
        app::StreamReply reply{std::make_unique<OpenAiStream>(std::move(*stream), oid, created, slug), std::move(sh), true};
        reply.raw = true;
        return Reply(std::move(reply));
    }
    Collected got = collect(**stream);
    if (got.error && py_strip(got.text).empty()) return fail(pub_error(502, *got.error, "agent_error"), cors, true);
    Headers h = {{"X-Conversation-Id", cid}};
    h.insert(h.end(), cors.begin(), cors.end());
    return Reply(JsonReply{Json::object({{"id", oid}, {"object", "chat.completion"},
                                         {"created", created}, {"model", slug},
                                         {"choices", arr({Json::object({{"index", 0},
                                                                                {"message", Json::object({{"role", "assistant"}, {"content", std::string(py_strip(got.text))}})},
                                                                                {"finish_reason", "stop"}})})},
                                         {"usage", got.done["usage"].truthy() ? got.done["usage"] : Json::object()}}),
                           200, std::move(h)});
}

std::optional<HandlerResult> PublishApi::v1_models(app::Context& ctx) {
    if (!has_web_token(ctx)) return std::nullopt;
    auto access = gate(*store_, ctx);
    if (!access) return fail(access.error(), {}, true);
    return Reply(JsonReply{Json::object({{"object", "list"},
                                         {"data", arr({Json::object({{"id", access->pub["slug"]}, {"object", "model"}, {"owned_by", "astrala"},
                                                                             {"created", static_cast<std::int64_t>(access->pub["updated"].double_or(0))}})})}}),
                           200, access->cors});
}

// ------------------------------------------------------------------------------------------------ hosted page, embed, icons

namespace {

HandlerResult html_reply(int status, std::string html, const std::string& nonce, std::string_view frame_ancestors, bool referrer_none) {
    auto csp = app::security::csp(nonce, frame_ancestors);
    if (!csp) return std::unexpected(app::http_error(500, "Internal Server Error"));
    RawReply raw;
    raw.status = status;
    raw.content_type = "text/html; charset=utf-8";
    raw.headers = {{"Content-Security-Policy", *csp}, {"Cache-Control", "no-store"}};
    if (referrer_none) raw.headers.emplace_back("Referrer-Policy", "no-referrer");
    if (text::trim(frame_ancestors) == "'none'") raw.headers.emplace_back("X-Frame-Options", "DENY");
    raw.body = std::move(html);
    return Reply(std::move(raw));
}

}   // namespace

static HandlerResult render_page(app::Services& svc, PublishStore& pub, PublishApi::Impl& impl, app::Context& ctx, std::string_view slug,
                                 std::string_view tmpl, const std::optional<Json>& key, std::string_view frame_ancestors) {
    const std::string nonce(ctx.csp_nonce().empty() ? app::security::new_nonce() : std::string(ctx.csp_nonce()));
    auto row = pub.by_slug(slug);
    std::optional<std::pair<Json, Json>> live;
    if (row && *row) {
        auto l = pub.live((**row)["agent_id"].str());
        if (l) live = std::move(*l);
    }
    if (!live || !key) {
        auto html = impl.render(svc, "error.html", Json::object({{"nonce", nonce}, {"code", 404}, {"title", "Not found"},
                                                                  {"message", "This agent is not available here."},
                                                                  {"action_url", "/"}, {"action_label", "Back to start"}}));
        if (!html) return std::unexpected(app::http_error(500, "Internal Server Error"));
        return html_reply(404, std::move(*html), nonce, "'none'", false);
    }
    auto draft = svc.studio().get((**row)["agent_id"].str());
    Json info = branding_of(live->first, live->second, draft ? std::optional<Json>(*draft) : std::nullopt);
    auto boot = pub.sign("wb", *key, kBootTtl);
    if (!boot) return std::unexpected(app::http_error(500, "Internal Server Error"));
    const bool embed = tmpl == "embed.html";
    Json config = Json::object({{"slug", std::string(slug)}, {"boot", boot->first}, {"key", (*key)["id"]}, {"name", info["name"]},
                                {"greeting", info["greeting"]}, {"starters", info["starters"]}, {"show_sources", info["show_sources"]},
                                {"show_thinking", info["show_thinking"]}, {"embed", embed}});
    const std::string accent = info["accent"].is_string() && accent_ok(info["accent"].str()) ? info["accent"].str() : std::string();
    const std::string name = py_str(info["name"]);
    std::string initial(cp_prefix(py_strip(name), 1));
    if (initial.empty()) initial = "A";
    initial = text::to_upper_ascii(initial);
    auto html = impl.render(svc, tmpl, Json::object({{"nonce", nonce}, {"title", info["name"]}, {"agent", info}, {"agent_accent", accent},
                                                     {"agent_on_accent", accent.empty() ? std::string() : on_accent(accent)},
                                                     {"config_json", dumps(config)}, {"initial", initial}, {"embed", embed}}));
    if (!html) return std::unexpected(app::http_error(500, "Internal Server Error"));
    return html_reply(200, std::move(*html), nonce, frame_ancestors, true);
}

HandlerResult PublishApi::hosted_page(app::Context& ctx) {
    const std::string slug(ctx.path_param("slug"));
    std::optional<Json> key;
    if (auto row = store_->by_slug(slug); row && *row) {
        if (auto k = store_->first_key((**row)["agent_id"].str(), "page"); k) key = std::move(*k);
    }
    return render_page(svc_, *store_, *impl_, ctx, slug, "agent_page.html", key, "'none'");
}

HandlerResult PublishApi::embed_page(app::Context& ctx) {
    const std::string slug(ctx.path_param("slug"));
    const std::string key_id(ctx.query("key").value_or(""));
    std::optional<Json> k;
    if (auto row = store_->by_slug(slug); row && *row) {
        if (auto kr = store_->key_row(key_id); kr && *kr) {
            const Json& r = **kr;
            const bool expired = r["expires"].truthy() && r["expires"].double_or(0) <= store_->now();
            if (r["agent_id"].str() == (**row)["agent_id"].str() && r["kind"].str() == "widget" && r["enabled"].truthy() && !expired) k = r;
        }
    }
    // Only the sites on this key's list may put the frame on their pages; none listed = not frameable.
    std::vector<std::string> origins;
    bool star = false;
    if (k)
        for (const Json& o : (*k)["allowed_origins"].items()) {
            if (!o.is_string()) continue;
            if (o.str() == "*") star = true;
            if (o.str() == "*" || norm_origin(o.str())) origins.push_back(o.str());
        }
    const std::string ancestors = star ? std::string("*") : (origins.empty() ? std::string("'none'") : text::join(origins, " "));
    return render_page(svc_, *store_, *impl_, ctx, slug, "embed.html", k, ancestors);
}

HandlerResult PublishApi::icon_file(app::Context& ctx) {
    const std::string name(ctx.path_param("name"));
    auto path = icons::resolve(name, svc_.paths().icons);
    if (!path) return std::unexpected(app::http_error(404, "Not found"));
    RawReply raw;
    raw.content_type = std::string(icons::media_type(name));
    raw.headers = icons::headers(name);
    raw.body = app::FileBody{path->string(), true};
    return Reply(std::move(raw));
}

// ------------------------------------------------------------------------------------------------ builder API

namespace {

std::expected<Json, app::HttpError> editable(app::Services& svc, app::Context& ctx, std::string_view agent_id) {
    const app::Principal& p = ctx.me();
    auto agent = svc.studio().get(agent_id);
    if (!agent || !app::can_edit_agent(*agent, p)) return std::unexpected(app::http_error(404, "No such agent"));
    return std::move(*agent);
}

}   // namespace

static std::expected<Json, app::HttpError> state(PublishStore& pub, app::Context& ctx, const Json& agent) {
    const std::string agent_id = agent["id"].str();
    auto r = pub.row(agent_id);
    if (!r) return std::unexpected(guard_error(r.error()));
    Json row = r->value_or(Json::object({{"slug", nullptr}, {"live_version", nullptr}, {"enabled", true}, {"branding", branding_default()},
                                         {"host_tools", Json::array()}, {"updated", nullptr}}));
    const std::string base = base_url(ctx);
    auto keys = pub.keys(agent_id);
    if (!keys) return std::unexpected(guard_error(keys.error()));
    std::string slug;
    if (row["slug"].truthy()) {
        slug = row["slug"].str();
    } else {
        auto fs = pub.free_slug(slugify(agent["name"].truthy() ? py_str(agent["name"]) : std::string()), agent_id);
        if (!fs) return std::unexpected(guard_error(fs.error()));
        slug = *fs;
    }
    std::optional<std::string> widget;
    bool has_page = false;
    for (const Json& k : keys->items()) {
        if (!widget && k["kind"].str() == "widget" && k["enabled"].truthy()) widget = k["id"].str();
        if (k["kind"].str() == "page" && k["enabled"].truthy() && !k["expired"].truthy()) has_page = true;
    }
    Json available = Json::array();
    for (const auto& t : host_tools_available()) available.push_back(t);
    available.push_back("custom");
    for (const Json& t : agent["custom_tools"].items()) available.push_back(t["name"]);
    Json safe = Json::array();
    for (const auto& t : published_safe_tools()) safe.push_back(t);
    auto vers = pub.versions(agent_id);
    if (!vers) return std::unexpected(guard_error(vers.error()));
    Json versions = Json::array();
    for (const Json& v : vers->items()) {
        Json o = v;
        o.set("live", !row["live_version"].is_null() && v["version"].int_or(-1) == row["live_version"].int_or(-2));
        versions.push_back(std::move(o));
    }
    auto dirty = pub.is_dirty(agent, r->has_value() ? std::optional<Json>(row) : std::nullopt);
    if (!dirty) return std::unexpected(guard_error(dirty.error()));
    const std::string wid = widget.value_or("WIDGET_KEY_ID");
    return Json::object({
        {"agent_id", agent_id}, {"published", !row["live_version"].is_null()}, {"enabled", row["enabled"]},
        {"slug", row["slug"]}, {"suggested_slug", slug}, {"live_version", row["live_version"]}, {"dirty", *dirty},
        {"versions", std::move(versions)}, {"keys", *keys}, {"branding", row["branding"]}, {"icon_image", agent["icon_image"]},
        {"host_tools", row["host_tools"]}, {"can_set_host_tools", ctx.me().is_admin()},
        {"host_tools_available", std::move(available)}, {"safe_tools", std::move(safe)}, {"has_page_key", has_page},
        {"urls", Json::object({{"base", base}, {"page", std::format("{}/a/{}", base, slug)},
                               {"embed", std::format("{}/embed/{}?key={}", base, slug, wid)}, {"api", base + "/api/pub/chat"},
                               {"openai", base + "/v1"}, {"widget_js", base + "/static/widget.js"}})},
        {"snippets", snippets(base, slug, widget ? std::optional<std::string_view>(*widget) : std::nullopt)},
        {"limits", Json::object({{"message_chars", static_cast<std::int64_t>(kMaxMessageChars)},
                                 {"metadata_bytes", static_cast<std::int64_t>(kMaxMetadataBytes)},
                                 {"body_bytes", static_cast<std::int64_t>(kMaxBodyBytes)}, {"turns", static_cast<std::int64_t>(kMaxTurns)},
                                 {"keys", kMaxKeysPerAgent}, {"origins", static_cast<std::int64_t>(kMaxOrigins)},
                                 {"icon_bytes", static_cast<std::int64_t>(icons::kMaxUploadBytes)}, {"rate_per_min", kDefaultRatePerMin},
                                 {"quota_per_day", kDefaultQuotaPerDay}, {"quota_tokens_day", kDefaultQuotaTokensDay},
                                 {"session_hours", static_cast<std::int64_t>(kSessionTtl / 3600)}})},
    });
}

#define PUB_EDITABLE(agent)                                                   \
    auto agent##_r = editable(svc_, ctx, ctx.path_param("agent_id"));         \
    if (!agent##_r) return std::unexpected(agent##_r.error());                \
    Json& agent = *agent##_r

static HandlerResult state_reply(PublishStore& pub, app::Context& ctx, const Json& agent) {
    auto s = state(pub, ctx, agent);
    if (!s) return std::unexpected(s.error());
    return Reply(JsonReply{std::move(*s), 200, {}});
}

HandlerResult PublishApi::publish_state(app::Context& ctx) {
    PUB_EDITABLE(agent);
    return state_reply(*store_, ctx, agent);
}

HandlerResult PublishApi::publish_now(app::Context& ctx) {
    Json body = Json::object();
    const bool has_body = ctx.header("transfer-encoding").has_value() ||
                          (ctx.header("content-length") && text::trim(*ctx.header("content-length")) != "0");
    if (has_body) {
        auto b = ctx.json_any();
        if (!b) return std::unexpected(b.error());
        if (!b->is_null() && !b->is_object())
            return std::unexpected(app::validation_error("dict_type", arr({"body"}), "Input should be a valid dictionary", *b));
        if (b->is_object()) body = std::move(*b);
    }
    PUB_EDITABLE(agent);
    const Json& note = body["note"];
    auto r = store_->publish(agent, note.truthy() ? py_str(note) : std::string(), ctx.me().id);
    if (!r) return std::unexpected(guard_error(r.error()));
    return state_reply(*store_, ctx, agent);
}

HandlerResult PublishApi::publish_rollback(app::Context& ctx) {
    auto body = ctx.json_object();
    if (!body) return std::unexpected(body.error());
    PUB_EDITABLE(agent);
    if (auto r = store_->rollback(agent["id"].str(), (*body)["version"]); !r) return std::unexpected(guard_error(r.error()));
    return state_reply(*store_, ctx, agent);
}

HandlerResult PublishApi::publish_unpublish(app::Context& ctx) {
    PUB_EDITABLE(agent);
    if (auto r = store_->unpublish(agent["id"].str()); !r) return std::unexpected(guard_error(r.error()));
    return state_reply(*store_, ctx, agent);
}

HandlerResult PublishApi::publish_settings(app::Context& ctx) {
    auto body = ctx.json_object();
    if (!body) return std::unexpected(body.error());
    PUB_EDITABLE(agent);
    if (auto r = store_->set_settings(agent["id"].str(), *body); !r) return std::unexpected(guard_error(r.error()));
    return state_reply(*store_, ctx, agent);
}

HandlerResult PublishApi::publish_host_tools(app::Context& ctx) {
    auto body = ctx.json_object();
    if (!body) return std::unexpected(body.error());
    PUB_EDITABLE(agent);
    if (!ctx.me().is_admin()) return std::unexpected(app::http_error(403, "Only an administrator can give a published agent host, MCP or custom tools."));
    if (auto r = store_->set_host_tools(agent["id"].str(), (*body)["tools"]); !r) return std::unexpected(guard_error(r.error()));
    return state_reply(*store_, ctx, agent);
}

HandlerResult PublishApi::keys_list(app::Context& ctx) {
    PUB_EDITABLE(agent);
    auto k = store_->keys(agent["id"].str());
    if (!k) return std::unexpected(guard_error(k.error()));
    return Reply(JsonReply{Json::object({{"keys", std::move(*k)}}), 200, {}});
}

HandlerResult PublishApi::keys_create(app::Context& ctx) {
    auto body = ctx.json_object();
    if (!body) return std::unexpected(body.error());
    PUB_EDITABLE(agent);
    auto r = store_->create_key(agent["id"].str(), *body, ctx.me().id);
    if (!r) return std::unexpected(guard_error(r.error()));
    return Reply(JsonReply{Json::object({{"key", r->first}, {"secret", r->second ? Json(*r->second) : Json()}}), 201, {{"Cache-Control", "no-store"}}});
}

HandlerResult PublishApi::keys_update(app::Context& ctx) {
    auto body = ctx.json_object();
    if (!body) return std::unexpected(body.error());
    PUB_EDITABLE(agent);
    auto r = store_->update_key(agent["id"].str(), ctx.path_param("key_id"), *body);
    if (!r) return std::unexpected(guard_error(r.error()));
    return Reply(JsonReply{Json::object({{"key", std::move(*r)}}), 200, {}});
}

HandlerResult PublishApi::keys_delete(app::Context& ctx) {
    PUB_EDITABLE(agent);
    if (auto r = store_->delete_key(agent["id"].str(), ctx.path_param("key_id")); !r) return std::unexpected(guard_error(r.error()));
    return Reply(JsonReply{Json::object({{"ok", true}}), 200, {}});
}

HandlerResult PublishApi::keys_rotate(app::Context& ctx) {
    PUB_EDITABLE(agent);
    auto r = store_->rotate_key(agent["id"].str(), ctx.path_param("key_id"));
    if (!r) return std::unexpected(guard_error(r.error()));
    return Reply(JsonReply{Json::object({{"key", r->first}, {"secret", r->second ? Json(*r->second) : Json()}}), 200, {{"Cache-Control", "no-store"}}});
}

HandlerResult PublishApi::icon_upload(app::Context& ctx) {
    PUB_EDITABLE(agent);
    auto data = ctx.bytes(icons::kMaxUploadBytes);
    if (!data) return std::unexpected(data.error());
    const auto ct = ctx.header("content-type");
    auto files = icons::process(*data, ct ? std::optional<std::string_view>(*ct) : std::nullopt,
                                std::filesystem::path(svc_.paths().runtime) / "icon-work");
    if (!files) {
        if (files.error().code == "icon") return std::unexpected(app::http_error(400, files.error().message));
        return std::unexpected(app::to_http_error(files.error()));
    }
    auto ref = icons::store(*files, svc_.paths().icons);
    if (!ref) {
        if (ref.error().code == "icon") return std::unexpected(app::http_error(400, ref.error().message));
        return std::unexpected(app::to_http_error(ref.error()));
    }
    const Json old = agent["icon_image"];
    agent.set("icon_image", *ref);
    if (auto saved = svc_.studio().save(ctx.me(), agent); !saved) return std::unexpected(app::to_http_error(saved.error()));
    store_->set_icon_ref(agent["id"].str(), *ref);
    if (!(old.is_string() && old.str() == *ref) && old.is_string()) (void)icons::remove(old.str(), svc_.paths().icons);
    return Reply(JsonReply{Json::object({{"icon_image", *ref}, {"icon_small", icons::small_ref(*ref).value_or(*ref)},
                                         {"kind", ref->ends_with(".svg") ? "svg" : "png"}}),
                           200, {}});
}

HandlerResult PublishApi::icon_delete(app::Context& ctx) {
    PUB_EDITABLE(agent);
    const Json old = agent["icon_image"];
    (void)agent.erase("icon_image");
    if (auto saved = svc_.studio().save(ctx.me(), agent); !saved) return std::unexpected(app::to_http_error(saved.error()));
    store_->set_icon_ref(agent["id"].str(), std::nullopt);
    if (old.is_string()) (void)icons::remove(old.str(), svc_.paths().icons);
    return Reply(JsonReply{Json::object({{"ok", true}, {"icon_image", nullptr}}), 200, {}});
}

HandlerResult PublishApi::publish_overview(app::Context& ctx) {
    auto days = ctx.query_float("days");
    if (!days) return std::unexpected(days.error());
    PUB_EDITABLE(agent);
    auto live = store_->live(agent["id"].str());
    if (!live) return std::unexpected(guard_error(live.error()));
    const bool has_kb = (*live ? (*live)->second : agent)["knowledge"].truthy();
    const auto channel = ctx.query("channel"), end_user = ctx.query("end_user");
    auto r = store_->overview(agent["id"].str(), days->value_or(kRetentionDays),
                              channel && !channel->empty() ? channel : std::nullopt, end_user && !end_user->empty() ? end_user : std::nullopt, has_kb);
    if (!r) return std::unexpected(guard_error(r.error()));
    return Reply(JsonReply{std::move(*r), 200, {}});
}

HandlerResult PublishApi::publish_session(app::Context& ctx) {
    PUB_EDITABLE(agent);
    auto d = store_->session_detail(agent["id"].str(), ctx.path_param("sid"));
    if (!d) return std::unexpected(guard_error(d.error()));
    if (!*d) return std::unexpected(app::http_error(404, "No such conversation"));
    return Reply(JsonReply{std::move(**d), 200, {}});
}

HandlerResult PublishApi::publish_sessions_clear(app::Context& ctx) {
    PUB_EDITABLE(agent);
    const auto channel = ctx.query("channel"), end_user = ctx.query("end_user");
    auto r = store_->clear_sessions(agent["id"].str(), channel && !channel->empty() ? channel : std::nullopt,
                                    end_user && !end_user->empty() ? end_user : std::nullopt);
    if (!r) return std::unexpected(guard_error(r.error()));
    return Reply(JsonReply{Json::object({{"ok", true}, {"deleted", std::move(*r)}}), 200, {}});
}

#undef PUB_EDITABLE

void PublishStore::delete_agent(std::string_view agent_id, std::string_view icons_folder) {
    if (auto ref = icon_ref(agent_id)) (void)icons::remove(*ref, std::string(icons_folder));
    const std::array<db::Value, 1> p{db::Value(agent_id)};
    if (auto keys = all(db_, "SELECT id FROM web_keys WHERE agent_id=?", p))
        for (const Json& k : keys->items()) (void)exec(db_, "DELETE FROM web_key_usage WHERE key_id=?", {value_of(k["id"])});
    for (std::string_view table : {"agent_publish", "agent_versions", "web_keys", "feedback", "agent_icons"})
        (void)exec(db_, std::format("DELETE FROM {} WHERE agent_id=?", table), {db::Value(agent_id)});
}

}   // namespace astrala::feat_publish
