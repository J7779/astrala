// Python matched: astrala/runs.py (RunManager: recover, start, row, active_counts, pump, _run, _settle, _finish,
// _set_status, _event, _expire, _answer_internal, _clear_pending, flush, events_after, cancel, approve,
// pending_for, purge; STATUSES, TRANSITIONS, LIVE_ONLY, MAX_EVENTS, MAX_RESULT), astrala/features/runs.py (LIMITS,
// principal_for, execute, resolve, key_problem, key_budget, key_policy, run_model; apicompat.model_allowed).
#include "manager.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>
#include <iterator>
#include <set>

#include "astrala/app/policy.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/json.hpp"
#include "astrala/textlib/glob.hpp"
#include "spec.hpp"

#if defined(ASTRALA_RUNS_WITH_CHATS)
#include "astrala/feat_chats/chat_store.hpp"
#endif

namespace astrala::feat_runs {

namespace {

bool is_final(std::string_view s) noexcept { return s == "done" || s == "failed" || s == "cancelled"; }

bool can_transition(std::string_view a, std::string_view b) noexcept {
    if (a == "queued") return b == "running" || b == "cancelled" || b == "failed";
    if (a == "running") return b == "waiting" || b == "done" || b == "failed" || b == "cancelled";
    if (a == "waiting") return b == "running" || b == "done" || b == "failed" || b == "cancelled";
    return false;
}

double env_num(const char* name, double fallback) {
    const char* v = std::getenv(name);
    if (v == nullptr) return fallback;
    std::string s(v, ::strnlen(v, 64));
    char* end = nullptr;
    const double d = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || std::isnan(d)) return fallback;
    while (end != nullptr && *end != '\0' && text::is_ascii_space(*end)) ++end;
    return (end != nullptr && *end == '\0') ? d : fallback;
}

int to_int_clamped(double d) noexcept {
    if (!(d > -1e9)) return -1'000'000'000;
    if (d > 1e9) return 1'000'000'000;
    return static_cast<int>(d);
}

// The first `n` code points of UTF-8 text.
std::string prefix_chars(std::string_view s, std::size_t n) {
    std::size_t count = 0, i = 0;
    for (; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xc0) != 0x80) {
            if (count == n) break;
            ++count;
        }
    }
    return std::string(s.substr(0, i));
}

// re.sub(r"\s+", " ", s).strip()
std::string collapse_ws(std::string_view s) {
    std::string out;
    bool space = false;
    std::size_t i = 0;
    while (i < s.size()) {
        auto cp = text::decode_utf8(s, i);
        const std::size_t len = cp ? cp->length : 1;
        if (cp && py_space(cp->value)) {
            space = true;
        } else {
            if (space && !out.empty()) out.push_back(' ');
            space = false;
            out.append(s.substr(i, len));
        }
        i += len;
    }
    return out;
}

Json row_json(const db::Row& r) {
    auto j = db::to_json(r, db::BlobPolicy::error);
    return j ? *j : Json();
}

std::string dumps_ascii(const Json& v) { return python_json_dumps(v); }
std::string dumps_utf8(const Json& v) { return python_json_dumps(v, PythonDumpOptions{.ensure_ascii = false}); }

}   // namespace

// ------------------------------------------------------------------------------------------------ limits
Limits Limits::from_env() {
    Limits l;
    l.per_user = to_int_clamped(env_num("ASTRALA_RUNS_PER_USER", 2));
    l.global = to_int_clamped(env_num("ASTRALA_RUNS_GLOBAL", 4));
    l.approval_timeout = env_num("ASTRALA_RUNS_APPROVAL_TIMEOUT", 900);
    l.tick = std::max(0.2, env_num("ASTRALA_RUNS_TICK", 30));
    l.min_interval = std::max(1.0, env_num("ASTRALA_RUNS_MIN_INTERVAL", 300));
    l.max_schedules = to_int_clamped(env_num("ASTRALA_RUNS_MAX_SCHEDULES", 20));
    l.max_queued = to_int_clamped(env_num("ASTRALA_RUNS_MAX_QUEUED", 200));
    return l;
}

// ------------------------------------------------------------------------------------------------ policies, keys
Json narrow_policy(const Json& base, const Json& extra) {
    if (base.is_null()) return extra;
    if (extra.is_null()) return base;
    Json out = base;
    std::set<std::string> names;
    auto set_of = [](const Json& j) {
        std::set<std::string> s;
        for (const auto& n : j["names"].items()) s.insert(n.str());
        return s;
    };
    if (base["all"].truthy() && extra["all"].truthy()) {
        return out;
    }
    if (base["all"].truthy()) names = set_of(extra);
    else if (extra["all"].truthy()) names = set_of(base);
    else {
        const auto a = set_of(base), b = set_of(extra);
        std::ranges::set_intersection(a, b, std::inserter(names, names.begin()));
    }
    Json arr = Json::array();
    for (const auto& n : names) arr.push_back(n);
    out.set("all", false);
    out.set("names", std::move(arr));
    for (std::string_view k : {"mcp", "custom", "auto_mode", "author_code"}) {
        out.set(k, base.contains(k) ? (base[k].truthy() && extra[k].truthy()) : extra[k].truthy());
    }
    out.set("ssrf_guard", base["ssrf_guard"].truthy() || extra["ssrf_guard"].truthy());
    return out;
}

