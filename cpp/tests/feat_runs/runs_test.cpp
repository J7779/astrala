// feat_runs: the run manager and every /api/runs route, against a fake executor (the agent package is not linked
// here; runs reach it through the Executor seam). Ports tests/unit/test_runs.py and adds the WP-17 security checks:
// ownership on every route (two accounts), the owner's current account at start, disabled accounts' schedules,
// unattended runs, limits, the licence gate, restart recovery.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>

#include "http/testenv.hpp"
#include "http/tsock.hpp"

#include <filesystem>
#include <format>
#include <functional>

#include "astrala/app/feature.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_runs/runs.hpp"
#include "astrala/textlib/regex.hpp"
#include "astrala/app/services.hpp"
#include "astrala/db/json.hpp"
#include "manager.hpp"
#include "schedule.hpp"
#include "routes.hpp"
#include "spec.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_runs;
using astrala::testing::TestApp;
using astrala::testing::TestAppOptions;

namespace {

// ------------------------------------------------------------------ accounts: X-User header -> users table row
class TestAuth final : public app::AuthService {
public:
    explicit TestAuth(app::Services* svc) : svc_(svc) {}
    Result<std::optional<app::Principal>> authenticate(const app::Context& ctx) override {
        const auto who = ctx.header("x-user").value_or("alice");
        auto r = svc_->db().one("SELECT id, email, name, role, disabled FROM users WHERE id=?", {db::Value(std::string(who))});
        if (!r || !*r || (*r)->truthy("disabled")) return fail("unauthorized", "Not signed in", 401);
        app::Principal p;
        p.id = std::string((*r)->text_or("id", ""));
        p.email = std::string((*r)->text_or("email", ""));
        p.role = (*r)->text_or("role", "user") == "admin" ? app::Role::admin : app::Role::user;
        p.via = app::Via::session;
        if (ctx.header("x-run")) p.via = app::Via::run;   // a buggy authenticator handing out a run principal
        if (auto k = ctx.header("x-key")) {
            p.via = app::Via::api_key;
            app::KeyScope ks;
            ks.key_id = std::string(*k);
            p.key = ks;
        }
        return p;
    }
    bool credential_checks_out(const app::Context&) override { return true; }
    Status check_csrf(const app::Context&, const app::Principal&) override { return {}; }
    std::string login_url(const app::Context&) const override { return "/login"; }
    Json describe(const app::Principal& p) const override { return Json::object({{"id", p.id}}); }
    Json quotas_for(const app::Principal&) const override { return Json::object(); }
    std::pair<bool, double> hit(std::string_view, std::int64_t, double) override { return {true, 0.0}; }
    Result<Json> api_key(std::string_view id) const override {
        std::lock_guard lock(mu_);
        auto it = keys_.find(std::string(id));
        if (it == keys_.end()) return fail("not_found", "no such key", 404);
        return it->second;
    }
    bool owner_claimed() const override { return true; }
    Result<Json> create_admin(std::string_view, std::string_view) override { return fail("unavailable", "no"); }
    Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)> fn) override {
        std::lock_guard lock(mu_);
        off_.push_back(std::move(fn));
    }
    void account_off(std::string_view id) {
        std::vector<std::function<void(std::string_view)>> fns;
        {
            std::lock_guard lock(mu_);
            fns = off_;
        }
        for (auto& f : fns) f(id);
    }
    void add_key(const Json& k) {
        std::lock_guard lock(mu_);
        keys_[k["id"].str()] = k;
    }

private:
    app::Services* svc_;
    mutable std::mutex mu_;
    std::vector<std::function<void(std::string_view)>> off_;
    std::map<std::string, Json> keys_;
};

// ------------------------------------------------------------------ the fake executor
class FakeExecutor final : public Executor {
public:
    struct Seen {
        std::string user, role, prompt, session;
        Json policy;
        app::Via via = app::Via::session;
    };
    std::expected<std::unique_ptr<app::RunHandle>, app::HttpError> start(app::Services& svc, const app::Principal& p, Json request,
                                                                         const std::optional<Json>& policy) override {
        std::string prompt;
        for (const auto& m : request["messages"].items()) {
            if (m["role"] == Json("user")) prompt = m["content"].is_string() ? m["content"].str() : py_str(m["content"]);
        }
        {
            std::lock_guard lock(mu_);
            seen_.push_back({p.id, std::string(app::role_name(p.role)), prompt, request["session_id"].str(), policy ? *policy : Json(), p.via});
        }
        app::RunSpec spec;
        spec.owner = p;
        spec.kind = "run";
        spec.body = [this, prompt](const app::EmitFn& emit, std::stop_token stop) -> Status {
            if (prompt.starts_with("fail")) return fail("boom", "it broke");
            if (prompt.starts_with("block")) {
                std::unique_lock lock(mu_);
                cv_.wait(lock, stop, [&] { return released_; });
                return {};
            }
            if (prompt.starts_with("steps")) {   // one text event per step(), until release()
                for (int i = 0;; ++i) {
                    {
                        std::unique_lock lock(mu_);
                        cv_.wait(lock, stop, [&] { return steps_ > i || released_; });
                        if (stop.stop_requested() || steps_ <= i) return {};
                    }
                    emit(Json::object({{"type", "text"}, {"text", std::format("s{}", i)}}));
                }
            }
            if (prompt.starts_with("flood")) {   // many events as fast as possible
                const std::string pad(512, 'x');
                for (int i = 0; i < 6000 && !stop.stop_requested(); ++i) emit(Json::object({{"type", "tool_running"}, {"n", i}, {"pad", pad}}));
                return {};
            }
            if (prompt.starts_with("perm")) {
                emit(Json::object({{"type", "permission"}, {"id", "call_" + prompt}, {"name", "run_command"}, {"arguments", Json::object()}}));
                std::string d;
                {
                    std::unique_lock lock(mu_);
                    cv_.wait(lock, stop, [&] { return decisions_.contains("call_" + prompt); });
                    d = decisions_["call_" + prompt];
                }
                emit(Json::object({{"type", "tool_result"}, {"id", "call_" + prompt}, {"ok", d != "deny"}}));
            }
            emit(Json::object({{"type", "assistant_start"}}));
            emit(Json::object({{"type", "text"}, {"text", "echo: " + prompt}}));
            emit(Json::object({{"type", "stats"}, {"prompt_tokens", 3}, {"output_tokens", 2}}));
            return {};
        };
        auto h = svc.runs().start(std::move(spec));
        if (!h) return std::unexpected(app::to_http_error(h.error()));
        return std::move(*h);
    }
    bool resolve(app::Services&, std::string_view call_id, std::string_view decision, const app::Principal&) override {
        std::lock_guard lock(mu_);
        decisions_[std::string(call_id)] = std::string(decision);
        cv_.notify_all();
        return true;
    }
    void release() {
        std::lock_guard lock(mu_);
        released_ = true;
        cv_.notify_all();
    }
    void step() {
        std::lock_guard lock(mu_);
        ++steps_;
        cv_.notify_all();
    }
    std::vector<Seen> seen() {
        std::lock_guard lock(mu_);
        return seen_;
    }

private:
    std::mutex mu_;
    std::condition_variable_any cv_;
    std::vector<Seen> seen_;
    std::map<std::string, std::string> decisions_;
    bool released_ = false;
    int steps_ = 0;
};

constexpr std::string_view kUsersSql =
    "CREATE TABLE IF NOT EXISTS users (id TEXT PRIMARY KEY, email TEXT, name TEXT NOT NULL DEFAULT '', role TEXT NOT NULL DEFAULT 'user', "
    "disabled INTEGER NOT NULL DEFAULT 0, quota_tokens_day INTEGER);"
    "CREATE TABLE IF NOT EXISTS api_keys (id TEXT PRIMARY KEY, user_id TEXT, name TEXT, prefix TEXT, requests INTEGER, tokens INTEGER);"
    "CREATE TABLE IF NOT EXISTS api_requests (id INTEGER PRIMARY KEY, ts REAL, user_id TEXT, key_id TEXT, surface TEXT, method TEXT, path TEXT, "
    "model TEXT, status INTEGER, prompt_tokens INTEGER, output_tokens INTEGER, duration_ms INTEGER, stream INTEGER, error TEXT, user_agent TEXT);"
    "INSERT OR IGNORE INTO users (id, email, role) VALUES ('alice', 'a@x', 'user'), ('bob', 'b@x', 'user'), ('root', 'r@x', 'admin');";
const app::SchemaStep kUsersStep[] = {{kUsersSql, {}, {}, {}}};

struct World {
    std::shared_ptr<TestAuth> auth;
    std::shared_ptr<FakeExecutor> exec = std::make_shared<FakeExecutor>();
    app::Feature feature;
    std::unique_ptr<TestApp> app;

