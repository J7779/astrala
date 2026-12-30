// Test helper: where the programs that some tests run are.
#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>

#include "astrala/proc/process.hpp"

namespace astrala::testing {

// The Git to test with: /usr/bin/git, on Windows the git.exe on the PATH.
inline std::string git_program() {
#if ASTRALA_WINDOWS
    const char* path = std::getenv("PATH");
    auto exe = proc::resolve_executable("git", proc::Lookup::path_lookup, path != nullptr ? path : "");
    return exe ? exe->string() : std::string("C:\\Program Files\\Git\\cmd\\git.exe");
#else
    return "/usr/bin/git";
#endif
}

// `json` with the program /usr/bin/true replaced by one that does as little on Windows.
inline std::string hook_json(std::string json) {
#if ASTRALA_WINDOWS
    const std::string from = "/usr/bin/true", to = "C:/Windows/System32/whoami.exe";
    for (auto at = json.find(from); at != std::string::npos; at = json.find(from, at + to.size())) json.replace(at, from.size(), to);
#endif
    return json;
}

// The name of the program `name` as a file of this system.
#if ASTRALA_WINDOWS
inline constexpr const char* kExe = ".exe";
#else
inline constexpr const char* kExe = "";
#endif

// Copies the program `from` to `to` (named without ".exe") and returns the copy. A Windows program finds its DLLs only
// in its own folder: they are copied along. Never an overwrite in place: macOS kills a program whose signed file was
// rewritten under the kernel's cached signature.
inline std::filesystem::path copy_program(const std::filesystem::path& from, std::filesystem::path to) {
    namespace stdfs = std::filesystem;
    to += kExe;
    stdfs::create_directories(to.parent_path());
    stdfs::remove(to);
    stdfs::copy_file(from, to);
#if ASTRALA_WINDOWS
    for (const auto& e : stdfs::directory_iterator(from.parent_path()))
        if (e.path().extension() == ".dll")
            stdfs::copy_file(e.path(), to.parent_path() / e.path().filename(), stdfs::copy_options::skip_existing);
#else
    stdfs::permissions(to, stdfs::perms::owner_all);
#endif
    return to;
}

// A folder of the system, and the root of the file system, written so that they fit into JSON text as they are.
#if ASTRALA_WINDOWS
inline constexpr const char* kSystemFolder = "C:/Windows";
inline constexpr const char* kRootFolder = "C:/";
#else
inline constexpr const char* kSystemFolder = "/etc";
inline constexpr const char* kRootFolder = "/";
#endif

}   // namespace astrala::testing
