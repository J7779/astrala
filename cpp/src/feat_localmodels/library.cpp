// Port of astrala/hub.py: gguf_role, gguf_quant, media_task, audio_input, classify, _classify, _classify_media,
// Library (download_root, roots, scan, _scan_root, _scan_embeddings, _sync_presets, find, embedding_path).
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/base/pathsep.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <set>

#include <sys/stat.h>

#include "astrala/base/fs.hpp"
#include "astrala/netclient/hfcache.hpp"
#include "astrala/textlib/regex.hpp"
#include "util.hpp"

namespace astrala::feat_localmodels {
namespace stdfs = std::filesystem;
namespace {

constexpr std::string_view kBertTypes[] = {"bert", "roberta", "xlm-roberta", "mpnet", "distilbert", "nomic_bert", "modernbert", "new"};
constexpr std::string_view kBuiltinEmbedTypes[] = {"bert"};
constexpr std::string_view kSttTypes[] = {"whisper", "parakeet", "parakeet_tdt", "moonshine", "wav2vec2", "sensevoice", "canary",
                                          "lasr_ctc", "mms", "nemotron_asr", "fun_asr_nano", "glmasr", "qwen3_asr"};
constexpr std::string_view kTtsTypes[] = {"kokoro", "pocket_tts", "soprano", "kitten_tts", "melotts", "outetts", "bark", "dia",
                                          "spark", "sesame", "csm", "chatterbox", "chatterbox_turbo", "qwen3_tts", "vibevoice",
                                          "voxcpm", "voxcpm2", "indextts", "zonos2", "zonos3", "maya2", "voxtral_tts",
                                          "speecht5", "vits"};

template <std::size_t N>
bool in(std::string_view v, const std::string_view (&set)[N]) noexcept { return std::ranges::find(set, v) != std::end(set); }
bool in_opt(const std::optional<std::string>& v, std::initializer_list<std::string_view> set) noexcept {
    return v && std::ranges::find(set, std::string_view(*v)) != set.end();
}
bool has(const std::vector<std::string>& v, std::string_view x) noexcept { return std::ranges::find(v, x) != v.end(); }

const textlib::Regex& rx(std::string_view pattern, unsigned flags = 0) {
    // One compiled program per pattern literal (all patterns are constants of this file).
    static std::mutex mu;
    static std::map<std::string, textlib::Regex, std::less<>> cache;
    std::lock_guard lock(mu);
    const std::string key = std::format("{}|{}", flags, pattern);
    auto it = cache.find(key);
    if (it == cache.end()) {
        auto r = textlib::Regex::compile(pattern, textlib::RegexOptions{.flags = flags});
        it = cache.emplace(key, std::move(*r)).first;   // constant patterns: compile cannot fail (tested)
    }
    return it->second;
}
std::optional<textlib::Match> rsearch(std::string_view pattern, std::string_view text, unsigned flags = 0) {
    auto m = rx(pattern, flags).search(text);
    if (!m) return std::nullopt;
    return *m;
}

constexpr std::string_view kQuantRe =
    R"([-._]((?:UD-)?(?:I?Q\d+(?:_[A-Z0-9]+)*|BF16|F16|F32|FP16|FP32|NVFP4|MXFP4))(?:[-._]\d{5}-of-\d{5})?\.gguf$)";
constexpr std::string_view kSplitRe = R"([-._](\d{5})-of-(\d{5})\.gguf$)";
constexpr std::string_view kMlxRe = R"((^|[-_/])mlx([-_/]|$))";
constexpr unsigned kIgnoreCase = 2;

std::string base_lower(std::string_view f) {
    const auto s = astrala::text::last_separator(f);
    return ascii_lower(s == std::string_view::npos ? f : f.substr(s + 1));
}

std::vector<std::string> lower_all(const std::vector<std::string>& v) {
    std::vector<std::string> out;
    for (const auto& s : v) out.push_back(ascii_lower(s));
    return out;
}

const Json& cfg_of(const RepoMeta& m) {
    static const Json empty = Json::object();
    return m.config != nullptr && m.config->is_object() ? *m.config : empty;
}

std::string json_str_lower(const Json& v) {   // str(config.get(k) or "").lower()
    if (!v.truthy()) return "";
    if (v.is_string()) return ascii_lower(v.str());
    return ascii_lower(v.dump());
}

Json classify_media(const std::string& task, const std::vector<std::string>& files, const RepoMeta& meta) {
    const auto tags = lower_all(meta.tags);
    std::vector<std::string> names;
    for (const auto& f : files) names.push_back(base_lower(f));
    Json out = Json::object({{"task", Json(task)}, {"vision", Json(false)}, {"audio", Json(false)}, {"embedding", Json(false)}});
    if (task == "image") {
        out.set("type", Json("unsupported"));
        out.set("reason", Json("Image-generation model (diffusers/FLUX layout). Local image generation is not installed here "
                               "(mflux would change pinned packages); use an OpenAI-compatible image endpoint instead."));
        return out;
    }
    if (task == "reranker") {
        out.set("type", Json("unsupported"));
        out.set("reason", Json("Reranker (cross-encoder). Recognised, but there is no built-in reranking engine yet."));
        return out;
    }
    const bool weights = std::ranges::any_of(names, [](const auto& n) { return n.ends_with(".safetensors") || n.ends_with(".npz"); });
    const std::string repo_low = ascii_lower(meta.repo);
    const bool mlx = has(tags, "mlx") || in_opt(meta.library, {"mlx", "mlx-audio"}) || cfg_of(meta).contains("quantization") ||
                     rsearch(kMlxRe, repo_low).has_value() || repo_low.starts_with("mlx-community/");
    const std::string what = task == "stt" ? "Speech-to-text" : "Text-to-speech";
    if (weights && mlx) {
        out.set("type", Json(task));
        out.set("reason", Json(std::format("{} model in MLX format: runs in-process with mlx-audio.", what)));
        return out;
    }
    out.set("type", Json("unsupported"));
    out.set("reason", Json(what + " model without MLX weights. Look for an mlx-community conversion, or use an OpenAI-compatible endpoint."));
    return out;
}

std::mutex g_classifiers_mu;
std::vector<Classifier>& classifiers() {   // guarded by g_classifiers_mu
    static std::vector<Classifier> v;
    return v;
}

Json classify_inner(const std::vector<std::string>& files, const RepoMeta& meta) {
    std::vector<Classifier> extra;
    {
        std::lock_guard lock(g_classifiers_mu);
        extra = classifiers();
    }
    for (const auto& fn : extra) {
        Json hit = fn(files, meta);
        if (hit.truthy()) return hit;
    }
    const bool any_gguf = std::ranges::any_of(files, [](const auto& f) { return ascii_lower(f).ends_with(".gguf"); });
    if (!any_gguf) {
        if (auto task = media_task(files, meta)) return classify_media(*task, files, meta);
    }
    const auto tags = lower_all(meta.tags);
    std::vector<std::string> names;
    for (const auto& f : files) names.push_back(base_lower(f));
    const Json& config = cfg_of(meta);
    if (any_gguf) {
        bool main = false, mmproj = false;
        for (const auto& f : files) {
            if (!ascii_lower(f).ends_with(".gguf")) continue;
            const auto role = gguf_role(f);
            main = main || role == "model";
            mmproj = mmproj || role == "mmproj";
        }
        if (!main)
            return Json::object({{"type", Json("unsupported")}, {"vision", Json(false)},
                                 {"reason", Json("Only auxiliary GGUF files (projector/draft), no model weights.")}});
        const bool emb = in_opt(meta.pipeline, {"feature-extraction", "sentence-similarity"}) ||
                         ascii_lower(meta.repo).find("embed") != std::string::npos;
        return Json::object({{"type", Json("gguf")}, {"vision", Json(mmproj)}, {"embedding", Json(emb)},
                             {"reason", Json("GGUF weights: runs on llama.cpp.")}});
    }
    const bool has_weights = std::ranges::any_of(names, [](const auto& n) { return n.ends_with(".safetensors"); });
    const std::string model_type = json_str_lower(config["model_type"]);
    const bool is_st = has(names, "modules.json") || meta.library == std::optional<std::string>("sentence-transformers") ||
                       has(tags, "sentence-transformers");
    const bool pipe_ok = !meta.pipeline || in_opt(meta.pipeline, {"feature-extraction", "sentence-similarity"});
    if (has_weights && (is_st || (in(model_type, kBertTypes) && pipe_ok && !config.contains("quantization")))) {
        const bool ok = in(model_type, kBuiltinEmbedTypes) || model_type.empty();
        return Json::object({{"type", Json("embedding")}, {"vision", Json(false)}, {"embedding", Json(true)},
                             {"reason", Json(ok ? std::string("Sentence-embedding model for knowledge bases.")
                                                : std::format("Embedding model of type '{}', which the built-in encoder does not "
                                                              "implement (BERT-family only).", model_type))}});
    }
    const bool is_mlx = config.contains("quantization") || has(tags, "mlx") || meta.library == std::optional<std::string>("mlx") ||
                        rsearch(kMlxRe, ascii_lower(meta.repo)).has_value();
    if (config["model_file"].truthy())
        return Json::object({{"type", Json("unsupported")}, {"vision", Json(false)},
                             {"reason", Json("This model needs custom code from its repository to run. Astrala never runs code "
                                             "that comes with a model.")}});
    if (has_weights && has(names, "config.json") && is_mlx) {
        const bool vision = config["vision_config"].truthy() || has(names, "preprocessor_config.json") ||
                            in_opt(meta.pipeline, {"image-text-to-text", "any-to-any"});
        return Json::object({{"type", Json("mlx")}, {"vision", Json(vision)},
                             {"reason", Json("MLX weights: runs in-process on Apple Silicon.")}});
    }
    if (has_weights || std::ranges::any_of(names, [](const auto& n) {
            return n.ends_with(".bin") || n.ends_with(".pt") || n.ends_with(".pth") || n.ends_with(".ckpt");
        }))
        return Json::object({{"type", Json("unsupported")}, {"vision", Json(false)},
                             {"reason", Json("PyTorch/Transformers weights. Look for an MLX or GGUF conversion of this model.")}});
    if (std::ranges::any_of(names, [](const auto& n) { return n.ends_with(".onnx"); }))
        return Json::object({{"type", Json("unsupported")}, {"vision", Json(false)}, {"reason", Json("ONNX weights are not supported.")}});
    return Json::object({{"type", Json("unsupported")}, {"vision", Json(false)}, {"reason", Json("No MLX or GGUF weights found in this repo.")}});
}

std::optional<Json> read_json_file(const stdfs::path& p) {
    auto text = fs::read_file(p, kMaxLibraryConfigBytes, true);
    if (!text) return std::nullopt;
    auto j = Json::parse(*text);
    if (!j) return std::nullopt;
    return std::move(*j);
}

}   // namespace

void register_classifier(Classifier classifier) {
    std::lock_guard lock(g_classifiers_mu);
    classifiers().push_back(std::move(classifier));
}

// A drafter that llama.cpp publishes next to a model (dflash-<model>.gguf, also DFlash 2; eagle3-; dspark-): it only
// predicts tokens for that model, and each kind needs its own spec-type.
bool is_companion_drafter(std::string_view filename) {
    const std::string base = base_lower(filename);
    return base.starts_with("dflash") || base.find("-dflash") != std::string::npos || base.starts_with("eagle3-") || base.starts_with("dspark-");
}

std::string gguf_role(std::string_view filename) {
    const std::string base = base_lower(filename);
    if (!base.ends_with(".gguf")) return "other";
    if (base.find("mmproj") != std::string::npos) return "mmproj";
    if (base.starts_with("mtp-") || base.starts_with("draft-") || base.find("-draft") != std::string::npos || is_companion_drafter(base)) return "draft";
    if (base.find("imatrix") != std::string::npos || base.starts_with("lora-") || base.starts_with("vocab-") ||
        base.find("-lora") != std::string::npos)
        return "other";
    return "model";
}

std::string gguf_quant(std::string_view filename) {
    if (auto m = rsearch(kQuantRe, filename, kIgnoreCase); m && m->group(1)) return text::to_upper_ascii(*m->group(1));
    return "GGUF";
}

std::string gguf_stem(std::string_view filename) {
    auto r = rx(kSplitRe, kIgnoreCase).sub(".gguf", filename);
    return r ? *r : std::string(filename);
}

std::optional<std::pair<int, int>> gguf_split(std::string_view filename) {
    auto m = rsearch(kSplitRe, filename, kIgnoreCase);
    if (!m || !m->group(1) || !m->group(2)) return std::nullopt;
    auto a = text::parse_int<int>(*m->group(1));
    auto b = text::parse_int<int>(*m->group(2));
    if (!a || !b) return std::nullopt;
    return std::pair{*a, *b};
}

std::optional<std::string> media_task(const std::vector<std::string>& files, const RepoMeta& meta) {
    const auto tags = lower_all(meta.tags);
    std::vector<std::string> names;
    std::set<std::string> dirs;
    for (const auto& f : files) {
        names.push_back(base_lower(f));
        if (const auto s = f.find('/'); s != std::string::npos) dirs.insert(ascii_lower(f.substr(0, s)));
    }
    const Json& config = cfg_of(meta);
    const std::string mtype = json_str_lower(config["model_type"]);
    std::string archs;
    if (const Json& a = config["architectures"]; a.truthy()) {
        if (a.is_array()) {
            for (std::size_t i = 0; i < a.size(); ++i) archs += (i ? " " : "") + (a[i].is_string() ? a[i].str() : a[i].dump());
        } else if (a.is_string()) {
            for (std::size_t i = 0; i < a.str().size(); ++i) archs += (i ? " " : "") + std::string(1, a.str()[i]);
        }
        archs = ascii_lower(archs);
    }
    const std::string repo_low = ascii_lower(meta.repo);
    const auto slash = repo_low.rfind('/');
    const std::string low = slash == std::string::npos ? repo_low : repo_low.substr(slash + 1);
    if (has(names, "model_index.json") || in_opt(meta.pipeline, {"text-to-image", "image-to-image"}) ||
        in_opt(meta.library, {"diffusers", "mflux"}) || (dirs.contains("transformer") && dirs.contains("vae")) ||
        has(tags, "text-to-image") || mtype.find("flux") != std::string::npos)
        return "image";
    if (in(mtype, kSttTypes) || archs.find("whisper") != std::string::npos || in_opt(meta.pipeline, {"automatic-speech-recognition"}) ||
        has(tags, "automatic-speech-recognition") || (config.contains("n_audio_ctx") && config.contains("n_text_ctx")))
        return "stt";
    const bool voice_weights = dirs.contains("voices") && std::ranges::any_of(names, [](const auto& n) {
        return n.ends_with(".safetensors") || n.ends_with(".pt") || n.ends_with(".bin");
    });
    if (in(mtype, kTtsTypes) || in_opt(meta.pipeline, {"text-to-speech", "text-to-audio"}) || has(tags, "text-to-speech") ||
        has(tags, "tts") || voice_weights || rsearch(R"((^|[-_])(kokoro|tts)([-_.]|$))", low))
        return "tts";
    if (in_opt(meta.pipeline, {"text-ranking"}) || has(tags, "reranker") || has(tags, "cross-encoder") ||
        rsearch("rerank|cross-encoder", repo_low) ||
        (archs.find("forsequenceclassification") != std::string::npos && rsearch("ms-marco|rerank|cross", repo_low)))
        return "reranker";
    return std::nullopt;
}

bool audio_input(const RepoMeta& meta) {
    const Json& config = cfg_of(meta);
    for (auto k : {"audio_config", "audio_token_id", "audio_token_index"}) {
        if (const Json* v = config.find(k); v != nullptr && !v->is_null()) return true;
    }
    return in_opt(meta.pipeline, {"audio-text-to-text"}) || has(lower_all(meta.tags), "audio-text-to-text");
}

Json classify(const std::vector<std::string>& files, const RepoMeta& meta) {
    Json out = classify_inner(files, meta);
    if (!out.contains("task")) {
        const bool emb = out["embedding"].truthy() || out["type"].string_or("") == "embedding";
        out.set("task", Json(emb ? "embedding" : "chat"));
    }
    if (!out.contains("audio")) out.set("audio", Json(out["task"].string_or("") == "chat" && audio_input(meta)));
    return out;
}

// ------------------------------------------------------------------ Library

Library::Library(LibraryPaths paths, std::shared_ptr<Presets> presets) : paths_(std::move(paths)), presets_(std::move(presets)) {}

stdfs::path Library::download_root() const {
    const std::string custom = paths_.download_dir ? paths_.download_dir() : std::string{};
    return custom.empty() ? paths_.hf_hub : expand_user(custom);
}

std::vector<stdfs::path> Library::roots() const {
    std::vector<stdfs::path> out{paths_.hf_hub};
    const auto dl = download_root();
    std::error_code e1, e2;
    const auto a = stdfs::weakly_canonical(dl, e1), b = stdfs::weakly_canonical(paths_.hf_hub, e2);
    if (a != b) out.push_back(dl);
    return out;
}

void Library::invalidate() noexcept {
    std::lock_guard lock(mu_);
    cache_.reset();
}

Json Library::scan(double max_age) {
    std::lock_guard lock(mu_);
    const double now = now_seconds();
    if (cache_ && now - cache_at_ < max_age) return *cache_;
    Json out = Json::array();
    for (const auto& root : roots()) {
        for (const auto& e : scan_root(root).items()) out.push_back(e);
    }
    for (const auto& e : scan_embeddings().items()) out.push_back(e);
    cache_at_ = now_seconds();
    cache_ = out;
    sync_presets(out);
    return out;
}

Json Library::scan_root(const stdfs::path& root) const {
    Json out = Json::array();
    std::error_code ec;
    if (!stdfs::exists(root, ec)) return out;
    auto info = netclient::HfCache(root).scan();
    if (!info) return out;
    const auto hub_real = stdfs::weakly_canonical(paths_.hf_hub, ec);
    const bool shared = stdfs::weakly_canonical(root, ec) == hub_real;
    for (const auto& repo : info->repos) {
        if (repo.type != netclient::RepoType::model || repo.revisions.empty()) continue;
        const netclient::CachedRevision* rev = &repo.revisions.front();
        for (const auto& r : repo.revisions) if (r.last_modified > rev->last_modified) rev = &r;
        std::map<std::string, const netclient::CachedFile*> files;
        for (const auto& f : rev->files) files[f.name] = &f;
        std::vector<std::string> names;
        for (const auto& [n, f] : files) names.push_back(n);
        std::optional<Json> config;
        if (auto it = files.find("config.json"); it != files.end()) config = read_json_file(it->second->file_path);
        RepoMeta meta;
        meta.config = config ? &*config : nullptr;
        meta.repo = repo.repo_id;
        const Json kind = classify(names, meta);
        const std::string type = kind["type"].str();
        const std::string task = kind["task"].str();
        const Json cfg = config && config->is_object() ? *config : Json::object();
        Json base = Json::object({{"repo", Json(repo.repo_id)}, {"root", Json(root.string())},
                                  {"snapshot", Json(rev->snapshot_path.string())}, {"revision", Json(rev->commit)},
                                  {"shared_cache", Json(shared)},
                                  {"partial_bytes", Json(static_cast<unsigned long long>(repo.incomplete_bytes))},
                                  {"modified", Json(rev->last_modified)}});
        std::uint64_t total = 0;
        for (const auto& f : rev->files) total += f.size_on_disk;
        auto with = [&](std::initializer_list<Json::Member> extra) {
            Json e = base;
            for (const auto& [k, v] : extra) e.set(k, v);
            return e;
        };
        std::vector<Json> added;
        if (type == "gguf") {
            std::vector<std::string> mmprojs, drafts;
            std::map<std::string, std::vector<std::string>> groups;
            for (const auto& n : names) {
                const auto role = gguf_role(n);
                if (role == "mmproj") mmprojs.push_back(n);
                else if (role == "draft") drafts.push_back(n);
                else if (role == "model") groups[gguf_stem(n)].push_back(n);
            }
            std::ranges::sort(mmprojs, [](const std::string& a, const std::string& b) {
                auto rank = [](const std::string& n) {
                    const auto l = ascii_lower(n);
                    return l.find("q8") != std::string::npos ? 0 : l.find("f16") != std::string::npos ? 1 : 2;
                };
                return std::pair(rank(a), a) < std::pair(rank(b), b);
            });
            for (auto& [stem, parts] : groups) {
                std::ranges::sort(parts);
                const std::string quant = gguf_quant(stem);
                const auto split = gguf_split(parts.front());
                const bool complete = !split || std::cmp_equal(parts.size(), split->second);
                std::optional<std::string> draft;
                const auto pick = [&](bool companion, bool same_quant) {
                    for (const auto& d : drafts)
                        if (!draft && is_companion_drafter(d) == companion && (!same_quant || ascii_lower(d).find(ascii_lower(quant)) != std::string::npos)) draft = d;
                };
                pick(false, true);
                pick(true, true);
                pick(true, false);   // such a drafter works with every quantisation of its model
                std::uint64_t size = 0;
                Json plist = Json::array();
                for (const auto& p : parts) {
                    size += files[p]->size_on_disk;
                    plist.push_back(Json(p));
                }
                added.push_back(with({{"type", Json("gguf")}, {"name", Json(std::format("{}:{}", repo.repo_id, quant))},
                                      {"quant", Json(quant)}, {"file", Json(parts.front())}, {"files", plist},
                                      {"path", Json(files[parts.front()]->file_path.string())},
                                      {"size", Json(static_cast<unsigned long long>(size))},
                                      {"mmproj", mmprojs.empty() ? Json() : Json(files[mmprojs.front()]->file_path.string())},
                                      {"draft", draft ? Json(files[*draft]->file_path.string()) : Json()},
                                      {"vision", Json(!mmprojs.empty())}, {"complete", Json(complete)},
                                      {"embedding", Json(kind["embedding"].truthy())}}));
            }
        } else if (type == "mlx") {
            std::vector<std::string> shards;
            for (const auto& n : names) if (rx(R"(model-\d{5}-of-(\d{5})\.safetensors$)").match(n).value_or(std::nullopt)) shards.push_back(n);
            bool complete = true;
            if (!shards.empty()) {
                // Python takes the "-of-" count of the first shard in its (unordered) file list.
                auto m = rsearch(R"(-of-(\d{5}))", shards.front());
                auto of = m && m->group(1) ? text::parse_int<int>(*m->group(1)) : Result<int>(0);
                complete = of && std::cmp_equal(shards.size(), *of);
            }
            const Json& q = cfg["quantization"];
            added.push_back(with({{"type", Json("mlx")}, {"name", Json(repo.repo_id)}, {"path", Json(rev->snapshot_path.string())},
                                  {"size", Json(static_cast<unsigned long long>(total))}, {"vision", kind["vision"]},
                                  {"bits", q.is_object() ? q["bits"] : Json()}, {"model_type", cfg["model_type"]},
                                  {"complete", Json(complete && repo.incomplete_bytes == 0)}}));
        } else if (type == "embedding") {
            added.push_back(with({{"type", Json("embedding")}, {"name", Json(repo.repo_id)},
                                  {"path", Json(rev->snapshot_path.string())}, {"size", Json(static_cast<unsigned long long>(total))},
                                  {"vision", Json(false)}, {"complete", Json(true)},
                                  {"builtin", Json(in(cfg.contains("model_type") ? (cfg["model_type"].is_string()
                                                                                       ? ascii_lower(cfg["model_type"].str())
                                                                                       : std::string("none"))
                                                                                 : std::string(),
                                                      kBuiltinEmbedTypes))}}));
        } else if (task != "chat" && task != "embedding") {
            Json e = with({{"type", Json(type)}, {"name", Json(repo.repo_id)}, {"path", Json(rev->snapshot_path.string())},
                           {"size", Json(static_cast<unsigned long long>(total))}, {"vision", Json(false)}, {"audio", Json(false)},
                           {"complete", Json(repo.incomplete_bytes == 0)}, {"model_type", cfg["model_type"]},
                           {"runnable", Json(type != "unsupported")}, {"reason", kind["reason"]}});
            if (task == "tts") {
                std::set<std::string> voices;
                for (const auto& n : names) {
                    if (!rx(R"((voices|embeddings)/[^/]+\.safetensors$)").match(n).value_or(std::nullopt)) continue;
                    std::string b = n.substr(n.rfind('/') + 1);
                    voices.insert(b.substr(0, b.rfind('.')));
                }
                Json v = Json::array();
                for (const auto& s : voices) v.push_back(Json(s));
                e.set("voices", v);
            }
            added.push_back(std::move(e));
        }
        for (auto& e : added) {
            e.set("task", kind["task"]);
            if (!e.contains("audio")) e.set("audio", Json(kind["audio"].truthy()));
            out.push_back(std::move(e));
        }
    }
    return out;
}

Json Library::scan_embeddings() const {
    Json out = Json::array();
    const auto base = embeddings_dir();
    std::error_code ec;
    if (!stdfs::exists(base, ec)) return out;
    std::vector<stdfs::path> dirs;
    for (stdfs::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) dirs.push_back(it->path());
    std::ranges::sort(dirs);
    for (const auto& d : dirs) {
        if (!stdfs::is_regular_file(d / "config.json", ec) || !stdfs::is_regular_file(d / "model.safetensors", ec)) continue;
        Json cfg = read_json_file(d / "config.json").value_or(Json::object());
        if (!cfg.is_object()) cfg = Json::object();
        std::uint64_t size = 0;
        for (stdfs::recursive_directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (it->is_regular_file(e2)) size += it->file_size(e2);
        }
        ec.clear();
        std::string name = d.filename().string();
        if (auto p = name.find("--"); p != std::string::npos) name.replace(p, 2, "/");
        const std::string mt = cfg.contains("model_type") ? (cfg["model_type"].is_string() ? ascii_lower(cfg["model_type"].str()) : "none") : "";
        out.push_back(Json::object({{"repo", Json(name)}, {"name", Json(name)}, {"type", Json("embedding")},
                                    {"path", Json(d.string())}, {"root", Json(base.string())}, {"shared_cache", Json(false)},
                                    {"local_dir", Json(true)}, {"complete", Json(true)},
                                    {"size", Json(static_cast<unsigned long long>(size))}, {"vision", Json(false)},
                                    {"task", Json("embedding")}, {"audio", Json(false)},
                                    {"builtin", Json(in(mt, kBuiltinEmbedTypes))}, {"dim", cfg["hidden_size"]}}));
    }
    return out;
}

void Library::sync_presets(const Json& models) {
    if (!presets_) return;
    std::set<std::string> known;
    for (const auto& s : presets_->llama_sections()) {
        const auto v = presets_->get(s);
        if (const auto* m = kv_find(v, "model")) known.insert(*m);
    }
    for (const auto& m : models.items()) {
        if (m["type"].str() != "gguf" || !m["complete"].truthy() || known.contains(m["path"].str()) || m["embedding"].truthy()) continue;
        if (presets_->has(m["name"].str())) continue;
        KeyValues values{{"model", m["path"].str()}};
        if (m["mmproj"].truthy()) values.emplace_back("mmproj", m["mmproj"].str());
        // Only an MTP head is switched on by itself; another drafter costs memory and is a choice (spec-type).
        if (m["draft"].truthy() && !is_companion_drafter(m["draft"].str()) && ascii_lower(stdfs::path(m["draft"].str()).filename().string()).find("mtp") != std::string::npos) {
            values.emplace_back("spec-type", "draft-mtp");
            values.emplace_back("spec-draft-model", m["draft"].str());
        }
        (void)presets_->ensure(m["name"].str(), values, "Added automatically when this model was found on disk.");
    }
}

std::optional<Json> Library::find(std::string_view type, std::string_view name) {
    for (const auto& m : scan().items())
        if (m["type"].str() == type && m["name"].str() == name) return m;
    return std::nullopt;
}

std::optional<std::string> Library::embedding_path(std::string_view repo) {
    for (const auto& m : scan().items())
        if (m["type"].str() == "embedding" && m["repo"].str() == repo) return m["path"].str();
    return std::nullopt;
}

Result<Json> Library::delete_model(std::string_view kind, std::string_view name) {
    auto m = find(kind, name);
    if (!m) return fail("not_found", std::format("No local {} model named {}", kind, name), 404);
    std::error_code ec;
    std::uint64_t freed = 0;
    if ((*m)["local_dir"].truthy()) {
        const auto target = stdfs::weakly_canonical(stdfs::path((*m)["path"].str()), ec);
        const auto base = stdfs::weakly_canonical(embeddings_dir(), ec);
        const auto rel = target.lexically_relative(base);
        if (ec || rel.empty() || rel == "." || *rel.begin() == "..")
            return fail("forbidden", "Refusing to delete outside the models folder.", 403);
        freed = static_cast<std::uint64_t>((*m)["size"].int_or(0));
#if ASTRALA_WINDOWS
        // Downloaded content: never through a junction (libc++ remove_all on Windows can follow one).
        if (auto r = fs::remove_tree(target); !r) return fail("io", r.error().message);
#else
        stdfs::remove_all(target, ec);
        if (ec) return fail("io", ec.message());
#endif
    } else {
        const stdfs::path root((*m)["root"].str());
        const std::string repo((*m)["repo"].str());
        const auto scan = netclient::HfCache(root).scan();
        const netclient::CachedRepo* cached = nullptr;
        if (scan) {
            for (const auto& r : scan->repos) if (r.repo_id == repo && r.type == netclient::RepoType::model) cached = &r;
        }
        if (cached == nullptr) return fail("not_found", repo, 404);
        bool others = false;
        if (kind == "gguf") {
            for (const auto& x : this->scan().items())
                if (x["type"].str() == "gguf" && x["repo"].str() == repo && x["root"].str() == root.string() && x["name"].str() != name) others = true;
        }
        auto folder = netclient::repo_folder_name(repo);
        if (!folder) return fail("not_found", repo, 404);
        const stdfs::path repo_dir = root / *folder;
        if (stdfs::is_symlink(repo_dir, ec))
            return fail("forbidden", "Refusing to delete outside the models folder.", 403);
        auto blob_of = [&](const stdfs::path& file) -> std::optional<stdfs::path> {
            auto b = stdfs::weakly_canonical(file, ec);
            const auto rel = b.lexically_relative(stdfs::weakly_canonical(repo_dir / "blobs", ec));
            if (ec || rel.empty() || *rel.begin() == ".." || rel == ".") return std::nullopt;
            return b;
        };
        if (kind == "gguf" && others) {
            std::set<std::string> wanted;
            for (const auto& f : (*m)["files"].items()) wanted.insert(std::string(f.str()));
            std::set<stdfs::path> drop_blobs, keep_blobs;
            std::vector<stdfs::path> drop_files;
            for (const auto& rev : cached->revisions) {
                for (const auto& f : rev.files) {
                    const auto rel = f.file_path.lexically_relative(rev.snapshot_path).generic_string();
                    auto b = blob_of(f.file_path);
                    if (wanted.contains(rel)) {
                        drop_files.push_back(f.file_path);
                        if (b) drop_blobs.insert(*b);
                    } else if (b) {
                        keep_blobs.insert(*b);
                    }
                }
            }
            for (const auto& f : drop_files) stdfs::remove(f, ec);
            for (const auto& b : drop_blobs) {
                if (keep_blobs.contains(b)) continue;
                const auto sz = stdfs::file_size(b, ec);
                if (!ec) freed += sz;
                stdfs::remove(b, ec);
            }
        } else {
            std::set<stdfs::path> blobs;
            for (const auto& rev : cached->revisions)
                for (const auto& f : rev.files) if (auto b = blob_of(f.file_path)) blobs.insert(*b);
            for (const auto& b : blobs) {
                const auto sz = stdfs::file_size(b, ec);
                if (!ec) freed += sz;
            }
#if ASTRALA_WINDOWS
            if (auto r = fs::remove_tree(repo_dir); !r) return fail("io", r.error().message);   // never through a junction
#else
            stdfs::remove_all(repo_dir, ec);   // every revision gone: the whole cached repo (with .incomplete files)
            if (ec) return fail("io", ec.message());
#endif
        }
    }
    if (kind == "gguf") {
        for (const auto& section : presets_->llama_sections()) {
            const KeyValues values = presets_->get(section);
            const std::string* model = kv_find(values, "model");
            if (model != nullptr && *model == (*m)["path"].str()) (void)presets_->remove(section);
        }
    } else if (kind == "mlx") {
        (void)presets_->remove(std::format("mlx:{}", name));
    }
    invalidate();
    return Json::object({{"freed", Json(static_cast<unsigned long long>(freed))}});
}

}   // namespace astrala::feat_localmodels
