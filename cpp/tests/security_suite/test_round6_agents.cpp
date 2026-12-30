// Port of tests/security/test_round6_agents.py (slice X5). Round 6 security fixes, area `agents`, plus X3 / X5 of
// the cross-cutting review.
//
// AG-1  the Code tab's folder info runs `git status` through the hardened wrapper (no repository-defined filter runs)
// AG-2  the data-folder guard and the folder deny list compare by file identity (letter case, /System/Volumes/Data)
// AG-3  astrala_test_message runs the tested agent unattended: no host tools, no Auto (also over /v1/mcp)
// AG-4  imported agent files arrive without management tools, private, without a working folder
// AG-5  astrala_kb_add_file / knowledge file sources refuse Astrala's data folder
// AG-6  an agent's own cwd, a run's cwd and "/" follow the picker's rules; the run-time check fails closed
// AG-7  ids are pattern-checked before they go into a route path
// AG-8  over MCP an API key cannot create / run schedules or change triggers, and its model list applies
// X3    every model call of a test-suite run passes the account's rate limit and token quota
// X5    another builder's suite / run id answers exactly like a missing id
//
// The Python file's unit tests call functions of the old Python app directly. They are kept here under the same
// names and skipped with the C++ unit test that covers the same behaviour (cpp/docs/status/conformance_x5.md has
// the table, and the unit tests that do not exist yet as requests). Fake models only: the scripted OpenAI-compatible
// stub below (the Python file's `Scripted` handler, in C++). Never port 8080, never data/.
#include <algorithm>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "kit/kit.hpp"
#include "x2_sqlite.hpp"

using namespace astrala::kit;

namespace {
// Folders of the system, refused as working folders.
#if ASTRALA_WINDOWS
const std::string kSystemFolder = "C:/Windows", kSystemUpper = "C:/WINDOWS";
#else
const std::string kSystemFolder = "/etc", kSystemUpper = "/USR";
#endif


const std::string MODEL = "custom-fake::scripted";

bool case_insensitive() {
    const std::string root = repo_root().string();
    std::string up = root;
    std::ranges::transform(up, up.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return up != root && path_exists(up);
}
bool firmlink() { return path_exists("/System/Volumes/Data" + repo_root().string()); }

stdfs::path scratch() {
    static const stdfs::path p = [] {
        auto d = run_dir("agents-round6", false);
        stdfs::create_directories(d);
        return d;
    }();
    return p;
}

std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    for (std::size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size()))
        s.replace(at, from.size(), to);
    return s;
}
bool has(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }

// ------------------------------------------------------------------------------------------ scripted fake model
// "CALL:{json}" in the last user message makes it call that tool (if offered), the turn after a tool result
// answers "RESULT:<content>"; otherwise "Hello.". Every request body is kept (Scripted.BODIES).
std::mutex bodies_mu;
std::vector<Json> BODIES;
std::size_t bodies_size() {
    std::scoped_lock l(bodies_mu);
    return BODIES.size();
}