Json unattended_policy(app::Services& svc, const app::Principal& principal) {
    const auto pol = app::tool_policy(svc.config(), svc.config().is_server() ? &principal : nullptr);
    std::set<std::string> names;
    if (pol.all) {
        for (const auto& t : svc.tools().describe(Json::array()).items()) {
            if (t["name"].is_string()) names.insert(t["name"].str());
        }
        names.insert("knowledge_search");
        names.insert("delegate");
    } else {
        names = pol.names;
    }
    for (auto h : app::host_tools()) names.erase(std::string(h));
    for (auto it = names.begin(); it != names.end();) {
        const auto* t = svc.tools().find(*it);
        it = (t != nullptr && t->host) ? names.erase(it) : std::next(it);
    }
    Json arr = Json::array();
    for (const auto& n : names) arr.push_back(n);
    return Json::object({{"all", false}, {"names", std::move(arr)}, {"mcp", false}, {"custom", false}, {"auto_mode", false},
                         {"author_code", false}, {"ssrf_guard", true}});
}

std::optional<app::Principal> principal_for(app::Services& svc, std::string_view user) {
    if (!svc.config().is_server()) return app::local_owner();
    auto r = svc.db().one("SELECT id, email, name, role, disabled FROM users WHERE id=?", {db::Value(std::string(user))});
    if (!r || !*r || (*r)->truthy("disabled")) return std::nullopt;
    const auto role = app::parse_role((*r)->text_or("role", "user"));
    app::Principal p;
    p.id = std::string((*r)->text_or("id", ""));
    p.email = std::string((*r)->text_or("email", ""));
    p.name = std::string((*r)->text_or("name", ""));
    p.role = role.value_or(app::Role::user);
    p.via = kRunVia;
    return p;
}

std::optional<std::string> key_problem(const Json& key, double now) {
    if (!key.is_object() || key["disabled"].truthy() ||
        (key["expires"].truthy() && key["expires"].double_or(0) <= now))
        return std::string("This API key is revoked or expired.");
    Json surfaces = key["surfaces"];
    if (surfaces.is_string()) {
        auto parsed = Json::parse(surfaces.str());
        surfaces = parsed ? *parsed : Json::array();
    }
    for (const auto& s : surfaces.items()) {
        if (s.is_string() && s.str() == "runs") return std::nullopt;
    }
    return std::string("This API key may not start runs.");
}

std::optional<std::string> key_budget(app::Services& svc, const Json& key, double now) {
    if (!key["tokens_day"].truthy()) return std::nullopt;
    auto r = svc.db().one("SELECT COALESCE(SUM(COALESCE(prompt_tokens,0)+COALESCE(output_tokens,0)),0) AS n FROM api_requests "
                          "WHERE key_id=? AND ts>?",
                          {db::Value(key["id"].str()), db::Value(now - 86400)});
    const std::int64_t used = (r && *r) ? (*r)->int_or("n", 0) : 0;
    if (used >= key["tokens_day"].int_or(0)) return std::string("This API key's daily token limit is used up.");
    return std::nullopt;
}

bool key_model_ok(const Json& key, std::string_view model_id) {
    Json pats = key["models"];
    if (pats.is_string()) {
        auto parsed = Json::parse(pats.str());
        pats = parsed ? *parsed : Json::array();
    }
    if (!pats.truthy()) return true;
    if (model_id.empty()) return false;
    const auto sep = model_id.find("::");
    const auto bare = sep == std::string_view::npos ? model_id : model_id.substr(sep + 2);
    for (const auto& p : pats.items()) {
        if (!p.is_string()) continue;
        if (textlib::fnmatchcase(model_id, p.str()) || textlib::fnmatchcase(bare, p.str())) return true;
    }
    return false;
}

std::string run_model(app::Services& svc, const Json& spec) {
    if (spec["agent_id"].truthy()) {
        auto a = svc.studio().get(spec["agent_id"].str());
        if (a && (*a)["model"].truthy()) {
            auto r = svc.models().resolve((*a)["model"].str());
            return r.empty() ? (*a)["model"].str() : r;
        }
    }
    std::string m = spec["model"].truthy() ? svc.models().resolve(spec["model"].str()) : std::string();
    return m.empty() ? svc.models().default_model() : m;
}

namespace {

class AgentExecutor final : public Executor {
public:
    std::expected<std::unique_ptr<app::RunHandle>, app::HttpError> start(app::Services& svc, const app::Principal& principal,
                                                                         Json request, const std::optional<Json>& policy) override {
        auto prepared = svc.agent().prepare_for(principal, std::move(request));
        if (!prepared) return std::unexpected(prepared.error());
        if (policy) prepared->set("_policy", narrow_policy((*prepared)["_policy"], *policy));
        app::RunSpec spec;
        spec.owner = principal;
        spec.kind = "run";
        app::AgentLoop* agent = &svc.agent();
        spec.body = [agent, req = std::move(*prepared)](const app::EmitFn& emit, std::stop_token stop) -> Status {
            return agent->run(req, emit, stop);
        };
        auto h = svc.runs().start(std::move(spec));
        if (!h) return std::unexpected(app::to_http_error(h.error()));
        return std::move(*h);
    }
    bool resolve(app::Services& svc, std::string_view call_id, std::string_view decision, const app::Principal& owner) override {
        return svc.agent().resolve_permission(call_id, decision, owner, Json());
    }
};

}   // namespace

std::shared_ptr<Executor> agent_executor() { return std::make_shared<AgentExecutor>(); }

