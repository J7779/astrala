// The check step of astrala-pack: fails a bundle that contains Python, or a Mach-O file that is not hardened.
// Also usable on any folder (the mounted disk image, a test tree).
//
// Python: any .py/.pyc/.pyo/.pyd/.pyw/.pyi/.pth/.pyz/.whl/.egg file, a __pycache__ / site-packages / dist-packages /
// Python.framework / *.dist-info / *.egg-info folder, a file named python, python3, python3.14 ... or libpython*,
// a script whose first line names python, a Mach-O that links Python.framework or libpython, or one that contains
// the interpreter's entry points (_Py_Initialize ...).
//
// Hardening, for every Mach-O slice: an arm64 slice and no other architecture; executables are PIE; no
// MH_ALLOW_STACK_EXECUTION; no segment both writable and executable (initial or maximum protection); stack-protector
// references; no LC_DYLD_ENVIRONMENT; every library path is a system path (/usr/lib/, /System/Library/) or an
// @rpath/@loader_path/@executable_path path that resolves to a file inside the bundle; every LC_RPATH is
// @loader_path/ or @executable_path/ relative and stays inside the bundle (an absolute or escaping rpath could be
// used to plant a library); a code signature with the hardened runtime (and ad hoc when asked); entitlements only
// as allowed per file. Links that point outside the bundle and world-writable files are refused too.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::buildtools {

struct EntitlementRule {
    std::string relative_path;              // from the checked root, e.g. "Contents/Helpers/astrala-engine"
    std::vector<std::string> allowed_keys;  // e.g. {"com.apple.security.cs.disable-library-validation"}
};

struct BundleCheckOptions {
    bool require_signature = true;          // LC_CODE_SIGNATURE with CS_RUNTIME on every Mach-O
    bool require_adhoc = true;              // and CS_ADHOC (this tool never signs with an identity)
    std::vector<EntitlementRule> entitlements;
};

struct BundleFinding {
    std::string path;                       // relative to the checked root
    std::string problem;
};

struct BundleReport {
    std::size_t files = 0, machos = 0;
    std::uint32_t max_minos = 0;            // highest LC_BUILD_VERSION minos of all Mach-O files
    std::vector<std::string> macho_paths;   // relative
    std::vector<BundleFinding> python, hardening;
    [[nodiscard]] bool ok() const noexcept { return python.empty() && hardening.empty(); }
};

inline constexpr std::size_t kMaxBundleEntries = 2'000'000;

// Walks `root` (links are not followed) and reports. Error only when the folder cannot be read.
[[nodiscard]] Result<BundleReport> check_bundle(const std::filesystem::path& root, const BundleCheckOptions& options);
// The keys of an entitlements XML plist (the <key> names at the top level of its dict).
[[nodiscard]] std::vector<std::string> entitlement_keys(std::string_view xml);

}   // namespace astrala::buildtools
