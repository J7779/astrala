// Running the macOS command-line tools the packager needs (codesign, hdiutil, ditto, swiftc, sips, iconutil,
// install_name_tool, spctl) with an argument vector, a fixed small environment and a timeout; and the bounded
// recursive file copy of tools/build_macapp.py copytree().
#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::buildtools {

struct RunOutput {
    int code = -1;              // exit status, or 128 + signal
    std::string output;         // stdout and stderr merged (head and tail kept when long)
};

// Runs argv (argv[0] absolute) with PATH=/usr/bin:/bin:/usr/sbin:/sbin, HOME, TMPDIR and LANG only. Error "io" when it
// cannot start, "timeout" when it runs too long. A non-zero exit is NOT an error here.
[[nodiscard]] Result<RunOutput> run_tool(const std::vector<std::string>& argv,
                                         std::chrono::milliseconds timeout = std::chrono::minutes(10),
                                         const std::filesystem::path& cwd = {},
                                         const std::vector<std::pair<std::string, std::string>>& extra_env = {});
// run_tool and require exit status 0; the error message names the command and carries the output's tail.
[[nodiscard]] Result<std::string> run_ok(const std::vector<std::string>& argv,
                                         std::chrono::milliseconds timeout = std::chrono::minutes(10),
                                         const std::filesystem::path& cwd = {});

inline constexpr std::size_t kMaxCopyEntries = 2'000'000;

// Copies the tree `src` to `dst` (created). Symbolic links are copied as links; a link that points outside `src`
// (absolute, or escaping with "..") is an error. `skip(name, is_dir)` true leaves an entry (and a folder's contents)
// out; every skipped path relative to src is appended to `skipped`.
[[nodiscard]] Status copy_tree(const std::filesystem::path& src, const std::filesystem::path& dst,
                               const std::function<bool(std::string_view name, bool is_dir)>& skip,
                               std::vector<std::string>* skipped = nullptr);
// Total size in bytes of a file or a tree (links not followed).
[[nodiscard]] std::uint64_t tree_size(const std::filesystem::path& p) noexcept;
// "12 B", "3.4 KB", "1.2 GB" as build_macapp.py human().
[[nodiscard]] std::string human_size(std::uint64_t n);

}   // namespace astrala::buildtools