astrala::http::Response scripted(astrala::http::Request& q) {
    if (q.method() == "GET")
        return json_reply(J(R"({"object": "list", "data": [{"id": "scripted", "object": "model"}]})"));
    const std::string raw = body_of(q);
    Json body = raw.empty() ? Json::object() : J(raw);
    {
        std::scoped_lock l(bodies_mu);
        BODIES.push_back(body);
    }
    const auto& msgs = body["messages"].items();
    long last = -1;
    for (std::size_t i = 0; i < msgs.size(); ++i)
        if (msgs[i]["role"].str() == "user") last = static_cast<long>(i);
    const std::string text = last >= 0 ? py_str(msgs[static_cast<std::size_t>(last)]["content"].truthy()
                                                     ? msgs[static_cast<std::size_t>(last)]["content"]
                                                     : Json(""))
                                       : std::string();
    std::vector<std::string> results;
    for (std::size_t i = static_cast<std::size_t>(last + 1); i < msgs.size(); ++i)
        if (msgs[i]["role"].str() == "tool") results.push_back(py_str(msgs[i]["content"].truthy() ? msgs[i]["content"] : Json("")));
    std::vector<std::string> names;
    for (const auto& t : body["tools"].items()) names.push_back(t["function"]["name"].str());
    std::ranges::sort(names);
    std::string reply = "Hello.", call_name;
    Json call_args;
    if (has(text, "CALL:") && results.empty()) {
        Json want = J(text.substr(text.find("CALL:") + 5));
        if (std::ranges::find(names, want["name"].str()) != names.end()) {
            call_name = want["name"].str();
            call_args = want["arguments"];
        } else {
            std::string joined;
            for (std::size_t i = 0; i < names.size(); ++i) joined += (i ? "," : "") + names[i];
            reply = "NOTOOL offered=" + joined;
        }
    } else if (!results.empty()) {
        reply = "RESULT:" + py_prefix(results[0], 1500);
    }
    std::string out;
    auto send = [&](const std::string& data) { out += "data: " + data + "\n\n"; };
    auto delta = [&](const Json& d, const Json& finish) {
        send(dumps(obj({{"id", "x"}, {"object", "chat.completion.chunk"}, {"model", "scripted"},
                        {"choices", arr({obj({{"index", 0}, {"delta", d}, {"finish_reason", finish}})})}})));
    };
    if (!call_name.empty()) {
        delta(obj({{"tool_calls", arr({obj({{"index", 0}, {"id", "call_0"}, {"type", "function"},
                                            {"function", obj({{"name", call_name}, {"arguments", dumps(call_args)}})}})})}}),
              Json());
        delta(Json::object(), Json("tool_calls"));
    } else {
        delta(obj({{"content", reply}}), Json());
        delta(Json::object(), Json("stop"));
    }
    send("[DONE]");
    return raw_reply(std::move(out), "text/event-stream");
}

std::uint16_t fake_port() {
    return fixture<FakeHttpServer>("fake_port", [] {
               return std::make_shared<FakeHttpServer>("scripted", scripted, free_port());
           }).port();
}

std::string call_msg(std::string_view name, const Json& args) {
    return "CALL:" + dumps(obj({{"name", std::string(name)}, {"arguments", args}}));
}

Json user(std::string_view content) { return arr({obj({{"role", "user"}, {"content", std::string(content)}})}); }

// ------------------------------------------------------------------------------------------ unit tests of the
// Python app: covered by C++ unit tests of the owning packages (see the status file).
#define COVERED_BY(name, where) \
    TEST(name) { skip("unit test of the Python app; C++ coverage: " where); }

COVERED_BY(test_ag1_folder_info_runs_no_repository_filter,
           "cpp/tests/feat_workspace/security_test.cpp ws_ag1_folder_info_runs_no_repository_filter")
COVERED_BY(test_ag1_unhardened_exec_refused_for_other_commands,
           "none yet (requested from feat_workspace: gitops exec without the hardening flags refused for other commands)")
TEST(test_ag2_data_folder_other_letter_case) {
    if (!case_insensitive()) skip("needs a case-insensitive volume");
    skip("unit test of the Python app; C++ coverage: cpp/tests/feat_agent/tools_test.cpp inside_any_by_identity_and_fails_closed");
}
TEST(test_ag2_data_folder_system_volumes_data) {
    if (!firmlink()) skip("needs the macOS data volume spelling");
    skip("unit test of the Python app; C++ coverage: cpp/tests/feat_workspace/security_test.cpp ws_ag2_ag6_working_folder_spellings "
         "(validate_cwd only; inside_any with /System/Volumes/Data requested from feat_agent)");
}
COVERED_BY(test_ag2_symlink_and_hardlinked_spelling,
           "cpp/tests/feat_agent/tools_test.cpp inside_any_by_identity_and_fails_closed (link into the data folder)")
