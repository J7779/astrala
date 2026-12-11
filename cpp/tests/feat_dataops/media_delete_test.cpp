// "Delete my data" with the chats and audio packages in the build (2026-12-09 follow-up): the caller's
// conversations, audio items, audio clips and their files go, another account's stay, exactly the rows and folders
// astrala/dataops.delete_user_data removes. 3-D generation and voice cloning were removed on 2026-12-10, but a data
// folder written by an older Astrala still holds their tables (threed_models, audiogen_voices) and the voices folder
// (audiogen/voices/<user>): the test creates them as such a folder has them and checks they are still deleted.
// Compiled with ASTRALA_DATAOPS_WITH_MEDIA only.
#include "test.hpp"

#ifdef ASTRALA_DATAOPS_WITH_MEDIA
#include <format>
#include <filesystem>
#include <fstream>
#include <map>
#include <chrono>
#include <print>
#include <thread>

#include "astrala/db/database.hpp"
#include "support.hpp"

const astrala::app::Feature& astrala_feature_dataops();
const astrala::app::Feature& astrala_feature_audiogen();
const astrala::app::Feature& astrala_feature_audioin();
astrala::app::FeatureSet astrala_features_chats();

using namespace astrala;
namespace stdfs = std::filesystem;
using astrala::testing::TestApp;

namespace {

std::int64_t count(db::Database& d, const std::string& sql) {
    auto r = d.one(sql);
    return r && *r ? (**r).at(0).as_int().value_or(-1) : -1;
}

void touch(const stdfs::path& p) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << "RIFFdata";
}

}   // namespace

TEST(delete_my_data_removes_audio_clips_chats_and_old_voice_and_3d_data) {
    app::Principal u2;
    u2.id = "u2";
    u2.email = "u2@example.com";
    u2.role = app::Role::user;
    std::vector<const app::Feature*> features;
    for (const auto* f : astrala_features_chats()) features.push_back(f);
    features.insert(features.end(), {&astrala_feature_audiogen(), &astrala_feature_audioin(), &astrala_feature_dataops()});
    TestApp t({.features = features, .mode = "server", .principal = u2,
               .scratch = std::string(ASTRALA_DATAOPS_SCRATCH) + "/media-delete", .name = "app"});
    REQUIRE(t.ok());
    // The first maintenance pass (retention purge, clip sweep) starts on a background thread at start-up; let it finish
    // before the old test rows go in, or it may delete some of them in the middle of the test (seen once in 4 runs).
    for (int i = 0; i < 500 && t.services().status().get("feature_maintenance").is_null(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    auto& d = t.services().db();
    const stdfs::path data = t.services().paths().data;
    // Tables of an older data folder (3-D models, cloned voices), as the Python app created them.
    REQUIRE(d.execute("CREATE TABLE IF NOT EXISTS threed_models (id TEXT PRIMARY KEY, user_id TEXT NOT NULL, created REAL NOT NULL)").has_value());
    REQUIRE(d.execute("CREATE TABLE IF NOT EXISTS audiogen_voices (id TEXT PRIMARY KEY, user_id TEXT NOT NULL, name TEXT NOT NULL, created REAL NOT NULL, "
                      "consent INTEGER NOT NULL DEFAULT 0, consent_at REAL, consent_text TEXT)").has_value());
    for (const std::string u : {"u1", "u2"}) {
        REQUIRE(d.execute(std::format("INSERT INTO audiogen_items (id, user_id, created, kind, file_id) VALUES ('i-{0}', '{0}', 1, 'speech', 'f{0}')", u)).has_value());
        REQUIRE(d.execute(std::format("INSERT INTO audiogen_voices (id, user_id, name, created, consent, consent_at, consent_text) "
                                      "VALUES ('v-{0}', '{0}', 'Voice', 1, 1, 1, 'mine')", u)).has_value());
        REQUIRE(d.execute(std::format("INSERT INTO audioin_clips (id, user_id, created) VALUES ('c-{0}', '{0}', 1)", u)).has_value());
        REQUIRE(d.execute(std::format("INSERT INTO threed_models (id, user_id, created) VALUES ('m-{0}', '{0}', 1)", u)).has_value());
        REQUIRE(d.execute(std::format("INSERT INTO audioin_ledger (fid, owner, created) VALUES ('l-{0}', '{0}', 1)", u)).has_value());
        touch(data / "media" / u / std::format("f{}.wav", u));
        touch(data / "media" / u / "clip.wav");
        touch(data / "media" / u / "model.glb");
        touch(data / "audiogen" / "voices" / u / std::format("v-{}.wav", u));
    }
    // a conversation of the caller through the chats package
    auto put = t.put("/api/chats/c-mine", R"({"id": "c-mine", "title": "mine", "messages": [{"role": "user", "content": "hi"}]})");
    REQUIRE(put.status == 200);
    REQUIRE(d.execute("INSERT INTO sessions (id, title, created, updated, user_id) VALUES ('c-other', 'other', 1, 1, 'u1')").has_value());

    // The audio package's own sweeps may drop rows whose files it cannot find (test rows); compare u1 across the
    // delete only, so what is measured is what "delete my data" removes.
    std::map<std::string, std::int64_t> u1_before;
    for (const char* table : {"audiogen_items", "audiogen_voices", "audioin_clips", "threed_models"}) {
        u1_before[table] = count(d, std::format("SELECT COUNT(*) FROM {} WHERE user_id='u1'", table));
    }
    const std::int64_t ledger_before = count(d, "SELECT COUNT(*) FROM audioin_ledger");
    CHECK(u1_before["audiogen_voices"] == 1 && u1_before["audioin_clips"] == 1);
    auto r = t.post("/api/dataops/me/delete", R"({"confirm": "DELETE"})");
    REQUIRE(r.status == 200);
    const Json c = r.json()["deleted"];
    CHECK(c["audiogen_items"].int_or(-1) >= 0);
    CHECK_EQ(c["audiogen_voices"].int_or(0), 1);
    CHECK_EQ(c["audioin_clips"].int_or(0), 1);
    CHECK_EQ(c["threed_models"].int_or(0), 1);
    CHECK_EQ(c["media_files"].int_or(0), 3);
    CHECK_EQ(c["voice_files"].int_or(0), 1);
    CHECK(c.find("audioin_ledger") == nullptr);   // no user_id column: Python leaves it (and its quota rows) alone
    for (const char* table : {"audiogen_items", "audiogen_voices", "audioin_clips", "threed_models"}) {
        CHECK_EQ(count(d, std::format("SELECT COUNT(*) FROM {} WHERE user_id='u2'", table)), 0);
        const auto kept = count(d, std::format("SELECT COUNT(*) FROM {} WHERE user_id='u1'", table));
        if (kept != u1_before[table]) std::println("{}: u1 rows {} (before {})", table, kept, u1_before[table]);
        CHECK_EQ(kept, u1_before[table]);
    }
    CHECK_EQ(count(d, "SELECT COUNT(*) FROM audioin_ledger"), ledger_before);
    CHECK(!stdfs::exists(data / "media" / "u2"));
    CHECK(!stdfs::exists(data / "audiogen" / "voices" / "u2"));
    CHECK(stdfs::exists(data / "media" / "u1" / "clip.wav"));
    CHECK(stdfs::exists(data / "audiogen" / "voices" / "u1" / "v-u1.wav"));
    CHECK_EQ(t.get("/api/chats/c-mine").status, 404);
    CHECK_EQ(count(d, "SELECT COUNT(*) FROM sessions WHERE id='c-other'"), 1);
}
#endif
