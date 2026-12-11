// feat_knowledge (WP-08): the knowledge store and the embeddings service, as other packages use them.
// Python reference: astrala/knowledge.py (Knowledge), astrala/embeddings.py (Embeddings), astrala/knowledgex.py
// (store_meta, apply_edits, ensure), astrala/crawler.py (crawl_source), astrala/features/knowledgex.py
// (chat_file_search, drop_temp, watch_once, maintenance).
//
// Plugged in by the "knowledge" feature (order 40): svc.set_embeddings(EmbeddingsService), svc.set_knowledge(
// KnowledgeStore), and svc.provide<KnowledgeStore>() / svc.provide<EmbeddingsService>() for packages that need more
// than the contract (the studio's copy_kb / delete_kb, chat-file search for the agent tools).
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <stop_token>
#include <thread>
#include <vector>

#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_knowledge/bert.hpp"
#include "astrala/feat_knowledge/retrieval.hpp"
#include "astrala/netclient/client.hpp"

namespace astrala::db {
class Database;
}

namespace astrala::feat_knowledge {

inline constexpr std::uint64_t kMaxFileBytes = 20'000'000;       // knowledge.MAX_FILE_BYTES
inline constexpr std::size_t kMaxFolderFiles = 2000;             // knowledge.MAX_FOLDER_FILES
inline constexpr std::size_t kKbMaxChars = 5'000'000;            // knowledge.KB_MAX_CHARS
inline constexpr std::size_t kEmbedBatchRows = 32;               // _store_docs batches of 32
inline constexpr std::size_t kBuiltinCache = 2;                  // Embeddings keeps at most two built-in models
inline constexpr std::chrono::seconds kRewriteTimeout{30};       // knowledgex.rewrite_queries timeout
inline constexpr std::size_t kRewriteMaxText = 4000;
inline constexpr std::chrono::seconds kRerankTimeout{60};
inline constexpr std::chrono::seconds kExtractTimeout{120};      // the extraction child's wall clock (OCR: 120 s in Python)
inline constexpr double kTempDays = 7.0;                         // features/knowledgex.TEMP_DAYS

// Where the built-in embedding models are (WP-05's Library; a fallback scan of <models>/embeddings otherwise).
class EmbeddingModels {
public:
    EmbeddingModels() = default;
    EmbeddingModels(const EmbeddingModels&) = delete;
    EmbeddingModels& operator=(const EmbeddingModels&) = delete;
    virtual ~EmbeddingModels() = default;
    // Library.scan() entries of type "embedding": {"repo", "path", "size", "dim", "builtin"}.
    [[nodiscard]] virtual Json embedding_models() = 0;
    // Library.embedding_path(repo).
    [[nodiscard]] virtual std::optional<std::string> embedding_path(std::string_view repo) = 0;
};
// <models>/embeddings/<org--name> folders with config.json + model.safetensors (Library.scan_embeddings subset).
[[nodiscard]] std::shared_ptr<EmbeddingModels> folder_embedding_models(std::filesystem::path models_dir);

// astrala/embeddings.py Embeddings: "builtin::<repo>" runs BertEmbedder in process; "<provider>::<name>" asks the
// ModelManager (vectors L2-normalised here). Thread-safe.
class EmbeddingsService final : public app::Embeddings {
public:
    EmbeddingsService(std::shared_ptr<EmbeddingModels> models, app::Services* svc);
    [[nodiscard]] Result<std::vector<std::vector<float>>> embed(std::string_view model_id, const std::vector<std::string>& texts,
                                                                std::string_view kind, std::stop_token stop) override;
    [[nodiscard]] Json available() const override;
    // Drops idle built-in models (Embeddings.sweep); 0 = now. Returns how many were freed.
    std::size_t sweep(double idle_seconds);
    [[nodiscard]] std::vector<std::string> loaded() const;

private:
    std::shared_ptr<EmbeddingModels> models_;
    app::Services* svc_;
    mutable std::mutex mu_;   // guards builtin_ (insertion order kept in order_) and used_
    std::map<std::string, std::shared_ptr<const BertEmbedder>> builtin_;
    std::vector<std::string> order_;
    double used_ = 0;
};

// Options of the store (server mode guards URLs; tests point the network client at fake sites).
struct KnowledgeOptions {
    bool guard_urls = false;                       // server mode: every URL through Policy::public_only()
    std::filesystem::path kb_files;                // paths.KB_FILES
    std::filesystem::path data_dir;                // paths.DATA (never indexed)
    std::filesystem::path work_dir;                // private scratch for the extraction child (inside runtime/)
    std::filesystem::path extractor;               // astrala-kb-extract; empty = next to the executable
    netclient::ClientOptions client;               // resolver / test seam
    double crawl_min_delay = -1;                   // tests only: overrides Options.delay (seconds) when >= 0
    std::chrono::milliseconds extract_timeout{0};  // tests only: the extraction child's wall clock; 0 = kExtractTimeout
};

// A knowledge-base search request (Knowledge.search keyword arguments).
struct SearchRequest {
    Json kb;                                       // the knowledge-base definition (agent JSON entry)
    std::string query;
    std::optional<std::string> method;             // hybrid | dense | bm25; else kb retrieval
    std::optional<std::int64_t> top_k;
    Json filters;                                  // knowledgex filters
    std::optional<std::string> rerank;             // off | fallback | model; else kb rerank
    Json context;                                  // recent messages (query rewriting)
    Json overrides;                                // kb settings for this call
    std::string user = "owner";
};

// The knowledge store (astrala/knowledge.py Knowledge + knowledgex storage). Thread-safe; indexing runs on one
// std::jthread per knowledge base, cancelled through its stop token.
class KnowledgeStore final : public app::Knowledge {
public:
    using OnDone = std::function<void(const std::optional<std::string>& embedded_with)>;
    using Transcriber = std::function<Result<std::string>(std::string_view data, std::string_view filename, std::stop_token)>;

