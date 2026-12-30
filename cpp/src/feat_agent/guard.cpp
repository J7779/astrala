// Path guards. Matches astrala/tools.py (inside_any, _resolve) and astrala/features/codeenv.py (SYSTEM, HOME_DENY,
// deny_list, is_root, refusal) as they stand after security round 6 (AG-2, AG-6).
#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <system_error>

#include "astrala/base/text.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "internal.hpp"

namespace astrala::feat_agent {
namespace fs = std::filesystem;

namespace {

#if ASTRALA_WINDOWS
// Windows: the system folders (from the environment, so another system drive is covered too) and, below the user's
// profile, the key folders shared with POSIX plus where Windows keeps saved credentials and DPAPI master keys.
// Paths are compared case-insensitively ('/' and '\' alike: fs::path normalises both to '\' on Windows).
constexpr std::string_view kSystemEnv[] = {"SystemRoot", "windir", "ProgramFiles", "ProgramFiles(x86)", "ProgramW6432",
                                           "ProgramData"};
constexpr std::string_view kHomeDeny[] = {".ssh", ".gnupg", ".aws", ".kube", ".docker", ".password-store",
                                          "AppData/Roaming/Microsoft/Credentials", "AppData/Local/Microsoft/Credentials",
                                          "AppData/Roaming/Microsoft/Protect", "AppData/Roaming/Microsoft/Crypto",
                                          "AppData/Roaming/gnupg", "NTUSER.DAT"};
constexpr char kSep = '\\';
using FileId = std::pair<std::uint64_t, std::uint64_t>;   // volume serial, file index (what st_dev, st_ino are)

std::optional<FileId> ident(const fs::path& p, int* err) {
    // No access rights needed for the identity; FILE_FLAG_BACKUP_SEMANTICS opens folders too. Links are followed, as
    // stat(2) follows them.
    HANDLE h = ::CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        if (err != nullptr) *err = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? ENOENT
                                   : e == ERROR_DIRECTORY                                  ? ENOTDIR
                                                                                           : EACCES;
        return std::nullopt;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = ::GetFileInformationByHandle(h, &info) != FALSE;
    ::CloseHandle(h);
    if (!ok) {
        if (err != nullptr) *err = EACCES;
        return std::nullopt;
    }
    return FileId{info.dwVolumeSerialNumber, (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
}

std::string home() {
    const char* h = std::getenv("USERPROFILE");
    return h != nullptr ? std::string(h) : std::string();
}

// Path.resolve() (non-strict): existing prefix canonical, the rest appended lexically. A root ("C:\") keeps its
// separator.
std::optional<fs::path> resolve_soft(const fs::path& p) {
    std::error_code ec;
    fs::path abs = p.is_absolute() ? p : fs::absolute(p, ec);
    if (ec) return std::nullopt;
    fs::path out = fs::weakly_canonical(abs, ec);
    if (ec) return std::nullopt;
    out.make_preferred();
    const std::size_t keep = out.root_path().string().size();
    std::string s = out.string();
    while (s.size() > std::max<std::size_t>(keep, 1) && (s.back() == '\\' || s.back() == '/')) s.pop_back();
    return fs::path(s);
}
#else
constexpr std::string_view kSystem[] = {"/etc", "/private/etc", "/System", "/bin", "/sbin", "/usr", "/dev", "/proc",
                                        "/sys", "/boot", "/root", "/var/root", "/private/var/root", "/var/db",
                                        "/private/var/db", "/Library/Keychains", "/cores"};
constexpr std::string_view kHomeDeny[] = {".ssh", ".gnupg", ".aws", ".kube", ".docker", ".password-store",
                                          "Library/Keychains"};
constexpr char kSep = '/';
using FileId = std::pair<dev_t, ino_t>;

std::optional<FileId> ident(const fs::path& p, int* err) {
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0) {
        if (err != nullptr) *err = errno;
        return std::nullopt;
    }
    return std::pair{st.st_dev, st.st_ino};
}

std::string home() {
    const char* h = std::getenv("HOME");
    return h != nullptr ? std::string(h) : std::string();
}

// Path.resolve() (non-strict): existing prefix canonical, the rest appended lexically.
std::optional<fs::path> resolve_soft(const fs::path& p) {
    std::error_code ec;
    fs::path abs = p.is_absolute() ? p : fs::absolute(p, ec);
    if (ec) return std::nullopt;
    fs::path out = fs::weakly_canonical(abs, ec);
    if (ec) return std::nullopt;
    std::string s = out.string();
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return fs::path(s);
}
#endif
constexpr std::size_t kMaxRefusalPath = 1024;

// A lower-cased spelling that is a root ("/"; Windows "c:\" or a share root): everything is inside it.
bool spelled_root(const std::string& s) {
#if ASTRALA_WINDOWS
    const fs::path p(s);
    return p.has_root_path() && p.relative_path().empty();
#else
    return s == "/";
#endif
}

}   // namespace

std::string expand_user(std::string_view path) {
    if (path == "~") return home().empty() ? std::string(path) : home();
#if ASTRALA_WINDOWS
    if (path.starts_with("~/") || path.starts_with("~\\")) {
#else
    if (path.starts_with("~/")) {
#endif
        const std::string h = home();
        if (h.empty()) return std::string(path);
        return h + std::string(path.substr(1));
    }
#if ASTRALA_WINDOWS
    // File names are UTF-16 there: no file has a name that is not valid UTF-8, and fs::path throws on one.
    return text::repair_utf8(path);
#else
    return std::string(path);
#endif
}

fs::path resolve_path(std::string_view path, std::string_view cwd) {
    fs::path p(expand_user(path.empty() ? std::string_view(".") : path));
    if (!p.is_absolute()) p = fs::path(cwd) / p;
    auto r = resolve_soft(p);
    return r ? *r : p.lexically_normal();
}

bool inside_any(const fs::path& p, const std::vector<fs::path>& folders) {
    auto rp = resolve_soft(fs::path(expand_user(p.string())));
    if (!rp) return true;   // fails closed
    std::set<FileId> ids;
    std::vector<std::string> spelled;
    for (const auto& f : folders) {
        auto fr = resolve_soft(fs::path(expand_user(f.string())));
        const fs::path use = fr ? *fr : f;
        std::string low = text::to_lower_ascii(use.string());
#if ASTRALA_WINDOWS
        const std::size_t keep = std::max<std::size_t>(use.root_path().string().size(), 1);
        while (low.size() > keep && (low.back() == '\\' || low.back() == '/')) low.pop_back();
#else
        while (low.size() > 1 && low.back() == '/') low.pop_back();
#endif
        spelled.push_back(low.empty() ? "/" : low);
        if (auto i = ident(use, nullptr)) ids.insert(*i);
    }
    const std::string low = text::to_lower_ascii(rp->string());
    for (const auto& s : spelled) {   // cheap first pass by spelling (covers protected folders that do not exist)
        if (low == s || low.starts_with(spelled_root(s) ? s : s + kSep)) return true;
    }
    if (ids.empty()) return false;
    for (fs::path q = *rp;; q = q.parent_path()) {
        int err = 0;
        auto i = ident(q, &err);
        if (i) {
            if (ids.contains(*i)) return true;
        } else if (err != ENOENT && err != ENOTDIR) {
            return true;   // an ancestor that cannot be judged: inside
        }
        if (q == q.parent_path() || q.empty()) break;
    }
    return false;
}

std::vector<fs::path> deny_list(const fs::path& data_dir) {
    std::vector<fs::path> out;
    auto add = [&](const fs::path& p) {
        auto r = resolve_soft(p);
        if (!r) return;
        for (const auto& e : out) {
            if (e == *r) return;
        }
        out.push_back(*r);
    };
#if ASTRALA_WINDOWS
    for (auto name : kSystemEnv) {
        const char* v = std::getenv(std::string(name).c_str());   // NOLINT(concurrency-mt-unsafe): read-only
        if (v != nullptr && *v != '\0' && fs::path(v).is_absolute()) add(fs::path(v));
    }
    if (const char* d = std::getenv("SystemDrive"); d != nullptr && *d != '\0') {   // NOLINT(concurrency-mt-unsafe)
        add(fs::path(std::string(d) + "\\System Volume Information"));
        add(fs::path(std::string(d) + "\\$Recycle.Bin"));
    }
#else
    for (auto s : kSystem) add(fs::path(s));
#endif
    const std::string h = home();
    if (!h.empty()) {
        for (auto s : kHomeDeny) add(fs::path(h) / s);
    }
    add(data_dir);
    return out;
}

bool is_root(const fs::path& p) {
    auto a = ident(p, nullptr);
#if ASTRALA_WINDOWS
    // Every drive (and share) has its own root: the root of p's own volume.
    const fs::path root = p.root_path();
    if (root.empty()) return true;
    auto b = ident(root, nullptr);
    if (!a || !b) return true;
    return *a == *b || p == root;
#else
    auto b = ident(fs::path("/"), nullptr);
    if (!a || !b) return true;
    return *a == *b || p == fs::path("/");
#endif
}

std::optional<std::string> folder_refusal(std::string_view path, const fs::path& data_dir) {
    if (detail::py_strip(path).empty() || path.find('\0') != std::string_view::npos ||
        detail::cp_len(path) > kMaxRefusalPath)
        return "Give a folder path.";
    const fs::path raw(expand_user(detail::py_strip(path)));
    if (!raw.is_absolute()) return "Give an absolute folder path (starting with / or ~).";
    auto p = resolve_soft(raw);
    if (!p) return "That folder cannot be checked, so it is not used.";
    if (inside_any(*p, deny_list(data_dir)))
        return "That folder is protected (keys, system files or Astrala's own data) and cannot be used.";
    std::error_code ec;
    if (fs::exists(*p, ec) && is_root(*p)) return "The file-system root cannot be a working folder.";
    if (ec) return "That folder cannot be checked, so it is not used.";
    return std::nullopt;
}

}   // namespace astrala::feat_agent