    explicit World(bool server = true, std::vector<std::pair<const char*, const char*>> env = {}) {
        ::setenv("ASTRALA_RUNS_TICK", "3600", 1);
        for (const char* k : {"ASTRALA_RUNS_PER_USER", "ASTRALA_RUNS_GLOBAL", "ASTRALA_RUNS_MAX_SCHEDULES", "ASTRALA_RUNS_MAX_QUEUED",
                              "ASTRALA_RUNS_APPROVAL_TIMEOUT", "ASTRALA_RUNS_MIN_INTERVAL"})
            ::unsetenv(k);
        for (auto [k, v] : env) ::setenv(k, v, 1);
        feature.name = "test_world";
        feature.order = -1;
        feature.schema = kUsersStep;
        auto* self = this;
        feature.install = [self, server](app::Routes&, app::Services& svc) -> Status {
            if (server) {
                self->auth = std::make_shared<TestAuth>(&svc);
                if (auto p = svc.provide<app::AuthService>(self->auth); !p) return p;
            }
            return svc.provide<Executor>(self->exec);
        };
        TestAppOptions o;
        o.features = {&feature, &astrala_feature_runs(), &astrala_feature_insights()};
        o.config = Json::object({{"mode", server ? "server" : "local"}});
        if (server) o.config.set("server", Json::object({{"allow_insecure_http", true}}));
        o.name = "runs";
        app = std::make_unique<TestApp>(std::move(o));
    }
    app::Services& svc() { return app->services(); }
    std::shared_ptr<RunManager> mgr() { return svc().find<RunsState>()->manager(); }
    static std::string as(std::string_view who) { return std::format("X-User: {}\r\n", who); }
    testing::HttpReply get(std::string_view t, std::string_view who = "alice") { return app->get(t, as(who)); }
    testing::HttpReply post(std::string_view t, const Json& b, std::string_view who = "alice", std::string extra = {}) {
        return app->post(t, python_json_dumps(b), as(who) + extra);
    }
    testing::HttpReply put(std::string_view t, const Json& b, std::string_view who = "alice") { return app->put(t, python_json_dumps(b), as(who)); }
    testing::HttpReply del(std::string_view t, std::string_view who = "alice") { return app->del(t, as(who)); }
    Json row(std::string_view rid) {
        auto r = svc().db().one("SELECT * FROM runs_runs WHERE id=?", {db::Value(std::string(rid))});
        return r && *r ? db::to_json(**r, db::BlobPolicy::error).value_or(Json()) : Json();
    }
    // Waits until the run reaches `status` (or any final status when empty).
    Json wait(std::string_view rid, std::string_view status = {}, int ms = 10000) {
        for (int i = 0; i < ms / 20; ++i) {
            Json r = row(rid);
            const std::string s = r["status"].str();
            if (status.empty() ? (s == "done" || s == "failed" || s == "cancelled") : s == status) return r;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return row(rid);
    }
    std::string start(std::string_view prompt, std::string_view who = "alice", Json extra = Json::object()) {
        extra.set("prompt", std::string(prompt));
        auto r = post("/api/runs", extra, who);
        return r.json()["id"].str();
    }
};

}   // namespace

// ------------------------------------------------------------------------------------------------ test_runs.py port

TEST(runs_run_to_done_with_tokens_result_and_replay) {
    World w;
    REQUIRE(w.app->ok());
    const std::string rid = w.start("hello world");
    REQUIRE(!rid.empty());
    const Json r = w.wait(rid);
    CHECK_EQ(r["status"].str(), std::string("done"));
    CHECK_EQ(r["result"].str(), std::string("echo: hello world"));
    CHECK_EQ(r["summary"].str(), std::string("echo: hello world"));
    CHECK_EQ(r["prompt_tokens"].int_or(0), 3);
    CHECK_EQ(r["output_tokens"].int_or(0), 2);
    // Replay: every stored frame with its id, then the end frame.
    auto ev = w.get(std::format("/api/runs/{}/events", rid));
    CHECK_EQ(ev.status, 200);
    CHECK(ev.header("content-type").starts_with("text/event-stream"));
    CHECK(ev.body.find("id: 1\ndata: {\"type\": \"run_status\", \"status\": \"queued\"}") != std::string::npos);
    CHECK(ev.body.find("\"text\": \"echo: hello world\"") != std::string::npos);
    CHECK(ev.body.ends_with("data: {\"type\": \"end\", \"status\": \"done\"}\n\n"));
    CHECK(ev.body.find("\"type\": \"start\"") == std::string::npos);
    // Last-Event-ID: only what follows.
    auto tail = w.app->get(std::format("/api/runs/{}/events", rid), "X-User: alice\r\nLast-Event-ID: 3\r\n");
    CHECK(tail.body.find("id: 1\n") == std::string::npos && tail.body.find("id: 4\n") != std::string::npos);
    auto full = w.get(std::format("/api/runs/{}", rid)).json();
    CHECK_EQ(full["spec"]["prompt"].str(), std::string("hello world"));
    CHECK_EQ(full["result"].str(), std::string("echo: hello world"));
}

TEST(runs_failed_run_records_error) {
    World w;
    const std::string rid = w.start("fail please");
    const Json r = w.wait(rid);
    CHECK_EQ(r["status"].str(), std::string("failed"));
    CHECK_EQ(r["error"].str(), std::string("it broke"));
}

TEST(runs_limits_per_user_and_global_and_fairness) {
    World w(true, {{"ASTRALA_RUNS_PER_USER", "1"}, {"ASTRALA_RUNS_GLOBAL", "2"}});
    const std::string a1 = w.start("block a1"), a2 = w.start("block a2"), b1 = w.start("block b1", "bob");
    w.wait(a1, "running");
    w.wait(b1, "running");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK_EQ(w.row(a2)["status"].str(), std::string("queued"));   // per-user limit 1
    const std::string b2 = w.start("hello", "bob");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK_EQ(w.row(b2)["status"].str(), std::string("queued"));   // global limit 2
    w.exec->release();
    CHECK_EQ(w.wait(a2)["status"].str(), std::string("done"));
    CHECK_EQ(w.wait(b2)["status"].str(), std::string("done"));
}

TEST(runs_batch_runs_one_after_another_in_order) {
    World w(true, {{"ASTRALA_RUNS_PER_USER", "4"}});
    auto r = w.post("/api/runs/batch", Json::object({{"template", "Say {{name}}"},
                                                      {"inputs", Json::object({{"text", "name\nAnn\nBo\n=SUM(1)\n"}, {"format", "csv"}})}}));
    REQUIRE(r.status == 200);
    const std::string bid = r.json()["batch_id"].str();
    std::vector<std::string> ids;
    for (const auto& x : r.json()["runs"].items()) ids.push_back(x.str());
    REQUIRE(ids.size() == 3);
    for (const auto& id : ids) CHECK_EQ(w.wait(id)["status"].str(), std::string("done"));
    std::vector<double> started;
    for (const auto& id : ids) started.push_back(w.row(id)["started"].double_or(0));
    CHECK(started[0] <= started[1] && started[1] <= started[2]);
    CHECK(w.row(ids[1])["started"].double_or(0) >= w.row(ids[0])["finished"].double_or(0));   // one at a time
    auto b = w.get("/api/runs/batches/" + bid).json();
    CHECK_EQ(b["rows"][std::size_t{1}]["result"].str(), std::string("echo: Say Bo"));
    auto csv = w.get("/api/runs/batches/" + bid + "/export");
    CHECK(csv.body.starts_with("index,name,status,result,error,run_id\r\n"));
    CHECK(csv.body.find("'=SUM(1)") != std::string::npos);   // formula neutralised
    CHECK(csv.header("content-disposition").find("batch-" + bid.substr(0, 8) + ".csv") != std::string::npos);
    auto big = Json::array();
    for (int i = 0; i < 501; ++i) big.push_back(std::format("p{}", i));
    auto too = w.post("/api/runs/batch", Json::object({{"prompts", big}}));
    CHECK_EQ(too.status, 400);
    CHECK_EQ(too.jstr("detail"), std::string("At most 500 items per batch."));
}

