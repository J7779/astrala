// Port of tests/integration/test_memory_real.py (slice I4).
// Nothing stays in memory: real llama.cpp processes (small GGUF), fake Ollama / LM Studio, crashes and restarts.
// Measures process state and memory, not just what the status endpoint claims.
// The tests that need the small GGUF skip when it is not downloaded (needs_lfm); the MLX one skips when
// ASTRALA_TEST_OFFLINE=1. Real-model tests run only through the GPU lock (astrala-gpu-lock -- <this test>).
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "i4_util.hpp"

using namespace astrala::kit;
using namespace i4;

namespace {

const std::string LFM_ID(LFM);

void needs_lfm() {
    if (!lfm_files()) skip("the small GGUF test model is not downloaded");
}

bool alive(int pid) {
    return run_command({"/bin/ps", "-p", std::to_string(pid)}, environ_pairs()).returncode == 0;
}

struct FakeSet {
    std::map<std::string, std::uint16_t> ports;
    std::vector<std::unique_ptr<FakeHttpServer>> servers;
    ~FakeSet() {
        for (auto& s : servers) s->shutdown();
    }
};

const std::map<std::string, std::uint16_t>& fakes() {
    return fixture<FakeSet>("fakes", [] {
               auto f = std::make_shared<FakeSet>();
               f->ports = {{"ollama", free_port()}, {"lmstudio", free_port()}, {"custom", free_port()}};
               for (const auto& [kind, port] : f->ports) f->servers.push_back(fake::start(kind, port));
               return f;
           }).ports;
}

ChatResult ask(Client& c, std::string_view model, std::string_view text = "Reply with exactly: pong", Json extra = Json::object(),
               ChatOptions o = {}) {
    Json body = obj({{"model", Json(model)}, {"settings", J(R"({"reasoning": "off", "max_tokens": 32})")}});
    return c.chat(user_msg(text), merged(body, extra), o);
}

ChatResult ask_msgs(Client& c, const Json& msgs, Json extra = Json::object()) {
    Json body = obj({{"model", Json(LFM_ID)}, {"settings", J(R"({"reasoning": "off", "max_tokens": 48})")}});
    return c.chat(msgs, merged(body, extra));
}

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    return s;
}

Json last_unload(const Json& events) {
    Json out;
    bool any = false;
    for (const auto& e : events.items())
        if (e["action"] == Json("unload")) out = e, any = true;
    if (!any) throw std::runtime_error("IndexError: no unload event in " + events.dump());
    return out;
}

TEST(test_llamacpp_is_unloaded_right_after_the_reply_and_memory_is_freed) {
    needs_lfm();
    const auto data = make_data("mem-after-reply", {.settings = J(R"({"idle_unload_seconds": 3})")});
    {
        Server srv(data);
        srv.start();
        Client c(srv.base());
        auto r = ask(c, LFM_ID, "Reply with exactly: pong", J(R"({"session_id": "m1"})"));
        ASSERT_MSG(r.errors.empty() && !trim(r.text).empty(), r.errors.empty() ? std::string() : r.errors[0]);
        const Json loaded = c.get("/api/models/loaded");
        PY_ASSERT(ids(key(loaded, "loaded"), "model") == std::vector<std::string>{LFM_ID});
        const auto pids = llama_pids(data);
        PY_ASSERT(pids.size() == 1 && key(nth(key(loaded, "llama_processes"), 0), "pid") == Json(pids[0]));
        ASSERT_MSG(nth(loaded["loaded"], 0)["memory_gb"].double_or(0) > 1.0, "a 2 GB model should hold more than 1 GB while loaded");
        ASSERT_MSG(wait_for([&] { return llama_pids(data).empty(); }, 15), "the llama.cpp process is still running after the idle time");
        // An exiting process drops out of the command-line match a moment before the server has reaped it:
        // give the pid itself a few seconds to disappear instead of looking once (this was the flaky spot).
        ASSERT_MSG(wait_for([&] { return !alive(pids[0]); }, 10), "the llama.cpp process has not exited");
        // The process is gone; the registry may say "unloading" for a moment while stop() finishes.
        ASSERT_MSG(wait_for([&] { return c.get("/api/models/loaded")["loaded"] == Json::array(); }, 10), "the model is still listed as loaded");
        const Json after = c.get("/api/models/loaded");
        PY_ASSERT(key(after, "loaded") == Json::array() && key(after, "llama_processes") == Json::array());
        const Json ev = last_unload(key(after, "events"));
        PY_ASSERT(ev["reason"] == Json("idle") && ev["verified"] == Json(true) && ev["freed_bytes"].double_or(0) > 1e9);
        const Json st = c.get("/api/status?model=" + LFM_ID);
        PY_ASSERT(key(st, "state") == Json("idle") && key(st, "sleeping") == Json(true) && key(st, "memory_gb").is_null());
        // the next message brings it back without the user doing anything
        PY_ASSERT(!trim(ask(c, LFM_ID, "Reply with exactly: pong", J(R"({"session_id": "m1"})")).text).empty());
        PY_ASSERT(llama_pids(data).size() == 1);
        srv.stop();
    }
    ASSERT_MSG(llama_pids(data).empty(), "shutting the server down must stop its llama.cpp child");
}

