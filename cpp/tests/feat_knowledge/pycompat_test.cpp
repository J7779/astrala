// Agreement with the Python implementation on reference data produced by make_fixtures.py (tokenizers library,
// astrala.embeddings.BertEmbedder, astrala.knowledge / knowledgex / rerank functions). Run make_fixtures.py first.
#include <cmath>
#include <filesystem>
#include <format>
#include <string>

#include "astrala/base/fs.hpp"
#include "astrala/feat_knowledge/bert.hpp"
#include "astrala/feat_knowledge/retrieval.hpp"
#include "astrala/feat_knowledge/text.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_knowledge;

namespace {
const std::filesystem::path kFix = ASTRALA_KB_FIXTURES;

Json load(const std::string& name) {
    auto raw = fs::read_file(kFix / name, 64u << 20);
    if (!raw) return Json();
    auto j = Json::parse(*raw, Json::ParseOptions{.max_depth = 64, .max_bytes = 64u << 20});
    return j ? *j : Json();
}

std::optional<std::int64_t> opt_int(const Json& v) { return v.is_null() ? std::nullopt : std::optional<std::int64_t>(v.int_or(0)); }
}   // namespace

TEST(tokenizer_matches_tokenizers_library_on_fixture) {
    const Json cases = load("tok_cases.json");
    REQUIRE(cases.is_object());
    const auto& strings = cases["strings"].items();
    REQUIRE(strings.size() > 2000);
    for (const char* variant : {"uncased", "cased", "lower-keep-accents"}) {
        auto tok = WordPieceTokenizer::from_file(kFix / (std::string("tok-") + variant) / "tokenizer.json");
        REQUIRE(tok.has_value());
        std::size_t bad = 0, bad_norm = 0;
        for (std::size_t i = 0; i < strings.size(); ++i) {
            for (const auto& [key, max] : {std::pair<const char*, std::size_t>{"full", 0}, {"trunc32", 32}}) {
                const auto ids = tok->encode(strings[i].str(), max);
                const auto& want = cases[variant][key][i].items();
                bool same = ids.size() == want.size();
                for (std::size_t k = 0; same && k < ids.size(); ++k) same = ids[k] == want[k].int_or(-1);
                if (!same && bad++ < 5) std::fprintf(stderr, "  %s/%s mismatch on #%zu: %s\n", variant, key, i, strings[i].dump().c_str());
            }
            if (i < cases[variant]["normalized"].size() &&
                to_utf8(tok->normalize(to_u32(strings[i].str()))) != cases[variant]["normalized"][i].str() && bad_norm++ < 5)
                std::fprintf(stderr, "  %s normalize mismatch on #%zu: %s\n", variant, i, strings[i].dump().c_str());
        }
        CHECK_EQ(bad, std::size_t{0});
        CHECK_EQ(bad_norm, std::size_t{0});
    }
}

TEST(bert_embeddings_match_python_within_1e4) {
    const Json ref = load("emb_ref.json");
    REQUIRE(ref.is_object());
    std::vector<std::string> sentences;
    for (const Json& s : ref["sentences"].items()) sentences.push_back(s.str());
    for (const char* model : {"model-mean", "model-cls"}) {
        auto e = BertEmbedder::load(kFix / model);
        REQUIRE(e.has_value());
        const auto got = (*e)->embed(sentences);
        REQUIRE(got.size() == sentences.size());
        double worst = 0, worst_cos = 1;
        for (std::size_t i = 0; i < got.size(); ++i) {
            const auto& want = ref[model][i].items();
            REQUIRE(want.size() == got[i].size());
            double dot = 0;
            for (std::size_t k = 0; k < want.size(); ++k) {
                worst = std::max(worst, std::fabs(want[k].double_or(0) - static_cast<double>(got[i][k])));
                dot += want[k].double_or(0) * static_cast<double>(got[i][k]);
            }
            worst_cos = std::min(worst_cos, dot);
        }
        std::fprintf(stderr, "  %s: max |diff| %.3g, min cosine %.8f over %zu sentences\n", model, worst, worst_cos, got.size());
        CHECK(worst <= 1e-4);
        CHECK(worst_cos >= 0.9999);
    }
}

