// Model files are data, never code (port of astrala/modelsafety.py, the checks the server uses; the in-process
// pickle guard stays in the Python helpers, WP-25). Safetensors and GGUF only; pickle formats and code files are
// never downloaded or loaded; a configuration asking for custom code is refused. Errors carry code "unsafe" and
// status 422 (UnsafeModel.status) with Python's message text.
#pragma once

#include <array>
#include <cstddef>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_localmodels {

inline constexpr std::string_view kSafeWeights[] = {".safetensors", ".gguf"};
inline constexpr std::string_view kPickleExt[] = {".ckpt", ".pt", ".pth", ".pt2", ".pkl", ".pickle", ".joblib", ".bin",
                                                  ".npy", ".h5", ".hdf5", ".keras", ".pb", ".tflite", ".mar", ".dill",
                                                  ".cloudpickle"};
inline constexpr std::string_view kCodeExt[] = {".py", ".pyc", ".pyo", ".pyd", ".so", ".dylib", ".dll", ".sh", ".bat",
                                                ".ps1", ".js", ".mjs", ".wasm", ".exe", ".jar", ".ipynb"};
inline constexpr std::string_view kRemoteCodeKeys[] = {"auto_map", "model_file", "custom_pipelines", "custom_pipeline",
                                                       "trust_remote_code"};
inline constexpr std::string_view kConfigFiles[] = {"config.json", "tokenizer_config.json", "preprocessor_config.json",
                                                    "processor_config.json", "generation_config.json", "model_index.json",
                                                    "video_preprocessor_config.json"};
inline constexpr std::uintmax_t kMaxConfigBytes = 4'000'000;   // MAX_CONFIG_BYTES
inline constexpr std::size_t kMaxScanFiles = 20'000;           // MAX_SCAN_FILES
inline constexpr int kUnsafeStatus = 422;

enum class FileKind { weights, pickle, code, other };

// kind_of: by the last path part, case-insensitive suffix match (weights first, then pickle, then code).
[[nodiscard]] FileKind kind_of(std::string_view name) noexcept;
[[nodiscard]] std::string_view kind_name(FileKind kind) noexcept;   // "weights" | "pickle" | "code" | "other"
// downloadable: never pickle or code files.
[[nodiscard]] bool downloadable(std::string_view name) noexcept;

// The result of a scan (scan_names / scan_dir): lists in input order.
struct ScanReport {
    std::vector<std::string> weights, pickle, code, remote_code;
    bool ok = true;
    [[nodiscard]] Json to_json() const;   // {"weights", "pickle", "code", "remote_code", "ok"}
};

// scan_names: classify names; `configs` maps a config file's relative name to its parsed JSON (remote-code keys).
[[nodiscard]] ScanReport scan_names(const std::vector<std::string>& names,
                                    const std::vector<std::pair<std::string, Json>>& configs = {});

// content_is_pickle: the first 8 bytes start with a pickle protocol 2-5 opcode or a zip signature. False when the
// file cannot be read (as Python).
[[nodiscard]] bool content_is_pickle(const std::filesystem::path& path) noexcept;

// whisper.cpp models: "ggml-<name>.bin" files (ggerganov/whisper.cpp) are GGML data, not pickle. Such a name counts as
// weights only when the file starts with the GGML magic (bytes "lmgg", uint32 0x67676d6c little-endian).
inline constexpr std::string_view kWhisperGgmlPrefix = "ggml-";
inline constexpr std::array<unsigned char, 4> kGgmlMagic = {0x6c, 0x6d, 0x67, 0x67};
[[nodiscard]] bool whisper_ggml_name(std::string_view name) noexcept;
// The first four bytes are the GGML magic. False when the file cannot be read.
[[nodiscard]] bool content_is_ggml(const std::filesystem::path& path) noexcept;
// The weights file's content matches its name: GGML magic for a whisper ggml-*.bin, no pickle / zip otherwise.
[[nodiscard]] bool weights_content_ok(const std::filesystem::path& path) noexcept;

// scan_dir: walks the folder (hidden folders too, symlinked files followed, a symlinked directory refused unless it
// points inside the folder), fails closed on oversized / unparsable config files and on too many files.
[[nodiscard]] Result<ScanReport> scan_dir(const std::filesystem::path& root);

// explain: the refusal text for a report (Python's wording).
[[nodiscard]] std::string explain(const ScanReport& report, std::string_view what = "This model");

// require_safe_dir: ok (the scan) or an "unsafe" error. A file path is checked with require_safe_file.
// `strict` is ignored and kept for source compatibility: every check is strict (no lenient MLX mode any more).
[[nodiscard]] Result<ScanReport> require_safe_dir(const std::filesystem::path& path, std::string_view what = "This model",
                                                  bool strict = true);
// require_safe_file: a single weights file must be safetensors / GGUF by name and not pickle by content.
[[nodiscard]] Status require_safe_file(const std::filesystem::path& path, std::string_view what = "This file");

}   // namespace astrala::feat_localmodels
