// Hostile input and fixed-seed mutation loops (run under ASan/UBSan), retention plan, maintenance, and a
// concurrent writer test for TSan.
#include <random>
#include <thread>
#include <vector>

#include "astrala/app/store_impl.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "chats_internal.hpp"
#include "fixture.hpp"
#include "test.hpp"
#include "db/win_posix.hpp"

using namespace chats_test;
using namespace astrala::feat_chats;
namespace db = astrala::db;

namespace {

std::string mutate(std::mt19937& rng, std::string s) {
    static const std::vector<std::string> pieces = {"*", "**", "_", "`", "```", "~~", "[", "](", ")", "![", "<", ">", "&", "#", "> ",
                                                    "- ", "1. ", "|", "---", "\n", "\n\n", "http://", "https://a.b/", "mailto:",
                                                    "\xc3", "\xa9", "\xff", std::string(1, '\0'), "\t", "\\", "\"", "'", "　",
                                                    "\U0001F600", "    ", "\r"};
    const int ops = 1 + static_cast<int>(rng() % 8);
    for (int i = 0; i < ops; ++i) {
        const std::size_t at = s.empty() ? 0 : rng() % (s.size() + 1);
        switch (rng() % 4) {
            case 0: s.insert(at, pieces[rng() % pieces.size()]); break;
            case 1:
                if (!s.empty()) s.erase(std::min(at, s.size() - 1), 1 + rng() % 4);
                break;
            case 2: s.insert(at, std::string(1 + rng() % 40, pieces[rng() % pieces.size()][0])); break;
            default:
                if (!s.empty()) s[std::min(at, s.size() - 1)] = static_cast<char>(rng() % 256);
        }
    }
    return s;
}

}   // namespace