// ------------------------------------------------------------------------------------------------ the manager
struct RunManager::Live {
    std::string id, user;
    Json spec;
    std::string status = "queued";
    std::vector<std::tuple<std::int64_t, double, Json>> events;   // not yet written
    std::int64_t seq = 0, stored = 0;
    Json pending;                       // null or the approval it waits for
    std::optional<double> expires;      // interactive approval deadline
    bool deny_due = false;              // non-interactive: refuse the pending approval
    bool answered = false;              // the pending approval was answered internally
    bool notice_sent = false;
    std::string text;                   // top-level assistant text of the last reply
    std::int64_t prompt_tokens = 0, output_tokens = 0;
    std::optional<std::string> error;
    std::string session_id;
    Json model;                         // string or null
    std::optional<std::string> batch_id;
    double created = 0;
    std::int64_t batch_index = 0;
    app::RunHandle* handle = nullptr;   // set while executing (owned by the worker)
    bool cancel_requested = false;
    bool owner_gone = false;
    std::vector<std::shared_ptr<Watch>> watchers;   // attached event streams (subscribers)
};

namespace {
// Lv.subscribers: q.put_nowait, bounded (see Watch).
void deliver(std::vector<std::shared_ptr<Watch>>& watchers, std::optional<std::int64_t> seq, const Json& ev) {
    for (auto& w : watchers) {
        if (w->lagged) continue;
        if (w->items.size() >= kWatchQueue) {
            w->items.clear();
            w->lagged = true;
            continue;
        }
        w->items.emplace_back(seq, ev);
    }
}
void end_watchers(std::vector<std::shared_ptr<Watch>>& watchers) {
    for (auto& w : watchers) w->ended = true;
    watchers.clear();
}
}   // namespace

RunManager::RunManager(app::Services& svc, std::shared_ptr<Executor> executor, Limits limits)
    : svc_(svc), executor_(std::move(executor)), limits_(limits) {
    limits_.per_user = std::max(1, limits_.per_user);
    limits_.global = std::max(1, limits_.global);
}

RunManager::~RunManager() { close(); }

double RunManager::now() const noexcept { return svc_.clock().now(); }

void RunManager::log(std::string_view message) noexcept { svc_.log().write(app::LogLevel::warning, "astrala.runs", message); }

Json RunManager::recover() {
    const double t = now();
    auto rows = svc_.db().query("SELECT id FROM runs_runs WHERE status IN ('running','waiting')");
    std::size_t interrupted = 0;
    if (rows) {
        for (const auto& r : *rows) {
            (void)svc_.db().execute("UPDATE runs_runs SET status='failed', finished=?, pending=NULL, error=? WHERE id=?",
                                    {db::Value(t), db::Value(std::string(kInterrupted)), db::Value(std::string(r.text_or("id", "")))});
            ++interrupted;
        }
    }
    auto queued = svc_.db().query("SELECT * FROM runs_runs WHERE status='queued' ORDER BY created");
    std::size_t requeued = 0;
    if (queued) {
        std::lock_guard lock(mu_);
        for (const auto& r : *queued) {
            auto lv = std::make_shared<Live>();
            lv->id = std::string(r.text_or("id", ""));
            lv->user = std::string(r.text_or("user_id", ""));
            auto spec = Json::parse(r.text_or("spec", "{}"));
            lv->spec = spec ? *spec : Json::object();
            lv->seq = r.int_or("last_seq", 0);
            if (!r.is_null("batch_id")) lv->batch_id = std::string(r.text_or("batch_id", ""));
            lv->session_id = std::string(r.text_or("session_id", ""));
            lv->model = r.is_null("model") ? Json() : Json(std::string(r.text_or("model", "")));
            lv->created = r.double_or("created", 0);
            lv->batch_index = r.int_or("batch_index", 0);
            live_[lv->id] = lv;
            ++requeued;
        }
    }
    return Json::object({{"interrupted", static_cast<std::int64_t>(interrupted)}, {"requeued", static_cast<std::int64_t>(requeued)}});
}

void RunManager::begin() {
    std::lock_guard lock(mu_);
    if (begun_ || closing_) return;
    begun_ = true;
    flusher_ = std::jthread([this](std::stop_token st) {
        while (!st.stop_requested()) {
            {
                std::unique_lock lock(mu_);
                cv_.wait_for(lock, st, kFlushEvery, [] { return false; });
            }
            if (st.stop_requested()) break;
            housekeeping();
        }
    });
    pump_locked();
}

void RunManager::close() {
    std::map<std::string, std::jthread, std::less<>> workers;
    {
        std::lock_guard lock(mu_);
        if (closing_ && workers_.empty() && finished_.empty() && !flusher_.joinable()) return;
        closing_ = true;
        for (auto& [id, lv] : live_) {
            if (lv->handle != nullptr) lv->handle->request_stop();
        }
        for (auto& [id, w] : workers_) w.request_stop();
        workers.swap(workers_);
        cv_.notify_all();
    }
    for (auto& [id, w] : workers) {
        if (w.joinable()) w.join();
    }
    if (flusher_.joinable()) {
        flusher_.request_stop();
        flusher_.join();
    }
    std::vector<std::jthread> done;
    {
        std::lock_guard lock(mu_);
        done.swap(finished_);
        for (auto& [id, lv] : live_) flush_locked(*lv);
    }
    for (auto& t : done) {
        if (t.joinable()) t.join();
    }
}

bool RunManager::closing() const {
    std::lock_guard lock(mu_);
    return closing_;
}