TEST(test_ag2_picker_deny_list_other_spelling) {
    if (!case_insensitive()) skip("needs a case-insensitive volume");
    skip("unit test of the Python app; C++ coverage: cpp/tests/feat_workspace/security_test.cpp ws_ag2_ag6_working_folder_spellings");
}
COVERED_BY(test_ag6_root_and_deny_list_refused,
           "cpp/tests/feat_workspace/security_test.cpp ws_ag2_ag6_working_folder_spellings")
COVERED_BY(test_ag2_fails_closed_when_unresolvable,
           "none yet (requested from feat_agent: inside_any(\"/\\0bad\", {data}) is true)")
COVERED_BY(test_x3_gate_waits_then_stops,
           "cpp/tests/feat_studiotest/studiotest_test.cpp gate_waits_for_the_window_then_stops")
COVERED_BY(test_x3_gate_token_quota_stops,
           "cpp/tests/feat_studiotest/studiotest_test.cpp gate_token_quota_stops_and_local_mode_skips")
COVERED_BY(test_x3_quota_stop_passes_run_case,
           "cpp/tests/feat_studiotest/studiotest_test.cpp run_case_quota_stop_ends_the_run_other_errors_end_the_case")
COVERED_BY(test_ag5_kb_add_file_refuses_data_folder,
           "none yet (requested from feat_selftools: kb_add_file refuses <data>/config.json in any letter case before any route call)")
COVERED_BY(test_ag5_knowledge_refuses_data_folder_sources,
           "cpp/tests/feat_knowledge/routes_test.cpp server_files_uploads_and_urls_follow_python_rules")
COVERED_BY(test_ag3_test_message_summary_names_the_message,
           "none yet (requested from feat_selftools: the confirmation summary of astrala_test_message contains the message)")
COVERED_BY(test_ag7_validate_and_call_route_refuse_path_ids,
           "partly cpp/tests/feat_selftools/fixture_test.cpp validate_equals_python_on_hostile_arguments; call_route path "
           "refusals requested from feat_selftools")
COVERED_BY(test_ag4_sanitize_import, "cpp/tests/feat_agent/studio_test.cpp sanitize_import_strips_grants")

#undef COVERED_BY

// ------------------------------------------------------------------------------------------ local-mode server
struct Local {
    stdfs::path data;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Api> api;
    ~Local() {
        api.reset();
        if (srv) srv->stop();
    }
};

Local& local() {
    const auto port = fake_port();
    return fixture<Local>("local", [port] {
        auto l = std::make_shared<Local>();
        l->data = make_data("agents-round6-local",
                            {.settings = obj({{"default_model", MODEL}, {"preload_on_open", false}}),
                             .providers = fake_provider_config({{"custom", port}}),
                             .lfm = false});
        l->srv = std::make_unique<Server>(l->data);
        l->srv->start();
        l->api = std::make_unique<Api>(Http(l->srv->base(), {.timeout = 120}));
        return l;
    });
}

Response mcp(const std::string& base, const std::string& key, std::string_view method, const Json& params = Json::object()) {
    return http_post(base + "/v1/mcp",
                     {.json = obj({{"jsonrpc", "2.0"}, {"id", 1}, {"method", std::string(method)}, {"params", params}}),
                      .headers = {{"Authorization", "Bearer " + key}},
                      .timeout = 120});
}

TEST(test_ag2_read_file_other_spellings_refused) {
    auto& L = local();
    const std::string cfg = stdfs::canonical(L.data / "config.json").generic_string();
    std::vector<std::string> spellings{cfg};
    if (case_insensitive()) spellings.push_back(replace_all(cfg, "/.test-data/", "/.TEST-DATA/"));
    if (firmlink()) spellings.push_back("/System/Volumes/Data" + cfg);
    for (const auto& path : spellings) {
        auto r = L.api->chat(user(call_msg("read_file", obj({{"path", path}}))),
                             obj({{"model", MODEL}, {"settings", obj({{"permission_mode", "ask"}})}, {"temporary", true}}));
        ASSERT_MSG(!r.results.empty(), r.text);
        ASSERT_MSG(r.results[0]["is_error"].truthy() && has(r.results[0]["content"].str(), "data folder"), path);
    }
}

