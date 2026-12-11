// Port of tests/unit/test_audioin.py rows not covered elsewhere (astrala/audioin.py: clip storage and ownership,
// the retention sweep, the chat-turn hook, native detection) onto feat_audio3d::audioin::Clips. Builder port-u2.
// Shape differences:
//  - Python runs Agent.run with a FakeProvider and reads the message the model got; here Clips::attach is called
//    exactly as the agent's build_messages calls it (feat_agent loop_test audio_input_is_attached_when_the_package_
//    is_present covers that wiring) and the message it builds is checked.
//  - db.put_session / delete_session are rows in the core sessions table (what ChatStore writes).
//  - M.find_file(user, id) is "the clip's file is gone": checked through Clips::get only.
//  - native(): the llama.cpp /props and projector-header branches need the local-models package; the provider-kind
//    branches are ported with a scripted model manager.
#include "a3support.hpp"
#include "audioin.hpp"
#include <map>
#include <set>

using namespace a3t;
namespace AI = astrala::feat_audio3d::audioin;
namespace db = astrala::db;
using astrala::fail;

namespace {

std::vector<std::uint8_t> as_bytes(const std::string& s) { return {s.begin(), s.end()}; }

AI::Clips* clips_of(Harness& h) { return dynamic_cast<AI::Clips*>(h.svc().find<A3::AudioInput>().get()); }

std::string clip(Harness& h, std::string_view user, std::optional<std::string> transcript = "the code is 472",
                 std::optional<double> created = std::nullopt) {
    auto* c = clips_of(h);
    if (c == nullptr) return {};
    const auto wav = as_bytes(wav_tone(1.0, 16000));
    auto row = c->store(user, wav, "memo.wav", "wav", 1.0);
    if (!row) return {};
    const std::string id((*row)["id"].string_or(""));
    if (transcript) (void)h.svc().db().execute("UPDATE audioin_clips SET transcript=? WHERE id=?", {db::Value(*transcript), db::Value(id)});
    if (created) (void)h.svc().db().execute("UPDATE audioin_clips SET created=? WHERE id=?", {db::Value(*created), db::Value(id)});
    return id;
}

void put_session(Harness& h, std::string_view sid, std::string_view user, const Json& messages) {
    const Json chat = Json::object({{"user_id", std::string(user)}, {"title", "t"}, {"messages", messages}});
    const double now = db::unix_now();
    (void)h.svc().db().execute("INSERT OR REPLACE INTO sessions (id, title, agent_id, created, updated, user_id, transcript) VALUES (?,?,?,?,?,?,?)",
                               {db::Value(sid), db::Value("t"), db::Value("default"), db::Value(now), db::Value(now), db::Value(user),
                                db::Value(chat.dump())});
}

Json audio_msg(std::string_view content, Json refs) {
    return Json::object({{"role", "user"}, {"content", std::string(content)}, {"audio", std::move(refs)}});
}

}   // namespace

TEST(audioin_ported_sniff_wav) {   // the one case of test_sniff_by_content_not_name sniff_audioin_python_cases lacks
    CHECK(AI::sniff(as_bytes(wav_tone(1.0, 44100))) == std::optional<std::string>("wav"));
}

TEST(audioin_ported_store_owner_only_and_delete) {
    Harness h;
    REQUIRE(h.app->ok());
    auto* c = clips_of(h);
    REQUIRE(c != nullptr);
    const std::string cid = clip(h, "alice");
    REQUIRE(!cid.empty());
    auto got = c->get("alice", cid);
    REQUIRE(got.has_value());
    CHECK((*got)["seconds"].double_or(0) == 1.0);
    CHECK(!c->get("bob", cid));
    CHECK(!c->remove("bob", cid));
    CHECK(c->get("alice", cid).has_value());
    CHECK(c->remove("alice", cid));
    CHECK(!c->get("alice", cid));
    CHECK(!c->get("alice", "../../etc"));
}