Result<std::string> RunManager::start(std::string_view user, const Json& spec, const StartOptions& o) {
    const std::string rid = ids::uuid4_hex();
    const std::string sid = spec["session_id"].truthy() ? spec["session_id"].str() : ids::uuid4_hex();
    std::string title;
    // (title or spec.title or spec.prompt or "").strip().splitlines() or ["Run"])[0][:120]
    std::string src = o.title && !o.title->empty() ? *o.title
                      : spec["title"].truthy()     ? spec["title"].str()
                      : spec["prompt"].truthy()    ? spec["prompt"].str()
                                                   : std::string();
    {
        const auto stripped = py_strip(src);
        std::string first;
        bool any = !stripped.empty();
        std::size_t i = 0;
        while (i < stripped.size()) {
            auto cp = text::decode_utf8(stripped, i);
            const std::size_t len = cp ? cp->length : 1;
            if (cp && (cp->value == '\n' || cp->value == '\r' || cp->value == 0x0b || cp->value == 0x0c || cp->value == 0x1c ||
                       cp->value == 0x1d || cp->value == 0x1e || cp->value == 0x85 || cp->value == 0x2028 || cp->value == 0x2029))
                break;
            first.append(stripped.substr(i, len));
            i += len;
        }
        title = any ? prefix_chars(first, 120) : std::string("Run");
    }
    const double created = now();
    db::NamedParams row{{"id", db::Value(rid)},
                        {"user_id", db::Value(std::string(user))},
                        {"kind", db::Value(o.kind)},
                        {"title", db::Value(title)},
                        {"session_id", db::Value(sid)},
                        {"model", spec["model"].is_string() ? db::Value(spec["model"].str()) : db::Value()},
                        {"agent_id", db::Value(spec["agent_id"].truthy() ? spec["agent_id"].str() : std::string("default"))},
                        {"mode", db::Value(spec["mode"].truthy() ? spec["mode"].str() : std::string("ask"))},
                        {"status", db::Value(std::string("queued"))},
                        {"created", db::Value(created)},
                        {"spec", db::Value(dumps_ascii(spec))},
                        {"batch_id", o.batch_id ? db::Value(*o.batch_id) : db::Value()},
                        {"batch_index", o.batch_index ? db::Value(static_cast<long long>(*o.batch_index)) : db::Value()},
                        {"schedule_id", o.schedule_id ? db::Value(*o.schedule_id) : db::Value()},
                        {"retry_of", o.retry_of ? db::Value(*o.retry_of) : db::Value()}};
    if (auto r = svc_.db().insert("runs_runs", row); !r) return std::unexpected(r.error());
    std::lock_guard lock(mu_);
    auto lv = std::make_shared<Live>();
    lv->id = rid;
    lv->user = std::string(user);
    lv->spec = spec;
    lv->session_id = sid;
    lv->model = spec["model"].is_string() ? spec["model"] : Json();
    lv->batch_id = o.batch_id;
    lv->created = created;
    lv->batch_index = o.batch_index.value_or(0);
    live_[rid] = lv;
    event_locked(*lv, Json::object({{"type", "run_status"}, {"status", "queued"}}));
    pump_locked();
    return rid;
}

Json RunManager::row(std::string_view rid, std::optional<std::string_view> user) {
    if (!valid_id(rid)) return Json();
    auto r = svc_.db().one("SELECT * FROM runs_runs WHERE id=?", {db::Value(std::string(rid))});
    if (!r || !*r) return Json();
    if (user && (*r)->text_or("user_id", "") != *user) return Json();
    return row_json(**r);
}

void RunManager::pump_locked() {
    if (closing_ || !begun_) return;
    std::int64_t total = 0;
    std::map<std::string, std::int64_t> per;
    std::set<std::string> busy_batches;
    for (const auto& [id, lv] : live_) {
        if (lv->status == "running" || lv->status == "waiting") {
            ++total;
            ++per[lv->user];
            if (lv->batch_id) busy_batches.insert(*lv->batch_id);
        }
    }
    std::vector<std::shared_ptr<Live>> queued;
    for (const auto& [id, lv] : live_) {
        if (lv->status == "queued") queued.push_back(lv);
    }
    const auto per_of = [&per](const std::string& u) { auto it = per.find(u); return it == per.end() ? 0 : it->second; };
    const auto snapshot = per;
    std::ranges::stable_sort(queued, [&](const auto& a, const auto& b) {
        auto pa = snapshot.contains(a->user) ? snapshot.at(a->user) : 0, pb = snapshot.contains(b->user) ? snapshot.at(b->user) : 0;
        if (pa != pb) return pa < pb;
        if (a->created != b->created) return a->created < b->created;
        return a->batch_index < b->batch_index;
    });
    for (const auto& lv : queued) {
        if (total >= limits_.global) break;
        if (per_of(lv->user) >= limits_.per_user) continue;
        if (lv->batch_id) {
            if (busy_batches.contains(*lv->batch_id)) continue;
            std::shared_ptr<Live> first;
            for (const auto& x : queued) {
                if (x->batch_id == lv->batch_id && x->status == "queued" && (!first || x->batch_index < first->batch_index)) first = x;
            }
            if (first != lv) continue;
            busy_batches.insert(*lv->batch_id);
        }
        if (!set_status_locked(*lv, "running", {{"started", db::Value(now())}})) continue;
        const std::string rid = lv->id;
        workers_[rid] = std::jthread([this, rid](std::stop_token st) { work(rid, st); });
        ++total;
        ++per[lv->user];
    }
}

