// Knowledge bases shared with the Python app, both ways:
//  * a base the Python app built (removed make_fixtures.py: kb-py/astrala.db, tiny random BERT, 26 text sources) searched by
//    the C++ store gives the same results as Python did (kb_py_results.json): same chunks in the same order (ties
//    in score may swap), BM25 and rounded scores equal, dense scores within 1e-4;
//  * a base the C++ store builds (kb-cpp/): its search results agree with what the Python app answered on that base
//    (golden kb_cpp_python_results.json, made once by the removed check_cpp_kb.py; see docs/status/cleanup2.md).
// The fixtures (make_fixtures.py output) were made once by the Python reference on 2026-12-10 and are checked in.
#include <algorithm>
#include <cmath>
#include <vector>
#include <filesystem>
#include <fstream>

#include "astrala/base/fs.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_knowledge;
namespace stdfs = std::filesystem;

namespace {

const stdfs::path kFix = ASTRALA_KB_FIXTURES;
const stdfs::path kScratch = stdfs::path(ASTRALA_APP_SCRATCH) / "kbcompat";

Json load(const stdfs::path& p) {
    auto raw = fs::read_file(p, 256u << 20);
    if (!raw) return Json();
    return Json::parse(*raw, Json::ParseOptions{.max_depth = 64, .max_bytes = 256u << 20}).value_or(Json());
}

// <scratch>/models/embeddings/tiny--model-mean = the fixture model
stdfs::path models_dir() {
    const stdfs::path m = kScratch / "models";
    const stdfs::path d = m / "embeddings" / "tiny--model-mean";
    std::error_code ec;
    stdfs::create_directories(d, ec);
    for (const char* f : {"config.json", "model.safetensors", "tokenizer.json", "sentence_bert_config.json", "modules.json", "1_Pooling"}) {
        if (stdfs::exists(kFix / "model-mean" / f, ec))
            stdfs::copy(kFix / "model-mean" / f, d / f, stdfs::copy_options::recursive | stdfs::copy_options::overwrite_existing, ec);
    }
    return m;
}

bool near(const Json& a, const Json& b, double tol) {
    if (a.is_null() || b.is_null()) return a.is_null() && b.is_null();
    return std::fabs(a.double_or(0) - b.double_or(0)) <= tol;
}

}   // namespace

TEST(python_built_kb_gives_python_results) {
    const Json ref = load(kFix / "kb_py_results.json");
    REQUIRE(ref.is_object());
    std::error_code ec;
    stdfs::remove_all(kScratch / "py", ec);
    stdfs::create_directories(kScratch / "py");
    stdfs::copy_file(kFix / "kb-py" / "astrala.db", kScratch / "py" / "astrala.db", stdfs::copy_options::overwrite_existing);
    auto db = db::Database::open(kScratch / "py" / "astrala.db");
    REQUIRE(db.has_value());
    EmbeddingsService emb(folder_embedding_models(models_dir()), nullptr);
    KnowledgeOptions opt;
    opt.kb_files = kFix / "kb-py" / "kb";
    opt.data_dir = kScratch / "nodata";
    KnowledgeStore store(nullptr, *db, emb, opt);
    std::size_t compared = 0, swapped = 0, bad = 0;
    double worst_dense = 0;
    for (const auto& s : ref["searches"].items()) {
        SearchRequest req;
        req.kb = ref["kb"];
        req.query = s["q"].str();
        req.method = s["method"].str();
        req.top_k = 6;
        if (s.contains("rerank")) {
            req.kb.set("rerank", s["rerank"]);
            req.top_k = 4;
        }
        if (s.contains("parent_tokens")) {
            req.kb.set("parent_tokens", s["parent_tokens"]);
            req.top_k = 3;
        }
        auto r = store.search(req, {});
        REQUIRE(r.has_value());
        const Json& want = s["result"];
        if (!((*r)["method"] == want["method"]) || !((*r)["note"] == want["note"]) || (*r)["results"].size() != want["results"].size()) {
            if (bad++ < 5)
                std::fprintf(stderr, "  shape differs for %s / %s: %s vs %s\n", req.query.c_str(), req.method->c_str(), (*r)["note"].dump().c_str(),
                             want["note"].dump().c_str());
            continue;
        }
        for (std::size_t i = 0; i < want["results"].size(); ++i) {
            const Json& g = (*r)["results"][i];
            const Json& w = want["results"][i];
            ++compared;
            if (!(g["chunk_id"] == w["chunk_id"])) {
                // ties: the Python order of equal scores comes from argpartition (not stable); accept a swap of
                // two results with the same score
                if (near(g["score"], w["score"], 1e-9)) {
                    ++swapped;
                    continue;
                }
                if (bad++ < 5)
                    std::fprintf(stderr, "  order differs for %s / %s at %zu: %s (%s) vs %s (%s)\n", req.query.c_str(), req.method->c_str(), i,
                                 g["chunk_id"].dump().c_str(), g["score"].dump().c_str(), w["chunk_id"].dump().c_str(), w["score"].dump().c_str());
                continue;
            }
            const bool dense_ok = near(g["dense"], w["dense"], 1e-4);
            if (!g["dense"].is_null() && !w["dense"].is_null())
                worst_dense = std::max(worst_dense, std::fabs(g["dense"].double_or(0) - w["dense"].double_or(0)));
            // hybrid: reciprocal-rank fusion uses the position in the BM25 list; chunks with equal BM25 scores are
            // ordered by index here and by numpy's argpartition order in Python, which moves fused scores slightly
            const bool fused = *req.method == "hybrid";
            if (fused && !near(g["score"], w["score"], 1e-4)) ++swapped;
            const bool same = near(g["score"], w["score"], fused ? 0.02 : 1e-4) && g["bm25"] == w["bm25"] && dense_ok && g["text"] == w["text"] &&
                              g["title"] == w["title"] && g["locator"] == w["locator"] && g["source_id"] == w["source_id"] && g["kind"] == w["kind"] &&
                              g["ref"] == w["ref"] && g["doc"] == w["doc"] && g["url"] == w["url"] && g["start"] == w["start"] && g["end"] == w["end"] &&
                              g["page"] == w["page"] && g["type"] == w["type"] && g["tags"] == w["tags"] && near(g["date"], w["date"], 1e-6) &&
                              (fused || (g["rerank"] == w["rerank"] && g["first_rank"] == w["first_rank"])) && g["parent_chunks"] == w["parent_chunks"];
            if (!same && bad++ < 5) std::fprintf(stderr, "  result differs:\n   %s\n   %s\n", g.dump().c_str(), w.dump().c_str());
        }
        if (*req.method != "hybrid" && want.contains("before") && !((*r)["before"] == want["before"]) && bad++ < 5) std::fprintf(stderr, "  before differs for %s\n", req.query.c_str());
    }
    std::fprintf(stderr, "  %zu results compared, %zu tie-order differences, max dense diff %.2g\n", compared, swapped, worst_dense);
    CHECK_EQ(bad, std::size_t{0});
    CHECK(compared > 300);
}