TEST(audioin_ported_sweep_follows_chats) {
    Harness h;
    REQUIRE(h.app->ok());
    auto* c = clips_of(h);
    REQUIRE(c != nullptr);
    const double old = db::unix_now() - 2 * AI::kGraceSeconds;
    const std::string kept = clip(h, "alice", "x", old), dropped = clip(h, "alice", "x", old), fresh = clip(h, "alice");
    put_session(h, "s1", "alice", Json(Json::Array{audio_msg("hi", Json(Json::Array{Json::object({{"id", kept}, {"name", "memo.wav"}, {"seconds", 1}})}))}));
    CHECK_EQ(c->sweep(), std::int64_t{1});
    CHECK(c->get("alice", kept).has_value());
    CHECK(c->get("alice", fresh).has_value());
    CHECK(!c->get("alice", dropped));
    (void)h.svc().db().execute("DELETE FROM sessions WHERE id='s1'");   // the chat is deleted -> its audio goes at the next sweep
    CHECK_EQ(c->sweep(), std::int64_t{1});
    CHECK(!c->get("alice", kept));
    // a clip sent in a chat goes soon after that chat is deleted, without waiting for the grace period
    const std::string sent = clip(h, "alice");
    put_session(h, "s2", "alice", Json(Json::Array{audio_msg("", Json(Json::Array{Json::object({{"id", sent}})}))}));
    (void)h.svc().db().execute("UPDATE audioin_clips SET used=? WHERE id=?", {db::Value(db::unix_now() - 2 * AI::kUsedMargin), db::Value(sent)});
    CHECK_EQ(c->sweep(), std::int64_t{0});
    (void)h.svc().db().execute("DELETE FROM sessions WHERE id='s2'");
    CHECK_EQ(c->sweep(), std::int64_t{1});
    CHECK(!c->get("alice", sent));
}

TEST(audioin_ported_model_without_audio_reads_a_marked_transcript) {
    Harness h;
    REQUIRE(h.app->ok());
    auto* c = clips_of(h);
    REQUIRE(c != nullptr);
    const std::string cid = clip(h, "owner");
    Json msg = Json::object({{"role", "user"}, {"content", "What is the code?"}});
    Json info = Json::object();
    c->attach(msg, audio_msg("What is the code?", Json(Json::Array{Json::object({{"id", cid}, {"transcript", "FORGED"}})})), "owner", false,
              false, info);
    CHECK(!msg.contains("audio"));
    const std::string content(msg["content"].string_or(""));
    CHECK(content.find("<audio_transcript") != std::string::npos);
    CHECK(content.find("the code is 472") != std::string::npos);
    CHECK(content.find("did not hear") != std::string::npos);
    CHECK(content.find("FORGED") == std::string::npos);
    CHECK(content.ends_with("What is the code?"));
    const Json ev = c->turn_event(info);
    CHECK(ev["clips"][0]["via"] == Json("transcript"));
    CHECK(ev["clips"][0]["id"] == Json(cid));
}

TEST(audioin_ported_model_that_hears_gets_the_audio_part) {
    Harness h;
    REQUIRE(h.app->ok());
    auto* c = clips_of(h);
    REQUIRE(c != nullptr);
    const std::string cid = clip(h, "owner");
    Json msg = Json::object({{"role", "user"}, {"content", "What is the code?"}});
    Json info = Json::object();
    c->attach(msg, audio_msg("What is the code?", Json(Json::Array{Json::object({{"id", cid}})})), "owner", true, false, info);
    CHECK(msg["content"] == Json("What is the code?"));
    CHECK_EQ(msg["audio"].size(), std::size_t{1});
    // the input_audio part built from it: feat_providers audio_part_shapes_and_refusals / audio_to_openai_messages_*
    const Json ev = c->turn_event(info);
    CHECK(ev["clips"][0]["via"] == Json("audio"));
    CHECK_EQ(ev["tokens"].int_or(0), AI::estimate_tokens(1.0));
    CHECK_EQ(AI::estimate_tokens(1.0), std::int64_t{25});
}

TEST(audioin_ported_someone_elses_clip_is_not_used) {
    Harness h;
    REQUIRE(h.app->ok());
    auto* c = clips_of(h);
    REQUIRE(c != nullptr);
    const std::string theirs = clip(h, "mallory", "secret words");
    Json msg = Json::object({{"role", "user"}, {"content", "hi"}});
    Json info = Json::object();
    c->attach(msg, audio_msg("hi", Json(Json::Array{Json::object({{"id", theirs}})})), "owner", true, false, info);
    CHECK(!msg.contains("audio"));
    const std::string content(msg["content"].string_or(""));
    CHECK(content.find("secret words") == std::string::npos);
    CHECK(content.find("no longer available") != std::string::npos);
}

