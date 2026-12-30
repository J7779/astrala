// Port of tests/integration/test_runs_server.py (slice I5).
// Background runs on a real harness server with the fake OpenAI-compatible backends.
// Local mode: a run keeps going when the client disconnects and can be re-attached (replay from Last-Event-ID);
// approval inbox flow (answer from the Runs API); cancel; retry; batch with CSV inputs and export; schedules fire with
// a shortened tick and refuse approvals (non-interactive); history; restart marks an in-flight run interrupted.
// Server mode: user A cannot see, attach to, cancel, retry, approve or delete user B's runs, batches or schedules;
// non-admins cannot pre-approve host tools or set a working directory for a schedule.
#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "i5_util.hpp"

using namespace astrala::kit;
using namespace i5;

namespace {

const std::vector<std::pair<std::string, std::string>> ENV{
    {"ASTRALA_RUNS_TICK", "0.3"}, {"ASTRALA_RUNS_MIN_INTERVAL", "1"}, {"ASTRALA_RUNS_APPROVAL_TIMEOUT", "60"}};

struct FakesFx {
    Fakes f;
    ~FakesFx() { f.shutdown(); }
};
std::map<std::string, std::uint16_t>& fakes() {
    return fixture<FakesFx>("fakes", [] {
               auto x = std::make_shared<FakesFx>();
               x->f = start_fakes();
               return x;
           })
        .f.ports;
}

Json run_settings() { return J(std::format(R"({{"default_model": "{}", "disabled_tools": ["read_file"]}})", FAKE)); }

struct Local {
    std::unique_ptr<Server> srv;
    std::unique_ptr<Http> c;
    ~Local() {
        c.reset();
        if (srv) srv->stop();
    }
};

// The runs start a moment after the server answers (503 until then), later on a busy machine.
void wait_for_runs(Http& c) {
    (void)wait_for([&] { return c.get("/api/runs").status_code == 200; }, 60);
}

Http& local() {
    auto& ports = fakes();
    return *fixture<Local>("local", [&] {
                // read_file disabled so the fake model's first tool call is write_file, which needs approval
                auto l = std::make_shared<Local>();
                const auto data =
                    make_data("runs-local", {.settings = run_settings(), .providers = fake_provider_config(ports), .lfm = false});
                l->srv = std::make_unique<Server>(data, ServerOptions{.env = ENV});
                l->srv->start();
                l->c = std::make_unique<Http>(l->srv->base(), HttpOptions{.timeout = 30});
                wait_for_runs(*l->c);
                return l;
            }).c;
}

Json run_row(Http& c, const std::string& rid) { return c.get("/api/runs/" + rid).json(); }

using Event = std::pair<std::optional<long long>, Json>;

// Reads the SSE stream; returns [(id, event)]. stop_after=N closes the connection after N events.
std::vector<Event> read_events(Http& c, const std::string& rid, std::optional<int> after = std::nullopt,
                               std::optional<long long> last_id = std::nullopt, int stop_after = 0) {
    RequestOptions o;
    if (last_id) o.headers.push_back({"Last-Event-ID", std::to_string(*last_id)});
    const std::string url = "/api/runs/" + rid + "/events" + (after ? std::format("?after={}", *after) : std::string());
    std::vector<Event> out;
    std::optional<long long> cur;
    auto r = c.stream_lines("GET", url, o, [&](std::string_view line) {
        if (line.starts_with("id: ")) {
            cur = std::stoll(std::string(line.substr(4)));
        } else if (line.starts_with("data: ")) {
            Json ev = J(line.substr(6));
            out.emplace_back(cur, ev);
            cur.reset();
            if (ev["type"] == Json("end") || (stop_after && static_cast<int>(out.size()) >= stop_after)) return false;
        }
        return true;
    });
    PY_ASSERT(r.status_code == 200);
    return out;
}

std::vector<long long> ids_of(const std::vector<Event>& evs) {
    std::vector<long long> v;
    for (const auto& [i, _] : evs)
        if (i) v.push_back(*i);
    return v;
}

std::string id_of(const Json& j) { return to_text(key(j, "id")); }

TEST(test_tools_off_run_done_and_reattach_replays) {
    auto& c = local();
    auto r = c.post("/api/runs", {.json = J(R"({"prompt": "Say hello", "tools": false})")});
    ASSERT_MSG(r.status_code == 200, r.text);
    const std::string rid = id_of(r.json());
    const auto first = read_events(c, rid, std::nullopt, std::nullopt, 2);   // disconnect early
    (void)wait_for([&] { return run_row(c, rid)["status"] == Json("done"); }, 20);
    const Json row = run_row(c, rid);
    PY_ASSERT(key(row, "result").truthy() && key(row, "output_tokens").int_or(0) > 0 && key(row, "session_id").truthy());
    const auto all_ = read_events(c, rid);
    const auto ids = ids_of(all_);
    std::vector<long long> expect;
    for (long long i = 1; i <= static_cast<long long>(ids.size()); ++i) expect.push_back(i);
    PY_ASSERT(ids == expect && !all_.empty() && all_.back().second == J(R"({"type": "end", "status": "done"})"));
    if (first.empty() || !first.back().first) fail("first[-1][0] is missing");
    const long long last = *first.back().first;
    const auto tail = read_events(c, rid, std::nullopt, last);
    PY_ASSERT(ids_of(tail) == std::vector<long long>(ids.begin() + std::min<long long>(last, static_cast<long long>(ids.size())), ids.end()));
    const auto tail2 = read_events(c, rid, 3);
    PY_ASSERT(!tail2.empty() && tail2[0].first == std::optional<long long>(4));
    // the conversation was stored: "continue in chat"
    const std::string sid = key(row, "session_id").str();
    const Json chat = c.get("/api/chats/" + sid).json();
    const Json roles = pluck(key(chat, "messages"), "role");
    PY_ASSERT(roles.size() >= 2 && roles[0] == Json("user") && roles[1] == Json("assistant"));
    // continue the same chat in the background
    const std::string r2 =
        id_of(c.post("/api/runs", {.json = obj({{"prompt", Json("And again")}, {"tools", Json(false)}, {"session_id", Json(sid)}})}).json());
    (void)wait_for([&] { return run_row(c, r2)["status"] == Json("done"); }, 20);
    PY_ASSERT(key(c.get("/api/chats/" + sid).json(), "messages").size() >= 4);
}

TEST(test_survives_disconnect_waits_for_approval_in_inbox) {
    auto& c = local();
    const std::string rid = id_of(c.post("/api/runs", {.json = J(R"({"prompt": "Write a file please"})")}).json());
    const auto got = read_events(c, rid, std::nullopt, std::nullopt, 3);   // the client goes away
    (void)wait_for([&] { return run_row(c, rid)["status"] == Json("waiting"); }, 20);
    const Json inbox = key(c.get("/api/runs/inbox").json(), "approvals");
    std::vector<Json> mine;
    for (const auto& a : inbox.items())
        if (to_text(a["run_id"]) == rid) mine.push_back(a);
    PY_ASSERT(mine.size() == 1 && key(mine[0], "name") == Json("write_file") && key(mine[0], "expires").double_or(0) > wall_s());
    PY_ASSERT(key(key(run_row(c, rid), "pending"), "name") == Json("write_file"));
    PY_ASSERT(c.post("/api/runs/" + rid + "/approve", {.json = J(R"({"call_id": "nope", "decision": "allow"})")}).status_code == 409);
    PY_ASSERT(c.post("/api/runs/" + rid + "/approve", {.json = obj({{"call_id", mine[0]["id"]}, {"decision", Json("deny")}})}).status_code ==
              200);
    (void)wait_for([&] { return run_row(c, rid)["status"] == Json("done"); }, 20);
    if (got.empty() || !got.back().first) fail("got[-1][0] is missing");
    const auto evs = read_events(c, rid, std::nullopt, *got.back().first);
    std::vector<std::string> types;
    for (const auto& [_, e] : evs) types.push_back(key(e, "type").str());
    PY_ASSERT(std::ranges::find(types, "permission") != types.end() && std::ranges::find(types, "tool_result") != types.end() &&
              !types.empty() && types.back() == "end");
    std::vector<std::string> sts;
    for (const auto& [_, e] : read_events(c, rid))
        if (e["type"] == Json("run_status")) sts.push_back(key(e, "status").str());
    PY_ASSERT(sts == (std::vector<std::string>{"queued", "running", "waiting", "running", "done"}));
    PY_ASSERT(key(c.get("/api/runs/inbox").json(), "approvals") == J("[]"));
}

TEST(test_cancel_retry_delete_and_list_filters) {
    auto& c = local();
    const std::string rid = id_of(c.post("/api/runs", {.json = J(R"({"prompt": "Write a file"})")}).json());
    (void)wait_for([&] { return run_row(c, rid)["status"] == Json("waiting"); }, 20);
    PY_ASSERT(c.del("/api/runs/" + rid).status_code == 409);
    PY_ASSERT(key(c.post("/api/runs/" + rid + "/cancel").json(), "ok").truthy());
    (void)wait_for([&] { return run_row(c, rid)["status"] == Json("cancelled"); }, 10);
    PY_ASSERT(key(c.get("/api/runs/inbox").json(), "approvals") == J("[]"));
    const Json listed = c.get("/api/runs", {.params = {{"status", "cancelled"}}}).json();
    bool in = false;
    for (const auto& r : key(listed, "runs").items())
        if (to_text(r["id"]) == rid) in = true;
    PY_ASSERT(in && key(key(listed, "counts"), "cancelled").int_or(0) >= 1);
    const std::string nw = id_of(c.post("/api/runs/" + rid + "/retry").json());
    PY_ASSERT(to_text(key(run_row(c, nw), "retry_of")) == rid);
    (void)c.post("/api/runs/" + nw + "/cancel");
    (void)wait_for([&] { return run_row(c, nw)["status"] == Json("cancelled"); }, 10);
    PY_ASSERT(key(c.del("/api/runs/" + rid).json(), "ok").truthy() && c.get("/api/runs/" + rid).status_code == 404);
    const Json up = c.get("/api/runs/updates", {.params = {{"since", std::format("{}", wall_s() - 60)}}}).json();
    bool fin = false;
    for (const auto& r : key(up, "finished").items())
        if (to_text(r["id"]) == nw) fin = true;
    PY_ASSERT(fin);
    PY_ASSERT(c.post("/api/runs", {.json = J(R"({"prompt": ""})")}).status_code == 400);
    PY_ASSERT(c.post("/api/runs", {.json = J(R"({"prompt": "x", "session_id": "../etc"})")}).status_code == 400);
    PY_ASSERT(c.post("/api/runs", {.json = J(R"({"prompt": "x", "agent_id": "no-such-agent"})")}).status_code == 404);
}

std::vector<std::string> split_lines(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    for (std::string l; std::getline(in, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        out.push_back(l);
    }
    return out;
}

TEST(test_batch_with_csv_inputs_and_export) {
    auto& c = local();
    auto r = c.post("/api/runs/batch", {.json = J(R"({"template": "Greet {{name}} from {{city}}", "tools": false,
                                                    "inputs": {"format": "csv", "text": "name,city\nAda,London\nAlan,=cmd\n"}})")});
    ASSERT_MSG(r.status_code == 200, r.text);
    const std::string bid = to_text(key(r.json(), "batch_id"));
    const Json ids = key(r.json(), "runs");
    PY_ASSERT(ids.size() == 2);
    (void)wait_for(
        [&] {
            for (const auto& i : ids.items())
                if (run_row(c, to_text(i))["status"] != Json("done")) return false;
            return true;
        },
        30);
    const Json a = run_row(c, to_text(ids[0])), b = run_row(c, to_text(ids[1]));
    PY_ASSERT(key(a, "finished").double_or(1e300) <= key(b, "started").double_or(-1));   // one after another
    PY_ASSERT(key(key(a, "spec"), "prompt") == Json("Greet Ada from London"));
    const Json batch = c.get("/api/runs/batches/" + bid).json();
    PY_ASSERT(key(batch, "columns") == J(R"(["name", "city"])") && pluck(key(batch, "rows"), "status") == J(R"(["done", "done"])"));
    const std::string csv_text = c.get("/api/runs/batches/" + bid + "/export?format=csv").text;
    const auto lines = split_lines(csv_text);
    PY_ASSERT(!lines.empty() && lines[0] == "index,name,city,status,result,error,run_id" && has(csv_text, "'=cmd"));
    const Json js = c.get("/api/runs/batches/" + bid + "/export?format=json").json();
    PY_ASSERT(key(nth(js, 0), "name") == Json("Ada") && key(js[0], "result").truthy());
    r = c.post("/api/runs/batch", {.json = J(R"({"prompts": ["one", "two"], "tools": false})")});
    PY_ASSERT(r.status_code == 200 && key(r.json(), "runs").size() == 2);
    PY_ASSERT(c.post("/api/runs/batch", {.json = J(R"({"template": "x"})")}).status_code == 400);
}

TEST(test_schedule_fires_non_interactive_and_history) {
    auto& c = local();
    PY_ASSERT(c.post("/api/runs/schedules", {.json = J(R"({"name": "bad", "prompt": "x", "schedule": "sometimes"})")}).status_code == 400);
    const Json prev = c.post("/api/runs/schedules/preview", {.json = J(R"({"schedule": "weekdays 08:00", "tz": "Europe/Berlin"})")}).json();
    PY_ASSERT(key(prev, "describe") == Json("Weekdays at 08:00") && key(prev, "next").size() == 5);
    auto r = c.post("/api/runs/schedules",
                    {.json = J(R"({"name": "Every 2 s", "prompt": "Write the report file", "schedule": "every 2s", "mode": "auto"})")});
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json s = r.json();
    PY_ASSERT(key(s, "mode") == Json("ask") && key(s, "enabled").truthy() && key(s, "next_run").double_or(0) > wall_s() - 1);
    const std::string sid = id_of(s);
    (void)wait_for([&] { return key(c.get("/api/runs/schedules/" + sid + "/history").json(), "runs").truthy(); }, 20);
    const Json hist = key(c.get("/api/runs/schedules/" + sid + "/history").json(), "runs");
    const std::string rid = id_of(last(hist));
    (void)wait_for(
        [&] {
            const Json st = run_row(c, rid)["status"];
            return st == Json("done") || st == Json("failed");
        },
        20);
    bool perm = false, refused = false;
    for (const auto& [_, e] : read_events(c, rid)) {
        if (e["type"] == Json("permission")) perm = true;
        if (has(e["message"].is_string() ? e["message"].str() : std::string(), "not interactive")) refused = true;
    }
    PY_ASSERT(perm && refused);   // refused, nobody to ask
    PY_ASSERT(key(run_row(c, rid), "kind") == Json("schedule"));
    const Json off = c.put("/api/runs/schedules/" + sid, {.json = J(R"({"enabled": false})")}).json();
    PY_ASSERT(key(off, "enabled") == Json(false));
    const auto n = key(c.get("/api/runs/schedules/" + sid + "/history").json(), "runs").size();
    sleep_s(2.5);
    PY_ASSERT(key(c.get("/api/runs/schedules/" + sid + "/history").json(), "runs").size() <= n + 1);   // at most the one in flight
    bool listed = false;
    for (const auto& x : key(c.get("/api/runs/schedules").json(), "schedules").items())
        if (to_text(x["id"]) == sid && x["last_status"].truthy()) listed = true;
    PY_ASSERT(listed);
    const std::string now_id = id_of(c.post("/api/runs/schedules/" + sid + "/run").json());
    (void)wait_for(
        [&] {
            const Json st = run_row(c, now_id)["status"];
            return st == Json("done") || st == Json("failed");
        },
        20);
    PY_ASSERT(key(c.del("/api/runs/schedules/" + sid).json(), "ok").truthy());
    PY_ASSERT(c.get("/api/runs/schedules/" + sid + "/history").status_code == 404);
}

TEST(test_restart_marks_running_run_interrupted) {
    auto& ports = fakes();
    const auto data = make_data("runs-restart", {.settings = run_settings(), .providers = fake_provider_config(ports), .lfm = false});
    Server srv(data, ServerOptions{.env = ENV});
    srv.start();
    std::string rid;
    {
        Http c(srv.base(), {.timeout = 30});
        wait_for_runs(c);
        rid = id_of(c.post("/api/runs", {.json = J(R"({"prompt": "Write it"})")}).json());
        (void)wait_for([&] { return run_row(c, rid)["status"] == Json("waiting"); }, 20);
    }
    srv.stop();
    srv.start();
    {
        Http c(srv.base(), {.timeout = 30});
        wait_for_runs(c);
        const Json row = run_row(c, rid);
        PY_ASSERT(key(row, "status") == Json("failed") && has(key(row, "error").str(), "Interrupted"));
        const auto evs = read_events(c, rid);
        PY_ASSERT(!evs.empty() && evs.back().second == J(R"({"type": "end", "status": "failed"})"));
    }
    srv.stop();
}

struct SmFx {
    std::unique_ptr<ServerMode> s;
    ~SmFx() {
        if (s) s->stop();
    }
};
ServerMode& sm() {
    auto& ports = fakes();
    return *fixture<SmFx>("sm", [&] {
                auto x = std::make_shared<SmFx>();
                x->s = std::make_unique<ServerMode>("runs-iso", ports);
                x->s->server.env() = ENV;
                x->s->start();
                (void)wait_for([&] { return x->s->user_a->r("GET", "/api/runs").status_code == 200; }, 60);
                return x;
            }).s;
}

TEST(test_server_mode_isolation) {
    auto& s = sm();
    auto& a = *s.user_a;
    auto& b = *s.user_b;
    const std::string rid = id_of(a.post("/api/runs", J(R"({"prompt": "Hello from A", "tools": false})")));
    (void)wait_for([&] { return a.get("/api/runs/" + rid)["status"] == Json("done"); }, 20);
    const std::vector<std::tuple<std::string, std::string, std::optional<Json>>> routes{
        {"GET", "/api/runs/" + rid, std::nullopt},
        {"GET", "/api/runs/" + rid + "/events", std::nullopt},
        {"POST", "/api/runs/" + rid + "/cancel", Json::object()},
        {"POST", "/api/runs/" + rid + "/retry", Json::object()},
        {"POST", "/api/runs/" + rid + "/approve", J(R"({"call_id": "x", "decision": "allow"})")},
        {"DELETE", "/api/runs/" + rid, std::nullopt}};
    for (const auto& [method, path, body] : routes) ASSERT_MSG(b.r(method, path, body).status_code == 404, method + " " + path);
    auto has_run = [&](const Json& list) {
        for (const auto& r : list.items())
            if (to_text(r["id"]) == rid) return true;
        return false;
    };
    PY_ASSERT(!has_run(key(b.get("/api/runs"), "runs")));
    PY_ASSERT(has_run(key(a.get("/api/runs"), "runs")));
    PY_ASSERT(key(b.get("/api/runs/updates?since=0"), "finished") == J("[]") || !has_run(key(b.get("/api/runs/updates?since=0"), "finished")));
    PY_ASSERT(key(b.get("/api/runs/inbox"), "approvals") == J("[]"));
    // A's chat cannot be continued by B
    const Json sid = key(a.get("/api/runs/" + rid), "session_id");
    PY_ASSERT(b.r("POST", "/api/runs", obj({{"prompt", Json("hijack")}, {"session_id", sid}})).status_code == 404);
    // batches
    const std::string bid = to_text(key(a.post("/api/runs/batch", J(R"({"prompts": ["p"], "tools": false})")), "batch_id"));
    PY_ASSERT(b.r("GET", "/api/runs/batches/" + bid).status_code == 404);
    PY_ASSERT(b.r("GET", "/api/runs/batches/" + bid + "/export").status_code == 404);
    // schedules
    const std::string schid = id_of(a.post("/api/runs/schedules", J(R"({"name": "A's", "prompt": "hi", "schedule": "daily 09:00"})")));
    const std::vector<std::tuple<std::string, std::string, std::optional<Json>>> sroutes{
        {"PUT", "/api/runs/schedules/" + schid, J(R"({"enabled": false})")},
        {"DELETE", "/api/runs/schedules/" + schid, std::nullopt},
        {"POST", "/api/runs/schedules/" + schid + "/run", Json::object()},
        {"GET", "/api/runs/schedules/" + schid + "/history", std::nullopt}};
    for (const auto& [method, path, body] : sroutes) ASSERT_MSG(b.r(method, path, body).status_code == 404, method + " " + path);
    PY_ASSERT(key(b.get("/api/runs/schedules"), "schedules") == J("[]"));
    // host power stays with admins
    PY_ASSERT(a.r("POST", "/api/runs/schedules",
                  J(R"({"name": "x", "prompt": "x", "schedule": "daily 09:00", "preapproved": ["write_file"]})"))
                  .status_code == 403);
    PY_ASSERT(a.r("POST", "/api/runs/schedules", J(R"({"name": "x", "prompt": "x", "schedule": "daily 09:00", "cwd": "/tmp"})"))
                  .status_code == 403);
    auto ok = s.admin->r("POST", "/api/runs/schedules",
                         J(R"({"name": "x", "prompt": "x", "schedule": "daily 09:00", "preapproved": ["write_file"]})"));
    ASSERT_MSG(ok.status_code == 200, ok.text);
    PY_ASSERT(s.anon->r("GET", "/api/runs").status_code == 401);
}

}   // namespace

KIT_MAIN
