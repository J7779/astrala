// Data compatibility with the Python app, both ways, against goldens the Python reference made once on 2026-12-10
// (fixtures/compat/, by the removed compat.py `write`; see docs/status/cleanup2.md):
//   compat_python_rows_read_by_cxx : rows Python wrote (py.db: sessions with organisation fields, unicode, a channel
//                                    row, prompts, compare runs) are read by the C++ store and routes; the redacted
//                                    exports equal Python's (py-export-alice.md / .json, export time aside);
//   compat_cxx_rows_for_python     : rows the C++ routes write are stored as Python stores them and pass the checks
//                                    compat.py `check` made (organisation fields, facets, prompt and run JSON with
//                                    the ensure_ascii column form).
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <regex>

#include "astrala/base/fs.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_dataops/redact.hpp"
#include "astrala/db/schema.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "chats_internal.hpp"
#include "fixture.hpp"
#include "test.hpp"

using namespace chats_test;
namespace db = astrala::db;

namespace {
// A scratch copy of the golden folder (SQLite writes next to a database it opens).
std::string compat_dir() {
    const std::filesystem::path dir = std::filesystem::path(ASTRALA_APP_SCRATCH) / "compat-golden";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    std::filesystem::copy(std::filesystem::path(ASTRALA_CHATS_FIXTURES) / "compat", dir, std::filesystem::copy_options::recursive, ec);
    return dir.string();
}

// The export time stamp is the only part of an export that depends on when it was made.
[[maybe_unused]] std::string without_export_time(const std::string& s) {
    static const std::regex md("_Exported [0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}_");
    static const std::regex js("\"exported\": \"[0-9T:-]+\"");
    return std::regex_replace(std::regex_replace(s, md, "_Exported <time>_"), js, "\"exported\": \"<time>\"");
}
}   // namespace