TEST(test_never_policy_keeps_it_and_explicit_unload_frees_it) {
    needs_lfm();
    const auto data = make_data("mem-never", {.settings = J(R"({"idle_unload_seconds": 0})")});
    Server srv(data);
    srv.start();
    Client c(srv.base());
    (void)ask(c, LFM_ID);
    sleep_s(4);
    ASSERT_MSG(llama_pids(data).size() == 1, "with 'never' the model stays loaded");
    PY_ASSERT(key(c.post("/api/models/unload", obj({{"model", Json(LFM_ID)}})), "unloaded") == Json(1));
    PY_ASSERT(llama_pids(data).empty());
    srv.stop();
}

TEST(test_cancelled_generation_still_unloads) {
    needs_lfm();
    const auto data = make_data("mem-cancel", {.settings = J(R"({"idle_unload_seconds": 2})")});
    Server srv(data);
    srv.start();
    Client c(srv.base());
    std::vector<std::string> seen;
    const std::string rid = uuid_hex();
    ChatOptions o;
    o.request_id = rid;
    o.on_event = [&](const Json& ev, Client& client) {
        const std::string type = ev["type"].str();
        seen.push_back(type);
        if ((type == "text" || type == "thinking") && std::ranges::count(seen, type) == 3)
            (void)client.post("/api/stop", obj({{"request_id", Json(rid)}}));
    };
    (void)c.chat(user_msg("Count from 1 to 400, one number per line."),
                 obj({{"model", Json(LFM_ID)}, {"settings", J(R"({"reasoning": "off", "max_tokens": 2000})")}}), o);
    PY_ASSERT(key(c.get("/api/status"), "generating") == Json(false));
    ASSERT_MSG(wait_for([&] { return llama_pids(data).empty(); }, 12), "a stopped generation left its model loaded");
    srv.stop();
}

TEST(test_a_crashed_server_does_not_leave_its_model_behind) {
    needs_lfm();
    const auto data = make_data("mem-crash", {.settings = J(R"({"idle_unload_seconds": 0})")});
    Server srv(data);
    srv.start();
    Client c(srv.base());
    (void)ask(c, LFM_ID);
    const auto pids = llama_pids(data);
    PY_ASSERT(pids.size() == 1);
    srv.kill9();   // no shutdown handler runs
    ASSERT_MSG(wait_for([&] { return !alive(pids[0]); }, 15), "the guardian did not stop the orphaned llama.cpp server");
}

TEST(test_orphans_are_reaped_at_startup_even_without_a_guardian) {
    needs_lfm();
    const auto data = make_data("mem-orphan", {.settings = J(R"({"idle_unload_seconds": 0})")});
    Server srv(data, {.env = {{"ASTRALA_NO_GUARDIAN", "1"}}});
    srv.start();
    Client c(srv.base());
    (void)ask(c, LFM_ID);
    const auto pids = llama_pids(data);
    srv.kill9();
    sleep_s(1.5);
    ASSERT_MSG(!pids.empty() && alive(pids[0]), "precondition: without a guardian the child survives the crash");
    Server srv2(data);
    srv2.start();
    ASSERT_MSG(wait_for([&] { return !alive(pids[0]); }, 10), "startup did not reap the orphan");
    PY_ASSERT(key(Client(srv2.base()).get("/api/models/loaded"), "llama_processes") == Json::array());
    srv2.stop();
}

