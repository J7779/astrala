// Port of tests/unit/test_knowledge.py (index and search without a server), builder port-u3, see
// cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3): four short documents indexed with a deterministic bag-of-words stand-in embedder
// (64 buckets of a hash of each token, normalised), then BM25, dense and hybrid search, the BM25-only base, and
// removing a source and the base. Python hashed with md5; sha256 here (any fixed hash gives the same rankings on
// this corpus because each query word lands in its own bucket or collides harmlessly; the assertions are rankings).
#include <cmath>
#include <filesystem>
#include <mutex>
#include <set>

#include "astrala/crypto/hash.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/feat_knowledge/retrieval.hpp"
#include "astrala/feat_knowledge/text.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_knowledge;
namespace stdfs = std::filesystem;

namespace {

const std::pair<const char*, const char*> kDocs[] = {
    {"telescope", "The main telescope is a reflector named Wren. It sits under the north dome."},
    {"food", "The cafe sells tomato soup and bread every evening."},
    {"parking", "Visitors park behind the generator shed next to the blue gate."},
    {"safety", "The emergency code is KST-7741. Call it when the dome motor jams."}};

class StubEmbeddings final : public app::Embeddings {
public:
    static constexpr std::size_t kDim = 64;
    struct Call {
        std::string model, kind;
        std::size_t n;
    };
    std::mutex mu;
    std::vector<Call> calls;

    Result<std::vector<std::vector<float>>> embed(std::string_view model, const std::vector<std::string>& texts, std::string_view kind,
                                                  std::stop_token) override {
        {
            std::lock_guard l(mu);
            calls.push_back({std::string(model), std::string(kind), texts.size()});
        }
        std::vector<std::vector<float>> out;
        for (const auto& t : texts) {
            std::vector<float> v(kDim, 0.0f);
            for (const auto& w : tokenize(t)) {
                const auto d = crypto::sha256(std::string_view(w));
                std::size_t h = 0;
                for (std::size_t i = 0; i < 8; ++i) h = (h << 8) | std::to_integer<std::size_t>(d[i]);
                v[h % kDim] += 1.0f;
            }
            double n = 0;
            for (float x : v) n += static_cast<double>(x) * static_cast<double>(x);
            n = std::sqrt(n);
            if (n > 0)
                for (float& x : v) x = static_cast<float>(static_cast<double>(x) / n);
            out.push_back(std::move(v));
        }
        return out;
    }
    Json available() const override { return Json::array(); }
};

struct Built {
    std::optional<db::Database> db;
    StubEmbeddings emb;
    std::unique_ptr<KnowledgeStore> store;
    Json kb;
};

std::unique_ptr<Built> build(std::string_view name, std::string_view retrieval = "hybrid") {
    auto b = std::make_unique<Built>();
    const stdfs::path dir = stdfs::path(ASTRALA_APP_SCRATCH) / "knowledge-ported" / name;
    std::error_code ec;
    stdfs::remove_all(dir, ec);
    stdfs::create_directories(dir);
    auto db = db::Database::open(dir / "kb.db");
    if (!db) return nullptr;
    b->db.emplace(std::move(*db));
    if (!b->db->script("CREATE TABLE IF NOT EXISTS kb_sources (\n  id TEXT PRIMARY KEY, kb_id TEXT NOT NULL, kind TEXT NOT NULL, ref TEXT, title TEXT,\n"
                       "  status TEXT, chunks INTEGER DEFAULT 0, bytes INTEGER DEFAULT 0, error TEXT, updated REAL\n);\n"
                       "CREATE TABLE IF NOT EXISTS kb_chunks (\n  id INTEGER PRIMARY KEY AUTOINCREMENT, kb_id TEXT NOT NULL, source_id TEXT NOT NULL, title TEXT, locator TEXT,\n"
                       "  ord INTEGER, text TEXT NOT NULL, emb BLOB\n);\n"))
        return nullptr;
    KnowledgeOptions opt;
    opt.kb_files = dir / "kbfiles";
    opt.data_dir = dir / "nodata";
    opt.work_dir = dir / "work";
    b->store = std::make_unique<KnowledgeStore>(nullptr, *b->db, b->emb, opt);
    b->kb = new_kb("Test");
    b->kb.set("retrieval", Json(std::string(retrieval)));
    b->kb.set("chunk_size", Json(300));
    b->kb.set("chunk_overlap", Json(0));
    b->kb.set("embedding_model", Json("stub::bow"));
    const std::string id = b->kb["id"].str();
    for (const auto& [title, text] : kDocs)
        if (!b->store->add_source(id, "text", text, title)) return nullptr;
    (void)b->store->start_index(b->kb, std::nullopt);
    b->store->wait(id);
    return b;
}

Json search(Built& b, std::string_view q, std::string_view method) {
    SearchRequest r;
    r.kb = b.kb;
    r.query = std::string(q);
    r.method = std::string(method);
    r.top_k = 3;
    auto out = b.store->search(r, {});
    if (!out) std::fprintf(stderr, "  search failed: %s\n", out.error().message.c_str());
    return out ? *out : Json();
}

}   // namespace