TEST(share_markdown_mutation_loop) {
    std::mt19937 rng(1234);
    std::string seed = "# T\n\n- a **b** `c`\n  - d\n1. x\n> q\n```py\ncode\n```\n| a | b |\n|---|---|\n| 1 | 2 |\n[l](https://x.y) ![i](http://z)";
    std::size_t ok = 0;
    for (int i = 0; i < 4000; ++i) {
        std::string s = mutate(rng, i % 50 == 0 ? std::string() : seed);
        if (i % 7 == 0) seed = s.size() < 4000 ? s : seed;
        auto md = share_markdown(s);
        auto in = share_inline(s);
        if (md && in) ++ok;
        // whatever the input, nothing executable comes out
        if (md) {
            CHECK(md->find("<script") == std::string::npos);
            CHECK(md->find("href=\"javascript") == std::string::npos);
            CHECK(md->find("<img") == std::string::npos);
        }
    }
    CHECK_EQ(ok, 4000u);
    // deep nesting and huge inputs stay bounded
    CHECK(share_markdown(std::string(200'000, '>') + " x").has_value());
    std::string deep;
    for (int i = 0; i < 300; ++i) deep += std::string(static_cast<std::size_t>(i) * 2, ' ') + "- x\n";
    CHECK(share_markdown(deep).has_value());
    CHECK(share_markdown(std::string(100'000, '*') + "a").has_value());
    CHECK(share_markdown(std::string(50'000, '[') + std::string(50'000, ']')).has_value());
    std::string table = "| a |\n|---|\n";
    for (int i = 0; i < 6000; ++i) table += "| x |\n";
    auto t = share_markdown(table);
    REQUIRE(t);
    CHECK(t->find("rows omitted") != std::string::npos || std::count(t->begin(), t->end(), '\n') < 6000);
}

TEST(attachment_name_mutation_loop) {
    std::mt19937 rng(99);
    for (int i = 0; i < 5000; ++i) {
        const std::string n = attachment_name(mutate(rng, "../../dir\\sub/file.name.txt"));
        CHECK(!n.empty());
        CHECK(n.find('/') == std::string::npos);
        CHECK(n != "." && n != "..");
        CHECK(cp_len(n) <= 200);
    }
}

TEST(extract_refusals_without_spawning) {
    const auto dir = std::filesystem::path(astrala::testing::scratch_base()) / "extract-unit";
    auto video = extract_attachment("a.mkv", std::string_view("\x1a\x45\xdf\xa3rest", 8), dir);
    REQUIRE(!video);
    CHECK_EQ(video.error().status, 415);
    auto dmg = extract_attachment("Installer.dmg", std::string(600, 'x'), dir);
    REQUIRE(!dmg);
    CHECK_EQ(dmg.error().status, 415);
    auto csv = extract_attachment("a.csv", std::string_view("PK\x03\x04\0\0", 6), dir);
    REQUIRE(!csv);
    CHECK_EQ(std::string(csv.error().detail.str()), "This looks like binary data, not CSV.");
}

TEST(extract_mutation_loop_through_child) {
    ::setenv("ASTRALA_CHATS_EXTRACT", ASTRALA_CHATS_EXTRACT_BIN, 1);
    const auto dir = std::filesystem::path(astrala::testing::scratch_base()) / "extract-mut";
    std::mt19937 rng(7);
    const std::string base = "a,b,c\n1,2,3\n\"q\"\"x\",y\n";
    for (int i = 0; i < 40; ++i) {
        const char* names[] = {"x.csv", "x.txt", "x.json", "x.md", "x.html", "x.rtf", "x.eml", "x.docx"};
        auto r = extract_attachment(names[i % 8], mutate(rng, base), dir);
        if (!r) CHECK(r.error().status == 415 || r.error().status == 422 || r.error().status == 413);
    }
    std::error_code ec;
    CHECK(std::filesystem::is_empty(dir, ec));
}

TEST(retention_plan_is_provided) {
    TestApp app(options(true, "retention"));
    REQUIRE(app.ok());
    auto plan = app.services().find<astrala::app::RetentionPlan>();
    REQUIRE(plan != nullptr);
    CHECK_EQ(plan->plan().first, 28.0);
    auto& d = app.services().db();
    REQUIRE(d.execute("INSERT INTO agents (id, data, owner_id, visibility) VALUES ('a7', '{\"retention_days\": 7}', 'alice', 'private'), "
                      "('a9', '{\"retention_days\": \"90\"}', 'bob', 'org'), ('ax', '{\"retention_days\": 5}', 'bob', 'private'), "
                      "('ab', '{\"retention_days\": 0}', 'bob', 'private')"));
    const auto p = plan->plan();
    CHECK_EQ(p.second.size(), 3u);
    const auto r = call(app, "GET", "/api/retention", "", "alice:user");
    CHECK_EQ(r.body, R"({"days":28,"allowed":[7,28,90,0],"agents":{"a7":7,"a9":90}})");
    const auto admin = call(app, "GET", "/api/retention", "", "root:admin");
    CHECK_EQ(admin.body, R"({"days":28,"allowed":[7,28,90,0],"agents":{"a9":90}})");
}

TEST(concurrent_writers_and_readers) {
    TestApp app(options(true, "concurrent"));
    REQUIRE(app.ok());
    std::vector<std::jthread> threads;
    std::atomic<int> failures{0};
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            const std::string who = "user" + std::to_string(t) + ":user";
            for (int i = 0; i < 15; ++i) {
                const std::string id = "c" + std::to_string(t) + "-" + std::to_string(i % 3);
                if (call(app, "PUT", "/api/chats/" + id, R"({"title":"t","messages":[{"role":"user","content":"x"}]})", who).status != 200) ++failures;
                if (call(app, "POST", "/api/chats/" + id + "/meta", R"({"pinned":true,"tags":["a"]})", who).status != 200) ++failures;
                if (call(app, "GET", "/api/chatlist?pinned=1", "", who).status != 200) ++failures;
                if (call(app, "POST", "/api/prompts", R"({"title":"p","text":"x"})", who).status != 200) ++failures;
            }
        });
    }
    threads.clear();
    CHECK_EQ(failures.load(), 0);
    CHECK_EQ(call(app, "GET", "/api/chatlist", "", "user2:user").json()["total"].int_or(-1), 3);
}

TEST(maintenance_removes_old_runs) {
    TestApp app(options(true, "maint"));
    REQUIRE(app.ok());
    REQUIRE(call(app, "POST", "/api/compare/runs", R"({"prompt":"q","answers":[]})", "alice:user").status == 200);
    REQUIRE(call(app, "POST", "/api/compare/runs", R"({"prompt":"old","answers":[]})", "alice:user").status == 200);
    REQUIRE(app.services().db().execute("UPDATE compare_runs SET created=1 WHERE prompt='old'"));
    const astrala::app::Feature* chatx = nullptr;
    for (const auto* f : astrala_features_chats())
        if (f->name == "chatx") chatx = f;
    REQUIRE(chatx != nullptr && chatx->maintenance);
    CHECK_EQ(chatx->maintenance(app.services()).dump(), R"({"compare_runs_removed":1})");
    CHECK_EQ(call(app, "GET", "/api/compare/runs", "", "alice:user").json()["runs"].size(), 1u);
}