    KnowledgeStore(app::Services* svc, db::Database& db, app::Embeddings& embeddings, KnowledgeOptions options);
    ~KnowledgeStore() override;
    KnowledgeStore(const KnowledgeStore&) = delete;
    KnowledgeStore& operator=(const KnowledgeStore&) = delete;

    // ---- sources
    [[nodiscard]] Result<Json> sources(std::string_view kb_id);
    [[nodiscard]] Result<Json> stats(std::string_view kb_id);
    // Errors "invalid" carry Python's ValueError text ("Unknown source type.", "Enter a full http(s) URL.", ...).
    [[nodiscard]] Result<Json> add_source(std::string_view kb_id, std::string_view kind, std::string_view ref,
                                          std::string_view title, std::optional<std::string_view> data = std::nullopt);
    [[nodiscard]] Status remove_source(std::string_view kb_id, std::string_view source_id);
    [[nodiscard]] Status delete_kb(std::string_view kb_id);
    // Duplicate sources and chunks under a new id (studio duplicate).
    [[nodiscard]] Status copy_kb(std::string_view old_id, std::string_view new_id);

    // ---- indexing
    // Starts (or returns the running) job: {"state","done","total","current","error","started"}.
    [[nodiscard]] Json start_index(const Json& kb, const std::optional<std::vector<std::string>>& source_ids, OnDone on_done = {});
    void cancel(std::string_view kb_id);
    [[nodiscard]] Json job(std::string_view kb_id) const;
    // Waits until the job of kb_id has finished (tests, shutdown).
    void wait(std::string_view kb_id);
    // Watched folders: re-index only changed files of a folder source and drop removed ones.
    [[nodiscard]] Result<Json> update_docs(const Json& kb, const Json& src, const std::vector<std::string>& changed,
                                           const std::vector<std::string>& removed);
    void forget_index(std::string_view kb_id);   // drop the cached index (after edits, tag changes)

    // ---- search
    [[nodiscard]] Result<Json> search(const SearchRequest& request, std::stop_token stop);
    // app::Knowledge: every knowledge base of an agent, results merged unsorted with "kb" (the base's name);
    // failures become "notices" ("Knowledge search failed for <name>: <Error>: <message>"). mode "auto" = the
    // base's own method.
    [[nodiscard]] Result<Json> search(const Json& knowledge_defs, std::string_view query, std::int64_t top_k,
                                      std::string_view mode, std::stop_token stop) override;
    // features/knowledgex chat_file_search: the chat's temporary bases of one account, merged, best first.
    [[nodiscard]] Result<Json> chat_file_search(std::string_view chat_id, std::string_view user, std::string_view query,
                                                std::int64_t top_k, std::stop_token stop);

