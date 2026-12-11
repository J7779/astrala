// Path confinement of astrala::fs, shared by every platform. Python references: astrala/engines.py (_safe_member,
// _safe_link: member names, "..", absolute and drive paths refused; resolved path must stay under the folder),
// astrala/media.py (_safe_user / id names), astrala/workspace.py (_inside_data: component-wise "inside").
#include <format>
#include <optional>

#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "fs_internal.hpp"

#if ASTRALA_WINDOWS
#include <windows.h>

#include <array>
#endif

namespace astrala::fs {

namespace detail {

std::string shown(std::string_view relative) { return text::clean_line(relative, 200); }

namespace {

char ascii_upper(char c) noexcept { return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c; }

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_upper(a[i]) != ascii_upper(b[i])) return false;
    }
    return true;
}

// A DOS device name: CON, PRN, AUX, NUL, COM0-9, LPT0-9 (also with the superscript digits 1-3), CONIN$, CONOUT$,
// alone or followed by an extension or spaces ("nul.txt", "CON  .log"): Windows opens the device, not a file.
bool is_device_name(std::string_view p) noexcept {
    std::string_view stem = p.substr(0, p.find('.'));
    while (!stem.empty() && stem.back() == ' ') stem.remove_suffix(1);
    for (const std::string_view d : {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"}) {
        if (iequals(stem, d)) return true;
    }
    if (stem.size() >= 4 && (iequals(stem.substr(0, 3), "COM") || iequals(stem.substr(0, 3), "LPT"))) {
        const std::string_view rest = stem.substr(3);
        if (rest.size() == 1 && rest[0] >= '0' && rest[0] <= '9') return true;
        if (rest == "\xC2\xB9" || rest == "\xC2\xB2" || rest == "\xC2\xB3") return true;
    }
    return false;
}

#if ASTRALA_WINDOWS
// The Windows-only rules of one path component (already known not to be "", "." or "..").
std::optional<Error> windows_component_error(std::string_view p, std::string_view relative) {
    for (const char c : p) {
        const auto u = static_cast<unsigned char>(c);
        if (c == ':') {
            return Error{"forbidden", std::format("drive or stream name in path: {}", shown(relative)), 403};
        }
        if (u < 0x20 || c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*') {
            return Error{"invalid", std::format("name not allowed on Windows: {}", shown(relative)), 400};
        }
    }
    if (p.back() == '.' || p.back() == ' ') {
        // Windows drops trailing dots and spaces: "a." is "a", "..." is the folder itself.
        return Error{"invalid", std::format("name ends with a dot or space: {}", shown(relative)), 400};
    }
    if (is_device_name(p)) return Error{"invalid", std::format("reserved device name: {}", shown(relative)), 400};
    return std::nullopt;
}
#endif

}   // namespace

Result<std::vector<std::string_view>> relative_parts(std::string_view relative) {
    if (relative.empty()) return fail("invalid", "empty path", 400);
    if (relative.size() > kMaxRelativePath) return fail("invalid", "path too long", 400);
    if (relative.find('\0') != std::string_view::npos) return fail("invalid", "path contains NUL", 400);
    if (relative[0] == '/' || relative[0] == '\\') return fail("forbidden", std::format("absolute path: {}", shown(relative)), 403);
    if (relative.size() >= 2 && relative[1] == ':' &&
        ((relative[0] >= 'A' && relative[0] <= 'Z') || (relative[0] >= 'a' && relative[0] <= 'z'))) {
        return fail("forbidden", std::format("absolute path: {}", shown(relative)), 403);
    }
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= relative.size(); ++i) {
        if (i == relative.size() || relative[i] == '/' || relative[i] == '\\') {
            const std::string_view p = relative.substr(start, i - start);
            if (p == "..") return fail("forbidden", std::format("path goes up: {}", shown(relative)), 403);
            if (!p.empty() && p != ".") {
#if ASTRALA_WINDOWS
                if (auto e = windows_component_error(p, relative)) return std::unexpected(std::move(*e));
#endif
                parts.push_back(p);
            }
            start = i + 1;
        }
    }
    return parts;
}

bool under(const stdfs::path& root, const stdfs::path& p) noexcept {
    auto r = root.begin();
    auto q = p.begin();
    for (; r != root.end(); ++r, ++q) {
        if (r->empty()) continue;   // a trailing separator yields an empty last element
        if (q == p.end() || *r != *q) return false;
    }
    return true;
}

}   // namespace detail

namespace {

// A link to resolve before going on: a symlink (POSIX); any reparse point (Windows: symlinks, junctions, mount
// points; std::filesystem::is_symlink reports only symlinks there).
bool is_link(const stdfs::path& p, const stdfs::file_status& st) noexcept {
#if ASTRALA_WINDOWS
    (void)st;
    const DWORD a = ::GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    (void)p;
    return stdfs::is_symlink(st);
#endif
}

}   // namespace

using detail::shown;

Result<stdfs::path> safe_join(const stdfs::path& root, std::string_view relative) {
    auto parts = detail::relative_parts(relative);
    if (!parts) return std::unexpected(parts.error());
    if (parts->empty()) return fail("invalid", "empty path", 400);
    std::error_code ec;
    const stdfs::path croot = stdfs::canonical(root, ec);
    if (ec) return fail("io", "root folder is not available");
    stdfs::path target = root;
    stdfs::path cur = croot;
    bool exists = true;
    for (const auto p : *parts) {
        target /= std::string(p);
        if (!exists) continue;
        cur /= std::string(p);
        const auto st = stdfs::symlink_status(cur, ec);
        if (ec || !stdfs::exists(st)) {
            exists = false;
            continue;
        }
        if (is_link(cur, st)) {
            // A dangling or looping symlink cannot be checked: weakly_canonical would keep it unresolved.
            (void)stdfs::status(cur, ec);
            if (ec) return fail("forbidden", std::format("path leaves the folder: {}", shown(relative)), 403);
            cur = stdfs::canonical(cur, ec);
            if (ec) return fail("forbidden", std::format("path leaves the folder: {}", shown(relative)), 403);
        }
    }
    const stdfs::path resolved = stdfs::weakly_canonical(target, ec);
    if (ec) return fail("io", std::format("cannot resolve {}", shown(relative)));
    if (!detail::under(croot, resolved)) return fail("forbidden", std::format("path leaves the folder: {}", shown(relative)), 403);
    return target;
}

bool is_within(const stdfs::path& root, const stdfs::path& path) noexcept {
    std::error_code ec;
    const stdfs::path croot = stdfs::weakly_canonical(root, ec);
    if (ec) return false;
    const stdfs::path cp = stdfs::weakly_canonical(path, ec);
    if (ec) return false;
    return detail::under(croot, cp);
}

bool is_safe_name(std::string_view name, std::size_t max_len) noexcept {
    if (name.empty() || name.size() > max_len || name == "." || name == "..") return false;
    for (const char c : name) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                        c == '.' || c == '-';
        if (!ok) return false;
    }
#if ASTRALA_WINDOWS
    // Ids become file names: Windows would open a device for "nul" or "con.txt" and drop a trailing dot.
    if (name.back() == '.' || detail::is_device_name(name)) return false;
#endif
    return true;
}

bool is_windows_file_name(std::string_view name) noexcept {
    if (name.empty() || name == "." || name == "..") return false;
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || c == ':' || c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*' || c == '/' || c == '\\') {
            return false;
        }
    }
    return name.back() != '.' && name.back() != ' ' && !detail::is_device_name(name);
}

}   // namespace astrala::fs
