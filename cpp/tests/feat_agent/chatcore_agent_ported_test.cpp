// Port of tests/unit/test_chatcore_agent.py (astrala/agent.py request options, stop cutting, prefill / continue,
// temporary chats, attached files, unknown chat fields) onto feat_agent's start_run. Builder port-u2.
// Differences that are only harness shape:
//  - The Python FakeProvider's `features` / `chunks` are a local scripted ModelManager here (fakes.hpp's FakeModels
//    reports a fixed {"seed","stop"}); the stored chat is read from a SessionSink (the C++ agent saves through it).
//  - Python's `fake.closed == 1` (the stream was closed after the stop string) is the sink refusing further events.
//  - `db.list_sessions(ids=...)["pinned"]` is the chats store, not the agent (feat_chats units_test covers listing).
//  - The cwd test is already covered (ws_hook_output_capped_and_cwd_rules); a body's "_policy" is dropped by
//    start_run in C++, so policy is never read from the request.
#include <map>
#include <mutex>

#include "astrala/db/database.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "fakes.hpp"
#include "service.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();

using namespace astrala;
using namespace astrala::feat_agent;
using namespace astrala::agent_test;

namespace {

// A model manager whose model reports `features` and streams `chunks` (FakeProvider in tests/fakes.py).
class ChunkModels final : public app::ModelManager {
public:
    std::set<std::string> features;
    std::vector<std::string> chunks = {"Hello from fake"};
    int refused = 0;   // sink returned false (the agent stopped the stream)

    std::vector<app::ChatRequest> requests() const {
        std::scoped_lock l(mu_);
        return requests_;
    }
    void add_provider(std::shared_ptr<app::Provider>) override {}
    std::shared_ptr<app::Provider> provider(std::string_view id) const override { return id == "fake" ? provider_ : nullptr; }
    std::vector<std::shared_ptr<app::Provider>> providers() const override { return {provider_}; }
    Result<Json> list_models(bool, std::stop_token) override { return Json::array(); }
    std::string resolve(std::string_view wanted) const override {
        return wanted.starts_with("fake::") ? std::string(wanted) : std::string();
    }
    std::string default_model() const override { return "fake::a"; }
    Status load(std::string_view, std::optional<std::int64_t>) override { return {}; }
    Status unload(std::string_view) override { return {}; }
    Result<std::unique_ptr<app::Lease>> acquire(std::string_view, const app::StreamOptions&, std::stop_token) override {
        return fail("unsupported", "no");
    }
    void stream(std::string_view, const app::ChatRequest& request, const app::StreamOptions&, const app::ProviderSink& sink,
                std::stop_token stop) override {
        {
            std::scoped_lock l(mu_);
            requests_.push_back(request);
        }
        for (const auto& c : chunks) {
            if (stop.stop_requested()) break;
            if (!sink(text_ev(c))) {
                ++refused;
                return;
            }
        }
        (void)sink(done_ev());
    }
    Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>&, std::stop_token) override {
        return fail("unsupported", "no");
    }
    std::optional<std::int64_t> context_size(std::string_view) const override { return 4096; }
    bool supports_vision(std::string_view) const override { return false; }
    std::set<std::string> request_features(std::string_view) const override { return features; }
    Json status() const override { return Json::object(); }
    void shutdown() noexcept override {}

private:
    mutable std::mutex mu_;
    std::vector<app::ChatRequest> requests_;
    std::shared_ptr<FakeProvider> provider_ = std::make_shared<FakeProvider>();
};

class MapSink final : public SessionSink {
public:
    std::map<std::string, Json> chats;
    Result<std::optional<Json>> get(std::string_view id) override {
        auto it = chats.find(std::string(id));
        return it == chats.end() ? std::optional<Json>() : std::optional<Json>(it->second);
    }
    Result<std::optional<std::string>> owner(std::string_view id) override {
        auto it = chats.find(std::string(id));
        if (it == chats.end()) return std::optional<std::string>();
        return std::optional<std::string>(std::string(it->second["user_id"].string_or("owner")));
    }
    Status put(std::string_view id, const Json& chat) override {
        chats[std::string(id)] = chat;
        return {};
    }
};