TEST(test_failed_load_leaves_no_process) {
    needs_lfm();
    const auto data = make_data("mem-failed", {.extra_ini = "\n[broken/model:Q4]\nmodel = /etc/hosts\n"});
    Server srv(data);
    srv.start();
    Client c(srv.base());
    auto r = ask(c, "llamacpp::broken/model:Q4");
    ASSERT_MSG(!r.errors.empty(), "loading a file that is not a model must fail");
    PY_ASSERT(llama_pids(data).empty() && c.get("/api/models/loaded")["loaded"] == Json::array());
    PY_ASSERT(key(c.get("/api/status?model=llamacpp::broken/model:Q4"), "state") == Json("error"));
    ASSERT_MSG(!trim(ask(c, LFM_ID).text).empty(), "a good model still loads after a failed one");
    srv.stop();
}

TEST(test_context_window_can_be_changed_mid_conversation) {
    needs_lfm();
    const auto data = make_data("ctx-llama", {.settings = J(R"({"idle_unload_seconds": 30})")});
    Server srv(data);
    srv.start();
    Client c(srv.base());
    Json msgs = J(R"([{"role": "user", "content": "Remember the word 'zebra'. Reply OK."}])");
    auto r1 = ask_msgs(c, msgs, J(R"({"session_id": "ctx1"})"));
    PY_ASSERT(key(last(r1.stats), "context_size") == Json(8192));
    Json info = key(c.get("/api/models/info?model=" + LFM_ID + "&chat=ctx1"), "context");
    PY_ASSERT(key(info, "current") == Json(8192) && key(info, "max") == Json(128000) && key(info, "loaded") == Json(8192) &&
              key(info, "bytes_per_1k").double_or(0) > 0);
    const auto first_pids = llama_pids(data);
    if (first_pids.empty()) throw std::runtime_error("IndexError: llama_pids(data)[0] of an empty list");
    const int first_pid = first_pids[0];
    auto too_big = c.http().put("/api/chats/ctx1/context", {.json = J(R"({"context": 999999999})")});
    PY_ASSERT(too_big.status_code == 400 && has(key(too_big.json(), "detail").str(), "128"));
    info = key(c.put("/api/chats/ctx1/context", J(R"({"context": 16384})")), "context");
    PY_ASSERT(key(info, "current") == Json(16384) && key(info, "override") == Json(16384));
    PY_ASSERT(key(info, "memory_bytes").double_or(0) >
              key(key(c.get("/api/models/info?model=" + LFM_ID), "context"), "memory_bytes").double_or(0));
    msgs.push_back(obj({{"role", Json("assistant")}, {"content", Json(r1.text)}}));
    msgs.push_back(J(R"({"role": "user", "content": "Which word did I ask you to remember?"})"));
    auto r2 = ask_msgs(c, msgs, J(R"({"session_id": "ctx1", "context": 16384})"));
    std::string lower = r2.text;
    for (auto& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    ASSERT_MSG(has(lower, "zebra"), r2.text);
    PY_ASSERT(key(last(r2.stats), "context_size") == Json(16384));
    const auto pids = llama_pids(data);
    ASSERT_MSG(pids.size() == 1 && pids[0] != first_pid, "llama.cpp must have been restarted with the new context");
    PY_ASSERT(key(c.get("/api/status?model=" + LFM_ID), "context_size") == Json(16384));
    // save as the model's default
    (void)c.put("/api/models/context", obj({{"model", Json(LFM_ID)}, {"context", Json(4096)}}));
    PY_ASSERT(key(key(c.get("/api/models/info?model=" + LFM_ID), "context"), "default") == Json(4096));
    PY_ASSERT(has(read_file(data / "models.ini"), "ctx-size = 4096"));
    srv.stop();
}

const Json NO_TOOLS = J(R"({"tools_enabled": false})");

std::vector<Json> bodies_where(const std::function<bool(const Json&)>& f) {
    std::vector<Json> out;
    for (const auto& b : fake::BODIES())
        if (f(b)) out.push_back(b);
    return out;
}

TEST(test_ollama_models_are_unloaded_through_keep_alive_and_the_unload_call) {
    const auto data = make_data("mem-ollama", {.settings = J(R"({"idle_unload_seconds": 2})"),
                                               .providers = fake_provider_config(fakes()),
                                               .lfm = false});
    fake::clear_loaded("ollama");
    Server srv(data);
    srv.start();
    Client c(srv.base());
    auto r = c.chat(user_msg("hi"), obj({{"model", Json("ollama::fake-native")}, {"context", Json(1024)}, {"settings", NO_TOOLS}}));
    ASSERT_MSG(has(r.text, "Hello from fake-native") && !r.thinking.empty(), r.text);
    Json sent = last(bodies_where([](const Json& b) { return b["path"] == Json("/api/chat"); }));
    PY_ASSERT(key(sent, "keep_alive") == Json(2) && key(key(sent, "options"), "num_ctx") == Json(1024) && key(sent, "think") == Json(true));
    PY_ASSERT(fake::loaded("ollama").contains("fake-native"));
    PY_ASSERT(wait_for([] { return !fake::loaded("ollama").contains("fake-native"); }, 10));
    const Json ev = last_unload(key(c.get("/api/models/loaded"), "events"));
    PY_ASSERT(ev["model"] == Json("ollama::fake-native") && ev["verified"] == Json(true));
    // a model without the thinking capability is never sent `think`
    (void)c.chat(user_msg("hi"), obj({{"model", Json("ollama::fake-tags")}, {"settings", NO_TOOLS}}));
    sent = last(bodies_where([](const Json& b) { return b["path"] == Json("/api/chat"); }));
    PY_ASSERT(!sent.contains("think"));
    srv.stop();
}

TEST(test_lmstudio_models_are_unloaded_through_its_api_and_ttl) {
    const auto data = make_data("mem-lmstudio", {.settings = J(R"({"idle_unload_seconds": 2})"),
                                                 .providers = fake_provider_config(fakes()),
                                                 .lfm = false});
    fake::clear_loaded("lmstudio");
    Server srv(data);
    srv.start();
    Client c(srv.base());
    auto r = c.chat(user_msg("hi"), obj({{"model", Json("lmstudio::fake-native")}, {"settings", NO_TOOLS}}));
    PY_ASSERT(has(r.text, "Hello from fake-native"));
    const Json sent = last(bodies_where(
        [](const Json& b) { return b["kind"] == Json("lmstudio") && b["path"] == Json("/v1/chat/completions"); }));
    PY_ASSERT(key(sent, "ttl") == Json(2));
    PY_ASSERT(fake::loaded("lmstudio").contains("fake-native"));
    ASSERT_MSG(wait_for([] { return !fake::loaded("lmstudio").contains("fake-native"); }, 10), "LM Studio's unload API was not called");
    PY_ASSERT(!bodies_where([](const Json& b) { return b["path"] == Json("/api/v1/models/unload"); }).empty());
    srv.stop();
}

TEST(test_remote_embedding_models_are_unloaded_too) {
    const auto data = make_data("mem-embed", {.settings = J(R"({"idle_unload_seconds": 2})"),
                                              .providers = fake_provider_config(fakes()),
                                              .lfm = false});
    fake::clear_loaded("ollama");
    const auto n0 = fake::bodies_size();   // fake.BODIES.clear(): only what this test caused counts
    Server srv(data);
    srv.start();
    // the knowledge-base path: embeddings through a provider
    const Json agent = Client(srv.base()).post("/api/agents", J(R"({"name": "kb agent"})"));
    Json kb = Client(srv.base()).post("/api/kb/new", J(R"({"name": "docs"})"));
    kb.set("embedding_model", Json("ollama::fake-embed"));
    (void)Client(srv.base()).put("/api/agents/" + key(agent, "id").str(), merged(agent, obj({{"knowledge", arr({kb})}})));
    (void)Client(srv.base()).post("/api/kb/" + key(kb, "id").str() + "/sources",
                                  obj({{"agent_id", agent["id"]}, {"kind", Json("text")}, {"ref", Json("Astrala unloads models after use.")},
                                       {"title", Json("note")}}));
    (void)Client(srv.base()).post("/api/kb/" + key(kb, "id").str() + "/index", obj({{"agent_id", agent["id"]}}));
    auto since = [n0](const std::function<bool(const Json&)>& f) {
        for (const auto& b : fake::bodies_since(n0))
            if (f(b)) return true;
        return false;
    };
    ASSERT_MSG(wait_for([&] { return since([](const Json& b) { return b["path"] == Json("/v1/embeddings"); }); }, 15),
               "no embedding request was made");
    ASSERT_MSG(wait_for([&] {
                   return since([](const Json& b) {
                       return b["path"] == Json("/api/generate") && b["keep_alive"] == Json(0) && b["model"] == Json("fake-embed");
                   });
               },
                        15),
               "the embedding model was never told to unload");
    srv.stop();
}


TEST(test_mlx_memory_really_falls_after_unload) {
    // Dropped: loads an MLX model (SmolLM2 MLX); MLX is removed (NOPY.md).
    skip("dropped: MLX model (NOPY.md)");
}

}   // namespace

KIT_MAIN
