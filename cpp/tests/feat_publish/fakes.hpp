// Test doubles for the publish tests: an in-memory Studio (WP-06 stand-in) and a scripted PubRunner that records
// what it was asked to run and writes the conversation the way the agent loop does (db.put_session columns).
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <span>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_publish/publish.hpp"
#include "support.hpp"

astrala::app::FeatureSet astrala_features_publish();

namespace pubtest {

using namespace astrala;

class FakeStudio final : public app::Studio {
public:
    Result<Json> get(std::string_view id) const override {
        std::lock_guard lock(mu_);
        auto it = agents_.find(std::string(id));
        if (it == agents_.end()) return fail("not_found", "No such agent", 404);
        return it->second;
    }
    Result<Json> list(const app::Principal&) const override {
        std::lock_guard lock(mu_);
        Json out = Json::array();
        for (const auto& [_, a] : agents_) out.push_back(a);
        return out;
    }
    Result<Json> save(const app::Principal& editor, Json agent) override {
        std::lock_guard lock(mu_);
        const std::string id = agent["id"].str();
        auto it = agents_.find(id);
        agent.set("owner_id", it != agents_.end() ? it->second["owner_id"] : Json(editor.id));
        agents_[id] = agent;
        return agent;
    }
    Status remove(const app::Principal&, std::string_view id) override {
        std::vector<std::function<void(std::string_view)>> cbs;
        {
            std::lock_guard lock(mu_);
            agents_.erase(std::string(id));
            cbs = deleted_;
        }
        for (auto& cb : cbs) cb(id);
        return {};
    }
    Json match_topic(const Json&, std::string_view) const override { return Json(); }
    void on_deleted(std::function<void(std::string_view)> cb) override {
        std::lock_guard lock(mu_);
        deleted_.push_back(std::move(cb));
    }
    void put(Json agent) {
        std::lock_guard lock(mu_);
        agents_[agent["id"].str()] = std::move(agent);
    }

private:
    mutable std::mutex mu_;
    std::map<std::string, Json> agents_;
    std::vector<std::function<void(std::string_view)>> deleted_;
};

class ListQueue final : public app::EventQueue {
public:
    bool push(app::Event e) override {
        std::lock_guard lock(mu_);
        if (closed_) return false;
        q_.push_back(std::move(e));
        cv_.notify_all();
        return true;
    }
    std::optional<app::Event> pop(std::chrono::milliseconds wait, std::stop_token stop) override {
        std::unique_lock lock(mu_);
        cv_.wait_for(lock, stop, wait, [this] { return closed_ || !q_.empty(); });
        if (q_.empty()) return std::nullopt;
        auto e = std::move(q_.front());
        q_.pop_front();
        return e;
    }
    void close() noexcept override {
        std::lock_guard lock(mu_);
        closed_ = true;
        cv_.notify_all();
    }

private:
    std::mutex mu_;
    std::condition_variable_any cv_;
    std::deque<app::Event> q_;
    bool closed_ = false;
};

class ListRun final : public app::RunHandle {
public:
    ListRun(std::string id, std::shared_ptr<std::atomic<int>> stops) : id_(std::move(id)), stops_(std::move(stops)) {}
    const std::string& request_id() const noexcept override { return id_; }
    app::EventQueue& events() noexcept override { return q_; }
    void request_stop() noexcept override {
        if (stops_) stops_->fetch_add(1);
        q_.close();
    }

private:
    std::string id_;
    std::shared_ptr<std::atomic<int>> stops_;
    ListQueue q_;
};

struct Call {
    std::string owner;
    Json body, snapshot, policy, channel;
};

class FakeRunner final : public feat_publish::PubRunner {
public:
    std::expected<std::unique_ptr<app::RunHandle>, app::HttpError> start(app::Services& svc, const app::Principal& owner, Json body,
                                                                        Json snapshot, Json policy, Json channel) override {
        {
            std::lock_guard lock(mu_);
            calls.push_back(Call{owner.id, body, snapshot, policy, channel});
        }
        // What the agent loop stores (db.put_session): the transcript with the reply, channel columns.
        const std::string sid = body["session_id"].str();
        Json msgs = body["messages"];
        msgs.push_back(Json::object({{"role", "assistant"}, {"content", reply}}));
        const double now = 1.0e9;
        Json chat = Json::object({{"id", sid}, {"agent_id", body["agent_id"]}, {"messages", msgs}, {"channel", channel},
                                  {"created", now}, {"updated", now}});
        const Json& eu = channel["end_user"];
        (void)svc.db().execute("INSERT INTO sessions (id, agent_id, created, updated, transcript, user_id, channel, end_user, origin) "
                               "VALUES (?,?,?,?,?,?,?,?,?) ON CONFLICT(id) DO UPDATE SET transcript=excluded.transcript",
                               {db::Value(sid), db::Value(body["agent_id"].str()), db::Value(now), db::Value(now),
                                db::Value(python_json_dumps(chat)), db::Value(owner.id), db::Value(channel["key_id"].str()),
                                eu.is_string() ? db::Value(eu.str()) : db::Value(), db::Value()});
        auto run = std::make_unique<ListRun>(sid, stops);
        (void)run->events().push(Json::object({{"type", "text"}, {"text", reply}}));
        if (hold.load()) return run;   // a turn that never finishes until it is stopped
        (void)run->events().push(Json::object({{"type", "thinking"}, {"text", "hidden thoughts"}}));
        (void)run->events().push(Json::object({{"type", "error"}, {"message", "internal path /Users/x leaked"}}));
        (void)run->events().push(Json::object({{"type", "stats"}, {"prompt_tokens", 3}, {"output_tokens", 2}}));
        (void)run->events().push(Json::object({{"type", "done"}}));
        return run;
    }
    std::vector<Call> snapshot_calls() {
        std::lock_guard lock(mu_);
        return calls;
    }
    std::string reply = "Hello there";
    std::atomic<bool> hold{false};
    std::shared_ptr<std::atomic<int>> stops = std::make_shared<std::atomic<int>>(0);

private:
    std::mutex mu_;
    std::vector<Call> calls;
};

struct World {
    std::shared_ptr<FakeStudio> studio = std::make_shared<FakeStudio>();
    std::shared_ptr<FakeRunner> runner = std::make_shared<FakeRunner>();
    app::Feature seam;
    std::unique_ptr<testing::TestApp> app;

