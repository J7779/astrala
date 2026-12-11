// Bundle check of astrala-pack (build_macapp.py check_load_commands / scan, extended: no Python, hardening).
#include "bundle_check.hpp"

#if ASTRALA_WINDOWS
#include "private_file_windows.hpp"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <format>
#include <optional>
#include <cctype>

#include "keyfile.hpp"
#include "macho.hpp"

namespace astrala::buildtools {
namespace stdfs = std::filesystem;

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
    return out;
}

bool ends_with(std::string_view s, std::string_view suffix) { return s.size() >= suffix.size() && s.ends_with(suffix); }

// python, python3, python3.14, python2.7 ...
bool python_program_name(std::string_view n) {
    if (!n.starts_with("python")) return false;
    n.remove_prefix(6);
    if (n.empty()) return true;
    std::size_t i = 0;
    while (i < n.size() && (std::isdigit(static_cast<unsigned char>(n[i])) != 0 || n[i] == '.')) ++i;
    return i == n.size() || n.substr(i) == "w" || n.substr(i) == "-config";
}

std::optional<std::string> python_name(std::string_view name, bool is_dir) {
    const std::string n = lower(name);
    if (is_dir) {
        if (n == "__pycache__" || n == "site-packages" || n == "dist-packages" || n == "python.framework" ||
            ends_with(n, ".dist-info") || ends_with(n, ".egg-info")) {
            return std::format("Python folder {}", name);
        }
        if (python_program_name(n) || n.starts_with("libpython")) return std::format("Python folder {}", name);
        return std::nullopt;
    }
    for (std::string_view ext : {".py", ".pyc", ".pyo", ".pyd", ".pyw", ".pyi", ".pth", ".pyz", ".whl", ".egg"}) {
        if (ends_with(n, ext)) return std::format("Python file ({})", ext);
    }
    if (python_program_name(n)) return std::string("Python interpreter by name");
    if (n.starts_with("libpython")) return std::string("Python library by name");
    return std::nullopt;
}

// First line of a script naming python ("#!/usr/bin/env python3", "#!.../python3.14").
bool python_shebang(const stdfs::path& p) {
#if ASTRALA_WINDOWS
    winpriv::Handle h(winpriv::open_private(p, winpriv::Open::kRead));
    if (!h.valid()) return false;
    std::array<char, 256> head{};
    const std::int64_t n = winpriv::read_some(h.get(), head.data(), head.size());
#else
    const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    std::array<char, 256> head{};
    const ssize_t n = ::read(fd, head.data(), head.size());
    ::close(fd);
#endif
    if (n < 2 || head[0] != '#' || head[1] != '!') return false;
    std::string_view line(head.data(), static_cast<std::size_t>(n));
    line = line.substr(0, line.find('\n'));
    return lower(line).find("python") != std::string::npos;
}

struct Image {
    stdfs::path path;   // absolute
    std::string rel;
    macho::File file;
    bool executable = false;
};

bool system_path(std::string_view p) { return p.starts_with("/usr/lib/") || p.starts_with("/System/Library/"); }

// Resolves an @loader_path / @executable_path prefix against `loader_dir` / `exe_dir`; nullopt for other forms.
std::optional<stdfs::path> resolve_at(std::string_view p, const stdfs::path& loader_dir, const stdfs::path& exe_dir) {
    if (p.starts_with("@loader_path/")) return (loader_dir / p.substr(13)).lexically_normal();
    if (p == "@loader_path") return loader_dir;
    if (p.starts_with("@executable_path/")) return (exe_dir / p.substr(17)).lexically_normal();
    if (p == "@executable_path") return exe_dir;
    return std::nullopt;
}

bool exists_inside(const stdfs::path& root, const stdfs::path& p) {
    std::error_code ec;
    return inside_tree(root, p) && stdfs::exists(p, ec);
}

}   // namespace

