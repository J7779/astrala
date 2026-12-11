// Where Astrala keeps its data, its models and its engines. Every place in the core that needs the data folder, the
// model cache or an engine program goes through these functions: no PATH lookup for engines, and the user's
// ~/.cache/huggingface is read only by the explicit one-time import at the end of this header.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::platform {

// ---- the shared contract (.scratch/NOPY.md point 5) ----

// $ASTRALA_DATA when set and non-empty (a leading "~/" is expanded, relative paths are made absolute), else
// ~/Library/Application Support/Astrala on macOS; elsewhere $XDG_DATA_HOME/Astrala (when absolute), else
// ~/.local/share/Astrala. Lexically normal and absolute; nothing is created.
[[nodiscard]] std::filesystem::path data_dir();

// data_dir()/models. Model downloads use the Hugging Face hub layout under models_dir()/hub.
[[nodiscard]] std::filesystem::path models_dir();

// models_dir()/hub (models--<org>--<name>/{blobs,snapshots,refs}): the only Hugging Face cache the core uses.
[[nodiscard]] std::filesystem::path hf_hub_dir();

// The engine program: llama.cpp, whisper.cpp, stable-diffusion.cpp and acestep.cpp compiled into one executable
// (cpp/src/engine), run as `astrala-engine <tool> [args...]`.
inline constexpr std::string_view kEngineProgram = "astrala-engine";

// Off macOS: the marker file in the bin/ folder of an unpacked Astrala package (next to astrala-server and
// astrala-engine). Its presence makes that folder the only engine location, as an app bundle does on macOS.
inline constexpr std::string_view kPackageMarker = ".astrala-package";

// The tools astrala-engine runs (the upstream program names; same options and output as the upstream programs).
inline constexpr std::string_view kEngineTools[] = {"llama-server", "llama-bench",  "llama-fit-params", "whisper-cli",
                                                    "whisper-server", "sd-cli",     "sd-server",    "ace-lm",
                                                    "ace-synth",    "ace-server",   "ace-understand"};

// True when `tool` is one of kEngineTools.
[[nodiscard]] bool engine_tool_known(std::string_view tool) noexcept;

// The command that runs engine tool `tool`: {"/abs/path/astrala-engine", tool}, or nullopt when `tool` is unknown or no
// acceptable astrala-engine exists. Callers append the tool's arguments. Where it looks (engine_candidates_for):
//   - inside an app bundle (the running executable is in X.app/Contents/MacOS): ONLY X.app/Contents/MacOS/astrala-engine,
//     where astrala-pack puts it next to astrala-server. $ASTRALA_ENGINES_DIR, the data folder and repository paths
//     are ignored: a signed app runs only its own bundled engine.
//   - off macOS, the same for an unpacked package: when the running executable's folder holds a regular file named
//     .astrala-package (kPackageMarker), ONLY <that folder>/astrala-engine;
//   - otherwise, when $ASTRALA_ENGINES_DIR is set (tests): ONLY $ASTRALA_ENGINES_DIR/astrala-engine, no fallback, so a
//     test never runs a real engine by accident;
//   - otherwise (development builds), first acceptable file wins:
//       1. <repo>/cpp/<build>/bin/astrala-engine     (the build folder the running executable lies in; <repo> = the
//                                                     nearest ancestor of the executable that holds cpp/CMakeLists.txt)
//       2. <repo>/engines/build/bin/astrala-engine   (installed there by engines/build.sh)
// Nothing in the data folder is ever looked at (the engine ships with the app version; no in-app engine installs).
// Accepted only if the file is a regular file (not a symlink), executable by this user, owned by this user or root
// and not group/world writable, and every directory from the search root down to the file is a real directory (no
// symlink below the root; the root itself is resolved) owned by this user or root and not group/world writable.
// $PATH is never consulted.
[[nodiscard]] std::optional<std::vector<std::string>> engine_command(std::string_view tool);

// The astrala-engine file engine_command() uses (same search and checks), or nullopt.
[[nodiscard]] std::optional<std::filesystem::path> engine_program();

// ---- helpers (also used by tests) ----

// True for 1..64 characters of [A-Za-z0-9._+-], not starting with '.' or '-'.
[[nodiscard]] bool valid_program_name(std::string_view program) noexcept;