struct Rig {
    std::shared_ptr<ChunkModels> models = std::make_shared<ChunkModels>();
    std::shared_ptr<MapSink> sink = std::make_shared<MapSink>();
    app::Feature plumbing;
    std::optional<testing::TestApp> app;
    Rig() {
        plumbing.name = "chatcore_agent_plumbing";
        plumbing.order = -2;
        auto m = models;
        plumbing.install = [m](app::Routes&, app::Services& svc) -> Status { return svc.set_models(m); };
        app.emplace(testing::TestAppOptions{.features = {&astrala_feature_agent(), &plumbing}, .mode = "local",
                                              .config = Json::object(), .scratch = std::string(ASTRALA_APP_SCRATCH),
                                              .name = "chatcore-agent"});
        if (!app->ok()) std::fprintf(stderr, "TestApp: %s\n", app->error().c_str());
        else (void)app->services().provide<SessionSink>(sink);
    }
    bool ok() const { return app->ok(); }
    app::Services& svc() { return app->services(); }
};

app::Principal owner() {
    app::Principal p;
    p.id = "owner";
    p.role = app::Role::admin;
    p.via = app::Via::local;
    return p;
}

Json J(std::string_view text) {
    auto j = Json::parse(text);
    return j ? *j : Json();
}

// One request with the given features / chunks (tests/unit/test_chatcore_agent.py go()).
std::vector<Json> go(Rig& rig, Json req, std::set<std::string> feats = {}, std::vector<std::string> chunks = {"Hello from fake"}) {
    rig.models->features = std::move(feats);
    rig.models->chunks = std::move(chunks);
    if (!req.contains("model")) req.set("model", "fake::a");
    if (!req.contains("messages")) req.set("messages", J(R"([{"role":"user","content":"hello"}])"));
    auto h = start_run(rig.svc(), owner(), std::move(req), {});
    std::vector<Json> out;
    if (!h) return out;
    for (int i = 0; i < 1200; ++i) {
        auto ev = (*h)->events().pop(std::chrono::milliseconds(50), {});
        if (!ev) continue;
        out.push_back(*ev);
        if ((*ev)["type"] == Json("done")) break;
    }
    return out;
}

std::vector<std::string> texts(const std::vector<Json>& evs) {
    std::vector<std::string> t;
    for (const auto& e : of_type(evs, "text")) t.push_back(e["text"].str());
    return t;
}
std::string joined(const std::vector<Json>& evs) {
    std::string s;
    for (const auto& t : texts(evs)) s += t;
    return s;
}
// Python's ev[0]["type"] == "error": the C++ run may open with "start"; nothing else comes before the error.
bool refused_first(const std::vector<Json>& evs) {
    for (const auto& e : evs) {
        if (e["type"] == Json("start")) continue;
        return e["type"] == Json("error");
    }
    return false;
}

const std::set<std::string> kAll = {"seed", "stop", "json", "json_schema", "grammar", "prefill"};
constexpr std::string_view kSchema = R"({"name":"person","schema":{"type":"object","properties":{"name":{"type":"string"}},"required":["name"]}})";

}   // namespace

TEST(chatcore_options_reach_params_when_supported) {
    Rig rig;
    REQUIRE(rig.ok());
    Json rf = Json::object({{"type", "json_schema"}, {"json_schema", J(kSchema)}});
    auto ev = go(rig, Json::object({{"options", Json::object({{"seed", 7}, {"stop", J(R"(["END"])")}, {"response_format", rf}})}}), kAll);
    REQUIRE(!rig.models->requests().empty());
    Json p = rig.models->requests().back().params;
    CHECK(p["seed"] == Json(7));
    CHECK(p["stop"] == J(R"(["END"])"));
    CHECK(p["response_format"] == rf);
    CHECK(of_type(ev, "notice").empty());
    CHECK(of_type(ev, "error").empty());
    ev = go(rig, J(R"({"options":{"grammar":"root ::= \"yes\" | \"no\"","response_format":{"type":"json_object"}}})"), kAll);
    p = rig.models->requests().back().params;
    CHECK(p["grammar"].string_or("").starts_with("root"));
    CHECK(!p.contains("response_format"));
    auto n = of_type(ev, "notice");
    REQUIRE(!n.empty());
    CHECK(n[0]["message"].str().find("grammar was used") != std::string::npos);
}

TEST(chatcore_unsupported_options_are_reported_once_not_dropped_silently) {
    Rig rig;
    REQUIRE(rig.ok());
    auto ev = go(rig, J(R"({"options":{"seed":1,"grammar":"root ::= x","response_format":{"type":"json_object"},"stop":["zz"]}})"), {"stop"});
    REQUIRE(!rig.models->requests().empty());
    const Json p = rig.models->requests().back().params;
    CHECK(!p.contains("seed"));
    CHECK(!p.contains("grammar"));
    CHECK(!p.contains("response_format"));
    auto n = of_type(ev, "notice");
    REQUIRE(n.size() == 1);
    CHECK(n[0]["content"] == n[0]["message"]);
    for (std::string_view word : {"seed", "JSON output", "grammar"}) CHECK(n[0]["message"].str().find(word) != std::string::npos);
    ev = go(rig, J(R"({"options":{"response_format":{"type":"json_object"}}})"), {"json_schema"});
    CHECK(of_type(ev, "notice").empty());
}