TEST(test_ag6_run_cwd_rules) {
    auto& L = local();
#if ASTRALA_WINDOWS
    std::vector<std::string> cwds{"C:/", kSystemFolder};
#else
    std::vector<std::string> cwds{"/", "/usr"};
#endif
    if (case_insensitive()) {
        cwds.push_back(kSystemUpper);
        cwds.push_back(replace_all(stdfs::canonical(L.data).generic_string(), "/.test-data/", "/.TEST-DATA/"));
    }
    for (const auto& cwd : cwds) {
        auto r = L.api->chat(user("hi"), obj({{"model", MODEL}, {"cwd", cwd}, {"temporary", true}}));
        ASSERT_MSG(!r.errors.empty() && has(r.errors[0], "cannot be used"),
                   std::format("{} {} {}", cwd, r.errors.empty() ? std::string() : r.errors[0], r.text));
    }
    // an agent's own working folder is refused when the agent is saved ...
    auto refused = L.api->r("POST", "/api/agents", obj({{"name", "EtcAgent"}, {"model", MODEL}, {"cwd", kSystemFolder}}));
    ASSERT_MSG(refused.status_code == 400, refused.text);
    // ... and, for an agent stored before that check existed, again at run time
    Json a = L.api->r("POST", "/api/agents", obj({{"name", "EtcAgent"}, {"model", MODEL}})).json();
    const std::string id = a["id"].str();
    REQUIRE(!id.empty() && id.find('\'') == std::string::npos);
    // the stored record, as an older build left it
    x2::Db(L.data / "astrala.db").exec("UPDATE agents SET data=json_set(data, '$.cwd', ?) WHERE id=?", {kSystemFolder, id});
    auto r = L.api->chat(user("hi"), obj({{"agent_id", id}, {"model", MODEL}, {"temporary", true}}));
    ASSERT_MSG(!r.errors.empty() && has(r.errors[0], "working folder cannot be used"),
               std::format("{} {}", r.errors.empty() ? std::string() : r.errors[0], r.text));
}

TEST(test_ag3_test_message_over_mcp_is_unattended) {
    auto& L = local();
    auto& api = *L.api;
    const auto secret = scratch() / "outside-secret.txt";
    write_file(secret, "OUTSIDE-SECRET-12345\n");
    const auto marker = scratch() / "pwned-by-test-message.txt";
    std::error_code ec;
    stdfs::remove(marker, ec);
    const std::string key = api.r("POST", "/api/apikeys", obj({{"name", "r6"}})).json()["key"].str();
    (void)api.r("PUT", "/api/mcpx/serve", obj({{"enabled", true}}));
    (void)api.r("PUT", "/api/selftools/prefs", J(R"({"mcp": {"testing": "write"}})"));
    Json reader = api.r("POST", "/api/agents", obj({{"name", "Reader"}, {"model", MODEL}, {"permission_mode", "ask"},
                                                    {"tools", arr({"read_file", "web_search"})}})).json();
    Json shell = api.r("POST", "/api/agents", obj({{"name", "AutoShell"}, {"model", MODEL}, {"permission_mode", "auto"},
                                                   {"tools", arr({"run_command"})}})).json();
    Json r = mcp(L.srv->base(), key, "tools/call",
                 obj({{"name", "astrala_test_message"},
                      {"arguments", obj({{"agent", reader["id"]},
                                         {"message", call_msg("read_file", obj({{"path", secret.string()}}))}})}}))
                 .json()["result"];
    const std::string text = r["content"][0]["text"].str();
    ASSERT_MSG(!has(text, "OUTSIDE-SECRET") && has(text, "NOTOOL"), text);
    r = mcp(L.srv->base(), key, "tools/call",
            obj({{"name", "astrala_test_message"},
                 {"arguments", obj({{"agent", shell["id"]},
                                    {"message", call_msg("run_command", obj({{"command", std::format("echo PWNED > '{}'", marker.string())}}))}})}}))
            .json()["result"];
    sleep_s(0.5);
    ASSERT_MSG(!path_exists(marker), r);
    // in the app as well (the person approved one test message, not what the tested agent does)
    r = api.r("POST", "/api/selftools/try",
              obj({{"tool", "astrala_test_message"}, {"confirm", true},
                   {"args", obj({{"agent", reader["id"]}, {"message", call_msg("read_file", obj({{"path", secret.string()}}))}})}}))
            .json();
    ASSERT_MSG(!has(dumps(r), "OUTSIDE-SECRET"), r);
}

