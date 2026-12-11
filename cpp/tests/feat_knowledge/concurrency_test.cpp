// Everything at once on one KnowledgeStore (for the ThreadSanitizer build): the built-in embedder, an index build,
// searches of the base being rebuilt, a watched-folder update and a crawl, each on its own thread.
#include <filesystem>
#include <latch>

#include "astrala/base/fs.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "fake_site.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_knowledge;
namespace stdfs = std::filesystem;

TEST(embedder_index_search_watch_and_crawl_run_together) {
    const stdfs::path dir = stdfs::path(ASTRALA_APP_SCRATCH) / "concurrency";
    std::error_code ec;
    stdfs::remove_all(dir, ec);
    const stdfs::path models = dir / "models";
    stdfs::create_directories(models / "embeddings" / "tiny--model-mean");
    for (const auto& e : stdfs::directory_iterator(stdfs::path(ASTRALA_KB_FIXTURES) / "model-mean"))
        stdfs::copy(e.path(), models / "embeddings" / "tiny--model-mean" / e.path().filename(), stdfs::copy_options::recursive, ec);
    const stdfs::path watched = dir / "watched";
    stdfs::create_directories(watched);
    for (int i = 0; i < 6; ++i) REQUIRE(fs::write_file_atomic(watched / std::format("note{}.txt", i), std::format("watched note {} about domes", i), 0600).has_value());
    kbtest::FakeSite site(kbtest::kSitePort, kbtest::site());
    REQUIRE(site.ok());

    auto db = db::Database::open(dir / "kb.db");
    REQUIRE(db.has_value());
    REQUIRE(db->script("CREATE TABLE IF NOT EXISTS kb_sources (\n  id TEXT PRIMARY KEY, kb_id TEXT NOT NULL, kind TEXT NOT NULL, ref TEXT, title TEXT,\n"
                       "  status TEXT, chunks INTEGER DEFAULT 0, bytes INTEGER DEFAULT 0, error TEXT, updated REAL\n);\n"
                       "CREATE TABLE IF NOT EXISTS kb_chunks (\n  id INTEGER PRIMARY KEY AUTOINCREMENT, kb_id TEXT NOT NULL, source_id TEXT NOT NULL, title TEXT, locator TEXT,\n"
                       "  ord INTEGER, text TEXT NOT NULL, emb BLOB\n);\n")
                .has_value());
    EmbeddingsService emb(folder_embedding_models(models), nullptr);
    KnowledgeOptions opt;
    opt.kb_files = dir / "kbfiles";
    opt.data_dir = dir / "nodata";
    opt.extractor = ASTRALA_KB_EXTRACT_BIN;
    opt.work_dir = dir / "work";
    KnowledgeStore store(nullptr, *db, emb, opt);
    const std::string model = "builtin::tiny/model-mean";
    const Json kb1 = Json::object({{"id", "kbconc000001"}, {"name", "One"}, {"retrieval", "hybrid"}, {"embedding_model", model}, {"chunk_size", 200}});
    const Json kb2 = Json::object({{"id", "kbconc000002"}, {"name", "Two"}, {"retrieval", "hybrid"}, {"embedding_model", model}});
    for (int i = 0; i < 8; ++i)
        REQUIRE(store.add_source("kbconc000001", "text", std::format("text {} about the telescope dome and the night sky, number {}", i, i * 7),
                                 std::format("t{}.txt", i))
                    .has_value());
    auto folder = store.add_source("kbconc000002", "folder", watched.string(), "watched");
    REQUIRE(folder.has_value());
    (void)store.start_index(kb2, std::nullopt);
    store.wait("kbconc000002");

    std::latch go(5);
    std::atomic<int> failures{0};
    std::vector<std::jthread> threads;
    threads.emplace_back([&] {   // the embedder
        go.arrive_and_wait();
        for (int i = 0; i < 20; ++i)
            if (!emb.embed(model, {std::format("query {}", i), "the dome"}, "query", {})) ++failures;
    });
    threads.emplace_back([&] {   // index builds, twice
        go.arrive_and_wait();
        for (int i = 0; i < 2; ++i) {
            (void)store.start_index(kb1, std::nullopt);
            store.wait("kbconc000001");
        }
    });
    threads.emplace_back([&] {   // searches of the base being rebuilt, and of the watched base
        go.arrive_and_wait();
        for (int i = 0; i < 30; ++i) {
            SearchRequest r;
            r.kb = i % 2 ? kb1 : kb2;
            r.query = "telescope dome";
            if (!store.search(r, {})) ++failures;
            Json defs = Json::array();
            defs.push_back(kb1);
            defs.push_back(kb2);
            (void)store.search(defs, "night sky", 5, "auto", {});
        }
    });
    threads.emplace_back([&] {   // the watched folder changes
        go.arrive_and_wait();
        for (int i = 0; i < 4; ++i) {
            (void)fs::write_file_atomic(watched / std::format("note{}.txt.tmp", i), std::format("changed note {} about lenses", i), 0600);
            stdfs::rename(watched / std::format("note{}.txt.tmp", i), watched / std::format("note{}.txt", i), ec);
            if (!store.update_docs(kb2, *folder, {std::format("note{}.txt", i)}, {})) ++failures;
        }
    });
    threads.emplace_back([&] {   // a crawl
        go.arrive_and_wait();
        CrawlOptions o;
        o.delay = 0;
        auto c = Crawler::make("http://site.test/", o, true, kbtest::client_to(kbtest::kSitePort));
        if (!c || c->run({}, {}, kbtest::plain()).pages.empty()) ++failures;
    });
    threads.clear();
    CHECK_EQ(failures.load(), 0);
    CHECK_EQ(store.job("kbconc000001")["state"].str(), std::string("done"));
    SearchRequest r;
    r.kb = kb2;
    r.query = "lenses";
    auto found = store.search(r, {});
    REQUIRE(found.has_value());
    CHECK(found->dump().find("lenses") != std::string::npos);
}