    // Speech-to-text for audio sources (set by the media package; absent = audio is refused as in Python).
    void set_transcriber(Transcriber t);
    [[nodiscard]] app::Embeddings& embeddings() noexcept { return *emb_; }
    [[nodiscard]] db::Database& database() noexcept { return *db_; }
    [[nodiscard]] app::Services* services() const noexcept { return svc_; }   // null in unit tests
    [[nodiscard]] const KnowledgeOptions& options() const noexcept { return opt_; }
    // Joins every indexing thread (shutdown).
    void stop_all();

    struct Index;   // a loaded index (rows, matrix or IVF, BM25), cached per knowledge base

private:
    [[nodiscard]] Result<std::shared_ptr<const Index>> load_index(const std::string& kb_id, const std::string& ann);
    void run_index(Json kb, std::optional<std::vector<std::string>> source_ids, OnDone on_done, std::stop_token stop);
    [[nodiscard]] Result<std::vector<Json>> load_docs(const Json& src, const std::optional<std::vector<std::string>>& only,
                                                      std::stop_token stop, const std::function<void(std::string)>& progress);
    [[nodiscard]] Result<bool> store_docs(const Json& kb, const Json& src, std::vector<Json>& docs,
                                          const std::optional<std::vector<std::string>>& replace, std::stop_token stop,
                                          const std::function<void(std::string)>& progress, std::string& error_note);
    [[nodiscard]] Result<Json> doc_from_bytes(std::string_view name, std::string_view data, std::stop_token stop);
    void set_job(const std::string& kb_id, const std::function<void(Json&)>& fn);

    app::Services* svc_;
    db::Database* db_;
    app::Embeddings* emb_;
    KnowledgeOptions opt_;
    mutable std::mutex mu_;   // guards jobs_, threads_, index_, transcriber_
    std::map<std::string, Json, std::less<>> jobs_;
    std::map<std::string, std::jthread, std::less<>> threads_;
    std::map<std::string, std::shared_ptr<const Index>, std::less<>> index_;
    Transcriber transcriber_;
};

// ---- helpers other packages may use
// The studio adapter (studio_adapter.cpp): WP-06's StudioStore (svc->find<feat_agent::StudioStore>()) when the
// agent package is in the build and installed; otherwise the agents table in `db` with Python's semantics.
// The agent that owns a knowledge base (studio.owner_of_kb): the agent with owner_id and visibility, or null.
[[nodiscard]] Result<Json> owner_of_kb(app::Services* svc, db::Database& db, std::string_view kb_id);
// studio.get(agent_id) as a JSON object with owner_id/visibility, or null.
[[nodiscard]] Result<Json> agent_row(app::Services* svc, db::Database& db, std::string_view agent_id);
// studio.set_kb_embedded.
[[nodiscard]] Status set_kb_embedded(app::Services* svc, db::Database& db, std::string_view agent_id, std::string_view kb_id,
                                     const std::optional<std::string>& model);
// tools.inside_any(p, [data_dir]) / in_data_folder: by device and inode of every ancestor; fails closed.
[[nodiscard]] bool in_data_folder(const std::filesystem::path& p, const std::filesystem::path& data_dir);

// The text macOS Vision recognises in one image (PNG, JPEG, HEIC, TIFF, GIF, BMP, WebP; at most 20 MB), read in the
// sandboxed astrala-kb-extract child. work_dir: a private scratch folder (the child's Vision cache stays there).
// Errors: "unsupported" (415, not an image), "damaged" (422), "unavailable" (503, the program is missing).
[[nodiscard]] Result<std::string> image_text(const std::filesystem::path& work_dir, std::string_view data,
                                             std::stop_token stop = {});

// Pictures in the sandboxed astrala-kb-extract child (ImageIO, CoreGraphics, Vision). input: a PDF (its embedded
// pictures are taken out) or a picture bundle (ocr_vision.hpp: kPictureBundleMagic, then length-prefixed names and
// data). see: each picture as a JPEG for a model that sees (at most 12, 1568 px); otherwise the text Vision reads
// in each (at most 30). Tiny pictures (icons, bullets) and duplicates are dropped.
struct Picture {
    std::string name;
    std::size_t width = 0, height = 0;
    std::string jpeg_base64;   // see
    std::string text;          // read
};
struct PictureBatch {
    std::vector<Picture> items;
    std::size_t found = 0, small = 0, unreadable = 0;
};
inline constexpr std::string_view kPictureBundleMagic = "ASTRALA-PICTURES-1\n";
[[nodiscard]] Result<PictureBatch> pictures(const std::filesystem::path& work_dir, std::string_view input, bool see,
                                            std::stop_token stop = {});

}   // namespace astrala::feat_knowledge