TEST(runs_approval_answer_wait_state_and_inbox) {
    World w;
    const std::string rid = w.start("perm one");
    w.wait(rid, "waiting");
    auto inbox = w.get("/api/runs/inbox").json()["approvals"];
    REQUIRE(inbox.size() == 1);
    CHECK_EQ(inbox[std::size_t{0}]["name"].str(), std::string("run_command"));
    CHECK_EQ(inbox[std::size_t{0}]["title"].str(), std::string("perm one"));
    CHECK(inbox[std::size_t{0}]["expires"].is_number());
    CHECK_EQ(w.get("/api/runs/inbox", "bob").json()["approvals"].size(), 0u);
    CHECK_EQ(w.post("/api/runs/" + rid + "/approve", Json::object({{"call_id", "wrong"}, {"decision", "allow"}})).status, 409);
    CHECK_EQ(w.post("/api/runs/" + rid + "/approve", Json::object({{"call_id", "call_perm one"}, {"decision", "allow"}})).status, 200);
    CHECK_EQ(w.wait(rid)["status"].str(), std::string("done"));
}

TEST(runs_approval_times_out_to_deny) {
    World w(true, {{"ASTRALA_RUNS_APPROVAL_TIMEOUT", "0.3"}});
    const std::string rid = w.start("perm late");
    const Json r = w.wait(rid);
    CHECK_EQ(r["status"].str(), std::string("done"));
    auto ev = w.get("/api/runs/" + rid + "/events");
    CHECK(ev.body.find("Approval for run_command refused: approval timed out.") != std::string::npos);
}

TEST(runs_non_interactive_run_is_refused_at_once_and_unattended) {
    World w;
    const std::string rid = w.start("perm cli", "alice", Json::object({{"interactive", false}, {"source", "cli"}}));
    const Json r = w.wait(rid);
    CHECK_EQ(r["status"].str(), std::string("done"));
    CHECK_EQ(r["kind"].str(), std::string("cli"));
    auto ev = w.get("/api/runs/" + rid + "/events").body;
    CHECK(ev.find("\"type\": \"permission\"") != std::string::npos);
    CHECK(ev.find("Approval for run_command refused: not interactive.") != std::string::npos);
    CHECK(ev.find("\"ok\": false") != std::string::npos);
    // Unattended: the policy has no host tools, no MCP / custom tools / Auto, SSRF guard on.
    auto seen = w.exec->seen();
    REQUIRE(!seen.empty());
    const Json pol = seen.back().policy;
    REQUIRE(pol.is_object());
    CHECK(!pol["all"].truthy() && !pol["mcp"].truthy() && !pol["custom"].truthy() && !pol["auto_mode"].truthy() && pol["ssrf_guard"].truthy());
    for (auto h : app::host_tools()) {
        for (const auto& n : pol["names"].items()) CHECK(n.str() != h);
    }
    // An administrator's own unattended run keeps the account policy.
    const std::string r2 = w.start("hello", "root", Json::object({{"interactive", false}}));
    w.wait(r2);
    CHECK(w.exec->seen().back().policy.is_null());
}

TEST(runs_cancel_queued_and_running) {
    World w(true, {{"ASTRALA_RUNS_PER_USER", "1"}});
    const std::string a = w.start("block x"), b = w.start("hello");
    w.wait(a, "running");
    CHECK_EQ(w.post("/api/runs/" + b + "/cancel", Json::object()).json()["ok"], Json(true));
    CHECK_EQ(w.wait(b)["status"].str(), std::string("cancelled"));
    CHECK_EQ(w.del("/api/runs/" + a).status, 409);   // Cancel the run first.
    CHECK_EQ(w.post("/api/runs/" + a + "/cancel", Json::object()).json()["ok"], Json(true));
    CHECK_EQ(w.wait(a)["status"].str(), std::string("cancelled"));
    CHECK_EQ(w.del("/api/runs/" + a).status, 200);
    CHECK_EQ(w.get("/api/runs/" + a).status, 404);
    auto retry = w.post("/api/runs/" + b + "/retry", Json::object());
    REQUIRE(retry.status == 200);
    CHECK_EQ(w.wait(retry.jstr("id"))["retry_of"].str(), b);
}

TEST(runs_recover_after_restart_and_nothing_runs_twice) {
    World w(false);
    auto& db = w.svc().db();
    const std::string spec = python_json_dumps(Json::object({{"prompt", "again"}, {"mode", "ask"}, {"tools_enabled", true}}));
    for (auto [id, st] : {std::pair{"aaaa1111", "running"}, {"aaaa2222", "waiting"}, {"aaaa3333", "queued"}})
        REQUIRE(db.execute("INSERT INTO runs_runs (id, user_id, kind, title, session_id, status, created, spec) VALUES (?,?,?,?,?,?,?,?)",
                           {db::Value(std::string(id)), db::Value(std::string("owner")), db::Value(std::string("run")), db::Value(std::string("t")),
                            db::Value(std::string("s") + id), db::Value(std::string(st)), db::Value(1.0), db::Value(spec)}));
    RunManager m(w.svc(), w.exec, Limits::from_env());
    const Json info = m.recover();
    CHECK_EQ(info["interrupted"].int_or(0), 2);
    CHECK_EQ(info["requeued"].int_or(0), 1);
    CHECK_EQ(w.row("aaaa1111")["error"].str(), std::string(kInterrupted));
    CHECK_EQ(w.row("aaaa2222")["status"].str(), std::string("failed"));
    m.begin();
    CHECK_EQ(w.wait("aaaa3333")["status"].str(), std::string("done"));
    m.close();
    int n = 0;
    for (const auto& s : w.exec->seen()) n += s.session == "saaaa3333" ? 1 : 0;
    CHECK_EQ(n, 1);
    // A run in flight when the server stops ends failed with the Interrupted text, and a new manager leaves it so.
    RunManager m2(w.svc(), w.exec, Limits::from_env());
    (void)m2.recover();
    m2.begin();
    auto rid = m2.start("owner", Json::object({{"prompt", "block me"}, {"mode", "ask"}}), StartOptions{});
    REQUIRE(rid.has_value());
    w.wait(*rid, "running");
    m2.close();
    CHECK_EQ(w.row(*rid)["status"].str(), std::string("failed"));
    CHECK_EQ(w.row(*rid)["error"].str(), std::string(kInterrupted));
    RunManager m3(w.svc(), w.exec, Limits::from_env());
    CHECK_EQ(m3.recover()["requeued"].int_or(-1), 0);
}

TEST(runs_retention_purges_old_runs_and_events) {
    World w(false);
    const std::string rid = w.start("hello");
    w.wait(rid);
    (void)w.svc().db().execute("UPDATE runs_runs SET finished=1, created=1 WHERE id=?", {db::Value(rid)});
    CHECK_EQ(w.mgr()->purge(28, w.svc().clock().now())["runs"].int_or(0), 1);
    CHECK(w.row(rid).is_null());
    auto ev = w.svc().db().one("SELECT COUNT(*) n FROM runs_events WHERE run_id=?", {db::Value(rid)});
    CHECK_EQ((*ev)->int_or("n", -1), 0);
}

// ------------------------------------------------------------------------------------------------ WP-17 security

// Every route that takes an id: another account's id answers exactly like a missing id (404, same text).
TEST(runs_ownership_on_every_route_two_accounts) {
    World w;
    const std::string rid = w.start("hello");
    w.wait(rid);
    const std::string bid = w.post("/api/runs/batch", Json::object({{"prompts", Json::array()}})).status == 400
                                ? w.post("/api/runs/batch", [] { Json p = Json::array(); p.push_back("x"); return Json::object({{"prompts", p}}); }()).jstr("batch_id")
                                : std::string();
    REQUIRE(!bid.empty());
    auto sc = w.post("/api/runs/schedules", Json::object({{"name", "n"}, {"prompt", "p"}, {"schedule", "every day at 09:00"}, {"tz", "UTC"}}));
    REQUIRE(sc.status == 200);
    const std::string sid = sc.jstr("id");
    const std::string missing = "0123456789abcdef0123456789abcdef";
    struct Case {
        std::string method, path;
        Json body;
    };
    auto cases = [&](const std::string& r, const std::string& b, const std::string& s) {
        return std::vector<Case>{
            {"GET", "/api/runs/" + r, {}},
            {"DELETE", "/api/runs/" + r, {}},
            {"POST", "/api/runs/" + r + "/cancel", Json::object()},
            {"POST", "/api/runs/" + r + "/retry", Json::object()},
            {"POST", "/api/runs/" + r + "/approve", Json::object({{"call_id", "x"}, {"decision", "allow"}})},
            {"GET", "/api/runs/" + r + "/events", {}},
            {"GET", "/api/runs/batches/" + b, {}},
            {"GET", "/api/runs/batches/" + b + "/export", {}},
            {"PUT", "/api/runs/schedules/" + s, Json::object({{"name", "stolen"}})},
            {"DELETE", "/api/runs/schedules/" + s, {}},
            {"POST", "/api/runs/schedules/" + s + "/run", Json::object()},
            {"GET", "/api/runs/schedules/" + s + "/history", {}},
        };
    };
    const auto theirs = cases(rid, bid, sid), none = cases(missing, missing, missing);
    for (const char* who : {"bob", "root"}) {   // an administrator does not see other accounts' runs either (as Python)
        for (std::size_t i = 0; i < theirs.size(); ++i) {
            auto send = [&](const Case& c) {
                if (c.method == "GET") return w.get(c.path, who);
                if (c.method == "DELETE") return w.del(c.path, who);
                if (c.method == "PUT") return w.put(c.path, c.body, who);
                return w.post(c.path, c.body, who);
            };
            auto a = send(theirs[i]), b = send(none[i]);
            CHECK_EQ(a.status, 404);
            CHECK_EQ(a.body, b.body);
        }
    }
    // Nothing changed for the owner.
    CHECK_EQ(w.get("/api/runs/" + rid).status, 200);
    CHECK_EQ(w.get("/api/runs/schedules/" + sid + "/history").status, 200);
    CHECK_EQ(w.get("/api/runs").json()["total"].int_or(0), 2);
    CHECK_EQ(w.get("/api/runs", "bob").json()["total"].int_or(-1), 0);
    CHECK_EQ(w.get("/api/runs/schedules", "bob").json()["schedules"].size(), 0u);
}

