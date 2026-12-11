// feat_knowledge (WP-08): ranking and the knowledgex helpers, pure functions with no I/O.
// Python reference: astrala/knowledge.py (BM25, normalize_kb, new_kb, _top, METHODS, KB_DEFAULTS),
// astrala/knowledgex.py (normalize_extra, parse_date, clean_tags, doc_type, edit_key, clean_filters, row_mask, fuse,
// merge_overlap, expand_parents, IVF, want_ann, clean_items, score_run, context_lines, _parse_rewrite),
// astrala/rerank.py (lexical_features, fallback_scores, _parse, clean_model_id).
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_knowledge {

inline constexpr std::string_view kDefaultEmbeddingModel = "builtin::sentence-transformers/all-MiniLM-L6-v2";
inline constexpr std::string_view kDefaultEmbeddingRepo = "sentence-transformers/all-MiniLM-L6-v2";
inline constexpr std::int64_t kAnnMin = 250'000;           // knowledgex.ANN_MIN
inline constexpr std::size_t kRerankMaxDocChars = 4000;    // rerank.MAX_DOC_CHARS
inline constexpr std::size_t kRerankMaxDocs = 100;         // rerank.MAX_DOCS

// ---- knowledge-base definitions (stored in the agent's JSON)
// knowledge.KB_DEFAULTS as a JSON object.
[[nodiscard]] Json kb_defaults();
// new_kb(name): {"id": 12 hex, "name", **KB_DEFAULTS, "embedded_with": null}.
[[nodiscard]] Json new_kb(std::string_view name);
// normalize_kb (with knowledgex.normalize_extra). Values Python's int() would refuse fall back to the default.
[[nodiscard]] Json normalize_kb(const Json& kb);
// rerank.clean_model_id.
[[nodiscard]] std::string clean_model_id(const Json& v);
// Python str() of a JSON value (str, int, float repr, True/False/None; lists and dicts as Python repr).
[[nodiscard]] std::string py_str(const Json& v);
// Python round(x, n) (correctly rounded, half to even on the exact binary value).
[[nodiscard]] double py_round(double x, int digits);

// ---- metadata
[[nodiscard]] std::optional<double> parse_date(const Json& v);
[[nodiscard]] std::optional<double> parse_date_text(std::string_view s);
[[nodiscard]] Json clean_tags(const Json& v);
[[nodiscard]] std::string doc_type(std::string_view name, std::string_view kind = {});
// sha1(text)[:16] hex.
[[nodiscard]] std::string edit_key(std::string_view text);
[[nodiscard]] Json clean_filters(const Json& f);
[[nodiscard]] Json clean_items(const Json& items);
// knowledgex.score_run: answers[i] is the result array of items[i].
[[nodiscard]] Json score_run(const Json& items, const std::vector<Json>& answers, std::int64_t k);
[[nodiscard]] std::string context_lines(const Json& context);
// knowledgex._parse_rewrite: (query, alternates).
[[nodiscard]] std::pair<std::string, std::vector<std::string>> parse_rewrite(std::string_view text);
inline constexpr std::string_view kRewritePrompt =
    "You turn the user's latest message into search queries for a document index. Use the conversation only to "
    "resolve references such as 'it', 'that one' or 'the second'. Answer with JSON only: "
    "{\"query\": \"<one standalone search query>\", \"alternates\": [\"<different phrasing>\", ...]}. "
    "Give at most {n} alternates. Do not answer the question.";

// ---- one row of a loaded index (knowledge._load_index rows)
struct IndexRow {
    std::int64_t id = 0;
    std::string source_id, title, locator, text, kind, ref, doc, url, type;
    bool has_url = false;
    std::int64_t ord = 0;
    std::optional<std::int64_t> start, end, page;
    bool disabled = false;
    std::optional<double> date;
    std::vector<std::string> tags;   // sorted
};
// knowledgex.row_mask: empty = every row; otherwise one flag per row.
[[nodiscard]] std::vector<bool> row_mask(std::span<const IndexRow> rows, bool disabled_any, const Json& filters);

// ---- BM25 (float32 arithmetic in numpy's order, so scores equal Python's)
class BM25 {
public:
    explicit BM25(const std::vector<std::vector<std::string>>& docs, float k1 = 1.5F, float b = 0.75F);
    // One float32 score per document.
    [[nodiscard]] std::vector<float> scores(const std::vector<std::string>& query) const;
    [[nodiscard]] std::size_t size() const noexcept { return n_; }

private:
    float k1_, b_;
    std::size_t n_ = 0;
    std::vector<float> norm_;
    std::map<std::string, std::vector<std::pair<std::uint32_t, float>>, std::less<>> postings_;
};

// Indices of the k largest scores, best first; ties by index (Python's stable argsort).
[[nodiscard]] std::vector<std::size_t> top_k_indices(std::span<const float> scores, std::size_t k);
// knowledgex.fuse (reciprocal rank fusion, normalised to the best; ties keep first-seen order).
[[nodiscard]] std::vector<std::pair<std::size_t, double>> fuse(
    const std::vector<std::vector<std::pair<std::size_t, double>>>& rankings);

// ---- reranking (rerank.py)
struct LexicalFeatures {
    double coverage = 0, phrase = 0, proximity = 0, exact = 0;
};
[[nodiscard]] LexicalFeatures lexical_features(std::string_view query, std::string_view text);
[[nodiscard]] std::vector<double> fallback_scores(std::string_view query, const std::vector<std::string>& texts);
// rerank._parse: one score per document or Error "invalid" with Python's message.
[[nodiscard]] Result<std::vector<double>> parse_rerank_answer(const Json& payload, std::size_t n);

// ---- small-to-big (knowledgex.merge_overlap / expand_parents)
[[nodiscard]] std::string merge_overlap(std::string_view a, std::string_view b);
struct ParentIndex {
    std::span<const IndexRow> rows;
    // (source_id, doc) -> row indices in order; where[i] = (group key index, position in group)
    std::vector<std::vector<std::size_t>> groups;
    std::vector<std::pair<std::size_t, std::size_t>> where;
};
[[nodiscard]] ParentIndex build_parent_index(std::span<const IndexRow> rows);
// results: search result objects carrying "_row"; returns the expanded list.
[[nodiscard]] Json expand_parents(const ParentIndex& index, const Json& results, std::int64_t budget_chars);

// ---- approximate nearest neighbours (knowledgex.IVF). Spherical k-means with a fixed-seed PRNG of our own: the
// clusters differ from numpy's default_rng(0), the search result is approximate in both.
class Ivf {
public:
    // matrix: n x dim unit vectors, row-major.
    Ivf(std::span<const float> matrix, std::size_t n, std::size_t dim, std::size_t nlist = 0, int iters = 8,
        std::uint64_t seed = 0, std::size_t sample = 30'000);
    // (original row indices, similarities), best first.
    [[nodiscard]] std::pair<std::vector<std::size_t>, std::vector<float>> search(std::span<const float> q, std::size_t k,
                                                                                 std::size_t nprobe = 0) const;
    // Exact similarities for every vector, original order.
    [[nodiscard]] std::vector<float> all_sims(std::span<const float> q) const;
    [[nodiscard]] std::size_t nlist() const noexcept { return nlist_; }

private:
    std::size_t n_, dim_, nlist_, nprobe_;
    std::vector<float> centroids_, sorted_;
    std::vector<std::size_t> perm_, offsets_;
};
[[nodiscard]] bool want_ann(std::string_view mode, std::size_t n) noexcept;

// y = M x for a row-major n x dim matrix (Accelerate sgemv).
[[nodiscard]] std::vector<float> mat_vec(std::span<const float> matrix, std::size_t n, std::size_t dim,
                                         std::span<const float> x);

}   // namespace astrala::feat_knowledge
