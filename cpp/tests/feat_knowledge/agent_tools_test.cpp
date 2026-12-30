// With WP-06's agent feature installed (builds that include feat_agent): agent lookups go through StudioStore, and
// the knowledge tools registered with svc.tools() search only what the calling run may use: knowledge_lookup the
// bases of the run's own agent (never another account's base, even when its text matches better), chat_file_search
// only the files the calling account attached to that chat.
#ifdef ASTRALA_KB_WITH_AGENT
#include <chrono>
#include <thread>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "support.hpp"
#include "test.hpp"

astrala::app::FeatureSet astrala_features_knowledge();
const astrala::app::Feature& astrala_feature_agent();

using namespace astrala;

namespace {

class Run final : public app::RunContext {
public:
    std::string sid, aid, user_, empty_, mode_ = "ask";
    Json agent_, settings_ = Json::object();
    const std::string& session_id() const noexcept override { return sid; }
    const std::string& agent_id() const noexcept override { return aid; }
    const Json& agent() const noexcept override { return agent_; }
    const Json& settings() const noexcept override { return settings_; }
    std::string_view mode() const noexcept override { return mode_; }
    const std::string& cwd() const noexcept override { return empty_; }
    const std::string& model_id() const noexcept override { return empty_; }
    const std::string& user() const noexcept override { return user_; }
    const app::Principal* principal() const noexcept override { return nullptr; }
    const app::ToolPolicy* policy() const noexcept override { return nullptr; }
    const Json& channel() const noexcept override { return empty_json_; }
    int depth() const noexcept override { return 0; }
    const std::string& parent() const noexcept override { return empty_; }
    bool temporary() const noexcept override { return false; }
    bool host_ok(std::string_view) const noexcept override { return false; }
    bool send(app::Event) override { return true; }
    Result<std::string> ask_permission(const Json&, const Json&) override { return std::string("allow"); }
    std::stop_token stop_token() const noexcept override { return {}; }
    Json owner_columns() const override { return Json::object({{"user_id", user_}}); }

private:
    Json empty_json_;
};

}   // namespace

TEST(agent_lookups_and_tools_respect_the_calling_account) {
    testing::TestAppOptions o;
    o.features.push_back(&astrala_feature_agent());
    for (const auto* f : astrala_features_knowledge()) o.features.push_back(f);
    o.name = "agenttools";
    o.scratch = ASTRALA_APP_SCRATCH;
    o.listen = false;
    testing::TestApp app(o);
    if (!app.ok()) std::fprintf(stderr, "  app: %s\n", app.error().c_str());
    REQUIRE(app.ok());
    auto& svc = app.services();
    auto studio = svc.find<feat_agent::StudioStore>();
    REQUIRE(studio != nullptr);
    auto& db = svc.db();
    for (const auto& [id, owner, kb, text] : {std::tuple{"agentA", "alice", "kbAAAAAAAAAA", "the secret launch code is pelican seven"},
                                              std::tuple{"agentB", "bob", "kbBBBBBBBBBB", "pelican notes from the harbour"}}) {
        const std::string data = std::format(R"({{"id":"{}","name":"{}","knowledge":[{{"id":"{}","name":"KB {}","retrieval":"bm25"}}]}})", id, id, kb, id);
        REQUIRE(db.execute("INSERT INTO agents (id, owner_id, visibility, data, created, updated) VALUES (?,?,'private',?,1,1)",
                           {db::Value(id), db::Value(owner), db::Value(data)})
                    .has_value());
        auto store = svc.find<feat_knowledge::KnowledgeStore>();
        REQUIRE(store->add_source(kb, "text", text, "t.txt").has_value());
        (void)store->start_index(Json::object({{"id", kb}, {"name", "x"}, {"retrieval", "bm25"}}), std::nullopt);
        store->wait(kb);
    }
    // the adapter answers through StudioStore (same rows, Python's shape)
    auto owner = feat_knowledge::owner_of_kb(&svc, db, "kbAAAAAAAAAA");
    REQUIRE(owner.has_value());
    CHECK_EQ((*owner)["id"].str(), std::string("agentA"));
    CHECK_EQ((*owner)["owner_id"].str(), std::string("alice"));
    CHECK_EQ(owner->dump(), studio->owner_of_kb("kbAAAAAAAAAA")->dump());
    REQUIRE(feat_knowledge::set_kb_embedded(&svc, db, "agentA", "kbAAAAAAAAAA", std::string("builtin::x/y")).has_value());
    CHECK_EQ((*studio->find("agentA"))["knowledge"][0]["embedded_with"].str(), std::string("builtin::x/y"));

    const app::ToolDef* lookup = svc.tools().find("knowledge_lookup");
    const app::ToolDef* chat = svc.tools().find("chat_file_search");
    REQUIRE(lookup != nullptr);
    REQUIRE(chat != nullptr);
    CHECK(lookup->read_only);
    CHECK(chat->read_only);
    CHECK(!lookup->host);
    // bob's run with bob's agent: only kbB, although alice's base matches "launch code pelican" better
    Run bob;
    bob.user_ = "bob";
    bob.aid = "agentB";
    bob.agent_ = *studio->find("agentB");
    REQUIRE(lookup->available(bob));
    auto r = lookup->handler(Json::object({{"query", "launch code pelican"}}), bob);
    REQUIRE(r.has_value());
    CHECK(r->text.find("harbour") != std::string::npos);
    CHECK(r->text.find("secret") == std::string::npos);
    // chat files: alice attaches a file to her chat; bob's run in that chat id sees nothing of it
    REQUIRE(db.execute("INSERT INTO sessions (id, created, updated, user_id) VALUES ('chatA', unixepoch(), unixepoch(), 'alice')").has_value());
    auto store = svc.find<feat_knowledge::KnowledgeStore>();
    const std::string tmp = "kbtmpchatA01";
    REQUIRE(store->add_source(tmp, "text", "the attached contract says ninety days", "contract.md").has_value());
    (void)store->start_index(Json::object({{"id", tmp}, {"name", "contract.md"}, {"retrieval", "bm25"}}), std::nullopt);
    store->wait(tmp);
    REQUIRE(db.execute("INSERT INTO kbx_temp (kb_id, chat_id, user_id, name, created) VALUES (?, 'chatA', 'alice', 'contract.md', 1)", {db::Value(tmp)})
                .has_value());
    Run alice;
    alice.user_ = "alice";
    alice.sid = "chatA";
    REQUIRE(chat->available(alice));
    auto mine = chat->handler(Json::object({{"query", "ninety days"}}), alice);
    REQUIRE(mine.has_value());
    CHECK(mine->text.find("ninety") != std::string::npos);
    Run intruder;
    intruder.user_ = "bob";
    intruder.sid = "chatA";
    CHECK(!chat->available(intruder));
    auto theirs = chat->handler(Json::object({{"query", "ninety days"}}), intruder);
    REQUIRE(theirs.has_value());
    CHECK_EQ(theirs->text, std::string("Nothing in the attached files matches."));
}
#endif