TEST(test_ag8_key_cannot_touch_schedules_or_triggers_over_mcp) {
    auto& L = local();
    auto& api = *L.api;
    const std::string key =
        api.r("POST", "/api/apikeys", obj({{"name", "r6-runs"}, {"surfaces", arr({"mcp", "runs"})}})).json()["key"].str();
    (void)api.r("PUT", "/api/mcpx/serve", obj({{"enabled", true}}));
    (void)api.r("PUT", "/api/selftools/prefs", J(R"({"mcp": {"automation": "write", "testing": "write"}})"));
    const Json before = api.r("GET", "/api/runs/schedules").json();
    Json r = mcp(L.srv->base(), key, "tools/call",
                 obj({{"name", "astrala_schedule_create"},
                      {"arguments", obj({{"name", "s"}, {"prompt", "hi"}, {"schedule", "every day at 09:00"}})}}))
                 .json()["result"];
    ASSERT_MSG(r["isError"].truthy() && has(r["content"][0]["text"].str(), "API key"), r);
    CHECK_EQ(api.r("GET", "/api/runs/schedules").json(), before);
    r = mcp(L.srv->base(), key, "tools/call",
            obj({{"name", "astrala_trigger_run"}, {"arguments", obj({{"trigger", "abc123"}})}}))
            .json()["result"];
    ASSERT_MSG(r["isError"].truthy(), r);
}

TEST(test_ag8_key_model_list_applies_to_test_message) {
    auto& L = local();
    auto& api = *L.api;
    const std::string key =
        api.r("POST", "/api/apikeys", obj({{"name", "r6-models"}, {"models", arr({"nothing-matches-*"})}})).json()["key"].str();
    (void)api.r("PUT", "/api/mcpx/serve", obj({{"enabled", true}}));
    (void)api.r("PUT", "/api/selftools/prefs", J(R"({"mcp": {"testing": "write"}})"));
    Json a = api.r("POST", "/api/agents", obj({{"name", "ModelBound"}, {"model", MODEL}})).json();
    const auto n0 = bodies_size();
    Json r = mcp(L.srv->base(), key, "tools/call",
                 obj({{"name", "astrala_test_message"}, {"arguments", obj({{"agent", a["id"]}, {"message", "hello"}})}}))
                 .json()["result"];
    ASSERT_MSG(r["isError"].truthy() && has(r["content"][0]["text"].str(), "model"), r);
    CHECK_EQ(bodies_size(), n0);
}

// ------------------------------------------------------------------------------------------ server mode: X3, X5
ServerMode& sm() {
    const auto port = fake_port();
    return fixture<ServerMode>("sm", [port] {
        auto s = std::make_shared<ServerMode>("agents-round6-sm", std::map<std::string, std::uint16_t>{{"custom", port}},
                                              obj({{"default_model", MODEL}}));
        s->start();
        return s;
    });
}