bool RunManager::set_status_locked(Live& lv, std::string_view status, std::vector<std::pair<std::string, db::Value>> cols) {
    if (status != lv.status && !can_transition(lv.status, status)) {
        log(std::format("run {}: refused transition {} -> {}", lv.id, lv.status, status));
        return false;
    }
    const std::string old = lv.status;
    lv.status = std::string(status);
    std::vector<std::pair<std::string, db::Value>> sets{{"status", db::Value(std::string(status))}};
    for (auto& c : cols) sets.push_back(std::move(c));
    if (status == "running" || status == "waiting")
        sets.emplace_back("pending", lv.pending.is_object() ? db::Value(dumps_ascii(lv.pending)) : db::Value());
    if (is_final(status)) {
        sets.emplace_back("pending", db::Value());
        sets.emplace_back("prompt_tokens", db::Value(static_cast<long long>(lv.prompt_tokens)));
        sets.emplace_back("output_tokens", db::Value(static_cast<long long>(lv.output_tokens)));
        sets.emplace_back("session_id", db::Value(lv.session_id));
        sets.emplace_back("model", lv.model.is_string() ? db::Value(lv.model.str()) : db::Value());
    }
    // Later duplicates win, as a Python dict update does.
    std::vector<std::pair<std::string, db::Value>> uniq;
    for (auto& s : sets) {
        auto it = std::ranges::find_if(uniq, [&](const auto& u) { return u.first == s.first; });
        if (it != uniq.end()) it->second = std::move(s.second);
        else uniq.push_back(std::move(s));
    }
    std::string sql = "UPDATE runs_runs SET ";
    db::Params params;
    for (std::size_t i = 0; i < uniq.size(); ++i) {
        sql += (i ? ", " : "") + uniq[i].first + "=?";
        params.push_back(std::move(uniq[i].second));
    }
    sql += " WHERE id=?";
    params.emplace_back(lv.id);
    if (auto r = svc_.db().execute(sql, params); !r) log("could not update a run: " + r.error().message);
    if (old != status && !is_final(status)) event_locked(lv, Json::object({{"type", "run_status"}, {"status", std::string(status)}}));
    return true;
}

void RunManager::clear_pending_locked(Live& lv) {
    lv.pending = Json();
    lv.expires.reset();
    lv.deny_due = false;
    lv.answered = false;
    lv.notice_sent = false;
}

void RunManager::event_locked(Live& lv, Json ev) {
    const std::string t = ev["type"].is_string() ? ev["type"].str() : std::string();
    const bool top = !ev["parent"].truthy();
    if (t == "permission") {
        lv.pending = Json::object({{"id", ev["id"]}, {"name", ev["name"]}, {"arguments", ev["arguments"]}, {"suggest", ev["suggest"]}});
        lv.pending.set("ts", now());
        lv.answered = false;
        lv.notice_sent = false;
        if (lv.status == "running") (void)set_status_locked(lv, "waiting", {});
        const Json* inter = lv.spec.find("interactive");
        if (inter == nullptr || inter->truthy()) {
            lv.expires = now() + limits_.approval_timeout;
            lv.pending.set("expires", *lv.expires);
        } else {
            lv.deny_due = true;   // nobody to ask (scheduled or headless): refused
        }
    } else if (lv.status == "waiting" && (t == "tool_running" || t == "tool_result" || t == "text" || t == "assistant_start" ||
                                          t == "reasoning" || t == "done")) {
        clear_pending_locked(lv);
        (void)set_status_locked(lv, "running", {});
    }
    if (t == "assistant_start" && top) {
        lv.text.clear();
    } else if (t == "text" && top) {
        if (lv.text.size() < kMaxResult * 4) lv.text += ev["text"].is_string() ? ev["text"].str() : std::string();
    } else if (t == "stats" && top) {
        lv.prompt_tokens += py_int(ev["prompt_tokens"].truthy() ? ev["prompt_tokens"] : Json(0)).value_or(0);
        lv.output_tokens += py_int(ev["output_tokens"].truthy() ? ev["output_tokens"] : Json(0)).value_or(0);
    } else if (t == "context" && ev["model"].truthy()) {
        lv.model = ev["model"];
    } else if (t == "error" && top) {
        const std::string msg = ev["message"].truthy() ? py_str(ev["message"]) : std::string("error");
        lv.error = prefix_chars(msg, kMaxErrorText);
    }
    if (t == "progress") {   // LIVE_ONLY: delivered to attached pages, never stored
        deliver(lv.watchers, std::nullopt, ev);
        cv_.notify_all();
        return;
    }
    lv.seq += 1;
    deliver(lv.watchers, lv.seq, ev);
    if (lv.stored < kMaxEvents || (t != "text" && t != "reasoning")) {
        lv.events.emplace_back(lv.seq, now(), std::move(ev));
        lv.stored += 1;
    }
    cv_.notify_all();
}

void RunManager::flush_locked(Live& lv) {
    if (lv.events.empty()) return;
    std::vector<db::Params> rows;
    rows.reserve(lv.events.size());
    for (const auto& [s, ts, ev] : lv.events) {
        rows.push_back(db::Params{db::Value(lv.id), db::Value(static_cast<long long>(s)), db::Value(ts), db::Value(dumps_utf8(ev))});
    }
    const std::int64_t last = std::get<0>(lv.events.back());
    lv.events.clear();
    if (auto r = svc_.db().executemany("INSERT OR IGNORE INTO runs_events (run_id, seq, ts, data) VALUES (?,?,?,?)", rows); !r) {
        log("could not store run events: " + r.error().message);
        return;
    }
    (void)svc_.db().execute("UPDATE runs_runs SET last_seq=? WHERE id=?", {db::Value(static_cast<long long>(last)), db::Value(lv.id)});
}

void RunManager::flush_all() {
    std::lock_guard lock(mu_);
    for (auto& [id, lv] : live_) flush_locked(*lv);
}