TEST(chatcore_invalid_options_refuse_the_run) {
    Rig rig;
    REQUIRE(rig.ok());
    for (std::string_view bad : {R"({"seed":"x"})", R"({"stop":["a","b","c","d","e"]})", R"({"response_format":{"type":"xml"}})",
                                 R"({"response_format":{"type":"json_schema","json_schema":{"name":"n"}}})"}) {
        const std::size_t before = rig.models->requests().size();
        auto ev = go(rig, Json::object({{"options", J(bad)}}));
        CHECK(refused_first(ev));
        REQUIRE(!ev.empty());
        CHECK(ev.back()["type"] == Json("done"));
        CHECK_EQ(rig.models->requests().size(), before);
    }
}

TEST(chatcore_stop_strings_cut_the_stream) {
    Rig rig;
    REQUIRE(rig.ok());
    auto ev = go(rig, J(R"({"session_id":"stop1","options":{"stop":["STOP","never"]}})"), {},
                 {"Hello wo", "rld ST", "OP and more", " text"});
    CHECK_EQ(joined(ev), std::string("Hello world "));
    auto stats = of_type(ev, "stats");
    REQUIRE(!stats.empty());
    CHECK_EQ(stats[0]["finish_reason"].string_or(""), std::string("stop"));
    CHECK_EQ(rig.models->refused, 1);
    REQUIRE(rig.sink->chats.contains("stop1"));
    const Json& msgs = rig.sink->chats["stop1"]["messages"];
    REQUIRE(msgs.size() > 0U);
    CHECK_EQ(msgs[msgs.size() - 1]["content"].string_or(""), std::string("Hello world "));
    ev = go(rig, J(R"({"options":{"stop":["STOP"]}})"), {}, {"a ST", "b S"});
    CHECK_EQ(joined(ev), std::string("a STb S"));
}

TEST(chatcore_prefill_native) {
    Rig rig;
    REQUIRE(rig.ok());
    auto ev = go(rig, J(R"({"session_id":"pre1","prefill":"{\"name\":"})"), {"prefill"}, {" \"Ada\"}"});
    CHECK(texts(ev) == (std::vector<std::string>{"{\"name\":", " \"Ada\"}"}));
    REQUIRE(!rig.models->requests().empty());
    const auto req = rig.models->requests().back();
    CHECK(req.messages[req.messages.size() - 1] == J(R"({"role":"assistant","content":"{\"name\":"})"));
    CHECK(req.params["continue_final"] == Json(true));
    REQUIRE(rig.sink->chats.contains("pre1"));
    const Json& msgs = rig.sink->chats["pre1"]["messages"];
    REQUIRE(msgs.size() == 2U);
    CHECK(msgs[0]["role"] == Json("user"));
    CHECK(msgs[1]["role"] == Json("assistant"));
    CHECK_EQ(msgs[1]["content"].string_or(""), std::string("{\"name\": \"Ada\"}"));
}

TEST(chatcore_prefill_fallback_instruction) {
    Rig rig;
    REQUIRE(rig.ok());
    auto ev = go(rig, J(R"({"prefill":"Dear Sir,"})"), {}, {" thank you."});
    CHECK(texts(ev) == (std::vector<std::string>{"Dear Sir,", " thank you."}));
    REQUIRE(!rig.models->requests().empty());
    const auto req = rig.models->requests().back();
    CHECK(req.messages[req.messages.size() - 1]["role"] == Json("user"));
    CHECK(req.messages[0]["content"].string_or("").find("Dear Sir,") != std::string::npos);
    CHECK(!req.params.contains("continue_final"));
    CHECK_EQ(of_type(ev, "notice").size(), std::size_t{1});
}