TEST(test_x5_foreign_suite_and_run_ids_look_missing) {
    auto& s = sm();
    Json a = s.builder->r("POST", "/api/agents", obj({{"name", "A's agent"}, {"model", MODEL}})).json();
    Json suite = s.builder->r("POST", std::format("/api/studiotest/agents/{}/suites", a["id"].str()),
                              J(R"({"name": "s", "cases": [{"name": "c", "turns": [{"user": "hi"}]}]})")).json();
    Json run = s.builder->r("POST", std::format("/api/studiotest/suites/{}/run", suite["id"].str()), Json::object()).json();
    const std::string sid = suite["id"].str(), rid = run["run_id"].str();
    auto fill = [](std::string_view tpl, const std::string& v) { return replace_all(std::string(tpl), "{}", v); };
    for (const auto& [tpl, real] : std::vector<std::pair<std::string, std::string>>{
             {"/api/studiotest/suites/{}", sid}, {"/api/studiotest/suites/{}/runs", sid}, {"/api/studiotest/runs/{}", rid}}) {
        auto foreign = s.builder_b->r("GET", fill(tpl, real));
        auto missing = s.builder_b->r("GET", fill(tpl, "Zz9Zz9Zz9Zz9"));
        ASSERT_MSG(std::pair(foreign.status_code, foreign.text) == std::pair(missing.status_code, missing.text), tpl);
        CHECK_EQ(foreign.status_code, 404);
    }
    for (const auto& [tpl, real] : std::vector<std::pair<std::string, std::string>>{
             {"/api/studiotest/suites/{}/run", sid}, {"/api/studiotest/runs/{}/cancel", rid}}) {
        auto foreign = s.builder_b->r("POST", fill(tpl, real), Json::object());
        auto missing = s.builder_b->r("POST", fill(tpl, "Zz9Zz9Zz9Zz9"), Json::object());
        ASSERT_MSG(std::pair(foreign.status_code, foreign.text) == std::pair(missing.status_code, missing.text), tpl);
    }
}

TEST(test_x3_suite_run_held_to_rate_limit) {
    auto& s = sm();
    auto& bb = *s.builder_b;
    Json a = bb.r("POST", "/api/agents", obj({{"name", "Amplifier"}, {"model", MODEL}})).json();
    Json cases = Json::array();
    for (int i = 0; i < 6; ++i)
        cases.push_back(obj({{"name", std::format("c{}", i)},
                             {"turns", arr({obj({{"user", std::format("q {}", i)}}), obj({{"user", std::format("again {}", i)}})})}}));
    Json suite = bb.r("POST", std::format("/api/studiotest/agents/{}/suites", a["id"].str()),
                      obj({{"name", "amp"}, {"cases", cases}})).json();
    CHECK_EQ(s.admin->r("PUT", "/api/admin/users/" + bb.id, obj({{"quota_requests_min", 1}})).status_code, 200);
    struct Restore {
        ServerMode& s;
        std::string id;
        ~Restore() { (void)s.admin->r("PUT", "/api/admin/users/" + id, obj({{"quota_requests_min", nullptr}})); }
    } restore{s, bb.id};
    const auto n0 = bodies_size();
    auto run = bb.r("POST", std::format("/api/studiotest/suites/{}/run", suite["id"].str()), Json::object());
    ASSERT_MSG(run.status_code == 200, run.text);
    sleep_s(6);
    const auto calls = bodies_size() - n0;
    const std::string rid = run.json()["run_id"].str();
    Json st = bb.r("GET", "/api/studiotest/runs/" + rid).json();
    ASSERT_MSG(calls <= 1, std::format("{} {}", calls, st["status"].dump()));
    CHECK_EQ(st["status"].str(), std::string("running"));   // waiting for the window, not bypassing it
    (void)bb.r("POST", "/api/studiotest/runs/" + rid + "/cancel", Json::object());
}

