// Port of tests/unit/test_knowledgex.py (builder port-u2b, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u2b)): reranking (fallback,
// model through the provider package's SchedulerView, failure), query rewriting / multi-query through a fake
// ModelManager, small-to-big parents, metadata filters, chunk positions and citations, chunk edits surviving a
// re-index, the IVF index, audio through a transcriber, the extraction of pptx / HTML / EPUB / e-mail / RTF / JSON
// lines / front matter, and tests/unit/test_chatx.py test_pdf_pages (the PDF made by Python's make_pdf).
// The stand-in embedder hashes each token into one of 64 buckets (Python: md5; sha256 here: the assertions are
// rankings that do not depend on which fixed hash is used).
#include <algorithm>
#include <cmath>
#include <functional>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <format>
#include <mutex>
#include <random>
#include <set>

#include "astrala/app/feature.hpp"
#include "astrala/app/provider.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/db/database.hpp"
#include "astrala/docs/extract.hpp"
#include "astrala/docs/html_text.hpp"
#include "astrala/docs/zip.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/feat_knowledge/retrieval.hpp"
#include "astrala/feat_knowledge/text.hpp"
#include "astrala/feat_providers/scheduler.hpp"
#include "astrala/proc/process.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_knowledge;
namespace stdfs = std::filesystem;

