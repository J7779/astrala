// Python reference: astrala/knowledge.py Knowledge._rank / search / _top, astrala/knowledgex.py rewrite_queries,
// astrala/rerank.py rerank / model_scores, astrala/agent.py _retrieve (the app::Knowledge entry point),
// astrala/features/knowledgex.py chat_file_search.
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <thread>

#include "astrala/db/database.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/feat_knowledge/text.hpp"
#include "astrala/feat_providers/scheduler.hpp"
#include "kb_internal.hpp"

namespace astrala::feat_knowledge {

namespace {

constexpr std::string_view kMethods[] = {"hybrid", "dense", "bm25"};
constexpr std::string_view kRerankKinds[] = {"off", "fallback", "model"};

template <class R>
bool among(const R& range, std::string_view v) {
    return std::find(std::begin(range), std::end(range), v) != std::end(range);
}

struct Ranked {
    std::vector<std::pair<std::size_t, double>> ranked;
    std::map<std::size_t, double> dense, bm;
    std::string method;
    std::optional<std::string> note;
};

// _top over float scores; -inf entries are kept by numpy too (the caller drops non-finite ones).
std::vector<std::size_t> top(std::span<const float> scores, std::size_t k) { return top_k_indices(scores, k); }

// knowledgex.rewrite_queries
std::pair<std::vector<std::string>, std::optional<std::string>> rewrite_queries(app::Services* svc, const std::string& model_id, const std::string& query,
                                                                                const Json& context, bool rewrite, std::int64_t alternates,
                                                                                const std::string& user, std::stop_token outer) {
    if (svc == nullptr) return {{query}, "Query rewriting needs a chat model; used the question as asked."};
    const std::string target = model_id.empty() ? svc->models().default_model() : model_id;
    if (target.empty()) return {{query}, "No model is selected for query rewriting; used the question as asked."};
    const std::string convo = rewrite ? context_lines(context) : std::string();
    std::string prompt(kRewritePrompt);
    if (const auto p = prompt.find("{n}"); p != std::string::npos) prompt.replace(p, 3, std::to_string(alternates));
    app::ChatRequest req;
    req.messages = Json::array();
    req.messages.push_back(Json::object({{"role", "system"}, {"content", prompt}}));
    req.messages.push_back(Json::object({{"role", "user"},
                                         {"content", (convo.empty() ? std::string() : "Conversation so far:\n" + convo + "\n\n") + "Latest message: " + query}}));
    req.tools = Json();
    req.params = Json::object({{"temperature", 0}, {"max_tokens", 200}, {"reasoning", "off"}});
    app::StreamOptions so;
    so.user = user;
    std::string text, failure;
    std::stop_source src;
    std::stop_callback forward(outer, [&src] { src.request_stop(); });
    std::mutex m;
    std::condition_variable_any cv;
    bool done = false, timed_out = false;
    std::jthread watchdog([&](std::stop_token st) {
        std::unique_lock lock(m);
        if (!cv.wait_for(lock, st, kRewriteTimeout, [&] { return done; }) && !st.stop_requested()) {
            timed_out = true;
            src.request_stop();
        }
    });
    svc->models().stream(
        target, req, so,
        [&](const app::ProviderEvent& ev) {
            if (ev.kind == app::ProviderEvent::Kind::text) text += ev.text;
            else if (ev.kind == app::ProviderEvent::Kind::error) {
                failure = "RuntimeError";
                return false;
            }
            return text.size() <= kRewriteMaxText;
        },
        src.get_token());
    {
        const std::lock_guard lock(m);
        done = true;
    }
    cv.notify_all();
    watchdog.request_stop();
    watchdog.join();
    if (timed_out) failure = "TimeoutError";
    else if (outer.stop_requested()) failure = "CancelledError";
    if (!failure.empty()) return {{query}, "Query rewriting failed (" + failure + "); used the question as asked."};
    auto [main, alts] = parse_rewrite(text);
    std::vector<std::string> out{rewrite && !main.empty() ? main : query};
    for (std::size_t i = 0; i < alts.size() && std::cmp_less(i, alternates); ++i) {
        const std::string low = to_utf8(py_lower(to_u32(alts[i])));
        bool dup = false;
        for (const auto& x : out) dup = dup || to_utf8(py_lower(to_u32(x))) == low;
        if (!dup) out.push_back(alts[i]);
    }
    return {out, std::nullopt};
}

// rerank.model_scores through the provider package's SchedulerView::rerank (the provider's own /v1/rerank, then
// /rerank endpoint; rerank.py's limits, answer parsing and error texts live there; the endpoint's address and key
// never reach this package). Without the providers feature: "Unknown rerank model '<id>'." as Python without a
// manager.
Result<std::vector<double>> model_scores(app::Services* svc, const std::string& model_id, const std::string& query,
                                         const std::vector<std::string>& texts, std::stop_token stop) {
    std::shared_ptr<feat_providers::SchedulerView> sched = svc != nullptr ? svc->find<feat_providers::SchedulerView>() : nullptr;
    if (!sched) return std::unexpected(detail::py_error("ValueError", "Unknown rerank model '" + model_id + "'."));
    return sched->rerank(model_id, query, texts, stop);
}

// rerank.rerank on result objects; returns the note.
std::optional<std::string> rerank(app::Services* svc, const std::string& kind, const std::string& query, std::vector<Json>& cands,
                                  const std::string& model_id, std::stop_token stop) {
    if ((kind != "fallback" && kind != "model") || cands.empty()) return std::nullopt;
    std::vector<std::string> texts;
    for (std::size_t n = 0; n < cands.size(); ++n) {
        cands[n].set("first_rank", static_cast<std::int64_t>(n + 1));
        const Json& t = cands[n]["title"];
        texts.push_back((t.is_string() ? t.str() : std::string()) + "\n" + cands[n]["text"].str());
    }
    std::optional<std::string> note;
    std::optional<std::vector<double>> scores;
    std::string used = "fallback";
    if (kind == "model") {
        auto r = model_scores(svc, model_id, query, texts, stop);
        if (r && r->size() <= cands.size() && (!r->empty() || cands.empty())) {
            scores = std::move(*r);
            used = "model";
            if (cands.size() > scores->size()) {   // beyond MAX_DOCS: keep the first-stage order after them
                const double low = *std::min_element(scores->begin(), scores->end());
                const std::size_t extra = cands.size() - scores->size();
                for (std::size_t i = 0; i < extra; ++i) scores->push_back(low - 1 - static_cast<double>(i));
            }
        } else if (r) {
            note = "Model reranking failed (the rerank answer does not score every document); used the built-in reranker.";
        } else {
            note = "Model reranking failed (" + r.error().message + "); used the built-in reranker.";
        }
    }
    if (!scores) scores = fallback_scores(query, texts);
    for (std::size_t i = 0; i < cands.size() && i < scores->size(); ++i) {
        cands[i].set("rerank", py_round((*scores)[i], 4));
        cands[i].set("reranker", used);
    }
    std::stable_sort(cands.begin(), cands.end(), [](const Json& a, const Json& b) {
        const double ra = a["rerank"].double_or(0), rb = b["rerank"].double_or(0);
        if (ra != rb) return ra > rb;
        return a["first_rank"].int_or(0) < b["first_rank"].int_or(0);
    });
    return note;
}

}   // namespace


namespace {

Ranked rank_one(app::Embeddings& emb, const Json& kb, const KnowledgeStore::Index& idx, const std::string& query, std::string method, std::size_t pool,
                const std::vector<bool>& mask, std::stop_token stop) {
    Ranked out;
    std::vector<std::pair<std::size_t, double>> dense_rank, bm_rank;
    if (method == "dense" || method == "hybrid") {
        const bool stale = kb["embedded_with"].truthy() && kb["embedded_with"] != kb["embedding_model"];
        if (!idx.dim || stale) {
            out.note = std::string(stale ? "The embedding model changed since the last index; re-index to use vectors. " : "No vectors in this index. ") +
                       "Used keyword search.";
            method = "bm25";
        } else {
            auto q = emb.embed(kb["embedding_model"].str(), {query}, "query", stop);
            std::optional<std::string> err;
            if (!q) err = detail::py_error_text(q.error());
            else if (q->empty() || q->front().size() != *idx.dim) err = "ValueError: embedding size differs from the index; re-index this knowledge base";
            if (err) {
                out.note = "Vector search failed (" + *err + "); used keyword search.";
                method = "bm25";
            } else {
                const std::vector<float>& qv = q->front();
                std::vector<bool> vmask;
                if (!mask.empty()) {
                    vmask.reserve(idx.vec_rows.size());
                    for (const auto r : idx.vec_rows) vmask.push_back(mask[r]);
                }
                std::vector<std::pair<std::size_t, double>> pairs;
                if (idx.ivf && vmask.empty()) {
                    auto [order, sims] = idx.ivf->search(qv, pool);
                    for (std::size_t i = 0; i < order.size(); ++i) pairs.emplace_back(order[i], static_cast<double>(sims[i]));
                } else {
                    std::vector<float> sims = idx.ivf ? idx.ivf->all_sims(qv) : mat_vec(idx.matrix, idx.vec_rows.size(), *idx.dim, qv);
                    if (!vmask.empty())
                        for (std::size_t i = 0; i < sims.size(); ++i)
                            if (!vmask[i]) sims[i] = -std::numeric_limits<float>::infinity();
                    for (const auto i : top(sims, pool))
                        if (std::isfinite(sims[i])) pairs.emplace_back(i, static_cast<double>(sims[i]));
                }
                const double floor = pairs.empty() ? 0.0 : std::max(pairs[0].second * 0.5, 0.05);
                for (const auto& [i, s] : pairs)
                    if (s >= floor || method == "dense") dense_rank.emplace_back(idx.vec_rows[i], s);
            }
        }
    }
    if (method == "bm25" || method == "hybrid") {
        std::vector<float> scores = idx.bm25->scores(tokenize(query));
        if (!mask.empty())
            for (std::size_t i = 0; i < scores.size(); ++i)
                if (!mask[i]) scores[i] = 0.0F;
        const auto order = top(scores, pool);
        const double top_bm = order.empty() ? 0.0 : static_cast<double>(scores[order[0]]);
        for (const auto i : order) {
            const double s = static_cast<double>(scores[i]);
            if (s > 0 && (method == "bm25" || s >= top_bm * 0.25)) bm_rank.emplace_back(i, s);
        }
    }
    if (method == "dense") {
        out.ranked = dense_rank;
    } else if (method == "bm25") {
        const double t = bm_rank.empty() ? 1.0 : bm_rank[0].second;
        for (const auto& [i, s] : bm_rank) out.ranked.emplace_back(i, s / t);
    } else {
        out.ranked = fuse({dense_rank, bm_rank});
    }
    for (const auto& [i, s] : dense_rank) out.dense.emplace(i, s);
    for (const auto& [i, s] : bm_rank) out.bm.emplace(i, s);
    out.method = method;
    return out;
}

Json opt_json(const std::optional<std::int64_t>& v) { return v ? Json(*v) : Json(); }

}   // namespace

Result<Json> KnowledgeStore::search(const SearchRequest& req, std::stop_token stop) {
    Json merged_kb = req.kb.is_object() ? req.kb : Json::object();
    if (req.overrides.is_object())
        for (const auto& [k, v] : req.overrides.members()) merged_kb.set(k, v);
    const Json kb = normalize_kb(merged_kb);
    std::string method = req.method && among(kMethods, *req.method) ? *req.method : kb["retrieval"].str();
    const std::int64_t want = req.top_k && *req.top_k != 0 ? *req.top_k : kb["top_k"].int_or(5);
    const std::size_t top_k = static_cast<std::size_t>(std::clamp<std::int64_t>(want, 1, 50));
    auto loaded = load_index(kb["id"].str(), kb["ann"].is_string() ? kb["ann"].str() : std::string("auto"));
    if (!loaded) return std::unexpected(loaded.error());
    const KnowledgeStore::Index& idx = **loaded;
    const Json filters = clean_filters(req.filters);
    if (idx.rows.empty())
        return Json::object({{"results", Json::array()}, {"method", method}, {"note", "This knowledge base has no indexed content yet."}});
    const std::vector<bool> mask = row_mask(idx.rows, idx.disabled_any, filters);
    std::vector<std::string> notes;
    std::vector<std::string> queries{req.query};
    if (kb["rewrite"].truthy() || kb["multi_query"].truthy()) {
        auto [qs, qnote] = rewrite_queries(svc_, kb["rewrite_model"].is_string() ? kb["rewrite_model"].str() : std::string(), req.query, req.context,
                                           kb["rewrite"].truthy(), kb["multi_query"].int_or(0), req.user, stop);
        queries = std::move(qs);
        if (qnote) notes.push_back(*qnote);
    }
    const std::size_t pool = std::max<std::size_t>(top_k * 4, 20);
    std::vector<std::vector<std::pair<std::size_t, double>>> rankings;
    std::map<std::size_t, double> dense_score, bm_score;
    std::string used = method;
    for (const auto& q : queries) {
        Ranked r = rank_one(*emb_, kb, idx, q, method, pool, mask, stop);
        rankings.push_back(std::move(r.ranked));
        for (const auto& [i, s] : r.dense) dense_score[i] = std::max(s, dense_score.contains(i) ? dense_score[i] : -1e9);
        for (const auto& [i, s] : r.bm) bm_score[i] = std::max(s, bm_score.contains(i) ? bm_score[i] : -1e9);
        used = r.method;
        if (r.note && std::find(notes.begin(), notes.end(), *r.note) == notes.end()) notes.push_back(*r.note);
    }
    const auto ranked = rankings.size() == 1 ? rankings[0] : fuse(rankings);
    std::vector<Json> cands;
    for (std::size_t n = 0; n < ranked.size() && n < pool; ++n) {
        const auto [i, score] = ranked[n];
        const IndexRow& r = idx.rows[i];
        Json tags = Json::array();
        for (const auto& t : r.tags) tags.push_back(t);
        cands.push_back(Json::object({{"chunk_id", r.id}, {"score", py_round(score, 4)}, {"text", r.text}, {"title", r.title}, {"locator", r.locator},
                                      {"source_id", r.source_id}, {"kind", r.kind}, {"ref", r.ref},
                                      {"dense", dense_score.contains(i) ? Json(py_round(dense_score[i], 4)) : Json()},
                                      {"bm25", bm_score.contains(i) ? Json(py_round(bm_score[i], 3)) : Json()}, {"doc", r.doc},
                                      {"url", r.has_url ? Json(r.url) : Json()}, {"start", opt_json(r.start)}, {"end", opt_json(r.end)},
                                      {"page", opt_json(r.page)}, {"type", r.type}, {"tags", tags}, {"date", r.date ? Json(*r.date) : Json()},
                                      {"_row", static_cast<std::int64_t>(i)}}));
    }
    std::string joined;
    for (const auto& n : notes) joined += (joined.empty() ? "" : " ") + n;
    Json out = Json::object({{"method", used}, {"note", joined.empty() ? Json() : Json(joined)}});
    const std::string rr_kind = req.rerank && among(kRerankKinds, *req.rerank) ? *req.rerank : kb["rerank"].str();
    if (rr_kind != "off" && !cands.empty()) {
        Json before = Json::array();
        for (std::size_t n = 0; n < cands.size() && n < top_k; ++n) before.push_back(cands[n]["chunk_id"]);
        cands.resize(std::min(cands.size(), std::max<std::size_t>(top_k * 3, 20)));
        auto rnote = rerank(svc_, rr_kind, queries[0], cands, kb["rerank_model"].is_string() ? kb["rerank_model"].str() : std::string(), stop);
        double hi = -std::numeric_limits<double>::infinity(), lo = std::numeric_limits<double>::infinity();
        for (const auto& c : cands) {
            hi = std::max(hi, c["rerank"].double_or(0));
            lo = std::min(lo, c["rerank"].double_or(0));
        }
        for (auto& c : cands) {
            c.set("first_score", c["score"]);
            c.set("score", hi > lo ? Json(py_round((c["rerank"].double_or(0) - lo) / (hi - lo), 4)) : Json(1.0));
        }
        out.set("rerank", cands[0].contains("reranker") ? cands[0]["reranker"] : Json(rr_kind));
        out.set("before", before);
        if (rnote) out.set("note", out["note"].is_string() ? out["note"].str() + " " + *rnote : *rnote);
    }
    Json results = Json::array();
    for (std::size_t n = 0; n < cands.size() && n < top_k; ++n) results.push_back(cands[n]);
    if (kb["parent_tokens"].int_or(0) > 0 && results.size() > 0) results = expand_parents(idx.parents, results, kb["parent_tokens"].int_or(0) * 4);
    Json clean = Json::array();
    for (Json r : results.items()) {
        r.erase("_row");
        clean.push_back(std::move(r));
    }
    out.set("results", clean);
    if (queries.size() > 1 || queries[0] != req.query) {
        Json qs = Json::array();
        for (const auto& q : queries) qs.push_back(q);
        out.set("queries", qs);
    }
    if (filters.is_object() && filters.size() > 0) out.set("filters", filters);
    return out;
}

Result<Json> KnowledgeStore::search(const Json& knowledge_defs, std::string_view query, std::int64_t /*top_k*/, std::string_view mode, std::stop_token stop) {
    // agent._retrieve: every base with its own settings (the caller sorts by score and cuts to its limit)
    Json results = Json::array(), notices = Json::array(), bases = Json::array();
    for (const auto& kb : knowledge_defs.items()) {
        if (!kb.is_object()) continue;
        SearchRequest req;
        req.kb = kb;
        req.query = std::string(query);
        if (among(kMethods, mode)) req.method = std::string(mode);
        auto r = search(req, stop);
        if (!r) {
            notices.push_back("Knowledge search failed for " + (kb["name"].is_null() ? std::string("None") : py_str(kb["name"])) + ": " +
                              detail::py_error_text(r.error()));
            // the per-base report a run's trace records (studiotest's search observer; Python observes each base)
            bases.push_back(Json::object({{"kb_id", kb["id"]}, {"kb", kb["name"]}, {"method", Json()}, {"note", Json()},
                                          {"error", detail::py_error_text(r.error())}}));
            continue;
        }
        bases.push_back(Json::object({{"kb_id", kb["id"]}, {"kb", kb["name"]}, {"method", (*r)["method"]}, {"note", (*r)["note"]}, {"error", Json()}}));
        for (Json x : (*r)["results"].items()) {
            x.set("kb", kb["name"]);
            results.push_back(std::move(x));
        }
    }
    return Json::object({{"results", results}, {"notices", notices}, {"bases", bases}});
}

Result<Json> KnowledgeStore::chat_file_search(std::string_view chat_id, std::string_view user, std::string_view query, std::int64_t top_k,
                                              std::stop_token stop) {
    auto rows = db_->query("SELECT * FROM kbx_temp WHERE chat_id=? AND user_id=?", {db::Value(chat_id), db::Value(user)});
    if (!rows) return std::unexpected(rows.error());
    std::vector<Json> merged;
    for (const auto& row : *rows) {
        SearchRequest req;
        req.kb = Json::object({{"id", std::string(row.text_or("kb_id", ""))}, {"name", "Chat file"}, {"retrieval", "hybrid"}, {"top_k", 5}});
        req.query = std::string(query);
        req.top_k = top_k;
        auto r = search(req, stop);
        if (!r) return std::unexpected(r.error());
        for (Json x : (*r)["results"].items()) {
            x.set("kb", row.is_null("name") ? Json() : Json(std::string(row.text_or("name", ""))));
            merged.push_back(std::move(x));
        }
    }
    std::stable_sort(merged.begin(), merged.end(), [](const Json& a, const Json& b) { return a["score"].double_or(0) > b["score"].double_or(0); });
    Json out = Json::array();
    for (std::size_t i = 0; i < merged.size() && std::cmp_less(i, top_k); ++i) out.push_back(merged[i]);
    return out;
}

}   // namespace astrala::feat_knowledge