TEST(compat_python_rows_read_by_cxx) {
    const std::string dir = compat_dir();
    const std::string py = dir + "/py.db";
    auto d = db::Database::open(py);
    REQUIRE(d);
    REQUIRE(db::apply_core_schema(*d));   // a no-op on a Python database
    astrala::feat_chats::ChatStore store(*d);
    auto chat = store.get("py-chat-1", std::string("alice"));
    REQUIRE(chat && *chat);
    const Json& c = **chat;
    CHECK_EQ(std::string(c["title"].str()), "Café ☃ \"q\"");
    CHECK_EQ(std::string(c["messages"][0]["content"].str()), "hello \U0001F600 world");
    CHECK_EQ(c["messages"][1]["stats"].dump(), R"({"tps":1.5})");
    CHECK(c["pinned"].bool_or(false));
    CHECK(c["keep"].bool_or(false));
    CHECK_EQ(std::string(c["folder"].str()), "Work");
    CHECK_EQ(c["tags"].dump(), R"(["red","blue"])");
    CHECK_EQ(c["tree"].dump(), R"({"a":[1]})");
    CHECK(!*store.get("py-chat-1", std::string("bob")));
    auto rows = store.list({.q = "WORLD", .detail = true, .user = "alice", .channels = false});
    REQUIRE(rows);
    CHECK_EQ(rows->size(), 1u);
    CHECK_EQ(*store.count({.user = "alice", .channels = true}), 0);   // put_session never stores channel (Python: 0 too)
    CHECK_EQ(*store.count({.user = "alice"}), 3);
    auto f = store.facets(std::string("alice"));
    CHECK_EQ(f->dump(), R"({"folders":[{"name":"Work","count":1}],"tags":[{"name":"blue","count":1},{"name":"red","count":1}],"archived":0,"pinned":1})");

    // prompts and compare runs through the routes: copy the Python rows into a C++ app's database
    TestApp app(options(true, "compat-read"));
    REQUIRE(app.ok());
    auto& adb = app.services().db();
    REQUIRE(adb.execute("ATTACH DATABASE ? AS py", {db::Value(py)}));
    REQUIRE(adb.execute("INSERT INTO prompts SELECT * FROM py.prompts"));
    REQUIRE(adb.execute("INSERT INTO compare_runs SELECT * FROM py.compare_runs"));
    REQUIRE(adb.execute("INSERT INTO sessions SELECT * FROM py.sessions"));
    REQUIRE(adb.execute("DETACH DATABASE py"));
    (void)adb.execute("UPDATE compare_runs SET created=?", {db::Value(astrala::feat_chats::now_unix())});
    const auto p = call(app, "GET", "/api/prompts", "", "bob:user").json()["prompts"];
    CHECK_EQ(p.size(), 1u);
    CHECK_EQ(std::string(p[0]["id"].str()), "pyprompt00000001");
    CHECK_EQ(std::string(p[0]["text"].str()), "T \u00e9");
    CHECK_EQ(p[0]["tags"].dump(), R"(["a"])");
    CHECK(p[0]["shared"].bool_or(false));
    CHECK(!p[0]["mine"].bool_or(true));
    CHECK_EQ(p[0]["updated"].double_or(0), 2.0);
    const auto run = call(app, "GET", "/api/compare/runs/pyrun00000000001", "", "alice:user").json();
    CHECK_EQ(run["answers"][0].dump(), R"({"model":"m","text":"a"})");
    CHECK(run["council"].is_null());
    CHECK_EQ(call(app, "GET", "/api/chats/py-chat-1", "", "alice:user").status, 200);
    CHECK_EQ(call(app, "GET", "/api/chats/py-chat-1", "", "bob:user").status, 404);
    CHECK_EQ(call(app, "GET", "/api/chatlist?pinned=1", "", "alice:user").json()["total"].int_or(-1), 1);
    CHECK(call(app, "GET", "/api/chats/py-chat-1/share", "", "alice:user").body.find("hello \U0001F600 world") != std::string::npos);

    // Export redaction, byte for byte against Python's analytics.sessions_export + redact.redact of the same rows.
    REQUIRE(app.services().settings().update_settings(Json::object({{"redact_exports", true}})));
#ifdef ASTRALA_CHATS_TEST_DATAOPS
    REQUIRE(app.services().provide<astrala::feat_dataops::Redactor>(std::make_shared<astrala::feat_dataops::Redactor>()));
    for (const std::string fmt : {"md", "json"}) {
        const auto got = call(app, "GET", "/api/export/sessions?format=" + fmt, "", "alice:user");
        CHECK_EQ(got.status, 200);
        auto want = astrala::fs::read_file(dir + "/py-export-alice." + fmt, 64 * 1024 * 1024);
        REQUIRE(want);
        if (without_export_time(got.body) != without_export_time(*want))
            std::fprintf(stderr, "  export %s differs\n   py=%s\n   c =%s\n", fmt.c_str(), want->c_str(), got.body.c_str());
        CHECK(without_export_time(got.body) == without_export_time(*want));
        CHECK(got.body.find("hunter2") == std::string::npos);
    }
#else
    CHECK_EQ(call(app, "GET", "/api/export/sessions", "", "alice:user").status, 503);
    std::fprintf(stderr, "  (redaction byte check skipped: feat_dataops is not in this build)\n");
#endif
}