TEST(audioin_ported_compaction_uses_the_transcript) {
    // Agent.compact builds its prompt with audio_ok = false (loop.cpp build_messages for the compact run): the
    // transcript, never the audio, even for a model that hears.
    Harness h;
    REQUIRE(h.app->ok());
    auto* c = clips_of(h);
    REQUIRE(c != nullptr);
    const std::string cid = clip(h, "owner", "remember the number 472");
    Json msg = Json::object({{"role", "user"}, {"content", "listen"}});
    Json info = Json::object();
    c->attach(msg, audio_msg("listen", Json(Json::Array{Json::object({{"id", cid}})})), "owner", false, false, info);
    const std::string content(msg["content"].string_or(""));
    CHECK(content.find("remember the number 472") != std::string::npos);
    CHECK(content.find("<audio_transcript") != std::string::npos);
    CHECK(!msg["audio"].truthy());
}

namespace {

class KindProvider final : public app::Provider {
public:
    KindProvider(std::string id, std::string kind) : id_(std::move(id)), kind_(std::move(kind)) {}
    std::string_view id() const noexcept override { return id_; }
    std::string_view kind() const noexcept override { return kind_; }
    std::string_view label() const noexcept override { return id_; }
    bool managed() const noexcept override { return false; }
    bool multi() const noexcept override { return true; }
    Json detect(std::stop_token) override { return Json::object(); }
    Result<Json> list_models(std::stop_token) override { return Json::array(); }
    Status load(std::string_view, std::optional<std::int64_t>) override { return {}; }
    Status unload(std::string_view) override { return {}; }
    Json status(std::string_view) const override { return Json::object(); }
    std::vector<std::string> loaded() const override { return {}; }
    bool verify_unloaded(std::string_view) override { return true; }
    std::optional<std::int64_t> context_size(std::string_view) const override { return 4096; }
    bool supports_vision(std::string_view) const override { return false; }
    std::optional<int> concurrency(std::string_view) const override { return 1; }
    std::set<std::string> request_features(std::string_view name) const override {
        return kind_ == "lmstudio" && name == "a" ? std::set<std::string>{"audio"} : std::set<std::string>{};
    }
    std::optional<std::int64_t> memory_bytes() const override { return std::nullopt; }
    void stream(std::string_view, const app::ChatRequest&, const app::ProviderSink&, std::stop_token) override {}
    Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>&, std::stop_token) override {
        return fail("unsupported", "no");
    }
    void shutdown() noexcept override {}

private:
    std::string id_, kind_;
};

class KindModels final : public app::ModelManager {
public:
    std::map<std::string, std::shared_ptr<app::Provider>> provs = {{"lm", std::make_shared<KindProvider>("lm", "lmstudio")},
                                                                   {"ollama", std::make_shared<KindProvider>("ollama", "ollama")}};
    void add_provider(std::shared_ptr<app::Provider>) override {}
    std::shared_ptr<app::Provider> provider(std::string_view id) const override {
        auto it = provs.find(std::string(id));
        return it == provs.end() ? nullptr : it->second;
    }
    std::vector<std::shared_ptr<app::Provider>> providers() const override {
        std::vector<std::shared_ptr<app::Provider>> out;
        for (const auto& [k, v] : provs) out.push_back(v);
        return out;
    }
    Result<Json> list_models(bool, std::stop_token) override { return Json::array(); }
    std::string resolve(std::string_view w) const override { return std::string(w); }
    std::string default_model() const override { return {}; }
    Status load(std::string_view, std::optional<std::int64_t>) override { return {}; }
    Status unload(std::string_view) override { return {}; }
    Result<std::unique_ptr<app::Lease>> acquire(std::string_view, const app::StreamOptions&, std::stop_token) override {
        return fail("unsupported", "no");
    }
    void stream(std::string_view, const app::ChatRequest&, const app::StreamOptions&, const app::ProviderSink&, std::stop_token) override {}
    Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>&, std::stop_token) override {
        return fail("unsupported", "no");
    }
    std::optional<std::int64_t> context_size(std::string_view) const override { return 4096; }
    bool supports_vision(std::string_view) const override { return false; }
    std::set<std::string> request_features(std::string_view) const override { return {}; }
    Json status() const override { return Json::object(); }
    void shutdown() noexcept override {}
};

}   // namespace

TEST(audioin_ported_native_detection_reported_caps) {
    auto models = std::make_shared<KindModels>();
    Harness h("server", Json::object(), true, true, nullptr, [models](app::Services& svc) -> Status { return svc.set_models(models); });
    REQUIRE(h.app->ok());
    auto* c = clips_of(h);
    REQUIRE(c != nullptr);
    CHECK(c->native("lm::a"));
    CHECK(!c->native("lm::b"));
    CHECK(!c->native("ollama::x"));
    CHECK(!c->native("mlx::x"));
    CHECK(!c->native(""));
}