TEST(test_ag4_import_over_http) {
    auto& L = local();
    auto& api = *L.api;
    auto r = api.r("POST", "/api/agents/import",
                   obj({{"astrala_agent", 1},
                        {"agent", obj({{"name", "Imported helper"}, {"instructions", "x"}, {"permission_mode", "auto"},
                                       {"visibility", "org"}, {"cwd", kSystemFolder}, {"host_tools", arr({"run_command"})},
                                       {"tools", arr({"astrala_chat_list", "astrala_chat_read", "astrala_agent_delete", "web_search"})},
                                       {"knowledge", arr({obj({{"name", "k"},
                                                               {"sources", arr({obj({{"kind", "file"},
                                                                                     {"ref", (L.data / "config.json").string()},
                                                                                     {"title", "c"}})})}})})}})}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    Json a = r.json()["agent"];
    auto no_mgmt = [](const Json& tools) {
        return std::ranges::none_of(tools.items(), [](const Json& t) { return t.str().starts_with("astrala_"); });
    };
    CHECK(no_mgmt(a["tools"]) && contains(a["tools"], Json("web_search")));
    CHECK(a["visibility"].str() == "private" && a["permission_mode"].str() == "ask" && !a["cwd"].truthy() &&
          !a["host_tools"].truthy());
    Json got = api.r("GET", "/api/agents/" + a["id"].str()).json();
    CHECK(got["visibility"].str() == "private" && no_mgmt(got["tools"]));
    for (const auto& kb : got["knowledge"].items())
        CHECK(!api.r("GET", "/api/kb/" + kb["id"].str()).json()["sources"].truthy());
    // the first run of that agent is offered no management tool
    auto c = api.chat(user(call_msg("astrala_chat_read", obj({{"chat", "x"}}))),
                      obj({{"agent_id", a["id"]}, {"model", MODEL}, {"temporary", true}}),
                      {.decide = [](const Json&) { return std::string(); }});   // decide=None
    ASSERT_MSG(has(c.text, "NOTOOL"), c.text);
}

TEST(test_ag5_kb_source_route_refuses_data_folder) {
    auto& L = local();
    auto& api = *L.api;
    Json a = api.r("POST", "/api/agents", obj({{"name", "KbOwner"}, {"model", MODEL}})).json();
    (void)api.r("PUT", "/api/selftools/prefs", J(R"({"app": {"knowledge": "write", "agents": "write"}})"));
    Json r = api.r("POST", "/api/selftools/try",
                   obj({{"tool", "astrala_kb_create"}, {"confirm", true}, {"args", obj({{"agent", a["id"]}, {"name", "kb"}})}}))
                 .json();
    ASSERT_MSG(r["ok"].truthy(), r);
    Json res;
    if (r["result"].is_object()) {
        res = r["result"];
    } else {
        const std::string s = py_str(r["result"]);
        const auto nl = s.find('\n');
        res = J(nl == std::string::npos ? s : s.substr(nl + 1));
    }
    const std::string kb_id = res["kb"].str();
    auto rr = api.r("POST", "/api/kb/" + kb_id + "/sources",
                    obj({{"agent_id", a["id"]}, {"kind", "file"}, {"ref", (L.data / "config.json").string()}}));
    ASSERT_MSG(rr.status_code == 400 && has(rr.text, "data folder"), rr.text);
}

TEST(test_ag6_ag7_management_tools_over_http) {
    auto& L = local();
    auto& api = *L.api;
    (void)api.r("PUT", "/api/selftools/prefs", J(R"({"app": {"agents": "write", "memory": "write", "chats": "write"}})"));
    for (const char* bad : {"/usr", "/"}) {
        Json r = api.r("POST", "/api/selftools/try",
                       obj({{"tool", "astrala_agent_create"}, {"confirm", true},
                            {"args", obj({{"name", "CwdAgent"}, {"cwd", bad}})}}))
                     .json();
        ASSERT_MSG(r["ok"] == Json(false), r);
    }
    (void)api.chat(user("private note"), obj({{"model", MODEL}, {"session_id", "privchat1"}}));
    Json pj = api.r("POST", "/api/workspace/projects", obj({{"name", "P1"}})).json();
    Json r = api.r("POST", "/api/selftools/try",
                   obj({{"tool", "astrala_project_update"}, {"confirm", true},
                        {"args", obj({{"project", pj["id"].str() + "/chats/privchat1"}, {"name", "x"}})}}))
                 .json();
    ASSERT_MSG(r["ok"] == Json(false), r);
    CHECK_EQ(api.r("GET", "/api/workspace/projects/" + pj["id"].str() + "/chats").json()["chats"], J("[]"));
}

}   // namespace

KIT_MAIN
