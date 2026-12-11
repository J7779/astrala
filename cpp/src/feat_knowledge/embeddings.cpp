// Python reference: astrala/embeddings.py Embeddings (sweep, loaded, available, _load_builtin, embed) and
// astrala/models/library.py Library._scan_embeddings / embedding_path (the part the embedder needs; WP-05's Library
// replaces folder_embedding_models when it is provided).
#include <algorithm>
#include <cmath>
#include <system_error>

#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/feat_localmodels/modelsafety.hpp"
#include "kb_internal.hpp"

namespace astrala::feat_knowledge {

namespace {
namespace stdfs = std::filesystem;

class FolderModels final : public EmbeddingModels {
public:
    explicit FolderModels(stdfs::path dir) : dir_(std::move(dir)) {}

    Json embedding_models() override {
        Json out = Json::array();
        std::error_code ec;
        if (!stdfs::is_directory(dir_, ec)) return out;
        std::vector<stdfs::path> dirs;
        for (stdfs::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) dirs.push_back(it->path());
        std::ranges::sort(dirs);
        for (const auto& d : dirs) {
            std::error_code e1;
            if (!stdfs::is_regular_file(d / "config.json", e1) || !stdfs::is_regular_file(d / "model.safetensors", e1)) continue;
            Json cfg = Json::object();
            if (auto raw = fs::read_file(d / "config.json", 4u << 20)) {
                if (auto j = Json::parse(*raw); j && j->is_object()) cfg = std::move(*j);
            }
            std::uint64_t size = 0;
            std::error_code e2;
            for (stdfs::recursive_directory_iterator it(d, e2), end; !e2 && it != end; it.increment(e2)) {
                std::error_code e3;
                if (it->is_regular_file(e3)) size += it->file_size(e3);
            }
            std::string name = d.filename().string();
            if (auto p = name.find("--"); p != std::string::npos) name.replace(p, 2, "/");
            const bool bert = cfg["model_type"].is_string() && text::to_lower_ascii(cfg["model_type"].str()) == "bert";
            out.push_back(Json::object({{"repo", name}, {"name", name}, {"type", "embedding"}, {"path", d.string()},
                                        {"size", static_cast<std::int64_t>(size)}, {"builtin", bert}, {"dim", cfg["hidden_size"]}}));
        }
        return out;
    }