void RunManager::housekeeping() {
    struct Answer {
        std::shared_ptr<Live> lv;
        std::string call_id, why;
    };
    std::vector<Answer> answers;
    std::vector<std::jthread> done;
    {
        std::lock_guard lock(mu_);
        const double t = now();
        for (auto& [id, lv] : live_) {
            if (lv->pending.is_object() && !lv->answered) {
                if (lv->deny_due) answers.push_back({lv, lv->pending["id"].is_string() ? lv->pending["id"].str() : std::string(), "not interactive"});
                else if (lv->expires && t >= *lv->expires)
                    answers.push_back({lv, lv->pending["id"].is_string() ? lv->pending["id"].str() : std::string(), "approval timed out"});
            }
            flush_locked(*lv);
        }
        done.swap(finished_);
    }
    for (auto& a : answers) {
        app::Principal owner;
        {
            std::lock_guard lock(mu_);
            if (!(a.lv->pending.is_object() && a.lv->pending["id"].is_string() && a.lv->pending["id"].str() == a.call_id)) continue;
            if (!a.lv->notice_sent) {
                a.lv->notice_sent = true;
                event_locked(*a.lv, Json::object({{"type", "notice"},
                                                  {"message", std::format("Approval for {} refused: {}.", py_str(a.lv->pending["name"]), a.why)}}));
            }
            owner.id = a.lv->user;
            if (a.why == "approval timed out") a.lv->answered = true;   // _expire fires once
        }
        const bool ok = executor_->resolve(svc_, a.call_id, "deny", owner);
        if (ok) {
            std::lock_guard lock(mu_);
            a.lv->answered = true;
        }
    }
    for (auto& t : done) {
        if (t.joinable()) t.join();
    }
}

void RunManager::work(std::string rid, std::stop_token stop) {
    std::shared_ptr<Live> lv;
    {
        std::lock_guard lock(mu_);
        auto it = live_.find(rid);
        if (it == live_.end()) return;
        lv = it->second;
    }
    const Json spec = lv->spec;
    const std::string user = lv->user, sid = lv->session_id;
    auto emit = [&](Json ev) {
        std::lock_guard lock(mu_);
        if (live_.contains(rid)) event_locked(*lv, std::move(ev));
    };
    auto finalize = [&]() {
        std::string status = "done";
        std::optional<std::string> error;
        {
            std::lock_guard lock(mu_);
            if (closing_) {
                status = "failed";
                error = std::string(kInterrupted);
            } else if (lv->owner_gone) {
                status = "failed";
                error = std::string(kOwnerGone);
            } else if (lv->cancel_requested) {
                status = "cancelled";
            } else if (lv->error) {
                status = "failed";
                error = lv->error;
            }
        }
        finish(rid, status, error);
    };
    auto p = principal_for(svc_, user);
    if (!p) {
        emit(Json::object({{"type", "error"}, {"message", std::string(kOwnerGone)}}));
        return finalize();
    }
    // The licence gate (core before-start hook): refused runs fail with the gate's text.
    if (auto no = svc_.check_before_start("run", Json::object({{"model", spec["model"]}, {"user", user}, {"kind", "run"}}))) {
        emit(Json::object({{"type", "error"}, {"message", no->message}}));
        return finalize();
    }
    Json history = Json::array();
    Json chat_meta;
#if defined(ASTRALA_RUNS_WITH_CHATS)
    if (auto store = svc_.find<feat_chats::ChatStore>(); store && !sid.empty()) {
        auto old = store->get(sid, std::nullopt);
        if (old && *old) {
            const Json& chat = **old;
            const std::string owner = chat["user_id"].is_string() ? chat["user_id"].str() : std::string("owner");
            if (owner != p->id) {
                emit(Json::object({{"type", "error"}, {"message", "No such chat"}}));
                return finalize();
            }
            for (const auto& m : chat["messages"].items()) {
                if (m.is_object()) history.push_back(m);
            }
        }
    }
#else
    if (auto o = svc_.db().one("SELECT user_id FROM sessions WHERE id=?", {db::Value(sid)}); o && *o) {
        if ((*o)->text_or("user_id", "owner") != p->id) {
            emit(Json::object({{"type", "error"}, {"message", "No such chat"}}));
            return finalize();
        }
    }
#endif
    if (history.size() == 0) {
        const std::string src = spec["title"].truthy() ? spec["title"].str() : spec["prompt"].str();
        const auto stripped = py_strip(src);
        std::string first(stripped.substr(0, stripped.find_first_of("\r\n")));
        first = prefix_chars(first, 60);
        chat_meta = Json::object({{"title", first.empty() ? std::string("Run") : first}});
    }
    Json req = build_request(spec, history);
    req.set("session_id", sid);
    if (chat_meta.is_object()) req.set("chat", chat_meta);
    std::optional<Json> policy;
    if (spec["key_id"].truthy()) {   // started with an API key: the key must still be good, and its limits hold
        auto key = svc_.auth().api_key(spec["key_id"].str());
        const Json k = key ? *key : Json();
        auto problem = key_problem(k, now());
        if (!problem) problem = key_budget(svc_, k, now());
        if (problem) {
            emit(Json::object({{"type", "error"}, {"message", *problem}}));
            return finalize();
        }
        req.erase("cwd");
        if (req["settings"]["permission_mode"] == Json("auto")) {
            Json s = req["settings"];
            s.set("permission_mode", "ask");
            req.set("settings", std::move(s));
        }
        if (!key_model_ok(k, run_model(svc_, spec))) {
            emit(Json::object({{"type", "error"}, {"message", "This API key may not use this model."}}));
            return finalize();
        }
        policy = unattended_policy(svc_, *p);
    } else if (svc_.config().is_server() && !p->is_admin()) {
        const Json* inter = spec.find("interactive");
        if (inter != nullptr && !inter->truthy()) policy = unattended_policy(svc_, *p);   // nobody watches it
    }
    auto handle = executor_->start(svc_, *p, std::move(req), policy);
    if (!handle) {
        const Json& d = handle.error().detail;
        emit(Json::object({{"type", "error"}, {"message", d.is_string() ? d.str() : python_json_dumps(d)}}));
        return finalize();
    }
    std::unique_ptr<app::RunHandle> h = std::move(*handle);
    {
        std::lock_guard lock(mu_);
        lv->handle = h.get();
        if (lv->cancel_requested || lv->owner_gone || closing_) h->request_stop();
    }
    std::stop_source never;
    std::optional<std::chrono::steady_clock::time_point> stop_deadline;
    while (true) {
        if (stop.stop_requested() && !stop_deadline) {
            h->request_stop();
            stop_deadline = std::chrono::steady_clock::now() + kStopGrace;
        }
        auto ev = h->events().pop(std::chrono::milliseconds(200), never.get_token());
        if (!ev) {
            if (stop_deadline && std::chrono::steady_clock::now() > *stop_deadline) break;
            continue;
        }
        const Json& type = (*ev)["type"];
        if (type == Json("start")) continue;   // the registry's own frame; Python's runs never store it
        const bool done = type == Json("done");
        emit(std::move(*ev));
        if (done) break;
    }
    {
        std::lock_guard lock(mu_);
        lv->handle = nullptr;
    }
    h.reset();
    finalize();
}