    explicit World(std::string name, std::string mode = "server", std::string role = "builder") {
        seam.name = "test_seams";
        seam.order = 1;
        auto s = studio;
        auto r = runner;
        seam.install = [s, r](app::Routes& routes, app::Services& svc) -> Status {
            if (auto st = svc.set_studio(s); !st) return st;
            if (auto st = svc.provide<feat_publish::PubRunner>(r); !st) return st;
            // What WP-10 does for a web key on /v1/chat/completions: hand the request to PublishApi::v1_chat.
            return routes.post("/v1/chat/completions", [](app::Context& ctx) -> app::HandlerResult {
                auto body = ctx.json_object();
                if (!body) return std::unexpected(body.error());
                auto api = ctx.services().find<feat_publish::PublishApi>();
                if (auto r = api->v1_chat(ctx, *body)) return std::move(*r);
                return std::unexpected(app::http_error(401, "no web key"));
            }, app::RouteOptions{.stream = true});
        };
        testing::TestAppOptions o;
        o.features = {&seam};
        for (const app::Feature* f : astrala_features_publish()) o.features.push_back(f);
        o.mode = mode;
        app::Principal p;
        p.id = "ua";
        p.email = "a@example.com";
        p.role = app::parse_role(role).value_or(app::Role::builder);
        p.via = app::Via::session;
        if (mode == "server") o.principal = p;
        o.name = std::move(name);
        app = std::make_unique<testing::TestApp>(std::move(o));
        if (!app->ok()) return;
        auto& db = app->services().db();
        (void)db.script("CREATE TABLE IF NOT EXISTS users (id TEXT PRIMARY KEY, email TEXT, name TEXT, role TEXT, disabled INTEGER DEFAULT 0)");
        for (const char* id : {"ua", "ub"})
            (void)db.execute("INSERT OR IGNORE INTO users (id, email, name, role, disabled) VALUES (?,?,?,?,0)",
                             {db::Value(id), db::Value(std::string(id) + "@example.com"), db::Value(id), db::Value("builder")});
        studio->put(Json::object({{"id", "ag_a"}, {"name", "Shop Helper"}, {"owner_id", "ua"}, {"model", "fake::m"},
                                  {"instructions", "SECRET-INSTRUCTIONS-a7"}, {"tools", Json::array()}}));
        studio->put(Json::object({{"id", "ag_b"}, {"name", "Other Agent"}, {"owner_id", "ub"}, {"model", "fake::m"},
                                  {"instructions", "SECRET-INSTRUCTIONS-b7"}, {"tools", Json::array()}}));
    }
    feat_publish::PublishStore& store() { return *app->services().find<feat_publish::PublishStore>(); }
};

}   // namespace pubtest