TEST(text_functions_match_python) {
    const Json ref = load("text_ref.json");
    REQUIRE(ref.is_object());
    std::size_t bad = 0;
    for (const Json& c : ref["chunks"].items()) {
        const auto got = chunk_text(c["text"].str(), static_cast<std::size_t>(c["size"].int_or(0)), static_cast<std::size_t>(c["overlap"].int_or(0)));
        const auto& want = c["chunks"].items();
        bool same = got.size() == want.size();
        for (std::size_t i = 0; same && i < got.size(); ++i) {
            same = got[i].text == want[i]["text"].str() && got[i].locator == want[i]["locator"].str() &&
                   got[i].start == opt_int(want[i]["start"]) && got[i].end == opt_int(want[i]["end"]) &&
                   got[i].page == opt_int(want[i]["page"]);
        }
        if (!same && bad++ < 3)
            std::fprintf(stderr, "  chunk mismatch size %lld overlap %lld: %zu vs %zu chunks, text %s\n", static_cast<long long>(c["size"].int_or(0)),
                         static_cast<long long>(c["overlap"].int_or(0)), got.size(), want.size(), c["text"].dump().substr(0, 120).c_str());
    }
    CHECK_EQ(bad, std::size_t{0});
    bad = 0;
    for (const Json& t : ref["tokens"].items()) {
        const auto got = tokenize(t["text"].str());
        Json g = Json::array();
        for (const auto& s : got) g.push_back(s);
        if (!(g == t["tokens"]) && bad++ < 5) std::fprintf(stderr, "  tokenize mismatch: %s -> %s vs %s\n", t["text"].dump().c_str(), g.dump().c_str(), t["tokens"].dump().c_str());
    }
    CHECK_EQ(bad, std::size_t{0});
    // BM25: the same float32 values
    std::vector<std::vector<std::string>> docs;
    for (const Json& d : ref["bm25"]["docs"].items()) docs.push_back(tokenize(d.str()));
    const BM25 bm(docs);
    bad = 0;
    for (const Json& q : ref["bm25"]["queries"].items()) {
        const auto s = bm.scores(tokenize(q["q"].str()));
        for (std::size_t i = 0; i < s.size(); ++i)
            // Python sums the terms of a query in set order (hash order, different per process): equal up to
            // float32 rounding of that order.
            if (std::fabs(static_cast<double>(s[i]) - q["scores"][i].double_or(-1)) > 2e-6 * std::max(1.0, std::fabs(q["scores"][i].double_or(0)))) {
                if (bad++ < 3) std::fprintf(stderr, "  bm25 %s doc %zu: %.9g vs %.9g\n", q["q"].str().c_str(), i, static_cast<double>(s[i]), q["scores"][i].double_or(-1));
            }
    }
    CHECK_EQ(bad, std::size_t{0});
    for (const Json& n : ref["normalize_kb"].items()) {
        if (n["out"].contains("error")) continue;   // Python raises; the C++ port uses the default (documented)
        Json got = normalize_kb(n["in"]);
        Json want = n["out"];
        if (!n["in"].contains("id")) {   // a random id on both sides
            got.erase("id");
            want.erase("id");
        }
        if (!(got == want)) std::fprintf(stderr, "  normalize_kb: %s vs %s\n", got.dump().c_str(), want.dump().c_str());
        CHECK(got == want);
    }
    for (const Json& t : ref["tags"].items()) CHECK(clean_tags(t["in"]) == t["out"]);
    for (const Json& d : ref["dates"].items()) {
        const auto got = parse_date(d["in"]);
        const bool same = d["out"].is_null() ? !got : (got && std::fabs(*got - d["out"].double_or(0)) < 1e-6);
        if (!same) std::fprintf(stderr, "  parse_date %s: %s vs %s\n", d["in"].dump().c_str(), got ? std::to_string(*got).c_str() : "None", d["out"].dump().c_str());
        CHECK(same);
    }
    for (const Json& t : ref["types"].items()) CHECK_EQ(doc_type(t["name"].str(), t["kind"].str()), t["out"].str());
    for (const Json& f : ref["fallback"].items()) {
        std::vector<std::string> texts;
        for (const Json& x : f["texts"].items()) texts.push_back(x.str());
        const auto got = fallback_scores(f["q"].str(), texts);
        for (std::size_t i = 0; i < got.size(); ++i) CHECK(got[i] == f["scores"][i].double_or(-1));
    }
    for (const Json& f : ref["fuse"].items()) {
        std::vector<std::vector<std::pair<std::size_t, double>>> rk;
        for (const Json& r : f["rankings"].items()) {
            rk.emplace_back();
            for (const Json& p : r.items()) rk.back().emplace_back(static_cast<std::size_t>(p[0].int_or(0)), p[1].double_or(0));
        }
        const auto got = fuse(rk);
        REQUIRE(got.size() == f["out"].size());
        for (std::size_t i = 0; i < got.size(); ++i)
            CHECK(std::cmp_equal(got[i].first, f["out"][i][0].int_or(-1)) && got[i].second == f["out"][i][1].double_or(-1));
    }
    for (const Json& m : ref["model_ids"].items()) CHECK_EQ(clean_model_id(m["in"]), m["out"].str());
    for (const Json& m : ref["merges"].items()) CHECK_EQ(merge_overlap(m["a"].str(), m["b"].str()), m["out"].str());
}