TEST(knowledge_ported_index_and_search_all_methods) {
    auto b = build("all");
    REQUIRE(b != nullptr);
    const std::string id = b->kb["id"].str();
    auto st = b->store->stats(id);
    REQUIRE(st.has_value());
    CHECK_EQ(b->store->job(id)["state"].str(), std::string("done"));
    CHECK_EQ((*st)["chunks"].int_or(-1), 4);
    CHECK_EQ((*st)["embedded"].int_or(-1), 4);
    CHECK_EQ((*st)["source_count"].int_or(-1), 4);
    if ((*st)["chunks"].int_or(-1) != 4) std::fprintf(stderr, "  stats: %s\n", st->dump().c_str());
    for (const auto& c : b->emb.calls) CHECK_EQ(c.kind, std::string("passage"));
    CHECK(!b->emb.calls.empty());
    for (const char* method : {"bm25", "dense", "hybrid"}) {
        Json r = search(*b, "what is the telescope named", method);
        CHECK_EQ(r["method"].str(), std::string(method));
        CHECK_EQ(r["results"][std::size_t{0}]["title"].str(), std::string("telescope"));
    }
    Json bm = search(*b, "generator shed", "bm25")["results"];
    REQUIRE(bm.size() == 1u);   // documents without the words are not returned by keyword search
    CHECK_EQ(bm[std::size_t{0}]["title"].str(), std::string("parking"));
    CHECK_EQ(bm[std::size_t{0}]["score"].double_or(0), 1.0);
    CHECK(bm[std::size_t{0}]["bm25"].double_or(0) > 0);
}

TEST(knowledge_ported_hybrid_fuses_both_rankings) {
    auto b = build("hybrid");
    REQUIRE(b != nullptr);
    Json r = search(*b, "dome", "hybrid")["results"];
    REQUIRE(r.size() >= 2u);
    std::set<std::string> top2 = {r[std::size_t{0}]["title"].str(), r[std::size_t{1}]["title"].str()};
    CHECK((top2 == std::set<std::string>{"telescope", "safety"}));
    CHECK_EQ(r[std::size_t{0}]["score"].double_or(0), 1.0);
    double prev = 2.0;
    for (const auto& x : r.items()) {
        CHECK(!x["dense"].is_null() || !x["bm25"].is_null());
        CHECK(x["score"].double_or(0) <= prev);
        prev = x["score"].double_or(0);
    }
}

TEST(knowledge_ported_bm25_only_kb_has_no_vectors_and_falls_back) {
    auto b = build("bm25", "bm25");
    REQUIRE(b != nullptr);
    CHECK(b->emb.calls.empty());
    CHECK_EQ((*b->store->stats(b->kb["id"].str()))["embedded"].int_or(-1), 0);
    Json r = search(*b, "soup", "dense");
    CHECK_EQ(r["method"].str(), std::string("bm25"));
    CHECK(r["note"].truthy());
    CHECK_EQ(r["results"][std::size_t{0}]["title"].str(), std::string("food"));
}

TEST(knowledge_ported_remove_source_and_empty_kb) {
    auto b = build("remove");
    REQUIRE(b != nullptr);
    const std::string id = b->kb["id"].str();
    auto src = b->store->sources(id);
    REQUIRE(src.has_value());
    std::string sid;
    for (const auto& s : src->items())
        if (s["title"].str() == "parking") sid = s["id"].str();
    REQUIRE(!sid.empty());
    REQUIRE(b->store->remove_source(id, sid).has_value());
    CHECK_EQ(search(*b, "generator shed", "bm25")["results"].size(), 0u);
    REQUIRE(b->store->delete_kb(id).has_value());
    CHECK_EQ((*b->store->stats(id))["chunks"].int_or(-1), 0);
    CHECK_EQ(search(*b, "x", "bm25")["results"].size(), 0u);
}