// One place engine_program() looks: `file` must lie below `root`; root and everything below it are checked.
struct EngineCandidate {
    std::filesystem::path root;
    std::filesystem::path file;
};

// The places engine_program() looks for the running executable, in order (places need not exist).
[[nodiscard]] std::vector<EngineCandidate> engine_candidates();

// The places looked at when the running executable is `exe` (resolved path; nullopt = unknown): the rules of
// engine_command(). Exposed so tests can check the app-bundle rule without running inside a bundle.
[[nodiscard]] std::vector<EngineCandidate> engine_candidates_for(const std::optional<std::filesystem::path>& exe);

// The first candidate that passes the checks, or nullopt.
[[nodiscard]] std::optional<std::filesystem::path> first_acceptable(std::span<const EngineCandidate> candidates);

// Why `file` under `root` is not an acceptable engine program ("" when it is acceptable).
[[nodiscard]] std::string engine_file_problem(const std::filesystem::path& root, const std::filesystem::path& file);

// The running executable (resolved), or nullopt.
[[nodiscard]] std::optional<std::filesystem::path> current_executable();

// Values for HF_HOME / HF_HUB_CACHE / LLAMA_CACHE when a child process needs one: always under models_dir().
[[nodiscard]] std::string child_hf_home();        // models_dir()
[[nodiscard]] std::string child_hf_hub_cache();   // hf_hub_dir()
[[nodiscard]] std::string child_llama_cache();    // models_dir()/llama.cpp

// ---- one-time import of an existing Hugging Face cache ----

inline constexpr std::size_t kImportMaxFilesPerRepo = 100'000;   // snapshot entries looked at per repository
inline constexpr std::size_t kImportConfigMax = 1024 * 1024;     // config.json bytes read when checking for MLX

// One repository folder of a Hugging Face hub cache that Astrala can use.
struct ImportCandidate {
    std::string folder;               // "models--org--name"
    std::string repo_id;              // "org/name"
    std::string kind;                 // "gguf" (llama.cpp), "sdcpp", "whisper", "acestep"
    std::uintmax_t bytes = 0;         // size of the regular files under blobs/ (symlinks not followed)
    bool already_present = false;     // the same folder exists in the destination; the import leaves it alone
};

struct ImportOutcome {
    std::string folder;
    bool moved = false;
    std::string method;   // "rename", or "copy" (copy + verify + delete across volumes)
    std::string error;    // empty on success
};

struct ImportOptions {
    std::vector<std::string> only;   // folder names or repo ids; empty = every candidate
    bool force_copy = false;         // tests: take the cross-volume path even on one volume
};

// The user's own Hugging Face hub cache: $HF_HUB_CACHE, else $HF_HOME/hub, else ~/.cache/huggingface/hub.
// Only the import reads it.
[[nodiscard]] std::filesystem::path legacy_hf_hub_dir();

// Repositories in `source_hub` Astrala can use: GGUF repos (llama.cpp), stable-diffusion.cpp image/video weights
// (GGUF or single-file safetensors, not diffusers folders), whisper.cpp models (ggml-*.bin or GGUF), ACE-Step GGUF.
// MLX repositories (repo name containing "mlx" in any case, or a config.json with a "quantization" key or naming mlx)
// are never listed. Reads only, never follows a symlink out of the repository folder. A missing source is an empty
// list. `dest_hub` is only looked at to set already_present.
[[nodiscard]] Result<std::vector<ImportCandidate>> list_importable(const std::filesystem::path& source_hub,
                                                                   const std::filesystem::path& dest_hub);

// Moves the listed repositories from `source_hub` into `dest_hub` (created 0700 if missing): rename(2) on the same
// volume; across volumes a copy into dest_hub/.import-<folder>.partial (symlinks recreated as symlinks), a full
// verification (types, symlink targets, sizes and bytes), a rename into place, then deletion of the source. A folder
// already present in dest_hub is not touched. Runs only when called.
[[nodiscard]] Result<std::vector<ImportOutcome>> import_hf_cache(const std::filesystem::path& source_hub,
                                                                 const std::filesystem::path& dest_hub,
                                                                 const ImportOptions& options = {});

}   // namespace astrala::platform