void RunManager::finish(const std::string& rid, std::string_view status, std::optional<std::string> error) {
    {
        std::lock_guard lock(mu_);
        auto it = live_.find(rid);
        if (it == live_.end()) return;
        auto lv = it->second;
        clear_pending_locked(*lv);
        const std::string result = prefix_chars(lv->text, kMaxResult);
        const std::string summary = prefix_chars(collapse_ws(result), kMaxSummary);
        Json ev = Json::object({{"type", "run_status"}, {"status", std::string(status)}});
        if (error) ev.set("error", *error);
        event_locked(*lv, std::move(ev));
        flush_locked(*lv);   // every event is stored before the final status is visible
        (void)set_status_locked(*lv, status,
                                {{"finished", db::Value(now())},
                                 {"error", error ? db::Value(*error) : db::Value()},
                                 {"result", db::Value(result)},
                                 {"summary", summary.empty() ? db::Value() : db::Value(summary)}});
        end_watchers(lv->watchers);
        live_.erase(it);
        if (auto w = workers_.find(rid); w != workers_.end()) {
            finished_.push_back(std::move(w->second));
            workers_.erase(w);
        }
        cv_.notify_all();
    }
    const Json r = row(rid);
    std::vector<std::function<void(const Json&)>> listeners;
    {
        std::lock_guard lock(mu_);
        listeners = listeners_;
    }
    for (const auto& fn : listeners) {
        try {
            fn(r);
        } catch (...) {
            log("run listener failed");
        }
    }
    std::lock_guard lock(mu_);
    pump_locked();
}

std::vector<std::pair<std::int64_t, Json>> RunManager::events_after(std::string_view rid, std::int64_t after, std::size_t limit) {
    std::vector<std::pair<std::int64_t, Json>> out;
    std::lock_guard lock(mu_);
    auto rows = svc_.db().query("SELECT seq, data FROM runs_events WHERE run_id=? AND seq>? ORDER BY seq LIMIT ?",
                                {db::Value(std::string(rid)), db::Value(static_cast<long long>(after)),
                                 db::Value(static_cast<long long>(limit))});
    if (rows) {
        for (const auto& r : *rows) {
            auto j = Json::parse(r.text_or("data", "null"));
            out.emplace_back(r.int_or("seq", 0), j ? *j : Json());
        }
    }
    if (auto it = live_.find(rid); it != live_.end()) {
        const std::int64_t last = out.empty() ? after : out.back().first;
        for (const auto& [s, ts, ev] : it->second->events) {
            if (s > last) out.emplace_back(s, ev);
        }
    }
    return out;
}

std::shared_ptr<Watch> RunManager::subscribe(std::string_view rid) {
    std::lock_guard lock(mu_);
    auto it = live_.find(rid);
    if (it == live_.end() || closing_) return nullptr;
    auto w = std::make_shared<Watch>();
    it->second->watchers.push_back(w);
    return w;
}

void RunManager::unsubscribe(std::string_view rid, const std::shared_ptr<Watch>& w) {
    std::lock_guard lock(mu_);
    if (auto it = live_.find(rid); it != live_.end()) std::erase(it->second->watchers, w);
    w->items.clear();
}

Pulled RunManager::pull(const std::shared_ptr<Watch>& w, std::chrono::milliseconds wait, std::stop_token stop) {
    Pulled out;
    std::unique_lock lock(mu_);
    const bool any = cv_.wait_for(lock, stop, wait, [&] { return closing_ || w->ended || w->lagged || !w->items.empty(); });
    out.items.assign(std::make_move_iterator(w->items.begin()), std::make_move_iterator(w->items.end()));
    w->items.clear();
    out.lagged = std::exchange(w->lagged, false);
    out.ended = w->ended || closing_;
    out.idle = !any && out.items.empty();
    return out;
}

std::size_t RunManager::watchers(std::string_view rid) {
    std::lock_guard lock(mu_);
    auto it = live_.find(rid);
    return it == live_.end() ? 0 : it->second->watchers.size();
}

std::optional<std::string> RunManager::live_status(std::string_view rid) {
    std::lock_guard lock(mu_);
    auto it = live_.find(rid);
    if (it == live_.end()) return std::nullopt;
    return it->second->status;
}