TEST(compat_cxx_rows_for_python) {
    TestApp app(options(true, "compat-write"));
    REQUIRE(app.ok());
    REQUIRE(call(app, "PUT", "/api/chats/cxx-chat-1",
                 R"({"title":"C++ été \"q\"","agent_id":"default","messages":[{"role":"user","content":"hi 😀"}],"tags":["x","y"]})",
                 "alice:user").status == 200);
    REQUIRE(call(app, "POST", "/api/chats/cxx-chat-1/meta", R"({"pinned":true,"folder":"Dev"})", "alice:user").status == 200);
    REQUIRE(call(app, "POST", "/api/prompts", R"({"title":"CP","text":"body","tags":["t1"]})", "alice:user").status == 200);
    REQUIRE(app.services().db().execute("UPDATE prompts SET id='cxxprompt0000001' WHERE title='CP'"));
    REQUIRE(call(app, "POST", "/api/compare/runs",
                 R"({"prompt":"cxx run","answers":[{"model":"mé","text":"é"}],"council":{"chair":"c","text":"t"},"votes":{"best":0}})",
                 "alice:user").status == 200);
    const std::string out = compat_dir() + "/cxx.db";
    std::remove(out.c_str());
    REQUIRE(app.services().db().execute("VACUUM INTO ?", {db::Value(out)}));

    // What compat.py `check` asserted, on the saved file.
    auto d = db::Database::open(out);
    REQUIRE(d);
    astrala::feat_chats::ChatStore store(*d);
    auto chat = store.get("cxx-chat-1", std::string("alice"));
    REQUIRE(chat && *chat);
    const Json& c = **chat;
    CHECK_EQ(std::string(c["title"].str()), "C++ été \"q\"");
    CHECK_EQ(std::string(c["messages"][0]["content"].str()), "hi \U0001F600");
    CHECK(c["pinned"].bool_or(false) && !c["keep"].bool_or(true));
    CHECK_EQ(std::string(c["folder"].str()), "Dev");
    CHECK_EQ(c["tags"].dump(), R"(["x","y"])");
    CHECK_EQ(std::string(c["user_id"].str()), "alice");
    auto rows = store.list({.q = "hi", .detail = true, .user = "alice"});
    REQUIRE(rows);
    REQUIRE(rows->size() == 1u);
    CHECK_EQ(std::string((*rows)[0]["id"].str()), "cxx-chat-1");
    CHECK_EQ(store.facets(std::string("alice"))->dump(),
             R"({"folders":[{"name":"Dev","count":1}],"tags":[{"name":"x","count":1},{"name":"y","count":1}],"archived":0,"pinned":1})");
    auto meta = store.update_meta("cxx-chat-1", Json::object({{"archived", Json(true)}}), std::string("alice"));
    REQUIRE(meta && *meta);
    CHECK((**meta)["archived"].bool_or(false) && (**meta)["pinned"].bool_or(false));
    // Columns in the form Python writes them (json.dumps with its default separators, ensure_ascii for runs), as
    // the golden py.db has them.
    auto col = [&](std::string_view sql) {
        auto r = d->one(sql);
        return r && *r ? std::string((**r).text_or("v", "<null>")) : std::string("<none>");
    };
    CHECK_EQ(col("SELECT tags AS v FROM sessions WHERE id='cxx-chat-1'"), std::string(R"(["x", "y"])"));
    CHECK_EQ(col("SELECT user_id AS v FROM prompts WHERE id='cxxprompt0000001'"), std::string("alice"));
    CHECK_EQ(col("SELECT tags AS v FROM prompts WHERE id='cxxprompt0000001'"), std::string(R"(["t1"])"));
    CHECK_EQ(col("SELECT CAST(shared AS TEXT) AS v FROM prompts WHERE id='cxxprompt0000001'"), std::string("0"));
    CHECK_EQ(col("SELECT models AS v FROM compare_runs WHERE prompt='cxx run'"), std::string(R"(["m\u00e9"])"));
    CHECK_EQ(col("SELECT votes AS v FROM compare_runs WHERE prompt='cxx run'"), std::string(R"({"best": 0})"));
    const Json answers = Json::parse(col("SELECT answers AS v FROM compare_runs WHERE prompt='cxx run'")).value_or(Json());
    CHECK_EQ(std::string(answers[0]["text"].str()), "é");
    const Json council = Json::parse(col("SELECT council AS v FROM compare_runs WHERE prompt='cxx run'")).value_or(Json());
    CHECK_EQ(std::string(council["chair"].str()), "c");
    // the golden shows these forms are Python's
    auto g = db::Database::open(compat_dir() + "/py.db");
    REQUIRE(g);
    auto gcol = [&](std::string_view sql) {
        auto r = g->one(sql);
        return r && *r ? std::string((**r).text_or("v", "<null>")) : std::string("<none>");
    };
    CHECK_EQ(gcol("SELECT tags AS v FROM sessions WHERE id='py-chat-1'"), std::string(R"(["red", "blue"])"));
    CHECK_EQ(gcol("SELECT votes AS v FROM compare_runs WHERE id='pyrun00000000001'"), std::string(R"({"best": 0})"));
}
