// Port of astrala/modelsafety.py (kind_of, downloadable, scan_names, content_is_pickle, scan_dir, explain,
// require_safe_dir, require_safe_file) as it stands after security review round 6 (S5: fail closed).
#include "astrala/feat_localmodels/modelsafety.hpp"
#include "astrala/base/pathsep.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <format>
#include <span>
#include <system_error>

#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "util.hpp"

namespace astrala::feat_localmodels {
namespace fs = std::filesystem;

namespace {

#if ASTRALA_WINDOWS
// The first bytes of a file (links followed, as open(2)); -1 if it cannot be opened.
long long read_head(const fs::path& path, std::span<unsigned char> out) noexcept {
    HANDLE f = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return -1;
    std::size_t got = 0;
    while (got < out.size()) {
        DWORD n = 0;
        if (::ReadFile(f, out.data() + got, static_cast<DWORD>(out.size() - got), &n, nullptr) == FALSE || n == 0) break;
        got += n;
    }
    ::CloseHandle(f);
    return static_cast<long long>(got);
}
#endif

bool ends_with_any(std::string_view low, std::span<const std::string_view> suffixes) noexcept {
    return std::ranges::any_of(suffixes, [&](std::string_view s) { return low.ends_with(s); });
}

Error unsafe(std::string message) { return Error{"unsafe", std::move(message), kUnsafeStatus}; }

// Path(...).name of a folder given with or without a trailing slash.
std::string folder_name(const fs::path& p) {
    fs::path q = p;
    if (!q.has_filename() && q.has_parent_path()) q = q.parent_path();
    return q.filename().string();
}

std::string join_list(const std::vector<std::string>& items, std::size_t max) {
    std::string out;
    for (std::size_t i = 0; i < items.size() && i < max; ++i) {
        if (i) out += ", ";
        out += items[i];
    }
    return out;
}

bool inside(const fs::path& target, const fs::path& root) {
    auto t = target.begin();
    for (auto r = root.begin(); r != root.end(); ++r, ++t) {
        if (t == target.end() || *t != *r) return false;
    }
    return true;
}

}   // namespace

FileKind kind_of(std::string_view name) noexcept {
    const auto slash = astrala::text::last_separator(name);
    const std::string low = ascii_lower(slash == std::string_view::npos ? name : name.substr(slash + 1));
    if (ends_with_any(low, kSafeWeights)) return FileKind::weights;
    if (whisper_ggml_name(low)) return FileKind::weights;   // checked by content (GGML magic) wherever it is loaded
    if (ends_with_any(low, kPickleExt)) return FileKind::pickle;
    if (ends_with_any(low, kCodeExt)) return FileKind::code;
    return FileKind::other;
}

std::string_view kind_name(FileKind kind) noexcept {
    switch (kind) {
        case FileKind::weights: return "weights";
        case FileKind::pickle: return "pickle";
        case FileKind::code: return "code";
        case FileKind::other: break;
    }
    return "other";
}

bool downloadable(std::string_view name) noexcept {
    const auto k = kind_of(name);
    return k == FileKind::weights || k == FileKind::other;
}

Json ScanReport::to_json() const {
    auto arr = [](const std::vector<std::string>& v) {
        Json a = Json::array();
        for (const auto& s : v) a.push_back(Json(s));
        return a;
    };
    return Json::object({{"weights", arr(weights)}, {"pickle", arr(pickle)}, {"code", arr(code)},
                         {"remote_code", arr(remote_code)}, {"ok", Json(ok)}});
}

ScanReport scan_names(const std::vector<std::string>& names, const std::vector<std::pair<std::string, Json>>& configs) {
    ScanReport rep;
    for (const auto& n : names) {
        switch (kind_of(n)) {
            case FileKind::weights: rep.weights.push_back(n); break;
            case FileKind::pickle: rep.pickle.push_back(n); break;
            case FileKind::code: rep.code.push_back(n); break;
            case FileKind::other: break;
        }
    }
    for (const auto& [fname, cfg] : configs) {
        if (!cfg.is_object()) continue;
        for (auto key : kRemoteCodeKeys) {
            if (const Json* v = cfg.find(key); v != nullptr && v->truthy()) rep.remote_code.push_back(std::format("{}: {}", fname, key));
        }
    }
    rep.ok = rep.pickle.empty() && rep.code.empty() && rep.remote_code.empty();
    return rep;
}

bool content_is_pickle(const fs::path& path) noexcept {
#if ASTRALA_WINDOWS
    std::array<unsigned char, 8> head{};
    const long long r = read_head(path, head);
    if (r < 0) return false;
    const auto got = static_cast<std::size_t>(r);
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::array<unsigned char, 8> head{};
    std::size_t got = 0;
    while (got < head.size()) {
        const auto n = ::read(fd, head.data() + got, head.size() - got);
        if (n <= 0) break;
        got += static_cast<std::size_t>(n);
    }
    ::close(fd);
#endif
    if (got >= 2 && head[0] == 0x80 && head[1] >= 2 && head[1] <= 5) return true;
    if (got >= 4 && head[0] == 'P' && head[1] == 'K' &&
        ((head[2] == 3 && head[3] == 4) || (head[2] == 5 && head[3] == 6)))
        return true;
    return false;
}

Result<ScanReport> scan_dir(const fs::path& root_in) {
    const fs::path root = root_in;
    const std::string rname = folder_name(root);
    std::error_code ec;
    fs::path real_root = fs::weakly_canonical(root, ec);
    if (ec) real_root = root;
    std::vector<std::string> names;
    std::vector<std::pair<std::string, Json>> configs;
    std::vector<std::string> pickled;
    std::size_t n = 0;

    // Iterative top-down walk without following directory links (os.walk(followlinks=False)); entries sorted.
    std::vector<fs::path> stack{fs::path{}};
    while (!stack.empty()) {
        const fs::path rel_dir = stack.back();
        stack.pop_back();
        std::vector<fs::directory_entry> entries;
        for (fs::directory_iterator it(root / rel_dir, ec), end; !ec && it != end; it.increment(ec)) entries.push_back(*it);
        ec.clear();
        std::ranges::sort(entries, [](const auto& a, const auto& b) { return a.path().filename() < b.path().filename(); });
        std::vector<fs::path> subdirs;
        for (const auto& e : entries) {
            const fs::path rel = rel_dir / e.path().filename();
            const bool link = e.is_symlink(ec);
            ec.clear();
            const bool dir = e.is_directory(ec);   // follows links
            ec.clear();
            if (dir) {
                if (link) {
                    fs::path target = fs::weakly_canonical(e.path(), ec);
                    if (ec || !inside(target, real_root))
                        return std::unexpected(unsafe(std::format(
                            "{}: the folder links to a directory outside it ({}); it is not loaded.", rname, rel.string())));
                    ec.clear();
                    continue;   // inside the folder: its files are scanned anyway
                }
                subdirs.push_back(rel);
                continue;
            }
            if (++n > kMaxScanFiles)
                return std::unexpected(unsafe(std::format("{}: too many files to check ({}+).", rname, kMaxScanFiles)));
            const std::string rs = rel.generic_string();
            const std::string fname = e.path().filename().string();
            names.push_back(rs);
            if (kind_of(fname) == FileKind::weights && !weights_content_ok(e.path())) pickled.push_back(rs);
            const std::string low = ascii_lower(fname);
            if (std::ranges::find(kConfigFiles, std::string_view(low)) != std::end(kConfigFiles)) {
                const auto unreadable = [&] {
                    return std::unexpected(unsafe(std::format(
                        "{}: {} cannot be read as JSON, so it cannot be checked; the model is not loaded.", rname, rs)));
                };
#if ASTRALA_WINDOWS
                std::error_code sz_ec;
                const auto size = fs::file_size(e.path(), sz_ec);
                if (sz_ec) return unreadable();
                if (std::cmp_greater(size, kMaxConfigBytes))
#else
                struct stat st {};
                if (::stat(e.path().c_str(), &st) != 0) return unreadable();
                if (std::cmp_greater(st.st_size, kMaxConfigBytes))
#endif
                    return std::unexpected(unsafe(std::format("{}: {} is too large to check; the model is not loaded.", rname, rs)));
                auto text = read_file_limited(e.path(), kMaxConfigBytes);
                if (!text) return unreadable();
                std::string_view body = *text;
                if (body.starts_with("\xEF\xBB\xBF")) body.remove_prefix(3);   // utf-8-sig
                auto parsed = Json::parse(utf8_replace_invalid(body));
                if (!parsed) return unreadable();
                configs.emplace_back(rs, std::move(*parsed));
            }
        }
        for (auto it = subdirs.rbegin(); it != subdirs.rend(); ++it) stack.push_back(*it);
    }
    ScanReport rep = scan_names(names, configs);
    if (!pickled.empty()) {
        for (const auto& r : pickled) rep.pickle.push_back(r + " (pickle content)");
        rep.ok = false;
    }
    return rep;
}

std::string explain(const ScanReport& rep, std::string_view what) {
    std::vector<std::string> parts;
    auto listed = [](std::vector<std::string> v) {
        std::ranges::sort(v);
        return join_list(v, 4) + (v.size() > 4 ? " ..." : "");
    };
    if (!rep.pickle.empty()) parts.push_back("pickle files (" + listed(rep.pickle) + ")");
    if (!rep.code.empty()) parts.push_back("code files (" + listed(rep.code) + ")");
    if (!rep.remote_code.empty())
        parts.push_back("a configuration that asks for custom code (" + join_list(rep.remote_code, 3) + ")");
    std::string joined;
    for (std::size_t i = 0; i < parts.size(); ++i) joined += (i ? " and " : "") + parts[i];
    return std::format("{} is not loaded: its folder contains {}. Astrala only loads safetensors and GGUF weights and never "
                       "runs code that comes with a model. Use a safetensors or GGUF version of it.",
                       what, joined);
}

Result<ScanReport> require_safe_dir(const fs::path& path_in, std::string_view what, bool) {
    // No lenient mode any more: no pickle, no code files, no remote-code configuration, ever.
    const fs::path p = expand_user(path_in);
    std::error_code ec;
    if (fs::is_regular_file(p, ec)) {
        if (auto ok = require_safe_file(p, what); !ok) return std::unexpected(ok.error());
        return scan_names({p.filename().string()});
    }
    auto rep = scan_dir(p);
    if (!rep) return rep;
    const bool bad = !rep->ok;
    if (bad) return std::unexpected(unsafe(explain(*rep, what)));
    return rep;
}

Status require_safe_file(const fs::path& path, std::string_view what) {
    const std::string name = path.filename().string();
    if (kind_of(path.string()) != FileKind::weights)
        return std::unexpected(unsafe(std::format("{} is not loaded: {} is not a safetensors or GGUF file. Astrala only "
                                                  "loads safetensors and GGUF weights.", what, name)));
    if (!weights_content_ok(expand_user(path)))
        return std::unexpected(unsafe(std::format("{} is not loaded: {} holds pickle content under a safetensors or GGUF "
                                                  "name. Astrala only loads safetensors and GGUF weights.", what, name)));
    return {};
}

}   // namespace astrala::feat_localmodels