void RunManager::wait_change(std::string_view rid, std::int64_t seq, std::chrono::milliseconds timeout, std::stop_token stop) {
    std::unique_lock lock(mu_);
    cv_.wait_for(lock, stop, timeout, [&] {
        if (closing_) return true;
        auto it = live_.find(rid);
        return it == live_.end() || it->second->seq > seq;
    });
}

bool RunManager::cancel(std::string_view rid) {
    std::unique_lock lock(mu_);
    auto it = live_.find(rid);
    if (it == live_.end()) return false;
    auto lv = it->second;
    if (lv->status == "queued") {
        lock.unlock();
        finish(std::string(rid), "cancelled", std::nullopt);
        return true;
    }
    if (!workers_.contains(rid)) return false;
    lv->cancel_requested = true;
    if (lv->handle != nullptr) lv->handle->request_stop();
    return true;
}

bool RunManager::approve(std::string_view rid, std::string_view call_id, std::string_view decision) {
    app::Principal owner;
    {
        std::lock_guard lock(mu_);
        auto it = live_.find(rid);
        if (it == live_.end()) return false;
        const auto& lv = it->second;
        if (!lv->pending.is_object() || !lv->pending["id"].is_string() || lv->pending["id"].str() != call_id) return false;
        owner.id = lv->user;
    }
    const std::string d = (decision == "allow" || decision == "always" || decision == "deny") ? std::string(decision) : "deny";
    if (!executor_->resolve(svc_, call_id, d, owner)) return false;
    std::lock_guard lock(mu_);
    auto it = live_.find(rid);
    if (it == live_.end()) return true;
    clear_pending_locked(*it->second);
    if (it->second->status == "waiting") (void)set_status_locked(*it->second, "running", {});
    return true;
}

Json RunManager::pending_for(std::optional<std::string_view> user) {
    std::vector<Json> out;
    std::lock_guard lock(mu_);
    for (const auto& [id, lv] : live_) {
        if (lv->pending.is_object() && lv->status == "waiting" && (!user || lv->user == *user)) {
            Json x = Json::object({{"run_id", lv->id}});
            for (const auto& [k, v] : lv->pending.members()) x.set(k, v);
            out.push_back(std::move(x));
        }
    }
    std::ranges::stable_sort(out, [](const Json& a, const Json& b) { return a["ts"].double_or(0) < b["ts"].double_or(0); });
    Json arr = Json::array();
    for (auto& x : out) arr.push_back(std::move(x));
    return arr;
}

void RunManager::account_off(std::string_view user) {
    std::vector<std::string> queued;
    {
        std::lock_guard lock(mu_);
        for (auto& [id, lv] : live_) {
            if (lv->user != user) continue;
            if (lv->status == "queued") {
                event_locked(*lv, Json::object({{"type", "error"}, {"message", std::string(kOwnerGone)}}));
                queued.push_back(id);
            } else {
                lv->owner_gone = true;
                if (lv->handle != nullptr) lv->handle->request_stop();
            }
        }
    }
    for (const auto& id : queued) finish(id, "failed", std::string(kOwnerGone));
}

bool RunManager::session_busy(std::string_view session_id) {
    std::lock_guard lock(mu_);
    return std::ranges::any_of(live_, [&](const auto& kv) { return kv.second->session_id == session_id; });
}

Json RunManager::purge(double days, double t, std::int64_t keep_per_user) {
    const double cut = t - days * 86400;
    std::vector<std::string> old;
    auto add = [&old](const std::vector<db::Row>& rows) {
        for (const auto& r : rows) {
            std::string id(r.text_or("id", ""));
            if (std::ranges::find(old, id) == old.end()) old.push_back(std::move(id));
        }
    };
    if (auto rows = svc_.db().query("SELECT id FROM runs_runs WHERE status IN ('done','failed','cancelled') AND COALESCE(finished, created) < ?",
                                    {db::Value(cut)}))
        add(*rows);
    if (auto users = svc_.db().query("SELECT user_id, COUNT(*) n FROM runs_runs GROUP BY user_id HAVING n > ?",
                                     {db::Value(static_cast<long long>(keep_per_user))})) {
        for (const auto& u : *users) {
            if (auto rows = svc_.db().query("SELECT id FROM runs_runs WHERE user_id=? AND status IN ('done','failed','cancelled') "
                                            "ORDER BY created DESC LIMIT -1 OFFSET ?",
                                            {db::Value(std::string(u.text_or("user_id", ""))), db::Value(static_cast<long long>(keep_per_user))}))
                add(*rows);
        }
    }
    for (std::size_t i = 0; i < old.size(); i += 500) {
        const std::size_t n = std::min<std::size_t>(500, old.size() - i);
        std::string marks;
        db::Params params;
        for (std::size_t k = 0; k < n; ++k) {
            marks += k ? ",?" : "?";
            params.emplace_back(old[i + k]);
        }
        (void)svc_.db().execute("DELETE FROM runs_events WHERE run_id IN (" + marks + ")", params);
        (void)svc_.db().execute("DELETE FROM runs_runs WHERE id IN (" + marks + ")", params);
    }
    // Batches whose runs are gone. Not one from the last hour: its runs may be about to be added.
    (void)svc_.db().execute("DELETE FROM runs_batches WHERE created < ? AND id NOT IN (SELECT DISTINCT batch_id FROM runs_runs WHERE batch_id IS NOT NULL)",
                            {db::Value(t - 3600)});
    return Json::object({{"runs", static_cast<std::int64_t>(old.size())}});
}

void RunManager::on_finish(std::function<void(const Json& row)> listener) {
    std::lock_guard lock(mu_);
    listeners_.push_back(std::move(listener));
}

}   // namespace astrala::feat_runs