TEST(cpp_built_kb_for_python) {
    std::error_code ec;
    const stdfs::path dir = kScratch / "kb-cpp";
    stdfs::remove_all(dir, ec);
    stdfs::create_directories(dir / "kb");
    auto db = db::Database::open(dir / "astrala.db");
    REQUIRE(db.has_value());
    // the core tables (astrala/db.py migration 1, kb part, verbatim)
    REQUIRE(db->script("CREATE TABLE IF NOT EXISTS kb_sources (\n  id TEXT PRIMARY KEY, kb_id TEXT NOT NULL, kind TEXT NOT NULL, ref TEXT, title TEXT,\n"
                       "  status TEXT, chunks INTEGER DEFAULT 0, bytes INTEGER DEFAULT 0, error TEXT, updated REAL\n);\n"
                       "CREATE INDEX IF NOT EXISTS kb_sources_kb ON kb_sources(kb_id);\n"
                       "CREATE TABLE IF NOT EXISTS kb_chunks (\n  id INTEGER PRIMARY KEY AUTOINCREMENT, kb_id TEXT NOT NULL, source_id TEXT NOT NULL, title TEXT, locator TEXT,\n"
                       "  ord INTEGER, text TEXT NOT NULL, emb BLOB\n);\n"
                       "CREATE INDEX IF NOT EXISTS kb_chunks_kb ON kb_chunks(kb_id);\nCREATE INDEX IF NOT EXISTS kb_chunks_source ON kb_chunks(source_id);\n")
                .has_value());
    EmbeddingsService emb(folder_embedding_models(models_dir()), nullptr);
    KnowledgeOptions opt;
    opt.kb_files = dir / "kb";
    opt.data_dir = kScratch / "nodata";
    opt.extractor = ASTRALA_KB_EXTRACT_BIN;
    opt.work_dir = kScratch / "work";
    KnowledgeStore store(nullptr, *db, emb, opt);
    const Json kb = Json::object({{"id", "kbcpp0000001"}, {"name", "Cpp"}, {"retrieval", "hybrid"}, {"embedding_model", "builtin::tiny/model-mean"},
                                  {"chunk_size", 300}, {"chunk_overlap", 50}, {"top_k", 5}, {"embedded_with", Json()}});
    const Json py = load(kFix / "kb_py_results.json");
    REQUIRE(py.is_object());
    // the same texts as the Python base (read back from its files)
    // In the order the golden was made with (fixtures/kb_cpp_file_order.txt): the chunk ids are compared with it, and
    // the order a folder is listed in differs between file systems.
    std::vector<stdfs::path> files;
    {
        const stdfs::path folder = kFix / "kb-py" / "kb" / "kbpy00000001";
        std::ifstream order(kFix / "kb_cpp_file_order.txt");
        for (std::string line; std::getline(order, line);)
            if (!line.empty()) files.push_back(folder / line);
        const auto on_disk = std::distance(stdfs::directory_iterator(folder), stdfs::directory_iterator());
        REQUIRE(static_cast<std::size_t>(on_disk) == files.size());
    }
    for (const auto& path : files) {
        auto t = fs::read_file(path, 1u << 20);
        REQUIRE(t.has_value());
        const std::string name = path.filename().string();
        auto added = store.add_source("kbcpp0000001", "text", *t, name.substr(name.find('-') + 1));
        if (!added) std::fprintf(stderr, "  add_source: %s %s\n", added.error().code.c_str(), added.error().message.c_str());
        REQUIRE(added.has_value());
    }
    (void)store.start_index(kb, std::nullopt);
    store.wait("kbcpp0000001");
    CHECK_EQ(store.job("kbcpp0000001")["state"].str(), std::string("done"));
    auto stats = store.stats("kbcpp0000001");
    REQUIRE(stats.has_value());
    if ((*stats)["embedded"].int_or(0) == 0) {
        auto srcs = store.sources("kbcpp0000001");
        std::fprintf(stderr, "  job %s\n  first source %s\n", store.job("kbcpp0000001").dump().c_str(), srcs ? (*srcs)[0].dump().c_str() : "?");
    }
    CHECK((*stats)["embedded"].int_or(0) > 0);
    Json searches = Json::array();
    std::set<std::string> qs;
    for (const auto& s : py["searches"].items()) qs.insert(s["q"].str());
    for (const auto& q : qs)
        for (const char* method : {"bm25", "dense", "hybrid"}) {
            SearchRequest req;
            req.kb = kb;
            req.query = q;
            req.method = method;
            req.top_k = 6;
            auto r = store.search(req, {});
            REQUIRE(r.has_value());
            searches.push_back(Json::object({{"q", q}, {"method", method}, {"result", *r}}));
        }
    REQUIRE(fs::write_file_atomic(dir / "kb_cpp_results.json", Json::object({{"kb", kb}, {"searches", searches}}).dump(), 0600).has_value());

    // What the Python app answered for the same searches on the base this test builds (golden
    // fixtures/kb_cpp_python_results.json, made once on 2026-12-10 by the removed check_cpp_kb.py): the C++ results
    // must agree as check_cpp_kb.py required (same shape; same chunks unless the scores tie; scores within 1e-4, 0.02
    // for hybrid; equal fields; dense within 1e-4).
    const Json golden = load(kFix / "kb_cpp_python_results.json");
    REQUIRE(golden["searches"].size() == searches.size());
    std::size_t bad = 0, compared = 0, ties = 0;
    for (std::size_t i = 0; i < searches.size(); ++i) {
        const Json& gs = golden["searches"][i];
        const Json& ws = searches[i];
        REQUIRE(gs["q"] == ws["q"] && gs["method"] == ws["method"]);
        const Json& g = gs["result"];
        const Json& w = ws["result"];
        if (!(g["method"] == w["method"]) || !(g["note"] == w["note"]) || g["results"].size() != w["results"].size()) {
            ++bad;
            std::fprintf(stderr, "  shape differs: %s %s\n", ws["q"].str().c_str(), ws["method"].str().c_str());
            continue;
        }
        const bool fused = ws["method"].str() == "hybrid";
        for (std::size_t k = 0; k < g["results"].size(); ++k) {
            const Json& a = g["results"][k];
            const Json& b = w["results"][k];
            ++compared;
            const double diff = std::fabs(a["score"].double_or(0) - b["score"].double_or(0));
            if (!(a["chunk_id"] == b["chunk_id"]) || diff > (fused ? 0.02 : 1e-4)) {
                if (diff < 1e-9) {
                    ++ties;
                    continue;
                }
                ++bad;
                std::fprintf(stderr, "  differs: %s %s %s\n", ws["q"].str().c_str(), ws["method"].str().c_str(), b["chunk_id"].dump().c_str());
                continue;
            }
            if (fused && diff > 1e-4) ++ties;
            for (const char* key : {"text", "title", "locator", "kind", "bm25", "doc", "url", "start", "end", "page", "type", "tags"}) {
                if (!(a[key] == b[key])) {
                    ++bad;
                    std::fprintf(stderr, "  field %s differs\n", key);
                }
            }
            // source ids are random per build and the file path names the build folder: the same file name
            // "<source id>-<name>" under the base's folder on both sides
            auto file_of = [](const Json& r) {
                const std::string ref = r["ref"].str(), sid = r["source_id"].str();
                const std::string base = stdfs::path(ref).filename().string();
                const bool ok = sid.size() == 12 && base.starts_with(sid + "-") && stdfs::path(ref).parent_path().filename() == "kbcpp0000001";
                return ok ? base.substr(sid.size() + 1) : std::string("<bad ref>");
            };
            if (file_of(a) != file_of(b) || file_of(b) == "<bad ref>") {
                ++bad;
                std::fprintf(stderr, "  ref differs: %s / %s\n", a["ref"].str().c_str(), b["ref"].str().c_str());
            }
            if (!near(a["dense"], b["dense"], 1e-4)) ++bad;
        }
    }
    std::fprintf(stderr, "  %zu results compared with Python's on the C++ base, %zu tie-order differences\n", compared, ties);
    CHECK_EQ(bad, std::size_t{0});
    CHECK(compared >= 250);
}
