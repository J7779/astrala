// Shared helpers of the NP-07 tool tests: run a built tool, scratch folders inside and outside the repository.
#pragma once

#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include "astrala/base/fs.hpp"

// A test that is inherently macOS-only (Mach-O binaries made by Apple's linker, codesign, hdiutil, the .app bundle
// layout): on other systems it prints a visible SKIP line and returns without checking anything.
#if ASTRALA_MACOS
#define ASTRALA_MACOS_ONLY(why) ((void)0)
#else
#include <cstdio>
#define ASTRALA_MACOS_ONLY(why)                                                                  \
    do {                                                                                         \
        std::fprintf(stderr, "SKIP %s (macOS only: %s)\n", __func__, why);                       \
        return;                                                                                  \
    } while (false)
#endif
#include "run.hpp"

namespace astrala::buildtools::test_support {

namespace stdfs = std::filesystem;

inline stdfs::path repo() { return stdfs::weakly_canonical(ASTRALA_REPO_ROOT); }
inline stdfs::path tool(std::string_view name) {
#if ASTRALA_WINDOWS
    return stdfs::path(ASTRALA_TOOLS_BIN) / (std::string(name) + ".exe");
#else
    return stdfs::path(ASTRALA_TOOLS_BIN) / name;
#endif
}

// A fresh folder two levels deep under .test-data/np07/<build>/ (inside the repository).
inline stdfs::path scratch(std::string_view name) {
    const stdfs::path p = stdfs::path(ASTRALA_TOOLS_SCRATCH) / std::format("{}-{}", name, ::getpid());
    std::error_code ec;
    stdfs::remove_all(p, ec);
    stdfs::create_directories(p, ec);
    return p;
}

// A fresh folder OUTSIDE the repository (the per-user temporary folder), removed by the destructor.
class OutsideDir {
public:
    explicit OutsideDir(std::string_view name) {
#if ASTRALA_WINDOWS
        const stdfs::path base = stdfs::temp_directory_path();
#else
        const char* t = std::getenv("TMPDIR");
        const stdfs::path base = t != nullptr && t[0] == '/' ? t : "/tmp";
#endif
        path_ = base / std::format("astrala-np07-{}-{}", name, ::getpid());
        std::error_code ec;
        stdfs::remove_all(path_, ec);
        stdfs::create_directories(path_, ec);
    }
    OutsideDir(const OutsideDir&) = delete;
    OutsideDir& operator=(const OutsideDir&) = delete;
    ~OutsideDir() {
        std::error_code ec;
        stdfs::remove_all(path_, ec);
    }
    [[nodiscard]] const stdfs::path& path() const noexcept { return path_; }

private:
    stdfs::path path_;
};

inline RunOutput run(const std::vector<std::string>& argv, std::chrono::milliseconds timeout = std::chrono::minutes(5),
                     const std::vector<std::pair<std::string, std::string>>& env = {}) {
    auto r = run_tool(argv, timeout, {}, env);
    if (!r) return RunOutput{-1, r.error().message};
    return *r;
}

inline std::string read(const stdfs::path& p) {
    auto r = fs::read_file(p, 512 * 1024 * 1024);
    return r ? *r : std::string();
}

inline bool write_text(const stdfs::path& p, std::string_view text) {
    std::error_code ec;
    stdfs::create_directories(p.parent_path(), ec);
    return fs::write_file_atomic(p, text).has_value();
}

inline bool contains(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }

}   // namespace astrala::buildtools::test_support
