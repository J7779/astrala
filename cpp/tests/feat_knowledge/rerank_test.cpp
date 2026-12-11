// Model reranking ("rerank": "model" + "rerank_model") against Python's (rerank_ref.json, make_rerank_fixture.py):
// a fake SchedulerView answers rerank() with the same known scores as Python's fake endpoint (sha1 of each
// document as sent: at most 100 documents, each cut to 4000 code points), so the final order, the rounded scores,
// the reranker name, the padding beyond MAX_DOCS and the fallback note must all match Python's.
#include <filesystem>

#include "astrala/base/fs.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/feat_knowledge/text.hpp"
#include "astrala/feat_providers/scheduler.hpp"
#include "astrala/app/feature.hpp"
#include "support.hpp"
#include "test.hpp"

astrala::app::FeatureSet astrala_features_knowledge();

using namespace astrala;
using namespace astrala::feat_knowledge;
namespace stdfs = std::filesystem;

namespace {

const stdfs::path kFix = ASTRALA_KB_FIXTURES;

double fake_score(std::string_view doc) {
    const auto d = crypto::sha1(doc);
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v = (v << 8) | std::to_integer<std::uint32_t>(d[static_cast<std::size_t>(i)]);
    return static_cast<double>(v) / 4294967296.0;
}

class FakeScheduler final : public feat_providers::SchedulerView {
public:
    std::vector<feat_providers::SlotInfo> slots() const override { return {}; }
    feat_providers::SchedulerLimits limits() const override { return {}; }
    int generating() const override { return 0; }
    int queued() const override { return 0; }
    Json events() const override { return Json::array(); }
    void log_event(std::string_view, std::string_view, const Json&) override {}
    void add_sweeper(std::function<void(double)> fn) override { sweepers.push_back(std::move(fn)); }
    Result<std::vector<double>> rerank(std::string_view model_id, std::string_view, const std::vector<std::string>& texts,
                                       std::stop_token) override {
        ++calls;
        max_texts = std::max(max_texts, texts.size());
        if (model_id != "fake::rr") return fail("invalid", std::format("Unknown rerank model '{}'.", model_id), 400);
        std::vector<double> out;
        for (std::size_t i = 0; i < texts.size() && i < feat_providers::kRerankMaxDocs; ++i) {
            const auto u = to_u32(texts[i]);
            out.push_back(fake_score(to_utf8(std::u32string_view(u).substr(0, feat_providers::kRerankMaxDocChars))));
        }
        return out;
    }
    std::vector<std::function<void(double)>> sweepers;
    int calls = 0;
    std::size_t max_texts = 0;
};

std::shared_ptr<FakeScheduler>& current_scheduler() {
    static std::shared_ptr<FakeScheduler> s;
    return s;
}

// Stands in for the providers feature (which provides SchedulerView at its install, before order 40).
const app::Feature& fake_scheduler_feature() {
    static const app::Feature f{.name = "test_fake_scheduler", .order = 1, .policy = {}, .schema = {},
                                .install = [](app::Routes&, app::Services& svc) {
                                    current_scheduler() = std::make_shared<FakeScheduler>();
                                    return svc.provide<feat_providers::SchedulerView>(current_scheduler());
                                },
                                .startup = {}, .shutdown = {}, .maintenance = {}};
    return f;
}

testing::TestAppOptions with_scheduler(std::string name) {
    testing::TestAppOptions o;
    o.features.push_back(&fake_scheduler_feature());
    for (const auto* f : astrala_features_knowledge()) o.features.push_back(f);
    o.name = std::move(name);
    o.scratch = ASTRALA_APP_SCRATCH;
    o.listen = false;
    return o;
}

}   // namespace