    std::optional<std::string> embedding_path(std::string_view repo) override {
        for (const auto& m : embedding_models().items())
            if (m["repo"].str() == repo) return m["path"].str();
        return std::nullopt;
    }

private:
    stdfs::path dir_;
};

double wall_now() { return detail::now(); }

}   // namespace

std::shared_ptr<EmbeddingModels> folder_embedding_models(std::filesystem::path models_dir) {
    return std::make_shared<FolderModels>(std::move(models_dir) / "embeddings");
}

EmbeddingsService::EmbeddingsService(std::shared_ptr<EmbeddingModels> models, app::Services* svc) : models_(std::move(models)), svc_(svc) {}

std::size_t EmbeddingsService::sweep(double idle_seconds) {
    const std::lock_guard lock(mu_);
    if (!builtin_.empty() && ((idle_seconds <= 0 && used_ >= 0) || wall_now() - used_ >= std::max(idle_seconds, 30.0))) {
        const std::size_t n = builtin_.size();
        builtin_.clear();
        order_.clear();
        return n;
    }
    return 0;
}

std::vector<std::string> EmbeddingsService::loaded() const {
    const std::lock_guard lock(mu_);
    return order_;
}

Json EmbeddingsService::available() const {
    Json out = Json::array();
    if (!models_) return out;
    for (const auto& m : models_->embedding_models().items()) {
        const std::string id = "builtin::" + m["repo"].str();
        out.push_back(Json::object({{"id", id}, {"label", m["repo"]}, {"provider", "Built-in"}, {"size", m["size"]}, {"dim", m["dim"]},
                                    {"usable", m["builtin"].truthy()}, {"default", id == kDefaultEmbeddingModel}}));
    }
    return out;
}

Result<std::vector<std::vector<float>>> EmbeddingsService::embed(std::string_view model_id, const std::vector<std::string>& texts_in,
                                                                 std::string_view kind, std::stop_token stop) {
    const std::string_view id = model_id.empty() ? kDefaultEmbeddingModel : model_id;
    const auto sep = id.find("::");
    const std::string provider(id.substr(0, sep));
    const std::string name(sep == std::string_view::npos ? std::string_view() : id.substr(sep + 2));
    const auto [qp, dp] = prefixes_for(name);
    const std::string& prefix = kind == "query" ? qp : dp;
    std::vector<std::string> texts;
    texts.reserve(texts_in.size());
    for (const auto& t : texts_in) texts.push_back(prefix + t);
    if (provider == "builtin") {
        std::shared_ptr<const BertEmbedder> emb;
        {
            const std::lock_guard lock(mu_);
            used_ = wall_now();
            if (auto it = builtin_.find(name); it != builtin_.end()) emb = it->second;
        }
        if (!emb) {
            const auto path = models_ ? models_->embedding_path(name) : std::nullopt;
            if (!path)
                return std::unexpected(detail::py_error("FileNotFoundError", "Embedding model " + name +
                                                                                 " is not downloaded. Get it from Models -> Embedding models.", 404));
            // WP-05 model safety on the one weights file read (safetensors by name, not pickle by content); the
            // strict parser in BertEmbedder::load then checks its structure.
            if (auto safe = feat_localmodels::require_safe_file(std::filesystem::path(*path) / "model.safetensors", "This embedding model"); !safe)
                return std::unexpected(safe.error());
            auto loaded = BertEmbedder::load(*path);
            if (!loaded) return std::unexpected(loaded.error());
            const std::lock_guard lock(mu_);
            if (auto it = builtin_.find(name); it != builtin_.end()) {
                emb = it->second;
            } else {
                emb = std::shared_ptr<const BertEmbedder>(std::move(*loaded));
                builtin_.emplace(name, emb);
                order_.push_back(name);
                while (builtin_.size() > kBuiltinCache) {
                    builtin_.erase(order_.front());
                    order_.erase(order_.begin());
                }
            }
        }
        if (stop.stop_requested()) return fail("cancelled", "cancelled", 499);
        auto out = emb->embed(texts);
        const std::lock_guard lock(mu_);
        used_ = wall_now();
        return out;
    }
    if (svc_ == nullptr || !svc_->models().provider(provider))
        return std::unexpected(detail::py_error("ValueError", "Unknown embedding provider '" + provider + "'."));
    std::vector<std::vector<float>> out;
    for (std::size_t i = 0; i < texts.size(); i += 32) {
        const std::vector<std::string> batch(texts.begin() + static_cast<std::ptrdiff_t>(i),
                                             texts.begin() + static_cast<std::ptrdiff_t>(std::min(texts.size(), i + 32)));
        auto r = svc_->models().embed(model_id, batch, stop);
        if (!r) return std::unexpected(r.error());
        for (auto& v : *r) out.push_back(std::move(v));
    }
    // arr / max(norm, 1e-12) in float32 (numpy: the norm is float32, the division float32)
    std::size_t dim = out.empty() ? 0 : out[0].size();
    for (auto& v : out) {
        if (v.size() != dim) return std::unexpected(detail::py_error("ValueError", "setting an array element with a sequence. The requested array has an inhomogeneous shape after 1 dimensions."));
        double ss = 0;
        for (const float x : v) ss += static_cast<double>(x) * static_cast<double>(x);
        const float norm = std::max(static_cast<float>(std::sqrt(ss)), 1e-12F);
        for (float& x : v) x /= norm;
    }
    return out;
}

}   // namespace astrala::feat_knowledge
