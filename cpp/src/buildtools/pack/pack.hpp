// astrala-pack: Astrala.app and Astrala-<version>.dmg for the C++ product, with no Python inside. Port of
// tools/build_macapp.py (both modes collapse into one: there is no Python server and no bundled Python any more).
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "bundle_check.hpp"

namespace astrala::buildtools::pack {

// Bundle layout (relative to Astrala.app).
inline constexpr std::string_view kServerRel = "Contents/MacOS/astrala-server";
inline constexpr std::string_view kAppExeRel = "Contents/MacOS/Astrala";
inline constexpr std::string_view kHelpersRel = "Contents/Helpers";            // helper executables (C++)
// The engine program astrala-engine (llama.cpp, whisper.cpp, stable-diffusion.cpp, acestep.cpp in one executable,
// cpp/src/engine): next to the server, where platform::engine_command() looks in the app bundle
// (cpp/include/astrala/platform/paths.hpp). Its pins and licences: kEngineLicensesRel.
inline constexpr std::string_view kEngineRel = "Contents/MacOS/astrala-engine";
inline constexpr std::string_view kEngineLicensesRel = "Contents/Resources/engine-licenses";
inline constexpr std::string_view kAppRootRel = "Contents/Resources/app";      // ASTRALA_ROOT
inline constexpr std::string_view kLibraryValidationKey = "com.apple.security.cs.disable-library-validation";
inline constexpr std::string_view kSwiftMinMacos = "14.0";

struct Options {
    std::filesystem::path repo;                       // source tree (defaults come from here)
    std::filesystem::path out;                        // results: <out>/Astrala.app, <out>/Astrala-<version>.dmg
    bool allow_dist = false;                          // <repo>/dist is refused unless this is set
    std::optional<std::string> version;               // default: astrala-server --version
    std::filesystem::path server;                     // REQUIRED: Release astrala-server
    std::optional<std::filesystem::path> helpers_dir; // optional: C++ helper executables (<build>/helpers)
    std::vector<std::filesystem::path> tools;         // optional: command-line programs copied to Contents/MacOS
                                                      // (astrala, astrala-mcp-stdio)
    std::optional<std::filesystem::path> engine;      // optional: astrala-engine (engines/build/bin/astrala-engine or
                                                      // <build>/bin/astrala-engine) -> kEngineRel
    std::filesystem::path static_dir, templates_dir, agent_templates_dir, macapp_dir, icon;
    std::vector<std::filesystem::path> extra_files;   // README.md, astrala.example.toml (copied when present)
    std::optional<std::filesystem::path> license_keys;// license_keys.json to embed
    bool license_required = false;
    std::optional<std::int64_t> license_released;     // default: build time when keys are given
    std::optional<std::string> update_url, update_public_key;
    std::vector<std::string> update_hosts;
    bool skip_dmg = false;
    std::function<void(std::string_view)> log;        // progress lines
};

// The default options for a source tree (everything optional left unset).
[[nodiscard]] Options defaults(const std::filesystem::path& repo);
// Builds the app (and the disk image unless skip_dmg). Returns the report (also written to <out>/pack-report.json).
// Error "refused" for bad inputs, "failed" when a step or the check fails.
[[nodiscard]] Result<Json> pack(const Options& options);
// The check of a built app with the entitlement rules of this packager.
[[nodiscard]] Result<BundleReport> check_app(const std::filesystem::path& app);
// Contents of the update_feed.json and license_keys.json the packager writes (validated). Exposed for tests.
[[nodiscard]] Result<std::string> update_feed_json(const Options& options);
[[nodiscard]] Result<std::string> license_keys_json(const Options& options, std::int64_t now);

}   // namespace astrala::buildtools::pack