namespace {

const std::vector<std::pair<std::string, std::string>> kDocs = {
    {"telescope", "The main telescope is a reflector named Wren. It sits under the north dome."},
    {"food", "The cafe sells tomato soup and bread every evening."},
    {"parking", "Visitors park behind the generator shed next to the blue gate."},
    {"safety", "The emergency code is KST-7741. Call it when the dome motor jams."}};

// Set by a test that needs a fixed first-stage order: a text -> vector override.
std::function<std::optional<std::vector<float>>(const std::string&)>& g_embed_override() {
    static std::function<std::optional<std::vector<float>>(const std::string&)> f;
    return f;
}

class StubEmbeddings final : public app::Embeddings {
public:
    static constexpr std::size_t kDim = 64;
    Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>& texts, std::string_view,
                                                  std::stop_token) override {
        std::vector<std::vector<float>> out;
        for (const auto& t : texts) {
            if (g_embed_override()) {
                if (auto v = g_embed_override()(t)) {
                    out.push_back(std::move(*v));
                    continue;
                }
            }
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

// FakeManager of the Python test: answers every generation with `reply` and records the messages.
class FakeModels final : public app::ModelManager {
public:
    std::mutex mu;
    std::string reply;
    std::vector<Json> calls;   // the messages of each stream() call
    void add_provider(std::shared_ptr<app::Provider>) override {}
    std::shared_ptr<app::Provider> provider(std::string_view) const override { return nullptr; }
    std::vector<std::shared_ptr<app::Provider>> providers() const override { return {}; }
    Result<Json> list_models(bool, std::stop_token) override { return Json::array(); }
    std::string resolve(std::string_view w) const override { return std::string(w); }
    std::string default_model() const override { return "fake::m"; }
    Status load(std::string_view, std::optional<std::int64_t>) override { return {}; }
    Status unload(std::string_view) override { return {}; }
    Result<std::unique_ptr<app::Lease>> acquire(std::string_view, const app::StreamOptions&, std::stop_token) override {
        return fail("unsupported", "no");
    }
    void stream(std::string_view, const app::ChatRequest& request, const app::StreamOptions&, const app::ProviderSink& sink,
                std::stop_token) override {
        std::string r;
        {
            std::lock_guard l(mu);
            calls.push_back(request.messages);
            r = reply;
        }
        app::ProviderEvent t;
        t.kind = app::ProviderEvent::Kind::text;
        t.text = r;
        if (!sink(t)) return;
        app::ProviderEvent d;
        d.kind = app::ProviderEvent::Kind::done;
        (void)sink(d);
    }
    Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>&, std::stop_token) override {
        return fail("unsupported", "no");
    }
    std::optional<std::int64_t> context_size(std::string_view) const override { return 4096; }
    bool supports_vision(std::string_view) const override { return false; }
    std::set<std::string> request_features(std::string_view) const override { return {}; }
    Json status() const override { return Json::object(); }
    void shutdown() noexcept override {}
};

// The model reranker (rerank.model_scores): scores by a word in each document, or a scripted failure.
class FakeScheduler final : public feat_providers::SchedulerView {
public:
    std::mutex mu;
    std::optional<Error> failure;
    std::vector<std::string> models, queries;
    std::vector<std::size_t> sizes;
    std::vector<feat_providers::SlotInfo> slots() const override { return {}; }
    feat_providers::SchedulerLimits limits() const override { return {}; }
    int generating() const override { return 0; }
    int queued() const override { return 0; }
    Json events() const override { return Json::array(); }
    void log_event(std::string_view, std::string_view, const Json&) override {}
    void add_sweeper(std::function<void(double)>) override {}
    Result<std::vector<double>> rerank(std::string_view model_id, std::string_view query, const std::vector<std::string>& texts,
                                       std::stop_token) override {
        std::lock_guard l(mu);
        models.emplace_back(model_id);
        queries.emplace_back(query);
        sizes.push_back(texts.size());
        if (failure) return std::unexpected(*failure);
        std::vector<double> out;   // Python's endpoint: a -2.0, b 5.0, c 1.0
        for (const auto& t : texts)
            out.push_back(t.find("alpha") != std::string::npos ? -2.0 : t.find("beta") != std::string::npos ? 5.0 : 1.0);
        return out;
    }
};

std::shared_ptr<FakeModels>& g_models() {
    static std::shared_ptr<FakeModels> m;
    return m;
}
std::shared_ptr<FakeScheduler>& g_sched() {
    static std::shared_ptr<FakeScheduler> s;
    return s;
}

const app::Feature& plumbing() {
    static const app::Feature f{.name = "kx_ported_plumbing", .order = 1, .policy = {}, .schema = {},
                                .install = [](app::Routes&, app::Services& svc) -> Status {
                                    g_models() = std::make_shared<FakeModels>();
                                    g_sched() = std::make_shared<FakeScheduler>();
                                    if (auto s = svc.set_models(g_models()); !s) return s;
                                    return svc.provide<feat_providers::SchedulerView>(g_sched());
                                },
                                .startup = {}, .shutdown = {}, .maintenance = {}};
    return f;
}

std::unique_ptr<testing::TestApp> make_app(std::string name) {
    testing::TestAppOptions o;
    o.features.push_back(&plumbing());
    o.name = std::move(name);
    o.scratch = ASTRALA_APP_SCRATCH;
    o.listen = false;
    return std::make_unique<testing::TestApp>(std::move(o));
}

struct Built {
    std::unique_ptr<testing::TestApp> app;   // null: the store has no services (Python: no manager)
    std::optional<db::Database> db;
    StubEmbeddings emb;
    std::unique_ptr<KnowledgeStore> store;
    Json kb;
    std::string id() const { return kb["id"].str(); }
    void reindex() {
        (void)store->start_index(kb, std::nullopt);
        store->wait(id());
    }
};

struct Doc {
    std::string title, data;
    bool upload = false;
};

// make(tmp_path, docs, manager, **kbopts): chunk_size 300, overlap 0, then one index run.
std::unique_ptr<Built> make(std::string name, const std::vector<Doc>& docs, bool with_app, Json opts = Json::object()) {
    auto b = std::make_unique<Built>();
    const stdfs::path dir = stdfs::path(ASTRALA_APP_SCRATCH) / "knowledgex-ported" / name;
    std::error_code ec;
    stdfs::remove_all(dir, ec);
    stdfs::create_directories(dir);
    if (with_app) {
        b->app = make_app("kx-" + name);
        if (!b->app->ok()) {
            std::fprintf(stderr, "  TestApp: %s\n", b->app->error().c_str());
            return nullptr;
        }
    }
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
    opt.extractor = ASTRALA_KB_EXTRACT_BIN;
    stdfs::create_directories(opt.work_dir);
    b->store = std::make_unique<KnowledgeStore>(with_app ? &b->app->services() : nullptr, *b->db, b->emb, opt);
    b->kb = new_kb("T");
    b->kb.set("chunk_size", Json(300));
    b->kb.set("chunk_overlap", Json(0));
    b->kb.set("embedding_model", Json("stub::bow"));
    for (const auto& [k, v] : opts.members()) b->kb.set(k, v);
    for (const auto& d : docs) {
        auto r = d.upload ? b->store->add_source(b->id(), "upload", "", d.title, std::string_view(d.data))
                          : b->store->add_source(b->id(), "text", d.data, d.title);
        if (!r) {
            std::fprintf(stderr, "  add_source %s: %s\n", d.title.c_str(), r.error().message.c_str());
            return nullptr;
        }
    }
    b->reindex();
    if (const auto srcs = b->store->sources(b->id())) {   // what was not indexed, and why
        for (const auto& s : srcs->items())
            if (s["status"].str() != "indexed" && !s["title"].str().starts_with("bad"))
                std::fprintf(stderr, "  %s: source %s is %s: %s\n", name.c_str(), s["title"].str().c_str(), s["status"].dump().c_str(), s["error"].dump().c_str());
    }
    return b;
}
std::vector<Doc> base_docs() {
    std::vector<Doc> v;
    for (const auto& [t, d] : kDocs) v.push_back({t, d, false});
    return v;
}

Json search(Built& b, std::string_view q, std::optional<std::string> method, std::int64_t k, Json filters = Json(),
            std::optional<std::string> rerank = std::nullopt, Json context = Json(), Json overrides = Json()) {
    SearchRequest r;
    r.kb = b.kb;
    r.query = std::string(q);
    r.method = std::move(method);
    r.top_k = k;
    r.filters = std::move(filters);
    r.rerank = std::move(rerank);
    r.context = std::move(context);
    r.overrides = std::move(overrides);
    auto out = b.store->search(r, {});
    if (!out) std::fprintf(stderr, "  search failed: %s\n", out.error().message.c_str());
    return out ? *out : Json();
}
Json J(std::string_view s) { return Json::parse(s).value_or(Json()); }
std::span<const std::byte> bytes(std::string_view s) { return std::as_bytes(std::span(s.data(), s.size())); }
std::string zip(const std::vector<std::pair<std::string, std::string>>& members) {
    auto w = docs::ZipWriter::to_memory(true);
    for (const auto& [n, d] : members)
        if (!w.add(n, d)) return {};
    if (!w.finish()) return {};
    return w.take();
}

}   // namespace

// ------------------------------------------------------------------ 1. reranking

// Python reranks two candidates given in this order; here the first stage puts them in the same order (dense
// search with fixed vectors: the paint document equals the query vector), then the fallback reranker swaps them.
TEST(knowledgex_ported_fallback_rerank_prefers_phrase_and_coverage) {
    const std::vector<std::string> texts = {"blue gate paint is sold at the shop", "the generator shed sits next to the blue gate"};
    const auto s = fallback_scores("generator shed blue gate", {"\n" + texts[0], "\n" + texts[1]});
    REQUIRE(s.size() == 2u);
    CHECK(s[1] > s[0]);
    g_embed_override() = [](const std::string& t) -> std::optional<std::vector<float>> {
        std::vector<float> v(StubEmbeddings::kDim, 0.0f);
        if (t.find("sits") != std::string::npos) {   // the shed document
            v[0] = 0.6f;
            v[1] = 0.8f;
        }
        else {
            v[0] = 1.0f;
        }                                                    // the paint document and the query
        return v;
    };
    struct Reset {
        ~Reset() { g_embed_override() = nullptr; }
    } reset;
    auto b = make("fallback", {{"p1", texts[0], false}, {"p2", texts[1], false}}, false);
    REQUIRE(b != nullptr);
    const Json first = search(*b, "generator shed blue gate", "dense", 2);
    REQUIRE(first["results"].size() == 2u);
    REQUIRE(first["results"][std::size_t{0}]["text"].str() == texts[0]);   // the Python input order
    const Json r = search(*b, "generator shed blue gate", "dense", 2, Json(), "fallback");
    CHECK(r["note"].is_null());
    REQUIRE(r["results"].size() == 2u);
    const Json& top = r["results"][std::size_t{0}];
    CHECK(top["text"].str().starts_with("the generator shed"));
    CHECK_EQ(top["first_rank"].int_or(0), 2);
    CHECK_EQ(top["reranker"].str(), std::string("fallback"));
    const double second = r["results"][std::size_t{1}]["rerank"].double_or(-1);
    CHECK(second >= 0 && second <= 1);
}

// The HTTP half (/v1/rerank 404 then /rerank, the body's model / documents) is the provider's:
// rerank_through_the_provider_with_its_key_and_fallback_path (feat_providers/stream_test.cpp). Here: the store asks
// the scheduler with the model id and query, and orders by the scores (-2, 5, 1 -> b, c, a).
TEST(knowledgex_ported_model_rerank_through_rerank_endpoint) {
    auto b = make("model-rerank", {{"", "alpha word", false}, {"", "beta word", false}, {"", "gamma word", false}}, true,
                  Json::object({{"rerank", "model"}, {"rerank_model", "rr::bge-reranker"}}));
    REQUIRE(b != nullptr);
    const Json r = search(*b, "word", "bm25", 3);
    CHECK(r["note"].is_null());
    REQUIRE(r["results"].size() == 3u);
    CHECK_EQ(r["results"][std::size_t{0}]["text"].str(), std::string("beta word"));
    CHECK_EQ(r["results"][std::size_t{1}]["text"].str(), std::string("gamma word"));
    CHECK_EQ(r["results"][std::size_t{2}]["text"].str(), std::string("alpha word"));
    CHECK_EQ(r["results"][std::size_t{0}]["reranker"].str(), std::string("model"));
    CHECK_EQ(r["rerank"].str(), std::string("model"));
    auto& s = *g_sched();
    std::lock_guard l(s.mu);
    REQUIRE(s.models.size() == 1u);
    CHECK_EQ(s.models[0], std::string("rr::bge-reranker"));
    CHECK_EQ(s.queries[0], std::string("word"));
    CHECK_EQ(s.sizes[0], std::size_t{3});
}

TEST(knowledgex_ported_model_rerank_failure_falls_back) {
    auto b = make("model-rerank-fail", {{"", "rerank failure alpha", false}}, true, Json::object({{"rerank", "model"}, {"rerank_model", "rr::x"}}));
    REQUIRE(b != nullptr);
    g_sched()->failure = Error{"unavailable", "the rerank endpoint answered HTTP 500", 502};
    const Json r = search(*b, "alpha", "bm25", 1);
    CHECK(r["note"].str().find("failed") != std::string::npos);
    CHECK_EQ(r["results"][std::size_t{0}]["reranker"].str(), std::string("fallback"));
    // no manager (Python: manager=None, "nope::x")
    auto n = make("model-rerank-none", {{"", "xylophone", false}}, false, Json::object({{"rerank", "model"}, {"rerank_model", "nope::x"}}));
    REQUIRE(n != nullptr);
    const Json r2 = search(*n, "xylophone", "bm25", 1);
    CHECK(r2["note"].str().find("Unknown rerank model") != std::string::npos);
    CHECK_EQ(r2["results"][std::size_t{0}]["reranker"].str(), std::string("fallback"));
}

TEST(knowledgex_ported_search_with_rerank_reports_before_order) {
    auto b = make("rerank-before", base_docs(), false, Json::object({{"rerank", "fallback"}}));
    REQUIRE(b != nullptr);
    const Json r = search(*b, "dome motor emergency code", std::nullopt, 3);
    CHECK_EQ(r["rerank"].str(), std::string("fallback"));
    CHECK(r["before"].truthy());
    REQUIRE(r["results"].size() > 0u);
    CHECK_EQ(r["results"][std::size_t{0}]["title"].str(), std::string("safety"));
    CHECK(r["results"][std::size_t{0}]["score"].double_or(0) == 1.0);
    CHECK(r["results"][std::size_t{0}].contains("first_rank"));
    const Json off = search(*b, "dome motor emergency code", std::nullopt, 3, Json(), "off");
    CHECK(!off.contains("before"));
    CHECK(!off.contains("rerank"));
}

// ------------------------------------------------------------------ 2. rewrite, multi-query, parents, filters

TEST(knowledgex_ported_rewrite_uses_context_and_multi_query) {
    auto b = make("rewrite", base_docs(), true, Json::object({{"rewrite", true}, {"multi_query", 2}}));
    REQUIRE(b != nullptr);
    auto& m = *g_models();
    m.reply = R"(Sure: {"query": "telescope name", "alternates": ["what is the reflector called", "telescope name"]})";
    const Json ctx = J(R"([{"role":"user","content":"tell me about the telescope"},{"role":"assistant","content":"It is a reflector."}])");
    const Json r = search(*b, "what is it called?", std::nullopt, 2, Json(), std::nullopt, ctx);
    CHECK(r["queries"] == J(R"(["telescope name","what is the reflector called"])"));
    CHECK_EQ(r["results"][std::size_t{0}]["title"].str(), std::string("telescope"));
    {
        std::lock_guard l(m.mu);
        REQUIRE(m.calls.size() == 1u);
        CHECK(m.calls[0][std::size_t{1}]["content"].str().find("tell me about the telescope") != std::string::npos);
    }
    // off by default: no model call
    auto b2 = make("rewrite-off", base_docs(), true);
    REQUIRE(b2 != nullptr);
    auto& m2 = *g_models();   // the second app's manager
    (void)search(*b2, "what is it called?", std::nullopt, 2, Json(), std::nullopt, ctx);
    std::lock_guard l(m2.mu);
    CHECK(m2.calls.empty());
}

TEST(knowledgex_ported_rewrite_failure_is_harmless) {
    auto b = make("rewrite-fail", base_docs(), true, Json::object({{"rewrite", true}}));
    REQUIRE(b != nullptr);
    g_models()->reply = "not json at all";
    const Json r = search(*b, "generator shed", "bm25", 2);
    CHECK_EQ(r["results"][std::size_t{0}]["title"].str(), std::string("parking"));
    CHECK(!r.contains("queries"));
}

TEST(knowledgex_ported_small_to_big_returns_parent_section) {
    std::string text = "# Engines\n\n";
    for (int i = 0; i < 12; ++i) text += std::format("{}Paragraph {} about the engine room and its valve number {}.", i ? "\n\n" : "", i, i);
    text += "\n\n# Kitchen\n\nThe kitchen has a red kettle.";
    auto b = make("parents", {{"manual.md", text, false}}, false, Json::object({{"chunk_size", 200}, {"parent_tokens", 150}}));
    REQUIRE(b != nullptr);
    const Json r = search(*b, "valve number 6", "bm25", 1);
    REQUIRE(r["results"].size() == 1u);
    const Json& hit = r["results"][std::size_t{0}];
    CHECK(hit["match"].str().find("valve number 6") != std::string::npos);
    CHECK(char_len(hit["text"].str()) > char_len(hit["match"].str()));
    CHECK(hit["parent_chunks"].int_or(0) > 1);
    CHECK(hit["text"].str().find("kettle") == std::string::npos);
    CHECK_EQ(hit["locator"].str(), std::string("Engines"));
    CHECK(char_len(hit["text"].str()) <= 150 * 4 + 50);
}

TEST(knowledgex_ported_filters_by_source_type_tag_date) {
    const std::string md_new = "---\ntitle: Release notes\ndate: 2026-05-01\ntags: [release, Product]\n---\n# Notes\n\nThe release adds dark mode.";
    const std::string md_old = "---\ndate: 2020-01-01\ntags:\n  - archive\n---\nThe old release had no dark mode.";
    const std::string html = "<html><head><title>Site</title><script>var dark='mode'</script></head><body><main><p>Dark mode toggle lives in "
                             "settings.</p></main></body></html>";
    auto b = make("filters", {{"new.md", md_new, true}, {"old.md", md_old, true}, {"page.html", html, true}}, false);
    REQUIRE(b != nullptr);
    auto titles = [&](Json f) {
        std::vector<std::string> out;
        for (const auto& x : search(*b, "dark mode", "bm25", 5, std::move(f))["results"].items()) out.push_back(x["title"].str());
        std::ranges::sort(out);
        return out;
    };
    using V = std::vector<std::string>;
    CHECK((titles(Json()) == V{"new.md", "old.md", "page.html"}));
    CHECK((titles(J(R"({"tag":"release"})")) == V{"new.md"}));
    CHECK((titles(J(R"({"tag":["archive","product"]})")) == V{"new.md", "old.md"}));
    CHECK((titles(J(R"({"type":"html"})")) == V{"page.html"}));
    CHECK((titles(J(R"({"type":["markdown"]})")) == V{"new.md", "old.md"}));
    CHECK((titles(J(R"({"date_from":"2025-01-01","type":"markdown"})")) == V{"new.md"}));
    CHECK((titles(J(R"({"date_to":"2021-01-01"})")) == V{"old.md"}));
    CHECK((titles(J(R"({"source":"old"})")) == V{"old.md"}));
    const Json res = search(*b, "dark mode", "bm25", 5, J(R"({"tag":"release"})"));
    CHECK(res["filters"] == J(R"({"tag":["release"]})"));
    CHECK(res["results"][std::size_t{0}]["tags"] == J(R"(["product","release"])"));
    const Json page = search(*b, "toggle", "bm25", 5)["results"][std::size_t{0}];
    CHECK(page["text"].str().find("var dark") == std::string::npos);
    CHECK_EQ(page["type"].str(), std::string("html"));
}

TEST(knowledgex_ported_chunk_positions_pages_and_citations) {
    std::string text = "[page 1]\nAlpha intro.\n\n[page 2]\n";
    for (int i = 0; i < 20; ++i) text += "Beta line about orbit. ";
    text += "\n\n[page 3]\nGamma ends here with comets.";
    const auto chunks = chunk_text(text, 200, 0);
    REQUIRE(!chunks.empty());
    for (const auto& ch : chunks) {
        REQUIRE(ch.start.has_value() && ch.end.has_value());
        const std::string head = prefix_chars(ch.text, 20);
        CHECK(text.substr(static_cast<std::size_t>(*ch.start), static_cast<std::size_t>(*ch.end - *ch.start)).starts_with(head));
    }
    CHECK(chunks.front().page == std::optional<std::int64_t>(1));
    CHECK((chunks.back().page == std::optional<std::int64_t>(2) || chunks.back().page == std::optional<std::int64_t>(3)));
    auto b = make("citations", {{"book.txt", text, false}}, false, Json::object({{"chunk_size", 200}}));
    REQUIRE(b != nullptr);
    const Json r = search(*b, "comets", "bm25", 1)["results"];
    REQUIRE(r.size() == 1u);
    const Json cite = public_sources(r)[std::size_t{0}];
    const auto page = cite["page"].int_or(0);
    CHECK((page == 2 || page == 3));
    CHECK(cite["chunk_id"].truthy());
    CHECK(cite["source_id"].truthy());
    CHECK(cite["end"].int_or(0) > cite["start"].int_or(0));
}

TEST(knowledgex_ported_edits_and_disabled_chunks_survive_reindex) {
    auto b = make("edits", base_docs(), false);
    REQUIRE(b != nullptr);
    const Json hit = search(*b, "tomato soup", "bm25", 1)["results"][std::size_t{0}];
    const std::string src = hit["source_id"].str();
    auto row = b->db->one("SELECT doc FROM kbx_chunks WHERE chunk_id=?", {db::Value(hit["chunk_id"].int_or(0))});
    if (!row || !*row) std::fprintf(stderr, "  hit %s, %s\n", hit.dump().c_str(), row ? "no such row" : row.error().message.c_str());
    REQUIRE(row && *row);
    const std::string doc((*row)->text_or("doc", ""));
    REQUIRE(b->db->execute("INSERT OR REPLACE INTO kbx_edits (source_id,doc,ord,orig,text,disabled) VALUES (?,?,?,?,?,?)",
                           {db::Value(src), db::Value(doc), db::Value(0LL), db::Value(edit_key(kDocs[1].second)), db::Value(), db::Value(1LL)})
                .has_value());
    b->reindex();
    CHECK_EQ(search(*b, "tomato soup", "bm25", 3)["results"].size(), 0u);
}

// ------------------------------------------------------------------ 7. ANN

TEST(knowledgex_ported_ivf_recall_and_auto_switch) {
    constexpr std::size_t kN = 6000, kD = 32, kC = 50;
    std::mt19937 rng(1);
    std::normal_distribution<double> unit(0.0, 1.0);
    std::uniform_int_distribution<std::size_t> pick(0, kC - 1);
    std::vector<double> centers(kC * kD);
    for (auto& x : centers) x = unit(rng);
    std::vector<float> m(kN * kD);
    auto normalise = [](std::span<float> v) {
        double n = 0;
        for (float x : v) n += static_cast<double>(x) * static_cast<double>(x);
        n = std::sqrt(n);
        for (float& x : v) x = static_cast<float>(static_cast<double>(x) / n);
    };
    for (std::size_t i = 0; i < kN; ++i) {
        const std::size_t c = pick(rng);
        for (std::size_t d = 0; d < kD; ++d) m[i * kD + d] = static_cast<float>(centers[c * kD + d] + 0.3 * unit(rng));
        normalise(std::span(m).subspan(i * kD, kD));
    }
    const Ivf ivf(m, kN, kD);
    std::size_t hits = 0;
    for (std::size_t qi = 0; qi < 40; ++qi) {
        std::vector<float> q(kD);
        for (std::size_t d = 0; d < kD; ++d) q[d] = m[qi * 100 * kD + d] + static_cast<float>(0.05 * unit(rng));
        normalise(q);
        const auto exact_sims = mat_vec(m, kN, kD, q);
        const auto top = top_k_indices(exact_sims, 10);
        const std::set<std::size_t> exact(top.begin(), top.end());
        const auto [got, sims] = ivf.search(q, 10);
        for (const auto g : got) hits += exact.contains(g) ? 1u : 0u;
        for (std::size_t i = 1; i < sims.size(); ++i) CHECK(sims[i] - sims[i - 1] <= 1e-6F);
    }
    std::fprintf(stderr, "  IVF recall@10: %zu / 400\n", hits);
    CHECK(static_cast<double>(hits) / 400.0 >= 0.9);
    const auto all = ivf.all_sims(std::span<const float>(m).subspan(0, kD));
    const auto want = mat_vec(m, kN, kD, std::span<const float>(m).subspan(0, kD));
    REQUIRE(all.size() == kN);
    bool close = true;
    for (std::size_t i = 0; i < kN; ++i) close = close && std::fabs(all[i] - want[i]) <= 1e-5F;
    CHECK(close);
    CHECK(!want_ann("auto", 5000));
    CHECK(want_ann("auto", static_cast<std::size_t>(kAnnMin)));
    CHECK(want_ann("ivf", 1000));
    CHECK(!want_ann("exact", 1'000'000));
}

// Python also reads k._index[kb]["ivf"] (not None / None); the C++ index is private to the store, so this checks
// what can be seen: the forced IVF search finds the exact search's best chunk, and filtered queries stay inside the mask.
TEST(knowledgex_ported_search_uses_ivf_when_forced) {
    std::vector<Doc> docs;
    for (int i = 0; i < 1100; ++i) docs.push_back({std::format("d{}", i), std::format("Document {} talks about topic{} and item{}.", i, i % 37, i), false});
    auto b = make("ivf", docs, false, Json::object({{"ann", "ivf"}}));
    REQUIRE(b != nullptr);
    const Json r = search(*b, "item517 topic36", "dense", 3);
    REQUIRE(r["results"].size() > 0u);
    b->store->forget_index(b->id());
    const Json exact = search(*b, "item517 topic36", "dense", 3, Json(), std::nullopt, Json(), Json::object({{"ann", "exact"}}));
    REQUIRE(exact["results"].size() > 0u);
    // Python: the same best chunk. The 64-bucket stand-in embedder makes ties (sha256 here, md5 in Python, collide
    // differently): the forced-IVF best must be one of the exact search's best-scored chunks.
    const Json& best = exact["results"][std::size_t{0}];
    CHECK(r["results"][std::size_t{0}]["dense"] == best["dense"]);
    bool d517_ivf = false, d517_exact = false;
    for (const auto& h : r["results"].items()) d517_ivf = d517_ivf || (h["title"].str() == "d517" && h["dense"] == best["dense"]);
    for (const auto& h : exact["results"].items()) d517_exact = d517_exact || (h["title"].str() == "d517" && h["dense"] == best["dense"]);
    if (!d517_ivf || !d517_exact) std::fprintf(stderr, "  ivf %s\n  exact %s\n", r["results"].dump().c_str(), exact["results"].dump().c_str());
    CHECK(d517_ivf && d517_exact);
    b->store->forget_index(b->id());
    const Json f = search(*b, "item517", "dense", 3, J(R"({"source":"d5"})"));
    CHECK(f["results"].size() > 0u);
    for (const auto& x : f["results"].items()) CHECK(x["title"].str().starts_with("d5"));
}

// ------------------------------------------------------------------ 3. formats

namespace {
constexpr std::string_view kA = "xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\"";
std::string pptx(std::string slide1 = {}) {
    if (slide1.empty()) slide1 = std::format("<p:sld {} xmlns:p='x'><a:p><a:r><a:t>Quarterly goals</a:t></a:r></a:p></p:sld>", kA);
    return zip({{"ppt/presentation.xml", "<p:presentation xmlns:p='x'/>"},
                {"ppt/slides/slide1.xml", slide1},
                {"ppt/slides/slide2.xml", std::format("<p:sld {} xmlns:p='x'><a:p><a:r><a:t>Hire two</a:t></a:r><a:r><a:t> engineers</a:t></a:r></a:p></p:sld>", kA)},
                {"ppt/notesSlides/notesSlide2.xml", std::format("<p:notes {} xmlns:p='x'><a:p><a:r><a:t>Say it slowly</a:t></a:r></a:p></p:notes>", kA)}});
}
}   // namespace

TEST(knowledgex_ported_pptx_text_notes_and_guards) {
    const std::string deck = pptx();
    auto r = docs::extract_text(bytes(deck), "deck.pptx", docs::Purpose::knowledge);
    REQUIRE(r.has_value());
    CHECK_EQ(r->kind, std::string("pptx"));
    CHECK(r->slides == std::optional<std::size_t>(2));
    CHECK(r->text.find("## Slide 1\nQuarterly goals") != std::string::npos);
    CHECK(r->text.find("Hire two engineers") != std::string::npos);
    CHECK(r->text.find("Notes: Say it slowly") != std::string::npos);
    const std::string ent = pptx(R"(<!DOCTYPE x [<!ENTITY a "aaaa">]><p:sld xmlns:p="x">&a;</p:sld>)");
    auto e = docs::extract_text(bytes(ent), "deck.pptx");
    REQUIRE(!e.has_value());
    CHECK_EQ(e.error().code, std::string("damaged"));
    const std::string bomb = zip({{"ppt/presentation.xml", "<p/>"},
                                  {"ppt/slides/slide1.xml", "<p>" + std::string(docs::ZipLimits{}.max_entry_bytes + 10, ' ') + "</p>"}});
    REQUIRE(!bomb.empty());
    CHECK(bomb.size() < 200'000);
    auto bb = docs::extract_text(bytes(bomb), "deck.pptx");
    REQUIRE(!bb.has_value());
    CHECK_EQ(bb.error().code, std::string("damaged"));
}

TEST(knowledgex_ported_html_readable_epub_eml_rtf_json_front_matter) {
    const std::string html = "<html><head><title>T &amp; Co</title><style>p{}</style></head><body><nav>Menu Home</nav><script>alert(1)</script>"
                             "<main><h2>Intro</h2><p>Hello &lt;world&gt;</p></main><footer>Copyright</footer></body></html>";
    auto h = docs::readable_html(html);
    REQUIRE(h.has_value());
    CHECK_EQ(h->title, std::string("T & Co"));
    CHECK(h->text.find("## Intro") != std::string::npos && h->text.find("Hello <world>") != std::string::npos);
    CHECK(h->text.find("alert") == std::string::npos && h->text.find("Menu") == std::string::npos && h->text.find("Copyright") == std::string::npos);
    CHECK(docs::extract_text(bytes(html), "a.html")->text.starts_with("<html>"));

    const std::string epub =
        zip({{"META-INF/container.xml", "<container><rootfiles><rootfile full-path='OEBPS/c.opf'/></rootfiles></container>"},
             {"OEBPS/c.opf", "<package><metadata><title>Book</title><date>2024-02-03</date></metadata><manifest>"
                             "<item id='a' href='a.xhtml'/><item id='b' href='b.xhtml'/></manifest><spine><itemref idref='b'/><itemref idref='a'/></spine></package>"},
             {"OEBPS/a.xhtml", "<!DOCTYPE html><html><body><p>Chapter A text</p></body></html>"},
             {"OEBPS/b.xhtml", "<html><body><h1>First</h1><p>Chapter B text</p></body></html>"}});
    auto ep = docs::extract_text(bytes(epub), "b.epub");
    REQUIRE(ep.has_value());
    CHECK_EQ(ep->kind, std::string("epub"));
    CHECK_EQ(ep->title, std::string("Book"));
    CHECK(ep->text.find("Chapter B") < ep->text.find("Chapter A"));
    CHECK(ep->text.find("Chapter A") != std::string::npos);

    const std::string eml = "Subject: Budget 2027\r\nFrom: a@example.com\r\nTo: b@example.com\r\nDate: Tue, 01 Dec 2026 10:00:00 +0000\r\n"
                            "MIME-Version: 1.0\r\nContent-Type: multipart/mixed; boundary=XX\r\n\r\n--XX\r\nContent-Type: text/html\r\n\r\n"
                            "<p>The budget is <b>40k</b></p><script>x()</script>\r\n--XX\r\nContent-Type: application/pdf\r\n"
                            "Content-Disposition: attachment; filename=plan.pdf\r\n\r\nJVBER\r\n--XX--\r\n";
    auto em = docs::extract_text(bytes(eml), "m.eml");
    REQUIRE(em.has_value());
    CHECK_EQ(em->kind, std::string("email"));
    CHECK_EQ(em->title, std::string("Budget 2027"));
    CHECK(em->text.find("The budget is 40k") != std::string::npos);
    CHECK(em->text.find("x()") == std::string::npos && em->text.find("Attachments: plan.pdf") != std::string::npos);
    const auto when = parse_date(Json(em->date));
    if (!when) std::fprintf(stderr, "  e-mail date not parsed: '%s'\n", em->date.c_str());
    CHECK(when.has_value() && *when > 1.7e9);

    const std::string rtf = R"({\rtf1\ansi{\fonttbl{\f0 Helvetica;}}{\*\generator Foo;}\f0 Hello \b bold\b0  caf\'e9\par Line two )" + std::string("\\") + "u8364?}";
    auto rt = docs::extract_text(bytes(rtf), "a.rtf");
    REQUIRE(rt.has_value());
    CHECK_EQ(rt->kind, std::string("rtf"));
    CHECK_EQ(rt->text, std::string("Hello bold caf\xc3\xa9\nLine two \xe2\x82\xac"));

    const std::string jl = "{\"name\": \"Ada\", \"tags\": [\"x\"]}\n\n{\"name\": \"Bob\"}\nnot json\n";
    auto j = docs::extract_text(bytes(jl), "a.jsonl", docs::Purpose::knowledge);
    REQUIRE(j.has_value());
    CHECK(j->text.find("[record 1]\nname: Ada\ntags[0]: x") != std::string::npos);
    CHECK(j->text.find("[record 4]\nnot json") != std::string::npos);
    const std::string deep = std::string(100000, '[') + std::string(100000, ']');
    auto dj = docs::extract_text(bytes(deep), "d.json", docs::Purpose::knowledge);
    REQUIRE(dj.has_value());
    CHECK(dj->text.starts_with("[[["));

    const std::string md = "---\ntitle: 'Hello'\ndate: 2026-01-02\ntags: [a, b]\n---\nBody here";
    auto m = docs::extract_text(bytes(md), "n.md", docs::Purpose::knowledge);
    REQUIRE(m.has_value());
    CHECK_EQ(m->text, std::string("Body here"));
    CHECK_EQ(m->title, std::string("Hello"));
    CHECK((m->tags == std::vector<std::string>{"a", "b"}));
    CHECK_EQ(m->date, std::string("2026-01-02"));
    CHECK(docs::extract_text(bytes(md), "n.md")->text.starts_with("---"));
}

namespace {
// test_chatx.make_pdf; `head` is the text-state prefix, `box` the MediaBox (Python: 12 pt at 72 720, 612 x 792).
std::string make_pdf(const std::vector<std::string>& lines, std::string_view head = "/F1 12 Tf 72 720 Td", std::string_view box = "0 0 612 792",
                     std::string_view pre = {}) {
    std::string content = std::format("{}BT {} ", pre, head);
    for (std::size_t i = 0; i < lines.size(); ++i) content += std::format("{}({}) Tj 0 -16 Td", i ? " " : "", lines[i]);
    content += " ET";
    const std::vector<std::string> objs = {
        "<< /Type /Catalog /Pages 2 0 R >>", "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        std::format("<< /Type /Page /Parent 2 0 R /MediaBox [{}] /Contents 4 0 R /Resources << /Font << /F1 5 0 R >> >> >>", box),
        std::format("<< /Length {} >>\nstream\n{}\nendstream", content.size(), content), "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"};
    std::string out = "%PDF-1.4\n";
    std::vector<std::size_t> offsets;
    for (std::size_t i = 0; i < objs.size(); ++i) {
        offsets.push_back(out.size());
        out += std::format("{} 0 obj\n{}\nendobj\n", i + 1, objs[i]);
    }
    const std::size_t xref = out.size();
    out += std::format("xref\n0 {}\n0000000000 65535 f \n", objs.size() + 1);
    for (const auto o : offsets) out += std::format("{:010d} 00000 n \n", o);
    out += std::format("trailer\n<< /Size {} /Root 1 0 R >>\nstartxref\n{}\n%%EOF\n", objs.size() + 1, xref);
    return out;
}
}   // namespace

// tests/unit/test_chatx.py make_pdf + test_pdf_pages: a minimal one-page PDF with a Helvetica text stream.
TEST(chatx_ported_pdf_pages) {
    const std::string out = make_pdf({"First line here", "Second line"});
    auto r = docs::extract_text(bytes(out), "a.pdf");
    REQUIRE(r.has_value());
    CHECK_EQ(r->kind, std::string("pdf"));
    CHECK(r->pages == std::optional<std::size_t>(1));
    CHECK(r->text.find("First line here") != std::string::npos);
    CHECK(r->text.find("[page 1]") != std::string::npos);
}

TEST(knowledgex_ported_audio_through_transcriber_and_missing_engine) {
    auto b = make("audio", {{"memo.wav", std::string("RIFF....WAVEfmt "), true}}, false, Json::object({{"retrieval", "bm25"}}));
    REQUIRE(b != nullptr);
    auto src = b->store->sources(b->id());
    REQUIRE(src.has_value() && src->size() == 1u);
    CHECK((*src)[std::size_t{0}]["error"].str().find("speech-to-text") != std::string::npos);
    CHECK((*src)[std::size_t{0}]["id"].truthy());
    b->store->set_transcriber([](std::string_view, std::string_view, std::stop_token) -> Result<std::string> {
        return std::string("the meeting moved to thursday");
    });
    b->reindex();
    const Json r = search(*b, "thursday", "bm25", 1);
    REQUIRE(r["results"].size() == 1u);
    CHECK_EQ(r["results"][std::size_t{0}]["type"].str(), std::string("audio"));
}

// Python draws "Invoice ZX-4821 total" in 44 pt Helvetica on a 700 x 120 white PNG with PIL and calls ocr_image.
// Here: the same text in a one-page PDF, turned into a PNG by macOS's own sips (a system tool, test only), then
// indexed as an image source, which runs the extraction child's Vision OCR (astrala-kb-extract --ocr).
// Skipped (as Python without Vision) when sips cannot render it.
TEST(knowledgex_ported_image_ocr_with_vision) {
    const stdfs::path dir = stdfs::path(ASTRALA_APP_SCRATCH) / "knowledgex-ported" / "ocr-src";
    std::error_code ec;
    stdfs::remove_all(dir, ec);
    stdfs::create_directories(dir);
    std::ofstream(dir / "scan.pdf", std::ios::binary) << make_pdf({"Invoice ZX-4821 total"}, "/F1 44 Tf 10 45 Td", "0 0 700 120", "1 g 0 0 700 120 re f 0 g ");
#if ASTRALA_MACOS
    proc::SpawnOptions sp;
    sp.argv = {"/usr/bin/sips", "-s", "format", "png", (dir / "scan.pdf").string(), "--out", (dir / "scan.png").string()};
    auto p = proc::Process::spawn(sp);
    if (!p || !p->wait_for(std::chrono::seconds(60)).value_or(proc::ExitStatus{}).success() || !stdfs::exists(dir / "scan.png")) {
        std::fprintf(stderr, "  skipped: sips could not render the test image\n");
        return;
    }
#else
    // No sips off macOS: the same picture as sips renders it, kept as a fixture (made once with sips from scan.pdf).
    // The recogniser here is Tesseract instead of Vision.
    stdfs::copy_file(stdfs::path(ASTRALA_KB_FIXTURES) / "ocr_scan.png", dir / "scan.png");
#endif
    std::ifstream in(dir / "scan.png", std::ios::binary);
    const std::string png((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    REQUIRE(png.starts_with("\x89PNG"));
    const auto t0 = std::chrono::steady_clock::now();
    auto b = make("ocr", {{"scan.png", png, true}, {"bad.png", "not an image", true}}, false, Json::object({{"retrieval", "bm25"}}));
    REQUIRE(b != nullptr);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60));
    auto src = b->store->sources(b->id());
    REQUIRE(src.has_value());
    for (const auto& s : src->items()) {
        if (s["title"].str() == "scan.png") CHECK(!s["error"].truthy());
        else CHECK(s["error"].truthy());   // Python: ocr_image(b"not an image") raises Unsupported
        std::fprintf(stderr, "  %s: %s\n", s["title"].str().c_str(), s["error"].dump().c_str());
    }
    const Json r = search(*b, "4821", "bm25", 1);
    REQUIRE(r["results"].size() == 1u);
    CHECK(r["results"][std::size_t{0}]["text"].str().find("ZX-4821") != std::string::npos);
    stdfs::remove_all(dir, ec);
}
