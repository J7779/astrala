// The configuration folder of every llama.cpp tool Astrala starts. Header only: feat_appmgmt uses it without linking
// feat_localmodels.
#pragma once

#include <filesystem>
#include <system_error>

#include "astrala/base/fs.hpp"
#include "astrala/proc/process.hpp"

namespace astrala::feat_localmodels {

// llama.cpp (b13805 and later) moves ~/.config/llama.cpp/config.ini to ~/.config/llama/ on every start, `--help` and
// `--version` included, and reads its settings from there. The tools get an empty folder of Astrala's own instead, so
// that the user's file is neither moved nor used. If the folder cannot be made, the tool finds nothing there either.
inline void isolate_llama_config(proc::Environment& env, const std::filesystem::path& runtime) {
    std::error_code ec;
    auto dir = std::filesystem::absolute(runtime / "engine-config", ec);
    if (ec) dir = runtime / "engine-config";
    (void)fs::create_directories(dir, 0700);
    env.set("XDG_CONFIG_HOME", dir.string());
#if ASTRALA_WINDOWS
    env.set("APPDATA", dir.string());   // where llama.cpp looks on Windows
#endif
}

}   // namespace astrala::feat_localmodels