namespace astrala::feat_localmodels {

bool whisper_ggml_name(std::string_view name) noexcept {
    const auto slash = astrala::text::last_separator(name);
    const std::string low = ascii_lower(slash == std::string_view::npos ? name : name.substr(slash + 1));
    return low.size() > kWhisperGgmlPrefix.size() + 4 && low.starts_with(kWhisperGgmlPrefix) && low.ends_with(".bin") &&
           low.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_.") == std::string::npos;
}

bool content_is_ggml(const fs::path& path) noexcept {
#if ASTRALA_WINDOWS
    std::array<unsigned char, 4> head{};
    const long long r = read_head(path, head);
    if (r < 0) return false;
    const auto got = static_cast<std::size_t>(r);
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::array<unsigned char, 4> head{};
    std::size_t got = 0;
    while (got < head.size()) {
        const auto n = ::read(fd, head.data() + got, head.size() - got);
        if (n <= 0) break;
        got += static_cast<std::size_t>(n);
    }
    ::close(fd);
#endif
    return got == head.size() && std::ranges::equal(head, kGgmlMagic);
}

bool weights_content_ok(const fs::path& path) noexcept {
    if (whisper_ggml_name(path.filename().string())) return content_is_ggml(path);
    return !content_is_pickle(path);
}

}   // namespace astrala::feat_localmodels
