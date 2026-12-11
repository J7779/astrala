// Ported from tests/unit/test_knowledge.py (chunking, tokenize, BM25) and test_knowledgex.py (settings, fuse, rerank,
// score_run, parents); exact agreement with Python on generated corpora is in pycompat_test.cpp.
#include <cmath>
#include <string>

#include "astrala/feat_knowledge/retrieval.hpp"
#include "astrala/feat_knowledge/text.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_knowledge;

TEST(chunking_respects_size_overlap_and_headings) {
    std::string words;
    for (int i = 0; i < 300; ++i) words += "word ";
    const auto chunks = chunk_text("# A\n\n" + words + "\n\n# B\n\nshort", 400, 50);
    REQUIRE(chunks.size() > 3);
    CHECK_EQ(chunks[0].locator, std::string("A"));
    CHECK(chunks.back().text.ends_with("short"));
    for (const auto& c : chunks) CHECK(char_len(c.text) <= 520);
    CHECK(chunk_text("", 400, 50).empty());
    const auto one = chunk_text("tiny text", 400, 50);
    REQUIRE(one.size() == 1);
    CHECK_EQ(one[0].text, std::string("tiny text"));
    CHECK(one[0].start == 0 && one[0].end == 9);
}

TEST(tokenize_and_bm25_ranking) {
    const auto t = tokenize("What is the ORD-123 code?");
    REQUIRE(t.size() == 3);
    CHECK(t[0] == "ord" && t[1] == "123" && t[2] == "code");
    CHECK(tokenize("the a of").size() == 2);   // only stop words: they are kept ("a" is one character)
    BM25 bm({tokenize("the red fox"), tokenize("a blue whale"), tokenize("red red wine")});
    const auto s = bm.scores(tokenize("red"));
    CHECK(s[2] > s[0] && s[0] > s[1] && s[1] == 0.0F);
    for (const float x : bm.scores(tokenize("zebra"))) CHECK(x == 0.0F);
}

TEST(python_lower_and_words) {
    CHECK_EQ(to_utf8(py_lower(to_u32("ΟΔΟΣ Σ ΣA İ"))), std::string("οδος σ σa i̇"));
    const auto t = tokenize("Ünïcödé naïve café_au_lait 東京 ①");
    REQUIRE(t.size() == 5);
    CHECK_EQ(t[0], std::string("ünïcödé"));
    CHECK_EQ(t[2], std::string("café_au_lait"));
    CHECK_EQ(t[3], std::string("東京"));
    CHECK_EQ(t[4], std::string("①"));   // isdigit, one character
}

TEST(page_markers_and_positions) {
    const std::string text = "[page 1]\nAlpha beta.\n\n[page 2]\nGamma delta.";
    const auto chunks = chunk_text(text, 200, 0);
    REQUIRE(chunks.size() == 1);
    CHECK_EQ(chunks[0].locator, std::string("page 1"));
    CHECK(chunks[0].page == 1);
    const auto two = chunk_text(text, 20, 0);
    REQUIRE(two.size() == 3);   // Python: "[page 1]\nAlpha beta.", "[page 2]\nGamma delta", "."
    CHECK(two[1].page == 2 && two[1].start == 22 && two[1].end == 42);
    CHECK(two[2].start == 42 && two[2].end == 43);
    CHECK_EQ(two[1].locator, std::string("page 2"));
}

TEST(kb_settings_are_validated) {
    const Json kb = normalize_kb(Json::object({{"id", "k1"}, {"rerank", "bogus"}, {"multi_query", 9}, {"parent_tokens", -5},
                                               {"ann", "x"}, {"rerank_model", "bad id"}, {"rewrite_model", "ollama::llama3"},
                                               {"chunk_size", 50}, {"chunk_overlap", 9999}, {"top_k", 0}}));
    CHECK_EQ(kb["rerank"].str(), std::string("off"));
    CHECK_EQ(kb["multi_query"].int_or(-1), 3);
    CHECK_EQ(kb["parent_tokens"].int_or(-1), 0);
    CHECK_EQ(kb["ann"].str(), std::string("auto"));
    CHECK_EQ(kb["rerank_model"].str(), std::string(""));
    CHECK_EQ(kb["rewrite_model"].str(), std::string("ollama::llama3"));
    CHECK_EQ(kb["chunk_size"].int_or(0), 200);
    CHECK_EQ(kb["chunk_overlap"].int_or(0), 100);
    CHECK_EQ(kb["top_k"].int_or(0), 5);
    CHECK_EQ(kb["retrieval"].str(), std::string("hybrid"));
}

TEST(fuse_and_fallback_rerank) {
    const auto f = fuse({{{3, 0.9}, {1, 0.5}}, {{1, 2.0}, {7, 1.0}}});
    REQUIRE(f.size() == 3);
    CHECK(f[0].first == 1 && f[0].second == 1.0);
    const auto s = fallback_scores("blue gate parking", {"nothing here at all", "park behind the shed near the blue gate"});
    CHECK(s[1] > s[0]);
    CHECK(py_round(0.12345, 4) == 0.1235 || py_round(0.12345, 4) == 0.1234);
    CHECK(py_round(2.675, 2) == 2.67);   // the binary value is below the half
}

TEST(dates_tags_types) {
    CHECK(parse_date(Json("2024-03-01")) == 1709251200.0);
    CHECK(parse_date(Json("2024-03-01T10:00:00Z")) == 1709287200.0);
    CHECK(parse_date(Json("2024-03-01T12:00:00+02:00")) == 1709287200.0);
    CHECK(parse_date(Json("Fri, 01 Mar 2024 10:00:00 GMT")) == 1709287200.0);
    CHECK(!parse_date(Json("yesterday")));
    CHECK(!parse_date(Json("")));
    const Json t = clean_tags(Json("A,  b;a ,  C  d "));
    REQUIRE(t.size() == 3);
    CHECK_EQ(t[2].str(), std::string("c d"));
    CHECK_EQ(doc_type("x.MD"), std::string("markdown"));
    CHECK_EQ(doc_type("https://example.com/page", "crawl"), std::string("html"));
    CHECK_EQ(doc_type("noext"), std::string("text"));
    CHECK_EQ(edit_key("hello"), std::string("aaf4c61ddcc5e8a2"));
}

TEST(score_run_recall_and_mrr) {
    const Json items = Json::parse(R"([{"q":"a","expect":["alpha.md"]},{"q":"b","expect":["beta"]},{"q":"c","expect":["zzz"]}])").value();
    std::vector<Json> answers = {Json::parse(R"([{"doc":"alpha.md"}])").value(),
                                 Json::parse(R"([{"doc":"x"},{"title":"The Beta doc"}])").value(),
                                 Json::parse(R"([{"doc":"y"}])").value()};
    const Json r = score_run(items, answers, 5);
    CHECK(r["recall"].double_or(0) == 0.6667);
    CHECK(r["mrr"].double_or(0) == 0.5);
    CHECK(r["questions"][1]["rank"].int_or(0) == 2);
    CHECK(r["questions"][2]["rank"].is_null());
}