TEST(runs_execute_as_owner_with_current_role_and_disabled_schedules_do_not_fire) {
    World w;
    auto sc = w.post("/api/runs/schedules", Json::object({{"name", "nightly"}, {"prompt", "check"}, {"schedule", "every day at 03:00"}, {"tz", "UTC"}}), "bob");
    REQUIRE(sc.status == 200);
    const std::string sid = sc.jstr("id");
    auto& db = w.svc().db();
    // Promoted after the schedule was made: the run executes with the CURRENT role.
    (void)db.execute("UPDATE users SET role='admin' WHERE id='bob'");
    auto fired = w.post("/api/runs/schedules/" + sid + "/run", Json::object(), "bob");
    REQUIRE(fired.status == 200);
    w.wait(fired.jstr("id"));
    CHECK_EQ(w.exec->seen().back().user, std::string("bob"));
    CHECK_EQ(w.exec->seen().back().role, std::string("admin"));
    (void)db.execute("UPDATE users SET role='user' WHERE id='bob'");
    // Due now: fires for an enabled account ...
    const double now = w.svc().clock().now();
    (void)db.execute("UPDATE runs_schedules SET next_run=? WHERE id=?", {db::Value(now - 5), db::Value(sid)});
    CHECK_EQ(tick_schedules(*w.mgr(), w.svc(), now), 1);
    auto last = w.get("/api/runs/schedules/" + sid + "/history", "bob").json()["runs"];
    REQUIRE(last.size() == 2);
    w.wait(last[std::size_t{0}]["id"].str());
    CHECK_EQ(w.exec->seen().back().role, std::string("user"));
    // ... not for a disabled one (the time is still consumed: next_run moves on).
    (void)db.execute("UPDATE users SET disabled=1 WHERE id='bob'");
    (void)db.execute("UPDATE runs_schedules SET next_run=? WHERE id=?", {db::Value(now - 5), db::Value(sid)});
    const auto before = w.exec->seen().size();
    CHECK_EQ(tick_schedules(*w.mgr(), w.svc(), now), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK_EQ(w.exec->seen().size(), before);
    auto nr = db.one("SELECT next_run FROM runs_schedules WHERE id=?", {db::Value(sid)});
    CHECK((*nr)->double_or("next_run", 0) > now);
    // A deleted account: same.
    (void)db.execute("DELETE FROM users WHERE id='bob'");
    (void)db.execute("UPDATE runs_schedules SET next_run=? WHERE id=?", {db::Value(now - 5), db::Value(sid)});
    CHECK_EQ(tick_schedules(*w.mgr(), w.svc(), now), 0);
}

TEST(runs_account_off_listener_fails_queued_and_stops_running) {
    World w(true, {{"ASTRALA_RUNS_PER_USER", "1"}});
    const std::string a = w.start("block me", "bob"), b = w.start("hello", "bob");
    w.wait(a, "running");
    (void)w.svc().db().execute("UPDATE users SET disabled=1 WHERE id='bob'");
    w.auth->account_off("bob");
    const Json ra = w.wait(a), rb = w.wait(b);
    CHECK_EQ(ra["status"].str(), std::string("failed"));
    CHECK_EQ(ra["error"].str(), std::string(kOwnerGone));
    CHECK_EQ(rb["status"].str(), std::string("failed"));
    CHECK_EQ(rb["error"].str(), std::string(kOwnerGone));
    // A queued run whose owner was disabled without the listener (e.g. directly in the database) fails at start.
    (void)w.svc().db().execute("UPDATE users SET disabled=0 WHERE id='bob'");
    auto rid = w.mgr()->start("bob", Json::object({{"prompt", "x"}, {"mode", "ask"}}), StartOptions{});
    REQUIRE(rid.has_value());
    (void)w.svc().db().execute("UPDATE users SET disabled=1 WHERE id='bob'");
    const Json rc = w.wait(*rid);
    CHECK(rc["status"].str() == "failed" || rc["status"].str() == "done");   // raced with the start; either is a consistent end
}

TEST(runs_licence_gate_refuses_at_start) {
    World w;
    std::atomic<int> asked{0};
    w.svc().add_before_start([&asked](std::string_view kind, const Json& info) -> std::optional<app::Refusal> {
        if (kind != "run") return std::nullopt;
        ++asked;
        if (info["user"] == Json("bob")) return app::Refusal{403, "This licence does not allow background runs."};
        return std::nullopt;
    });
    const std::string a = w.start("hello", "alice"), b = w.start("hello", "bob");
    CHECK_EQ(w.wait(a)["status"].str(), std::string("done"));
    const Json rb = w.wait(b);
    CHECK_EQ(rb["status"].str(), std::string("failed"));
    CHECK_EQ(rb["error"].str(), std::string("This licence does not allow background runs."));
    CHECK(asked.load() >= 2);
    for (const auto& s : w.exec->seen()) CHECK(s.user != "bob");   // never reached the agent
}

TEST(runs_per_account_limits) {
    World w(true, {{"ASTRALA_RUNS_MAX_SCHEDULES", "2"}, {"ASTRALA_RUNS_MAX_QUEUED", "2"}, {"ASTRALA_RUNS_PER_USER", "1"}});
    auto mk = [&](std::string_view sched) {
        return w.post("/api/runs/schedules", Json::object({{"name", "n"}, {"prompt", "p"}, {"schedule", std::string(sched)}, {"tz", "UTC"}}));
    };
    auto tight = mk("every 1 minute");
    CHECK_EQ(tight.status, 400);
    CHECK_EQ(tight.jstr("detail"), std::string("Runs must be at least 5 minute(s) apart (300 s)."));
    CHECK_EQ(mk("every day at 09:00").status, 200);
    CHECK_EQ(mk("every day at 10:00").status, 200);
    auto third = mk("every day at 11:00");
    CHECK_EQ(third.status, 429);
    CHECK_EQ(third.jstr("detail"), std::string("You can have at most 2 schedules."));
    w.start("block 1");
    w.start("q1");
    w.start("q2");
    auto over = w.post("/api/runs", Json::object({{"prompt", "q3"}}));
    CHECK_EQ(over.status, 429);
    CHECK_EQ(over.jstr("detail"), std::string("You already have 2 runs waiting. Let some finish first (limit 2)."));
    CHECK_EQ(w.post("/api/runs", Json::object({{"prompt", "fine"}}), "bob").status, 200);   // per account
    auto lim = w.get("/api/runs/limits").json();
    CHECK_EQ(lim["max_schedules"].int_or(0), 2);
    CHECK_EQ(lim["per_user"].int_or(0), 1);
    w.exec->release();
}

TEST(runs_api_key_rules) {
    World w;
    const double now = w.svc().clock().now();
    Json surfaces = Json::array();
    surfaces.push_back("runs");
    w.auth->add_key(Json::object({{"id", "k1"}, {"user_id", "alice"}, {"surfaces", surfaces}, {"tokens_day", 0}}));
    w.auth->add_key(Json::object({{"id", "k2"}, {"user_id", "alice"}, {"surfaces", Json::array()}}));
    w.auth->add_key(Json::object({{"id", "k3"}, {"user_id", "alice"}, {"surfaces", surfaces}, {"expires", now - 1}}));
    auto ok = w.post("/api/runs", Json::object({{"prompt", "via key"}}), "alice", "X-Key: k1\r\n");
    REQUIRE(ok.status == 200);
    w.wait(ok.jstr("id"));
    CHECK(w.exec->seen().back().policy["ssrf_guard"].truthy());   // key runs are unattended
    // A key without the "runs" surface is already refused by the core's key gate (server._key_allowed), as in Python.
    CHECK_EQ(w.post("/api/runs", Json::object({{"prompt", "x"}}), "alice", "X-Key: k2\r\n").status, 403);
    CHECK_EQ(key_problem(Json::object({{"id", "k2"}, {"surfaces", Json::array()}}), now).value_or(""), std::string("This API key may not start runs."));
    auto expired = w.post("/api/runs", Json::object({{"prompt", "x"}}), "alice", "X-Key: k3\r\n");
    CHECK_EQ(expired.status, 401);
    auto cwd = w.post("/api/runs", Json::object({{"prompt", "x"}, {"cwd", "/tmp"}}), "alice", "X-Key: k1\r\n");
    CHECK_EQ(cwd.status, 403);
    CHECK_EQ(cwd.jstr("detail"), std::string("A run started with an API key cannot set a working directory. Start it in the app."));
    // The tokens are booked on the key.
    auto booked = w.svc().db().one("SELECT COUNT(*) n FROM api_requests WHERE key_id='k1' AND surface='runs'");
    CHECK_EQ((*booked)->int_or("n", 0), 1);
}

// One ThreadSanitizer-friendly stress of the scheduler: concurrent creates, cancels and schedule fires.
TEST(runs_scheduler_concurrent_creates_cancels_and_fires) {
    World w(false, {{"ASTRALA_RUNS_PER_USER", "3"}, {"ASTRALA_RUNS_GLOBAL", "3"}, {"ASTRALA_RUNS_MIN_INTERVAL", "1"}});
    auto m = w.mgr();
    auto sc = w.post("/api/runs/schedules", Json::object({{"name", "s"}, {"prompt", "tick"}, {"schedule", "every 1 hour"}, {"tz", "UTC"}}));
    REQUIRE(sc.status == 200);
    const std::string sid = sc.jstr("id");
    std::vector<std::string> ids;
    std::mutex ids_mu;
    std::atomic<bool> stop{false};
    std::vector<std::jthread> threads;
    for (int t = 0; t < 3; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937 rng(static_cast<unsigned>(17 + t));
            for (int i = 0; i < 15; ++i) {
                auto rid = m->start("owner", Json::object({{"prompt", std::format("p{}-{}", t, i)}, {"mode", "ask"}}), StartOptions{});
                if (!rid) continue;
                {
                    std::lock_guard lock(ids_mu);
                    ids.push_back(*rid);
                }
                if (rng() % 3 == 0) (void)m->cancel(*rid);
            }
        });
    }
    threads.emplace_back([&] {
        while (!stop) {
            (void)w.svc().db().execute("UPDATE runs_schedules SET next_run=? WHERE id=?", {db::Value(w.svc().clock().now() - 1), db::Value(sid)});
            (void)tick_schedules(*m, w.svc(), w.svc().clock().now());
            (void)m->pending_for(std::nullopt);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    for (std::size_t i = 0; i + 1 < threads.size(); ++i) threads[i].join();
    stop = true;
    threads.back().join();
    for (const auto& id : ids) {
        const auto s = w.wait(id, {}, 20000)["status"].str();
        CHECK(s == "done" || s == "cancelled");
    }
    // Nothing ran twice.
    std::set<std::string> sessions;
    for (const auto& s : w.exec->seen()) CHECK(sessions.insert(s.session).second);
    // The schedule never overlapped with itself.
    auto hist = w.svc().db().query("SELECT status FROM runs_runs WHERE schedule_id=? AND status IN ('queued','running','waiting')", {db::Value(sid)});
    CHECK(hist && hist->size() <= 1);
}

TEST(runs_hostile_ids_and_inputs) {
    World w;
    for (std::string_view id : {"..%2F..%2Fetc", "%00", "x' OR 1=1 --", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"}) {
        // 404 from the route, or 400 from the HTTP layer for a target it refuses (NUL, spaces): never 200 or 500.
        const int a = w.get(std::format("/api/runs/{}", id)).status, b = w.get(std::format("/api/runs/batches/{}", id)).status;
        CHECK(a == 404 || a == 400);
        CHECK(b == 404 || b == 400);
    }
    CHECK_EQ(w.post("/api/runs", Json::object({{"prompt", ""}})).jstr("detail"), std::string("A prompt is required."));
    CHECK_EQ(w.post("/api/runs", Json::object({{"prompt", "x"}, {"mode", "yolo"}})).jstr("detail"), std::string("mode must be plan, ask or auto."));
    CHECK_EQ(w.post("/api/runs", Json::object({{"prompt", "x"}, {"cwd", "/definitely/not/here"}})).status, 403);   // not an admin
    CHECK_EQ(w.post("/api/runs", Json::object({{"prompt", "x"}, {"cwd", "/definitely/not/here"}}), "root").jstr("detail"),
             std::string("The working directory does not exist: /definitely/not/here"));
    auto pre = w.post("/api/runs/schedules", Json::object({{"name", "n"}, {"prompt", "p"}, {"schedule", "every day at 09:00"}, {"tz", "UTC"},
                                                          {"preapproved", [] { Json a = Json::array(); a.push_back("run_command"); return a; }()}}));
    CHECK_EQ(pre.status, 403);
    CHECK_EQ(pre.jstr("detail"), std::string("Only an administrator can pre-approve tools that act on the server: run_command"));
    CHECK_EQ(w.post("/api/runs/schedules/preview", Json::object({{"schedule", "every day at 09:00"}, {"tz", "Mars/Olympus"}})).jstr("detail"),
             std::string("Unknown time zone: Mars/Olympus"));
    auto prev = w.post("/api/runs/schedules/preview", Json::object({{"schedule", "every 1 minute"}, {"tz", "UTC"}})).json();
    CHECK_EQ(prev["next"].size(), 5u);
    CHECK(prev["too_frequent"].truthy());
}

// Data written by the Python server (tests/feat_runs/fixtures/python_runs.db, made by astrala/runs.py RunManager and
// next_run): the C++ manager recovers it as Python does, reads its events and agrees on every schedule's next time.
TEST(runs_reads_a_python_data_folder) {
    World w(false);
    auto& db = w.svc().db();
    REQUIRE(db.execute("ATTACH DATABASE ? AS py", {db::Value(std::string(ASTRALA_RUNS_FIXTURES) + "/python_runs.db")}).has_value());
    for (std::string_view t : {"runs_runs", "runs_events", "runs_schedules"})
        REQUIRE(db.execute(std::format("INSERT INTO main.{0} SELECT * FROM py.{0}", t)).has_value());
    REQUIRE(db.execute("DETACH DATABASE py").has_value());
    (void)db.execute("UPDATE runs_runs SET user_id='owner'");   // local mode: the owner reads them
    const std::string done = "f7efa3dea1e442aeb93714b0ec042755";
    auto ev = w.get("/api/runs/" + done + "/events").body;
    CHECK(ev.find("\"text\": \"héllo «py»\"") != std::string::npos);
    CHECK(ev.ends_with("data: {\"type\": \"end\", \"status\": \"done\"}\n\n"));
    auto full = w.get("/api/runs/" + done).json();
    CHECK_EQ(full["result"].str(), std::string("héllo «py»"));
    CHECK_EQ(full["spec"]["prompt"].str(), std::string("Ünïcode prompt"));
    RunManager m(w.svc(), w.exec, Limits::from_env());
    CHECK_EQ(m.recover()["interrupted"].int_or(0), 1);
    CHECK_EQ(w.row(std::string(32, 'd'))["error"].str(), std::string(kInterrupted));
    const double created = 1796847304.042027;
    for (const char* sid : {"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "cccccccccccccccccccccccccccccccc"}) {
        auto r = db.one("SELECT schedule, tz, next_run FROM runs_schedules WHERE id=?", {db::Value(std::string(sid))});
        REQUIRE(r && *r);
        auto parsed = parse_schedule((*r)->text_or("schedule", ""));
        REQUIRE(parsed.has_value());
        const bool interval = parsed->kind == Schedule::Kind::interval;
        auto n = next_run(*parsed, created, std::string((*r)->text_or("tz", "")), interval ? std::optional<double>(created) : std::nullopt);
        REQUIRE(n.has_value() && n->has_value());
        CHECK_EQ(**n, (*r)->double_or("next_run", 0));
    }
}

// ------------------------------------------------------------------ live event stream, RunsApi, principal via
namespace {

// A plain HTTP/1.1 client that reads a streamed answer as it arrives (TestApp's helpers wait for the whole body).
class StreamClient {
public:
    StreamClient(std::uint16_t port, std::string_view target, std::string_view head_extra, bool read_nothing = false) {
        fd_ = tsock::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) return;
        if (read_nothing) {   // a tiny receive buffer: the server's writes back up quickly
            int small = 4096;
            (void)tsock::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
        }
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (tsock::connect(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
            close();
            return;
        }
        const std::string req = std::format("GET {} HTTP/1.1\r\nHost: 127.0.0.1\r\n{}Connection: close\r\n\r\n", target, head_extra);
        if (tsock::send(fd_, req.data(), req.size(), 0) != static_cast<tsock::ssize_type>(req.size())) close();
    }
    ~StreamClient() { close(); }
    StreamClient(const StreamClient&) = delete;
    StreamClient& operator=(const StreamClient&) = delete;
    void close() {
        if (fd_ >= 0) tsock::close(fd_);
        fd_ = -1;
    }
    // Reads until `pred(body)` holds, the peer closes, or `ms` pass. The body is de-chunked.
    bool read_until(const std::function<bool(const std::string&)>& pred, int ms = 10000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (fd_ >= 0 && std::chrono::steady_clock::now() < end) {
            if (pred(body())) return true;
            tsock::PollFd p{fd_, POLLIN, 0};
            if (tsock::poll(&p, 1, 50) <= 0) continue;
            char buf[8192];
            const auto n = tsock::recv(fd_, buf, sizeof buf, 0);
            if (n <= 0) {
                close();
                break;
            }
            raw_.append(buf, static_cast<std::size_t>(n));
        }
        return pred(body());
    }
    [[nodiscard]] int status() const {
        return raw_.size() > 12 && raw_.starts_with("HTTP/1.1 ") ? std::atoi(raw_.substr(9, 3).c_str()) : 0;
    }
    // The body so far (chunked transfer decoded when used).
    [[nodiscard]] std::string body() const {
        const auto h = raw_.find("\r\n\r\n");
        if (h == std::string::npos) return {};
        std::string rest = raw_.substr(h + 4);
        if (raw_.substr(0, h).find("chunked") == std::string::npos) return rest;
        std::string out;
        std::size_t i = 0;
        while (i < rest.size()) {
            const auto eol = rest.find("\r\n", i);
            if (eol == std::string::npos) break;
            const auto len = std::strtoul(rest.substr(i, eol - i).c_str(), nullptr, 16);
            if (len == 0 || eol + 2 + len > rest.size()) {
                if (len != 0) out += rest.substr(eol + 2);   // partial chunk: what has arrived
                break;
            }
            out += rest.substr(eol + 2, len);
            i = eol + 2 + len + 2;
        }
        return out;
    }
    // The "id:" of every complete frame that has one (in order).
    [[nodiscard]] std::vector<std::int64_t> ids() const {
        std::vector<std::int64_t> out;
        const std::string b = body();
        std::size_t i = 0;
        while (true) {
            const auto end = b.find("\n\n", i);
            if (end == std::string::npos) break;
            const std::string frame = b.substr(i, end - i);
            i = end + 2;
            if (frame.starts_with("id: ")) out.push_back(std::atoll(frame.substr(4).c_str()));
        }
        return out;
    }
    // The JSON of every complete "data: " frame so far.
    [[nodiscard]] std::vector<Json> frames() const {
        std::vector<Json> out;
        const std::string b = body();
        std::size_t i = 0;
        while (true) {
            const auto end = b.find("\n\n", i);
            if (end == std::string::npos) break;
            const std::string frame = b.substr(i, end - i);
            i = end + 2;
            for (const auto& line : text::split(frame, "\n")) {
                if (line.starts_with("data: ")) {
                    if (auto j = Json::parse(line.substr(6))) out.push_back(*j);
                }
            }
        }
        return out;
    }

private:
    int fd_ = -1;
    std::string raw_;
};

bool has_end(const std::vector<Json>& f) { return !f.empty() && f.back()["type"] == Json("end"); }
bool has_text(const std::vector<Json>& f, std::string_view t) {
    return std::ranges::any_of(f, [&](const Json& e) { return e["type"] == Json("text") && e["text"].str() == t; });
}

struct LiveWorld : World {
    explicit LiveWorld(bool server = true) : World(server) {}
    FakeExecutor& fx() { return *exec; }
};

}   // namespace

TEST(runs_events_stream_live_frame_before_the_run_ends) {
    LiveWorld w;
    const std::string rid = w.start("steps");
    w.wait(rid, "running");
    StreamClient sc(w.app->port(), std::format("/api/runs/{}/events", rid), World::as("alice"));
    w.fx().step();
    CHECK(sc.read_until([](const std::string& b) { return b.find("\"s0\"") != std::string::npos; }));
    CHECK_EQ(sc.status(), 200);
    CHECK(has_text(sc.frames(), "s0"));
    CHECK_EQ(w.row(rid)["status"].str(), std::string("running"));   // the frame came before the run ended
    CHECK(!has_end(sc.frames()));
    w.fx().step();
    CHECK(sc.read_until([](const std::string& b) { return b.find("\"s1\"") != std::string::npos; }));
    w.fx().release();
    CHECK(sc.read_until([](const std::string& b) { return b.find("\"end\"") != std::string::npos; }));
    const auto f = sc.frames();
    REQUIRE(has_end(f));
    CHECK_EQ(f.back()["status"].str(), std::string("done"));
    // Every stored event exactly once, in order, then the end frame.
    const auto stored = w.mgr()->events_after(rid, 0);
    REQUIRE(f.size() == stored.size() + 1);
    for (std::size_t i = 0; i < stored.size(); ++i) CHECK(f[i] == stored[i].second);
}

TEST(runs_events_stream_resume_after_a_disconnect_misses_and_repeats_nothing) {
    LiveWorld w;
    const std::string rid = w.start("steps");
    w.wait(rid, "running");
    std::vector<Json> got;
    std::int64_t last_id = 0;
    {
        StreamClient a(w.app->port(), std::format("/api/runs/{}/events", rid), World::as("alice"));
        w.fx().step();
        w.fx().step();
        CHECK(a.read_until([](const std::string& b) { return b.find("\"s1\"") != std::string::npos; }));
        got = a.frames();
        const auto ids = a.ids();
        REQUIRE(ids.size() == got.size());
        for (std::size_t i = 0; i < ids.size(); ++i) CHECK_EQ(ids[i], static_cast<std::int64_t>(i + 1));   // seq = SSE id
        last_id = ids.back();
    }   // the client goes away mid-run
    for (int i = 0; i < 50 && w.mgr()->watchers(rid) != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(w.mgr()->watchers(rid), std::size_t{0});   // the dropped watcher let go of the run
    w.fx().step();   // happens while nobody watches
    w.wait(rid, "running");
    // Resume from the last "id:" received, as EventSource and astrala-cli do.
    REQUIRE(!got.empty());
    const std::int64_t last = last_id;
    StreamClient b(w.app->port(), std::format("/api/runs/{}/events", rid), World::as("alice") + std::format("Last-Event-ID: {}\r\n", last));
    w.fx().step();
    CHECK(b.read_until([](const std::string& x) { return x.find("\"s3\"") != std::string::npos; }));
    w.fx().release();
    CHECK(b.read_until([](const std::string& x) { return x.find("\"end\"") != std::string::npos; }));
    auto tail = b.frames();
    REQUIRE(has_end(tail));
    const auto tail_ids = b.ids();
    REQUIRE(!tail_ids.empty());
    CHECK_EQ(tail_ids.front(), last + 1);   // nothing repeated, nothing skipped
    for (std::size_t i = 1; i < tail_ids.size(); ++i) CHECK_EQ(tail_ids[i], tail_ids[i - 1] + 1);
    tail.pop_back();
    got.insert(got.end(), tail.begin(), tail.end());
    const auto stored = w.mgr()->events_after(rid, 0);
    REQUIRE(got.size() == stored.size());
    for (std::size_t i = 0; i < stored.size(); ++i) CHECK(got[i] == stored[i].second);
    CHECK(has_text(got, "s0") && has_text(got, "s1") && has_text(got, "s2") && has_text(got, "s3"));
    // ?after= gives the same tail.
    StreamClient again(w.app->port(), std::format("/api/runs/{}/events?after={}", rid, last), World::as("alice"));
    CHECK(again.read_until([](const std::string& x) { return x.find("\"end\"") != std::string::npos; }));
    auto tail2 = again.frames();
    CHECK_EQ(tail2.size(), stored.size() - static_cast<std::size_t>(last) + 1);
}

TEST(runs_events_stream_other_account_gets_the_missing_404) {
    LiveWorld w;
    const std::string rid = w.start("steps");
    w.wait(rid, "running");
    auto theirs = w.get(std::format("/api/runs/{}/events", rid), "bob");
    auto missing = w.get(std::format("/api/runs/{}/events", std::string(32, 'e')), "bob");
    CHECK_EQ(theirs.status, 404);
    CHECK_EQ(missing.status, 404);
    CHECK_EQ(theirs.body, missing.body);
    CHECK_EQ(theirs.jstr("detail"), std::string("No such run"));
    CHECK_EQ(w.mgr()->watchers(rid), std::size_t{0});   // nothing was attached
    w.fx().release();
    w.wait(rid);
}

TEST(runs_events_stream_slow_watcher_cannot_stall_the_run_or_grow_memory) {
    LiveWorld w;
    // Manager level: a watcher that never reads keeps at most kWatchQueue items and is told it lagged.
    const std::string rid = w.start("steps");
    w.wait(rid, "running");
    auto m = w.mgr();
    auto idle = m->subscribe(rid);
    REQUIRE(idle != nullptr);
    w.fx().release();
    w.wait(rid);
    const std::string flood = w.start("flood");
    auto stuck = m->subscribe(flood);
    // HTTP level: a client that connects and never reads.
    StreamClient sc(w.app->port(), std::format("/api/runs/{}/events", flood), World::as("alice"), true);
    const auto t0 = std::chrono::steady_clock::now();
    const Json done = w.wait(flood, {}, 20000);
    CHECK_EQ(done["status"].str(), std::string("done"));   // the run finished although nobody read
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(15));
    if (stuck) {
        auto p = m->pull(stuck, std::chrono::milliseconds(0), {});
        CHECK(p.items.size() <= kWatchQueue);
        CHECK(p.lagged);
        CHECK(p.ended);
    }
    CHECK(m->row(flood)["status"] == Json("done"));
    CHECK(m->events_after(flood, 0, 100000).size() >= std::size_t{6000});   // every event stored
    sc.close();
    m->unsubscribe(rid, idle);
}

TEST(runs_api_for_other_packages) {
    World w;
    auto api = w.svc().find<RunsApi>();
    REQUIRE(api != nullptr);
    auto bad = api->start_api("nobody", Json::object({{"prompt", "x"}}));
    REQUIRE(!bad);
    CHECK_EQ(bad.error().status, 400);
    CHECK_EQ(bad.error().message, std::string("Unknown or disabled account."));
    auto empty = api->start_api("alice", Json::object());
    REQUIRE(!empty);
    CHECK_EQ(empty.error().message, std::string("A prompt is required."));
    (void)w.svc().db().execute("INSERT OR REPLACE INTO sessions (id, user_id, title, created, updated) VALUES ('s-bob', 'bob', 't', 0, 0)", {});
    auto chat2 = api->start_api("alice", Json::object({{"prompt", "x"}, {"session_id", "s-bob"}}));
    REQUIRE(!chat2);
    CHECK_EQ(chat2.error().status, 404);
    CHECK_EQ(chat2.error().message, std::string("No such chat"));
    auto id = api->start_api("alice", Json::object({{"prompt", "block"}, {"session_id", "s-alice"}, {"interactive", false}}));
    REQUIRE(id.has_value());
    w.wait(*id, "running");
    CHECK(api->session_busy("s-alice"));
    CHECK(!api->session_busy("s-other"));
    CHECK(!api->session_busy(""));
    CHECK_EQ(w.row(*id)["kind"].str(), std::string("api"));
    // The unattended policy applies (server mode, non-admin, not interactive).
    for (int i = 0; i < 500 && w.exec->seen().empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(!w.exec->seen().empty());
    CHECK(w.exec->seen().back().policy["ssrf_guard"].truthy());
    auto st = api->status("alice", *id);
    REQUIRE(st.has_value());
    CHECK_EQ((*st)["id"].str(), *id);
    auto theirs = api->status("bob", *id);
    auto none = api->status("bob", std::string(32, 'e'));
    REQUIRE(!theirs && !none);
    CHECK_EQ(theirs.error().status, 404);
    CHECK_EQ(theirs.error().message, none.error().message);
    auto c_bob = api->cancel("bob", *id);
    REQUIRE(!c_bob);
    CHECK_EQ(c_bob.error().status, 404);
    CHECK(w.row(*id)["status"] == Json("running"));
    auto c = api->cancel("alice", *id);
    REQUIRE(c.has_value());
    CHECK(*c);
    w.exec->release();
    CHECK_EQ(w.wait(*id)["status"].str(), std::string("cancelled"));
    CHECK(!api->session_busy("s-alice"));
    // A disabled account cannot have runs started for it.
    (void)w.svc().db().execute("UPDATE users SET disabled=1 WHERE id='alice'", {});
    auto off = api->start_api("alice", Json::object({{"prompt", "x"}}));
    REQUIRE(!off);
    CHECK_EQ(off.error().message, std::string("Unknown or disabled account."));
}

TEST(runs_principal_via_is_not_branched_on) {
    World w;
    // A run's principal is Via::run (Python via="run"), with no session and no key.
    auto p = principal_for(w.svc(), "alice");
    REQUIRE(p.has_value());
    CHECK(p->via == app::Via::run);
    CHECK_EQ(std::string(app::via_name(p->via)), std::string("run"));
    CHECK(p->session_hash.empty() && !p->key.has_value());
    // The policy checks a run meets give the answer a signed-in session of the same account gets.
    for (auto role : {app::Role::user, app::Role::builder, app::Role::admin}) {
        app::Principal a = *p, b = *p;
        a.role = b.role = role;
        b.via = app::Via::session;
        const auto pa = app::tool_policy(w.svc().config(), &a), pb = app::tool_policy(w.svc().config(), &b);
        CHECK(pa.all == pb.all && pa.names == pb.names && pa.mcp == pb.mcp && pa.auto_mode == pb.auto_mode &&
              pa.author_code == pb.author_code && pa.custom == pb.custom && pa.ssrf_guard == pb.ssrf_guard &&
              pa.no_approval == pb.no_approval);
        const Json agent = Json::object({{"owner_id", "carol"}, {"visibility", "private"}});
        CHECK_EQ(app::can_view_agent(agent, a), app::can_view_agent(agent, b));
    }
    // Every comparison of `via` in the core, feat_auth and feat_agent (core.md item 31 table). A new one fails this
    // test until it is reviewed for runs.
    const std::vector<std::pair<std::string, std::string>> allowed = {
        {"src/app/pipeline.cpp", "principal->via == Via::run"},                      // a request never carries a run
        {"src/app/pipeline.cpp", "principal->via == Via::api_key"},                  // server._key_allowed
        {"src/app/services.cpp", "{\"via\", std::string(via_name(p.via))}"},        // /api/me text
        {"src/feat_auth/service.cpp", "principal.via != app::Via::session || principal.session_hash.empty()"},   // csrf_of
        {"src/feat_auth/service.cpp", "if (principal.via == app::Via::run) return fail(\"forbidden\""},          // CSRF: runs refused
        {"src/feat_auth/service.cpp", "if (principal.via != app::Via::session) return {};"},                    // CSRF exempt
        {"src/feat_auth/service.cpp", "principal.via == app::Via::session ? csrf_of(principal)"},              // /api/me
        {"src/feat_auth/service.cpp", "{\"via\", Json(via_text(principal.via))}"},                              // /api/me
        {"src/feat_auth/service.cpp", "{\"csrf\", principal.via == app::Via::session"},                         // /api/me
        {"src/feat_auth/routes.cpp", "if (session && p->via != app::Via::session)"},                           // session-only
        {"src/feat_auth/routes.cpp", "if (p.via != app::Via::session && p.via != app::Via::local)"},           // reauthenticate
        {"src/feat_auth/routes.cpp", "if (p != nullptr && p->via == app::Via::run)"},                          // sign-out refused
        {"src/feat_auth/routes.cpp", "if (p != nullptr && p->via == app::Via::session)"},                      // sign-out
        {"src/feat_agent/loop.cpp", "{\"via\", static_cast<std::int64_t>(p.via)}"},                            // copy
        {"src/app/dispatch.cpp", "if (as.via == Via::web_key)"},                                               // item 32
        {"src/app/dispatch.cpp", "if (as.via == Via::run && method != \"GET\")"},                              // runs only read
        {"src/app/dispatch.cpp", "->via != as.via) return fail("},                                            // re-check
        // item 34: the API-key opt-in for management tools. Both only ever apply to an API key, never to a run.
        {"src/app/dispatch.cpp", "if (options.key_may_use_app_routes && (*fresh)->via == Via::api_key && has_body &&"},
        {"src/app/dispatch.cpp", "const bool key_app_routes = options.key_may_use_app_routes && (*fresh)->via == Via::api_key;"},
        // AuthCore::refresh (item 32: the principal as it stands NOW for an in-process call): a run is refreshed
        // from the account (current role, not disabled) like a session, without the session-row check.
        {"src/feat_auth/service.cpp", "if (principal.via == app::Via::api_key) {"},
        {"src/feat_auth/service.cpp", "principal.via != app::Via::local && principal.via != app::Via::run && principal.via != app::Via::api_key"},
        {"src/feat_auth/service.cpp", "principal.via != app::Via::session && principal.via != app::Via::run && principal.via != app::Via::api_key"},
        {"src/feat_auth/service.cpp", "    if (principal.via == app::Via::session) {"},
    };
    const std::string root = std::string(ASTRALA_APP_ROOT) + "/cpp/";
    auto re = textlib::Regex::compile(R"((\.|->)via\b)", {});
    REQUIRE(re.has_value());
    std::size_t seen = 0;
    for (const char* dir : {"src/app", "src/feat_auth", "src/feat_agent"}) {
        std::error_code ec;
        for (const auto& e : std::filesystem::recursive_directory_iterator(root + dir, ec)) {
            const auto ext = e.path().extension();
            if (ext != ".cpp" && ext != ".hpp") continue;
            auto text = fs::read_file(e.path());
            if (!text) continue;
            const std::string rel = std::filesystem::relative(e.path(), root).generic_string();
            for (const auto& line : text::split(*text, "\n")) {
                auto hit = re->search(line);
                if (!hit || !*hit) continue;
                const std::string l(line);
                if (l.find("==") == std::string::npos && l.find("!=") == std::string::npos && l.find("{\"via\"") == std::string::npos)
                    continue;   // an assignment or a copy (who the principal is), not a branch
                if (l.find_first_not_of(" ") != std::string::npos && l.substr(l.find_first_not_of(" ")).starts_with("//")) continue;
                const bool ok = std::ranges::any_of(allowed, [&](const auto& a) { return a.first == rel && l.find(a.second) != std::string::npos; });
                if (!ok) std::fprintf(stderr, "unreviewed use of via: %s: %s\n", rel.c_str(), l.c_str());
                CHECK(ok);
                ++seen;
            }
        }
    }
    CHECK(seen >= 8);
}

TEST(runs_api_schedules_for_other_packages) {
    World w;
    auto api = w.svc().find<RunsApi>();
    REQUIRE(api != nullptr);
    const Json body = Json::object({{"name", "nightly"}, {"prompt", "block until released"}, {"schedule", "every 1 hour"}, {"tz", "UTC"}});
    auto noname = api->schedule_create("alice", Json::object({{"prompt", "x"}, {"schedule", "every 1 hour"}}));
    REQUIRE(!noname);
    CHECK_EQ(noname.error().status, 400);
    CHECK_EQ(noname.error().message, std::string("Give the schedule a name."));
    Json pre = body;
    Json names = Json::array();
    names.push_back("run_command");
    pre.set("preapproved", std::move(names));
    auto host = api->schedule_create("alice", pre);
    REQUIRE(!host);
    CHECK_EQ(host.error().status, 403);
    CHECK(host.error().message.starts_with("Only an administrator can pre-approve tools that act on the server"));
    auto gone = api->schedule_create("nobody", body);
    REQUIRE(!gone);
    CHECK_EQ(gone.error().message, std::string("Unknown or disabled account."));
    auto made = api->schedule_create("alice", body);
    REQUIRE(made.has_value());
    const std::string sid = (*made)["id"].str();
    CHECK_EQ((*made)["name"].str(), std::string("nightly"));
    // The same row the route shows.
    auto via_route = w.get("/api/runs/schedules");
    CHECK_EQ(python_json_dumps(via_route.json()["schedules"][std::size_t{0}]), python_json_dumps(*made));
    auto mine = api->schedule_list("alice");
    REQUIRE(mine.has_value());
    CHECK_EQ((*mine)["schedules"].items().size(), std::size_t{1});
    auto theirs = api->schedule_list("bob");
    REQUIRE(theirs.has_value());
    CHECK((*theirs)["schedules"].items().empty());
    // Another account's schedule answers like a missing one.
    const std::string missing(32, 'f');
    for (const auto& id : {sid, missing}) {
        auto u = api->schedule_update("bob", id, Json::object({{"name", "x"}}));
        auto d = api->schedule_delete("bob", id);
        auto r = api->schedule_run("bob", id);
        REQUIRE(!u && !d && !r);
        CHECK_EQ(u.error().status, 404);
        CHECK_EQ(u.error().message, std::string("No such schedule"));
        CHECK_EQ(d.error().message, std::string("No such schedule"));
        CHECK_EQ(r.error().message, std::string("No such schedule"));
    }
    auto renamed = api->schedule_update("alice", sid, Json::object({{"name", "renamed"}}));
    REQUIRE(renamed.has_value());
    CHECK_EQ((*renamed)["name"].str(), std::string("renamed"));
    auto bad = api->schedule_update("alice", sid, Json::object({{"tz", "Mars/Base"}}));
    REQUIRE(!bad);
    CHECK_EQ(bad.error().message, std::string("Unknown time zone: Mars/Base"));
    // Run now: kind "schedule", never interactive: the unattended policy applies (server mode, non-admin).
    auto rid = api->schedule_run("alice", sid);
    REQUIRE(rid.has_value());
    w.wait(*rid, "running");
    CHECK_EQ(w.row(*rid)["kind"].str(), std::string("schedule"));
    for (int i = 0; i < 500 && w.exec->seen().empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(!w.exec->seen().empty());   // "running" is set just before the executor starts
    CHECK(w.exec->seen().back().policy["ssrf_guard"].truthy());
    auto again = api->schedule_run("alice", sid);
    REQUIRE(!again);
    CHECK_EQ(again.error().status, 409);
    CHECK_EQ(again.error().message, std::string("The previous run of this schedule is still in progress."));
    w.exec->release();
    w.wait(*rid);
    REQUIRE(api->schedule_delete("alice", sid).has_value());
    CHECK((*api->schedule_list("alice"))["schedules"].items().empty());
    CHECK(!api->schedule_delete("alice", sid).has_value());
}

// Via::run (core item 31): a run's principal never passes an HTTP check, a resumed run keeps Via::run, and a request
// that somehow carries a run principal cannot create, change or delete a schedule (it is dropped: 401).
TEST(runs_via_run_consequences) {
    World w;
    auto& db = w.svc().db();
    const std::string spec = python_json_dumps(Json::object({{"prompt", "resumed"}, {"mode", "ask"}}));
    REQUIRE(db.execute("INSERT INTO runs_runs (id, user_id, kind, title, status, created, spec) VALUES (?,?,?,?,?,?,?)",
                       {db::Value(std::string("bbbb3333")), db::Value(std::string("alice")), db::Value(std::string("run")),
                        db::Value(std::string("t")), db::Value(std::string("queued")), db::Value(1.0), db::Value(spec)}));
    RunManager m(w.svc(), w.exec, Limits::from_env());
    CHECK_EQ(m.recover()["requeued"].int_or(0), 1);
    m.begin();
    CHECK_EQ(w.wait("bbbb3333")["status"].str(), std::string("done"));
    m.close();
    bool found = false;
    for (const auto& s : w.exec->seen()) {
        if (s.prompt != "resumed") continue;
        found = true;
        CHECK(s.via == app::Via::run);   // rebuilt from the owner's account at start, not from anything stored
    }
    CHECK(found);
    // HTTP: the pipeline drops a run principal, so every schedule change is refused before the route.
    auto made = w.post("/api/runs/schedules", Json::object({{"name", "n"}, {"prompt", "p"}, {"schedule", "every 1 hour"}, {"tz", "UTC"}}));
    REQUIRE(made.status == 200);
    const std::string sid = made.jstr("id");
    const std::string run = "X-Run: 1\r\n";
    CHECK_EQ(w.post("/api/runs/schedules", Json::object({{"name", "x"}, {"prompt", "p"}, {"schedule", "every 1 hour"}}), "alice", run).status, 401);
    CHECK_EQ(w.app->put("/api/runs/schedules/" + sid, python_json_dumps(Json::object({{"name", "x"}})), World::as("alice") + run).status, 401);
    CHECK_EQ(w.app->del("/api/runs/schedules/" + sid, World::as("alice") + run).status, 401);
    CHECK_EQ(w.post("/api/runs", Json::object({{"prompt", "x"}}), "alice", run).status, 401);
    auto list = w.get("/api/runs/schedules");
    REQUIRE(list.json()["schedules"].items().size() == 1);
    CHECK_EQ(list.json()["schedules"][std::size_t{0}]["name"].str(), std::string("n"));
}