// manager.sweepers.append(embeddings.sweep): registered with the scheduler, no timer of its own; a sweep with 0
// frees the loaded built-in model at once.
TEST(embedder_sweep_is_registered_with_the_scheduler) {
    testing::TestApp app(with_scheduler("sweeper"));
    REQUIRE(app.ok());
    auto sched = current_scheduler();
    REQUIRE(sched != nullptr);
    CHECK_EQ(sched->sweepers.size(), std::size_t{1});
    const stdfs::path d = stdfs::path(app.services().paths().models) / "embeddings" / "tiny--model-mean";
    stdfs::create_directories(d);
    std::error_code ec;
    for (const auto& e : stdfs::directory_iterator(kFix / "model-mean")) stdfs::copy(e.path(), d / e.path().filename(), stdfs::copy_options::recursive, ec);
    auto emb = app.services().find<EmbeddingsService>();
    REQUIRE(emb != nullptr);
    REQUIRE(emb->embed("builtin::tiny/model-mean", {"a dome"}, "passage", {}).has_value());
    CHECK_EQ(emb->loaded().size(), std::size_t{1});
    sched->sweepers[0](3600);   // used just now: kept
    CHECK_EQ(emb->loaded().size(), std::size_t{1});
    sched->sweepers[0](0);      // force
    CHECK(emb->loaded().empty());
}

TEST(model_reranking_matches_python) {
    const Json ref = [] {
        auto raw = fs::read_file(kFix / "rerank_ref.json", 64u << 20);
        REQUIRE(raw.has_value());
        return Json::parse(*raw, Json::ParseOptions{.max_depth = 64, .max_bytes = 64u << 20}).value_or(Json());
    }();
    REQUIRE(ref.is_object());
    testing::TestApp app(with_scheduler("rerank"));
    REQUIRE(app.ok());
    auto sched = current_scheduler();
    REQUIRE(sched != nullptr);

    const stdfs::path dir = stdfs::path(ASTRALA_APP_SCRATCH) / "rerank-db";
    std::error_code ec;
    stdfs::remove_all(dir, ec);
    stdfs::create_directories(dir);
    stdfs::copy_file(kFix / "kb-py" / "astrala.db", dir / "astrala.db");
    const stdfs::path models = dir / "models";
    stdfs::create_directories(models / "embeddings" / "tiny--model-mean");
    for (const auto& e : stdfs::directory_iterator(kFix / "model-mean"))
        stdfs::copy(e.path(), models / "embeddings" / "tiny--model-mean" / e.path().filename(), stdfs::copy_options::recursive, ec);
    auto db = db::Database::open(dir / "astrala.db");
    REQUIRE(db.has_value());
    EmbeddingsService emb(folder_embedding_models(models), nullptr);
    KnowledgeOptions opt;
    opt.kb_files = kFix / "kb-py" / "kb";
    opt.data_dir = dir / "nodata";
    KnowledgeStore store(&app.services(), *db, emb, opt);

    std::size_t compared = 0, padded = 0;
    for (const auto& s : ref["searches"].items()) {
        SearchRequest req;
        req.kb = ref["kb"];
        req.kb.set("rerank", "model");
        req.kb.set("rerank_model", s["model"]);
        req.query = s["q"].str();
        req.method = "dense";
        req.top_k = s["top_k"].int_or(5);
        auto got = store.search(req, {});
        REQUIRE(got.has_value());
        const Json& want = s["result"];
        CHECK_EQ((*got)["note"].dump(), want["note"].dump());
        CHECK_EQ((*got)["rerank"].dump(), want["rerank"].dump());
        CHECK_EQ((*got)["before"].dump(), want["before"].dump());
        REQUIRE((*got)["results"].size() == want["results"].size());
        for (std::size_t i = 0; i < want["results"].size(); ++i) {
            const Json &g = (*got)["results"][i], &w = want["results"][i];
            ++compared;
            for (const char* key : {"chunk_id", "rerank", "reranker", "first_rank", "score"})
                if (g[key].dump() != w[key].dump()) {
                    std::fprintf(stderr, "  %s %s #%zu %s: %s vs %s\n", s["q"].str().c_str(), s["model"].str().c_str(), i, key, g[key].dump().c_str(),
                                 w[key].dump().c_str());
                    CHECK(false);
                }
            if (w["first_rank"].int_or(0) > 100) ++padded;
        }
    }
    std::fprintf(stderr, "  model rerank: %zu results compared with Python, %zu from beyond MAX_DOCS, %d rerank calls, up to %zu candidates sent\n", compared, padded,
                 sched->calls, sched->max_texts);
    CHECK(sched->max_texts > feat_providers::kRerankMaxDocs);   // the top_k 40 searches exercise the padding
    CHECK(compared > 500);
}