TEST(chatcore_continue_native_merges_into_one_message) {
    Rig rig;
    REQUIRE(rig.ok());
    Json req = J(R"({"session_id":"cont1","continue":true,"messages":[{"role":"user","content":"q?","id":"u1"},
        {"role":"assistant","content":"The answer is","id":"a1","parent":"u1","edited":true,"custom":{"k":1}}]})");
    auto ev = go(rig, std::move(req), {"prefill"}, {" 42", "."});
    CHECK(texts(ev) == (std::vector<std::string>{" 42", "."}));
    REQUIRE(!rig.models->requests().empty());
    const auto sent = rig.models->requests().back();
    CHECK(sent.messages[sent.messages.size() - 1] == J(R"({"role":"assistant","content":"The answer is"})"));
    CHECK(sent.params["continue_final"].truthy());
    REQUIRE(rig.sink->chats.contains("cont1"));
    const Json& msgs = rig.sink->chats["cont1"]["messages"];
    REQUIRE(msgs.size() == 2U);
    const Json& a = msgs[1];
    CHECK_EQ(a["content"].string_or(""), std::string("The answer is 42."));
    CHECK(a["id"] == Json("a1"));
    CHECK(a["parent"] == Json("u1"));
    CHECK(a["edited"] == Json(true));
    CHECK(a["custom"] == J(R"({"k":1})"));
    CHECK(msgs[0]["id"] == Json("u1"));
}

TEST(chatcore_continue_fallback_and_nothing_to_continue) {
    Rig rig;
    REQUIRE(rig.ok());
    auto ev = go(rig, J(R"({"continue":true,"messages":[{"role":"user","content":"q?"},{"role":"assistant","content":"Part"}]})"), {}, {" two"});
    REQUIRE(!rig.models->requests().empty());
    const auto sent = rig.models->requests().back();
    REQUIRE(sent.messages.size() >= 2U);
    CHECK(sent.messages[sent.messages.size() - 2]["content"] == Json("Part"));
    CHECK(sent.messages[sent.messages.size() - 1]["role"] == Json("user"));
    CHECK_EQ(of_type(ev, "notice").size(), std::size_t{1});
    const std::size_t before = rig.models->requests().size();
    ev = go(rig, J(R"({"continue":true})"));
    CHECK(refused_first(ev));
    CHECK_EQ(rig.models->requests().size(), before);
}

TEST(chatcore_temporary_stores_nothing) {
    Rig rig;
    REQUIRE(rig.ok());
    auto ev = go(rig, J(R"({"session_id":"temp1","temporary":true})"));
    CHECK(!texts(ev).empty());
    CHECK(!rig.sink->chats.contains("temp1"));
    auto all = rig.svc().db().one("SELECT COUNT(*) AS n FROM replies");
    auto with = rig.svc().db().one("SELECT COUNT(*) AS n FROM replies WHERE session_id IS NOT NULL");
    REQUIRE(all.has_value() && all->has_value() && with.has_value() && with->has_value());
    CHECK((**all)["n"].as_int().value_or(0) > 0);
    CHECK_EQ((**with)["n"].as_int().value_or(-1), std::int64_t{0});
}

TEST(chatcore_files_are_attached_to_the_user_turn) {
    Rig rig;
    REQUIRE(rig.ok());
    Json files = Json::array();
    files.push_back(Json::object({{"name", "t.csv"}, {"text", "a,b\n1,2"}}));
    files.push_back(Json::object({{"name", "q\"<>.txt"}, {"text", std::string(70'000, 'x')}}));
    Json msgs = Json::array();
    msgs.push_back(Json::object({{"role", "user"}, {"content", "summarise"}, {"files", files}}));
    (void)go(rig, Json::object({{"session_id", "files1"}, {"messages", msgs}}));
    REQUIRE(!rig.models->requests().empty());
    const auto sent = rig.models->requests().back();
    const std::string user(sent.messages[sent.messages.size() - 1]["content"].string_or(""));
    CHECK(user.starts_with("summarise\n\n<file name=\"t.csv\">\na,b\n1,2\n</file>"));
    CHECK(user.find("<file name=\"q___.txt\">") != std::string::npos);
    CHECK(user.find("[file truncated]") != std::string::npos);
    CHECK(user.size() < 70'000U);
    REQUIRE(rig.sink->chats.contains("files1"));
    const Json& stored = rig.sink->chats["files1"]["messages"][0];
    CHECK(stored["files"][0]["name"] == Json("t.csv"));
    CHECK(stored["content"] == Json("summarise"));
}

TEST(chatcore_unknown_chat_fields_survive_a_run) {
    Rig rig;
    REQUIRE(rig.ok());
    rig.sink->chats["keep1"] = J(R"({"title":"t","messages":[],"tree":{"b":[1]},"pinned":true,"tags":["x"]})");
    (void)go(rig, J(R"({"session_id":"keep1","chat":{"branches":{"main":"a1"}}})"));
    const Json& got = rig.sink->chats["keep1"];
    CHECK(got["tree"] == J(R"({"b":[1]})"));
    CHECK(got["branches"] == J(R"({"main":"a1"})"));
    CHECK(got["pinned"] == Json(true));
    CHECK(got["tags"] == J(R"(["x"])"));
}
