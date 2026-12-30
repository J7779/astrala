// The model library (port of astrala/hub.py: gguf_role, gguf_quant, media_task, audio_input, classify, Library).
// Models live in Hugging Face cache layout: the shared cache (HF_HUB_CACHE) and, if the user set one, a separate
// download folder; sentence-embedding models for knowledge bases live in <models>/embeddings/<org--name>.
// Entries are JSON objects with the same keys and values as Python's dicts (what GET /api/hub/local returns).
#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_localmodels/presets.hpp"

namespace astrala::feat_localmodels {

inline constexpr std::string_view kDefaultEmbedding = "sentence-transformers/all-MiniLM-L6-v2";
inline constexpr std::string_view kEmbedFiles[] = {
    "config.json", "tokenizer.json", "tokenizer_config.json", "vocab.txt", "special_tokens_map.json", "modules.json",
    "sentence_bert_config.json", "config_sentence_transformers.json", "1_Pooling/config.json", "model.safetensors"};
inline constexpr std::uintmax_t kMaxLibraryConfigBytes = 16u << 20;   // config.json read by the scan
inline constexpr double kLibraryCacheSeconds = 5.0;                     // Library.scan(max_age=5.0)

// Whether a .gguf file name is a DFlash, Eagle3 or DSpark drafter (role "draft"): offered with its model, never run by itself.
[[nodiscard]] bool is_companion_drafter(std::string_view filename);
// "model" | "mmproj" | "draft" | "other" for a .gguf file name.
[[nodiscard]] std::string gguf_role(std::string_view filename);
// The quantization label of a GGUF file name ("Q4_K_M", "BF16", ...), "GGUF" when there is none.
[[nodiscard]] std::string gguf_quant(std::string_view filename);
// SPLIT_RE.sub(".gguf", name): the file name without its "-00001-of-00003" part.
[[nodiscard]] std::string gguf_stem(std::string_view filename);
// (part, of) of a split GGUF name, if it is one.
[[nodiscard]] std::optional<std::pair<int, int>> gguf_split(std::string_view filename);

// What classify() looks at besides the file names (Hub metadata; any may be absent).
struct RepoMeta {
    const Json* config = nullptr;          // parsed config.json (object) or null
    std::vector<std::string> tags;
    std::optional<std::string> library;    // library_name
    std::optional<std::string> pipeline;   // pipeline_tag
    std::string repo;
};

// "stt" | "tts" | "image" | "reranker", or nullopt (chat / embedding).
[[nodiscard]] std::optional<std::string> media_task(const std::vector<std::string>& files, const RepoMeta& meta);
// Chat models that take audio in.
[[nodiscard]] bool audio_input(const RepoMeta& meta);
// {"type": mlx|gguf|embedding|stt|tts|image|reranker|unsupported, "task", "vision", "audio", "reason", ...}.
[[nodiscard]] Json classify(const std::vector<std::string>& files, const RepoMeta& meta);

// Extra classifiers added by feature packages (hub.EXTRA_CLASSIFIERS, e.g. image generation): asked first; the
// first non-null object wins. Register during startup only.
using Classifier = std::function<Json(const std::vector<std::string>& files, const RepoMeta& meta)>;
void register_classifier(Classifier classifier);

struct LibraryPaths {
    std::filesystem::path hf_hub;    // paths.HF_HUB
    std::filesystem::path models;    // paths.MODELS (embeddings live in models/embeddings)
    // The user's download folder: ASTRALA_DOWNLOAD_DIR / ORRERY_DOWNLOAD_DIR, else settings "download_dir", else "".
    std::function<std::string()> download_dir;
};

class Library {
public:
    Library(LibraryPaths paths, std::shared_ptr<Presets> presets);

    [[nodiscard]] std::filesystem::path download_root() const;
    [[nodiscard]] std::vector<std::filesystem::path> roots() const;
    [[nodiscard]] std::filesystem::path embeddings_dir() const { return paths_.models / "embeddings"; }
    void invalidate() noexcept;
    // Every local model (cached for max_age seconds; 0 = scan now). Adds a preset for each complete GGUF found.
    [[nodiscard]] Json scan(double max_age = kLibraryCacheSeconds);
    [[nodiscard]] std::optional<Json> find(std::string_view type, std::string_view name);
    [[nodiscard]] std::optional<std::string> embedding_path(std::string_view repo);
    // Library.delete: removes a local model's files (only inside the library roots) and its presets. {"freed": bytes}.
    // Errors: "not_found" 404 "No local <kind> model named <name>", "forbidden" 403 "Refusing to delete outside the
    // models folder.". A GGUF quant that shares its repo with other quants removes only its own files (and blobs no
    // other snapshot file uses); otherwise the whole cached repo goes (huggingface_hub delete_revisions).
    [[nodiscard]] Result<Json> delete_model(std::string_view kind, std::string_view name);

private:
    [[nodiscard]] Json scan_root(const std::filesystem::path& root) const;
    [[nodiscard]] Json scan_embeddings() const;
    void sync_presets(const Json& models);

    LibraryPaths paths_;
    std::shared_ptr<Presets> presets_;
    std::mutex mu_;                    // guards cache_at_ / cache_ and serializes scans
    double cache_at_ = 0;
    std::optional<Json> cache_;
};

}   // namespace astrala::feat_localmodels