std::vector<std::string> entitlement_keys(std::string_view xml) {
    std::vector<std::string> keys;
    std::size_t pos = 0;
    while ((pos = xml.find("<key>", pos)) != std::string_view::npos) {
        const auto end = xml.find("</key>", pos);
        if (end == std::string_view::npos) break;
        keys.emplace_back(xml.substr(pos + 5, end - pos - 5));
        pos = end + 6;
    }
    return keys;
}

Result<BundleReport> check_bundle(const stdfs::path& root_in, const BundleCheckOptions& options) {
    std::error_code ec;
    const stdfs::path root = stdfs::weakly_canonical(root_in, ec);
    if (ec || !stdfs::is_directory(root)) return fail("io", std::format("{} is not a folder", root_in.string()));
    BundleReport rep;
    std::vector<Image> images;
    std::size_t entries = 0;
    stdfs::recursive_directory_iterator it(root, stdfs::directory_options::none, ec), end;
    if (ec) return fail("io", std::format("cannot read {}: {}", root.string(), ec.message()));
    for (; it != end; it.increment(ec)) {
        if (ec) return fail("io", std::format("cannot read {}: {}", root.string(), ec.message()));
        if (++entries > kMaxBundleEntries) return fail("too_large", "too many entries");
        const stdfs::path p = it->path();
        const std::string rel = p.lexically_relative(root).string();
        const auto st = it->symlink_status(ec);
        const bool is_dir = stdfs::is_directory(st);
        if (auto py = python_name(p.filename().string(), is_dir)) rep.python.push_back({rel, *py});
        if (stdfs::is_symlink(st)) {
            const stdfs::path target = stdfs::read_symlink(p, ec);
            const stdfs::path joined = (stdfs::weakly_canonical(p.parent_path(), ec) / target).lexically_normal();
            if (target.is_absolute() || !inside_tree(root, joined)) {
                rep.hardening.push_back({rel, std::format("link points outside the bundle ({})", target.string())});
            }
            continue;
        }
        if ((static_cast<unsigned>(st.permissions()) & static_cast<unsigned>(stdfs::perms::others_write)) != 0) {
            rep.hardening.push_back({rel, "world-writable"});
        }
        if (is_dir || !stdfs::is_regular_file(st)) continue;
        ++rep.files;
        if (!macho::is_macho_file(p)) {
            if (python_shebang(p)) rep.python.push_back({rel, "script run by python (#! line)"});
            continue;
        }
        auto f = macho::parse_file(p);
        if (!f) {
            rep.hardening.push_back({rel, std::format("unreadable Mach-O: {}", f.error().message)});
            continue;
        }
        ++rep.machos;
        rep.macho_paths.push_back(rel);
        const bool exe = std::ranges::any_of(f->slices, [](const auto& s) { return s.filetype == macho::kFileExecute; });
        images.push_back({p, rel, std::move(*f), exe});
    }

    // Rpaths of every executable (a library's @rpath is searched in the rpaths of the program that loads it).
    std::vector<stdfs::path> exe_dirs;
    std::vector<stdfs::path> exe_rpath_dirs;
    for (const auto& im : images) {
        if (!im.executable) continue;
        exe_dirs.push_back(im.path.parent_path());
        if (const auto* s = im.file.arm64()) {
            for (const auto& r : s->rpaths) {
                if (auto d = resolve_at(r, im.path.parent_path(), im.path.parent_path())) exe_rpath_dirs.push_back(*d);
            }
        }
    }
    if (exe_dirs.empty()) exe_dirs.push_back(root / "Contents" / "MacOS");

    for (const auto& im : images) {
        auto add = [&](std::string problem) { rep.hardening.push_back({im.rel, std::move(problem)}); };
        const macho::Slice* arm = im.file.arm64();
        if (arm == nullptr) {
            add("no arm64 code");
            continue;
        }
        if (im.file.slices.size() > 1) add("contains code for other architectures than arm64 (thin it)");
        for (const auto& s : im.file.slices) {
            if (s.python_symbols) rep.python.push_back({im.rel, "contains the Python interpreter (Py_Initialize)"});
            for (const auto& d : s.dylibs) {
                const std::string l = lower(d.path);
                if (l.find("python.framework") != std::string::npos || l.find("libpython") != std::string::npos) {
                    rep.python.push_back({im.rel, std::format("links {}", d.path)});
                }
            }
        }
        const macho::Slice& s = *arm;
        rep.max_minos = std::max(rep.max_minos, s.minos);
        if (s.filetype == macho::kFileExecute && !s.pie()) add("executable is not position independent (no MH_PIE)");
        if ((s.flags & macho::kFlagAllowStackExecution) != 0) add("allows stack execution (MH_ALLOW_STACK_EXECUTION)");
        for (const auto& seg : s.segments) {
            const auto wx = macho::kProtWrite | macho::kProtExecute;
            if ((seg.initprot & wx) == wx || (seg.maxprot & wx) == wx) {
                add(std::format("segment {} is writable and executable", seg.name));
            }
        }
        if (s.dyld_environment) add("sets dyld environment variables (LC_DYLD_ENVIRONMENT)");
        if (s.has_symtab && !s.stack_protector) add("no stack-protector references (built without -fstack-protector?)");
        if (!s.has_symtab) add("no symbol table: stack protection cannot be checked");

        const stdfs::path dir = im.path.parent_path();
        std::vector<stdfs::path> own_rpath_dirs;
        for (const auto& r : s.rpaths) {
            auto d = resolve_at(r, dir, im.executable ? dir : exe_dirs.front());
            if (!d) {
                add(std::format("LC_RPATH {} is not relative to @loader_path or @executable_path", r));
                continue;
            }
            if (!inside_tree(root, *d)) add(std::format("LC_RPATH {} leaves the bundle", r));
            else own_rpath_dirs.push_back(*d);
        }
        if (s.id && !s.id->starts_with("@rpath/") && !s.id->starts_with("@loader_path/") &&
            !s.id->starts_with("@executable_path/") && !system_path(*s.id)) {
            add(std::format("install name {} is an absolute path outside the system", *s.id));
        }
        for (const auto& d : s.dylibs) {
            if (system_path(d.path)) continue;
            if (d.path.starts_with("@rpath/")) {
                const std::string leaf = d.path.substr(7);
                std::vector<stdfs::path> search = own_rpath_dirs;
                if (!im.executable) search.insert(search.end(), exe_rpath_dirs.begin(), exe_rpath_dirs.end());
                const bool found = std::ranges::any_of(search, [&](const stdfs::path& base) {
                    return exists_inside(root, (base / leaf).lexically_normal());
                });
                if (!found) add(std::format("{} does not resolve to a file inside the bundle", d.path));
                continue;
            }
            if (d.path.starts_with("@loader_path/") || d.path.starts_with("@executable_path/")) {
                bool found = false;
                for (const auto& ed : im.executable ? std::vector<stdfs::path>{dir} : exe_dirs) {
                    if (auto target = resolve_at(d.path, dir, ed); target && exists_inside(root, *target)) found = true;
                }
                if (!found) add(std::format("{} does not resolve to a file inside the bundle", d.path));
                continue;
            }
            add(std::format("links {} (outside the system and the bundle)", d.path));
        }
        if (options.require_signature) {
            if (!s.signature.present) {
                add("not signed");
            } else {
                if ((s.signature.cd_flags & macho::kCsRuntime) == 0) add("signed without the hardened runtime");
                if (options.require_adhoc && (s.signature.cd_flags & macho::kCsAdhoc) == 0) add("not an ad-hoc signature");
            }
        }
        if (!s.signature.entitlements.empty()) {
            std::vector<std::string> allowed;
            for (const auto& rule : options.entitlements) {
                if (rule.relative_path == im.rel) allowed = rule.allowed_keys;
            }
            for (const auto& k : entitlement_keys(s.signature.entitlements)) {
                if (std::ranges::find(allowed, k) == allowed.end()) add(std::format("entitlement {} is not allowed here", k));
            }
        }
    }
    return rep;
}

}   // namespace astrala::buildtools
