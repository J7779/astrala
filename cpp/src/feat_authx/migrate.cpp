// Port of astrala/migrate.py (Llama-app import) and astrala/datamigrate.py (Orrery 2.x data folder upgrade).
#include "migrate.hpp"

#if ASTRALA_WINDOWS
#include "private_file_windows.hpp"
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#endif
#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <format>
#include <map>
#include <set>
#include <system_error>

#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"

namespace astrala::feat_authx {

namespace stdfs = std::filesystem;

namespace {

bool py_space(char c) noexcept { return c == ' ' || (c >= '\t' && c <= '\r') || (c >= '\x1c' && c <= '\x1f'); }

std::string_view trim(std::string_view s) {
    while (!s.empty() && py_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && py_space(s.back())) s.remove_suffix(1);
    return s;
}

std::string_view lstrip(std::string_view s) {
    while (!s.empty() && py_space(s.front())) s.remove_prefix(1);
    return s;
}

// _SECTION_RE ^\s*\[(.+)\]\s*$ -> the name (group 1, greedy), or nullopt.
std::optional<std::string_view> section_of(std::string_view line) {
    std::string_view s = lstrip(line);
    while (!s.empty() && py_space(s.back())) s.remove_suffix(1);
    if (s.size() < 3 || s.front() != '[' || s.back() != ']') return std::nullopt;
    return s.substr(1, s.size() - 2);
}

bool key_char(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
}

// _KV_RE ^\s*([A-Za-z0-9_.\-]+)\s*=\s*(.*?)\s*$
std::optional<std::pair<std::string_view, std::string_view>> kv_of(std::string_view line) {
    std::string_view s = lstrip(line);
    std::size_t n = 0;
    while (n < s.size() && key_char(s[n])) ++n;
    if (n == 0) return std::nullopt;
    const std::string_view key = s.substr(0, n);
    std::string_view rest = lstrip(s.substr(n));
    if (rest.empty() || rest.front() != '=') return std::nullopt;
    return std::pair{key, trim(rest.substr(1))};
}

std::string expanduser(std::string_view p, std::string_view home) {
    if (p == "~") return std::string(home);
    if (p.starts_with("~/")) return std::string(home) + std::string(p.substr(1));
    return std::string(p);
}

// str(Path(p)): repeated slashes collapsed, "." parts and a trailing slash dropped (".." kept, as pathlib does).
std::string pathlib_str(std::string_view p) {
    if (p.empty()) return ".";
    const bool absolute = p.front() == '/';
    std::vector<std::string_view> parts;
    std::size_t i = 0;
    while (i <= p.size()) {
        const auto j = p.find('/', i);
        const std::string_view part = p.substr(i, j == std::string_view::npos ? std::string_view::npos : j - i);
        if (!part.empty() && part != ".") parts.push_back(part);
        if (j == std::string_view::npos) break;
        i = j + 1;
    }
    std::string out = absolute ? "/" : "";
    for (std::size_t k = 0; k < parts.size(); ++k) {
        if (k) out += "/";
        out += parts[k];
    }
    return out.empty() ? std::string(".") : out;
}

bool exists(const std::string& p) {
    std::error_code ec;
    return stdfs::exists(p, ec);
}
bool is_file(const std::string& p) {
    std::error_code ec;
    return stdfs::is_regular_file(p, ec);
}

const std::string* find_value(const ini::Pairs& pairs, std::string_view key) {
    for (const auto& [k, v] : pairs) {
        if (k == key) return &v;
    }
    return nullptr;
}

void set_value(ini::Pairs& pairs, const std::string& key, std::string value) {
    for (auto& [k, v] : pairs) {
        if (k == key) {
            v = std::move(value);
            return;
        }
    }
    pairs.emplace_back(key, std::move(value));
}

__attribute__((format(strftime, 1, 0))) std::string local_time(const char* fmt) {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#if ASTRALA_WINDOWS
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::array<char, 64> buf{};
    const std::size_t n = std::strftime(buf.data(), buf.size(), fmt, &tm);
    return std::string(buf.data(), n);
}

constexpr std::array<std::string_view, 4> kFileKeys{"lora", "lora-scaled", "control-vector", "control-vector-scaled"};

}   // namespace

// ================================================================================================ llama
namespace llama {

std::string app_ini(std::string_view home) { return std::string(home) + "/Library/Application Support/Llama/models.ini"; }
std::string user_ini(std::string_view home) { return std::string(home) + "/.config/llama/models.user.ini"; }
std::vector<std::string> old_roots(std::string_view home) {
    const std::string h(home);
    return {"/Applications/Llama.app", h + "/.llama-app", h + "/.config/llama", h + "/Library/Application Support/Llama"};
}

Sections read_ini_text(std::string_view text) {
    std::string normalized;
    normalized.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r') {   // read_text's universal newlines: "\r\n" and "\r" are "\n"
            normalized.push_back('\n');
            if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
            continue;
        }
        normalized.push_back(text[i]);
    }
    Sections out;
    std::optional<std::size_t> current;
    std::string_view rest = normalized;
    while (true) {
        const auto nl = rest.find('\n');
        const std::string_view line = rest.substr(0, nl);
        const std::string_view l = lstrip(line);
        if (!(l.starts_with(';') || l.starts_with('#'))) {
            if (auto name = section_of(line)) {
                const std::string n(trim(*name));
                auto it = std::ranges::find_if(out, [&](const auto& s) { return s.first == n; });
                if (it == out.end()) {
                    out.emplace_back(n, ini::Pairs{});
                    current = out.size() - 1;
                } else {
                    current = static_cast<std::size_t>(it - out.begin());
                }
            } else if (auto kv = kv_of(line); kv && current) {
                set_value(out[*current].second, std::string(kv->first), std::string(kv->second));
            }
        }
        if (nl == std::string_view::npos) break;
        rest = rest.substr(nl + 1);
    }
    return out;
}

Sections read_ini(std::string_view path) {
    auto text = fs::read_file(std::string(path), kMaxIniBytes);
    if (!text) return {};
    return read_ini_text(*text);
}

bool under_old_root(std::string_view path, std::string_view home) {
    const std::string rp = pathlib_str(expanduser(path, home));
    for (const auto& root : old_roots(home)) {
        if (rp.starts_with(root + "/") || rp == root) return true;
    }
    return false;
}

bool available(std::string_view home) { return is_file(app_ini(home)) || is_file(user_ini(home)); }

namespace {

// migrate._relocate: every file of 'path[:scale],...' under an old root is copied into data/lora and pointed there.
Result<std::string> relocate(std::string_view value, Json& copied, bool dry, const Locations& where) {
    std::string out;
    std::string_view rest = value;
    bool first = true;
    while (true) {
        const auto comma = rest.find(',');
        const std::string item(trim(rest.substr(0, comma)));
        std::string path = item, scale;
        if (!exists(expanduser(item, where.home)) && item.find(':') != std::string::npos) {
            const auto c = item.rfind(':');
            path = item.substr(0, c);
            scale = item.substr(c + 1);
        }
        const std::string src = pathlib_str(expanduser(path, where.home));
        if (under_old_root(path, where.home) && is_file(src)) {
            const std::string dst = pathlib_str(where.lora + "/" + stdfs::path(src).filename().string());
            if (!dry) {
                if (auto st = fs::create_directories(where.lora, 0755); !st) return std::unexpected(st.error());
                std::error_code ec;
                const bool same = exists(dst) && stdfs::file_size(dst, ec) == stdfs::file_size(src, ec) && !ec;
                if (!same) {
                    stdfs::copy_file(src, dst, stdfs::copy_options::overwrite_existing, ec);
                    if (ec) return fail("io", std::format("could not copy {}: {}", src, ec.message()));
                    stdfs::last_write_time(dst, stdfs::last_write_time(src, ec), ec);   // shutil.copy2 keeps the time
                }
            }
            copied.push_back(Json::array());
            copied.mutable_items()->back().push_back(Json(src));
            copied.mutable_items()->back().push_back(Json(dst));
            path = dst;
        }
        if (!first) out += ",";
        out += scale.empty() ? path : path + ":" + scale;
        first = false;
        if (comma == std::string_view::npos) break;
        rest = rest.substr(comma + 1);
    }
    return out;
}

}   // namespace

Result<Json> run(const Locations& where, const PresetSink& presets, bool dry) {
    if (!presets.has || !presets.ensure || !presets.update) return fail("unavailable", "No model presets store.");
    // read_ini catches OSError only: an ini file that is not UTF-8 raises UnicodeDecodeError out of migrate.run.
    for (const std::string& f : {app_ini(where.home), user_ini(where.home)}) {
        if (auto t = fs::read_file(f, kMaxIniBytes); t && !astrala::text::is_valid_utf8(*t))
            return fail("invalid", std::format("{} is not valid UTF-8.", stdfs::path(f).filename().string()));
    }
    const Sections app = read_ini(app_ini(where.home));
    const Sections user = read_ini(user_ini(where.home));
    Sections merged;
    for (const Sections* src : {&app, &user}) {   // user overrides win
        for (const auto& [section, values] : *src) {
            auto it = std::ranges::find_if(merged, [&](const auto& s) { return s.first == section; });
            if (it == merged.end()) {
                merged.emplace_back(section, ini::Pairs{});
                it = merged.end() - 1;
            }
            for (const auto& [k, v] : values) set_value(it->second, k, v);
        }
    }
    Json copied = Json::array();
    Json unresolved = Json::array();
    for (auto& [section, values] : merged) {
        for (auto& [key, value] : values) {
            if (std::ranges::find(kFileKeys, key) != kFileKeys.end()) {
                auto v = relocate(value, copied, dry, where);
                if (!v) return std::unexpected(v.error());
                value = std::move(*v);
            }
            std::string_view rest = value;
            while (true) {
                const auto comma = rest.find(',');
                std::string piece(rest.substr(0, comma));
                if (key.ends_with("-scaled") && piece.find(':') != std::string::npos) piece = piece.substr(0, piece.rfind(':'));
                if (piece.starts_with('/') || piece.starts_with('~') || stdfs::path(piece).is_absolute()) {
                    bool is_copy = false;
                    for (const Json& pair : copied.items()) is_copy = is_copy || pair[1].str() == piece;
                    if (under_old_root(piece, where.home)) {
                        unresolved.push_back(Json(std::format("[{}] {} still points into the old app: {}", section, key, piece)));
                    } else if (!exists(expanduser(piece, where.home)) && !is_copy) {
                        unresolved.push_back(Json(std::format("[{}] {}: file not found: {}", section, key, piece)));
                    }
                }
                if (comma == std::string_view::npos) break;
                rest = rest.substr(comma + 1);
            }
        }
    }
    Json sections = Json::object();
    for (const auto& [section, values] : merged) {
        Json v = Json::object();
        for (const auto& [k, val] : values) v.set(k, Json(val));
        sections.set(section, std::move(v));
    }
    Json overridden = Json::object();
    for (const auto& [section, values] : user) {
        auto a = std::ranges::find_if(app, [&](const auto& s) { return s.first == section; });
        if (a == app.end()) continue;
        std::set<std::string> both;
        for (const auto& [k, v] : values) {
            if (find_value(a->second, k)) both.insert(k);
        }
        Json list = Json::array();
        for (const auto& k : both) list.push_back(Json(k));
        overridden.set(section, std::move(list));
    }
    Json out = Json::object({{"sections", sections},
                             {"copied", copied},
                             {"unresolved", unresolved},
                             {"sources", Json::object({{"app", app.empty() ? Json() : Json(app_ini(where.home))},
                                                       {"user", user.empty() ? Json() : Json(user_ini(where.home))}})},
                             {"overridden", overridden}});
    Json added = Json::array(), updated = Json::array();
    if (dry) {
        for (const auto& [section, values] : merged) {
            if (!presets.has(section)) added.push_back(Json(section));
        }
        out.set("added", std::move(added));
        out.set("updated", std::move(updated));
        return out;
    }
    const std::string stamp = local_time("%Y-%m-%d");
    if (!presets.has("*")) {
        auto e = presets.ensure("*", {{"fit-target", "1024"}, {"spec-default", "1"}},
                                "Defaults for every llama.cpp model (the Llama app started its server with these).");
        if (!e) return std::unexpected(e.error());
    }
    for (const auto& [section, values] : merged) {
        if (section == "*") {
            if (auto st = presets.update("*", values); !st) return std::unexpected(st.error());
            continue;
        }
        auto made = presets.ensure(section, values,
                                   std::format("Imported from the Llama app on {} (app settings + your models.user.ini overrides).", stamp));
        if (!made) return std::unexpected(made.error());
        if (*made) {
            added.push_back(Json(section));
        } else {
            if (auto st = presets.update(section, values); !st) return std::unexpected(st.error());
            updated.push_back(Json(section));
        }
    }
    out.set("added", std::move(added));
    out.set("updated", std::move(updated));
    return out;
}

}   // namespace llama

// ================================================================================================ orrery
namespace orrery {

namespace {

constexpr std::size_t kMaxConfigBytes = 16 * 1024 * 1024;

// Python `\s` on str: ASCII whitespace plus the Unicode spaces (the text is valid UTF-8 here). The length of the
// whitespace character at `at`, 0 if none.
std::size_t py_unicode_space(std::string_view t, std::size_t at) noexcept {
    if (at >= t.size()) return 0;
    if (py_space(t[at])) return 1;
    const auto b = [&](std::size_t i) { return at + i < t.size() ? static_cast<unsigned char>(t[at + i]) : 0U; };
    if (b(0) == 0xc2 && (b(1) == 0x85 || b(1) == 0xa0)) return 2;
    if (b(0) == 0xe1 && b(1) == 0x9a && b(2) == 0x80) return 3;                                     // U+1680
    if (b(0) == 0xe2 && b(1) == 0x80 && ((b(2) >= 0x80 && b(2) <= 0x8a) || b(2) == 0xa8 || b(2) == 0xa9 || b(2) == 0xaf)) return 3;
    if (b(0) == 0xe2 && b(1) == 0x81 && b(2) == 0x9f) return 3;                                     // U+205F
    if (b(0) == 0xe3 && b(1) == 0x80 && b(2) == 0x80) return 3;                                     // U+3000
    return 0;
}

std::size_t skip_space(std::string_view t, std::size_t at) noexcept {
    while (const std::size_t n = py_unicode_space(t, at)) at += n;
    return at;
}

// _KEY_RE = ^(\s*)orrery-([A-Za-z0-9_.\-]+\s*=) with re.M, then .sub(r"\1astrala-\2"): `^` is the start or after a
// "\n", and both `\s*` may cross lines (a key whose "=" is on a later line is renamed too, as in Python).
std::string rename_keys(std::string_view text, bool* found = nullptr) {
    std::string out;
    out.reserve(text.size());
    std::size_t copied = 0;   // text[0, copied) is in `out`
    std::size_t p = 0;        // a candidate line start
    while (p <= text.size()) {
        const std::size_t j = skip_space(text, p);
        bool hit = false;
        std::size_t m = 0;
        if (text.substr(j).starts_with("orrery-")) {
            const std::size_t k = j + 7;
            std::size_t n = 0;
            while (k + n < text.size() && key_char(text[k + n])) ++n;
            m = skip_space(text, k + n);
            hit = n > 0 && m < text.size() && text[m] == '=';
        }
        std::size_t resume = p;
        if (hit) {
            out.append(text.substr(copied, j - copied));
            out += "astrala-";
            out.append(text.substr(j + 7, m + 1 - (j + 7)));
            copied = m + 1;
            resume = m + 1;
            if (found) *found = true;
        }
        const auto nl = text.find('\n', hit ? resume : p);
        if (nl == std::string_view::npos) break;
        p = nl + 1;
    }
    out.append(text.substr(copied));
    return out;
}

// pathlib.Path.read_text(encoding="utf-8"): strict UTF-8 (UnicodeDecodeError otherwise) and universal newlines
// ("\r\n" and "\r" read as "\n").
Result<std::string> read_text_py(const std::string& path, std::size_t cap) {
    auto raw = fs::read_file(path, cap);
    if (!raw) return std::unexpected(raw.error());
    if (!astrala::text::is_valid_utf8(*raw)) return fail("invalid", std::format("{} is not valid UTF-8.", stdfs::path(path).filename().string()));
    std::string out;
    out.reserve(raw->size());
    for (std::size_t i = 0; i < raw->size(); ++i) {
        const char c = (*raw)[i];
        if (c == '\r') {
            out += '\n';
            if (i + 1 < raw->size() && (*raw)[i + 1] == '\n') ++i;
        } else {
            out += c;
        }
    }
    return out;
}

std::string replace_all(std::string s, std::string_view what, std::string_view with) {
    for (std::size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + with.size())) s.replace(at, what.size(), with);
    return s;
}

void checkpoint(const std::string& path) {   // PRAGMA wal_checkpoint(TRUNCATE); errors ignored as Python does
    sqlite3* raw = nullptr;
    if (sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK) {
        (void)sqlite3_exec(raw, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);
    }
    sqlite3_close_v2(raw);
}

// ---- tar (POSIX ustar) through zlib's gzip writer
class GzFile {
public:
    explicit GzFile(const std::string& path) : f_(gzopen(path.c_str(), "wb6")) {}
    GzFile(const GzFile&) = delete;
    GzFile& operator=(const GzFile&) = delete;
    ~GzFile() { (void)close(); }
    [[nodiscard]] bool ok() const noexcept { return f_ != nullptr; }
    [[nodiscard]] bool write(std::string_view data) {
        while (!data.empty()) {
            const unsigned n = static_cast<unsigned>(std::min<std::size_t>(data.size(), 1U << 20));
            if (gzwrite(f_, data.data(), n) != static_cast<int>(n)) return false;
            data.remove_prefix(n);
        }
        return true;
    }
    [[nodiscard]] bool close() {
        if (f_ == nullptr) return true;
        const int rc = gzclose(f_);
        f_ = nullptr;
        return rc == Z_OK;
    }

private:
    gzFile f_;
};

void octal(std::array<char, 512>& h, std::size_t at, std::size_t width, std::uint64_t value) {
    const std::string s = std::format("{:0{}o}", value, width - 1);
    std::ranges::copy(s.substr(s.size() - (width - 1)), h.begin() + static_cast<std::ptrdiff_t>(at));
}

Result<std::string> ustar_header(std::string_view name, char type, std::uint64_t size, std::uint32_t mode, std::int64_t mtime) {
    std::array<char, 512> h{};
    std::string_view prefix, base = name;
    if (name.size() > 100) {   // split at a '/' so that prefix <= 155 and name <= 100
        const auto cut = name.rfind('/', 155);
        if (cut == std::string_view::npos || name.size() - cut - 1 > 100 || cut == 0) return fail("too_large", std::format("name too long for tar: {}", name));
        prefix = name.substr(0, cut);
        base = name.substr(cut + 1);
    }
    std::ranges::copy(base, h.begin());
    octal(h, 100, 8, mode);
    octal(h, 108, 8, 0);
    octal(h, 116, 8, 0);
    if (size > 077777777777ULL) return fail("too_large", "file too large for tar");
    octal(h, 124, 12, size);
    octal(h, 136, 12, static_cast<std::uint64_t>(std::max<std::int64_t>(mtime, 0)));
    std::ranges::fill_n(h.begin() + 148, 8, ' ');
    h[156] = type;
    std::ranges::copy(std::string_view("ustar\0" "00", 8), h.begin() + 257);
    std::ranges::copy(prefix, h.begin() + 345);
    unsigned sum = 0;
    for (char c : h) sum += static_cast<unsigned char>(c);
    const std::string cs = std::format("{:06o}", sum);
    std::ranges::copy(cs, h.begin() + 148);
    h[154] = '\0';
    h[155] = ' ';
    return std::string(h.data(), h.size());
}

#if ASTRALA_WINDOWS
// Windows: the entry itself through std::filesystem (a symlink or junction is skipped, as S_ISLNK). The mode written
// is what Python's os.lstat reports on Windows (tarfile takes st_mode & 0o7777): 0777 for a folder, 0666 for a file
// (0444 when read-only).
Status add_path(GzFile& gz, const stdfs::path& path, const std::string& arcname) {
    std::error_code ec;
    const auto st = stdfs::symlink_status(path, ec);
    if (ec || !stdfs::exists(st)) return {};   // vanished meanwhile: skipped
    const DWORD attrs = ::GetFileAttributesW(path.c_str());   // any reparse point: symlink, junction, mount point
    if (stdfs::is_symlink(st) || attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return {};
    const auto mtime = stdfs::last_write_time(path, ec);
    const std::int64_t secs = ec ? 0
                                 : std::chrono::floor<std::chrono::seconds>(
                                       std::chrono::file_clock::to_sys(mtime))
                                       .time_since_epoch()
                                       .count();
    const bool read_only = (st.permissions() & stdfs::perms::owner_write) == stdfs::perms::none;
    if (stdfs::is_directory(st)) {
        auto h = ustar_header(arcname + "/", '5', 0, 0777, secs);
        if (!h) return std::unexpected(h.error());
        if (!gz.write(*h)) return fail("io", "could not write the backup archive");
        std::vector<stdfs::path> children;
        for (const auto& e : stdfs::directory_iterator(path, ec)) children.push_back(e.path());
        std::ranges::sort(children);   // tarfile adds sorted(os.listdir)
        for (const auto& c : children) {
            if (auto s = add_path(gz, c, arcname + "/" + c.filename().string()); !s) return s;
        }
        return {};
    }
    if (!stdfs::is_regular_file(st)) return {};
    const auto size = stdfs::file_size(path, ec);
    if (ec) return {};
    auto data = fs::read_file(path, static_cast<std::size_t>(size) + 1);
    if (!data) return std::unexpected(data.error());
    auto h = ustar_header(arcname, '0', data->size(), read_only ? 0444 : 0666, secs);
    if (!h) return std::unexpected(h.error());
    const std::size_t pad = (512 - data->size() % 512) % 512;
    if (!gz.write(*h) || !gz.write(*data) || !gz.write(std::string(pad, '\0'))) return fail("io", "could not write the backup archive");
    return {};
}
#else
// Modification time in whole seconds (st_mtimespec on macOS, st_mtim elsewhere).
std::int64_t mtime_seconds(const struct stat& st) noexcept {
#if ASTRALA_MACOS
    return static_cast<std::int64_t>(st.st_mtimespec.tv_sec);
#else
    return static_cast<std::int64_t>(st.st_mtim.tv_sec);
#endif
}

Status add_path(GzFile& gz, const stdfs::path& path, const std::string& arcname) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) return {};   // vanished meanwhile: skipped
    if (S_ISLNK(st.st_mode)) return {};               // symbolic links are not followed or archived
    if (S_ISDIR(st.st_mode)) {
        auto h = ustar_header(arcname + "/", '5', 0, st.st_mode & 07777, mtime_seconds(st));
        if (!h) return std::unexpected(h.error());
        if (!gz.write(*h)) return fail("io", "could not write the backup archive");
        std::vector<stdfs::path> children;
        std::error_code ec;
        for (const auto& e : stdfs::directory_iterator(path, ec)) children.push_back(e.path());
        std::ranges::sort(children);   // tarfile adds sorted(os.listdir)
        for (const auto& c : children) {
            if (auto s = add_path(gz, c, arcname + "/" + c.filename().string()); !s) return s;
        }
        return {};
    }
    if (!S_ISREG(st.st_mode)) return {};
    auto data = fs::read_file(path, static_cast<std::size_t>(st.st_size) + 1);
    if (!data) return std::unexpected(data.error());
    auto h = ustar_header(arcname, '0', data->size(), st.st_mode & 07777, mtime_seconds(st));
    if (!h) return std::unexpected(h.error());
    const std::size_t pad = (512 - data->size() % 512) % 512;
    if (!gz.write(*h) || !gz.write(*data) || !gz.write(std::string(pad, '\0'))) return fail("io", "could not write the backup archive");
    return {};
}
#endif

}   // namespace

bool needs_migration(std::string_view data_dir) {
    const std::string data(data_dir);
    if (exists(data + "/orrery.db") && !exists(data + "/astrala.db")) return true;
    const std::string ini = data + "/models.ini";
    if (exists(ini)) {
        auto text = read_text_py(ini, kMaxIniBytes);   // Python: a decoding error propagates (see run)
        bool found = false;
        if (text) (void)rename_keys(*text, &found);
        return found;
    }
    return false;
}

Result<std::string> backup(std::string_view data_dir, std::string_view stamp, std::string_view label) {
    const std::string data(data_dir);
    const std::string dest_dir = data + "/backups";
    if (auto st = fs::create_directories(dest_dir, 0700); !st) return std::unexpected(st.error());
    std::string dest = std::format("{}/{}-{}.tgz", dest_dir, label, stamp);
    for (int n = 2; exists(dest); ++n) dest = std::format("{}/{}-{}-{}.tgz", dest_dir, label, stamp, n);
    for (const char* name : {"orrery.db", "astrala.db"}) {   // fold the WAL into the main file so the copy is complete
        if (exists(data + "/" + name)) checkpoint(data + "/" + name);
    }
    {
        // Created 0600 before anything is written into it (Python chmods afterwards).
#if ASTRALA_WINDOWS
        winpriv::Handle h(winpriv::open_private(stdfs::path(dest), winpriv::Open::kCreateNew));
        if (!h.valid()) return fail("io", std::format("could not create {}", dest));
#else
        const int fd = ::open(dest.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) return fail("io", std::format("could not create {}", dest));
        ::close(fd);
#endif
    }
    GzFile gz(dest);
    if (!gz.ok()) return fail("io", std::format("could not open {}", dest));
    for (const char* name : {"orrery.db", "orrery.db-wal", "astrala.db", "astrala.db-wal", "models.ini", "config.json", "agents", "kb", "chats"}) {
        const stdfs::path p = stdfs::path(data) / name;
        std::error_code ec;
        if (!stdfs::exists(stdfs::symlink_status(p, ec))) continue;
        if (auto s = add_path(gz, p, name); !s) return std::unexpected(s.error());
    }
    if (!gz.write(std::string(1024, '\0')) || !gz.close()) return fail("io", "could not write the backup archive");
    if (auto st = fs::set_mode(dest, 0600); !st) return std::unexpected(st.error());
    return dest;
}

Result<Json> run(std::string_view data_dir) {
    const std::string data(data_dir);
    std::error_code ec;
    if (stdfs::is_directory(data, ec) && exists(data + "/models.ini")) {
        // needs_migration's read_text raises UnicodeDecodeError (not OSError) before anything is changed
        if (auto t = read_text_py(data + "/models.ini", kMaxIniBytes); !t && t.error().code == "invalid") return std::unexpected(t.error());
    }
    if (!stdfs::is_directory(data, ec) || !needs_migration(data)) {
        return Json::object({{"migrated", Json(false)}, {"backup", Json()}, {"steps", Json::array()}});
    }
    auto saved = backup(data, local_time("%Y%m%d-%H%M%S"));
    if (!saved) return std::unexpected(saved.error());
    Json steps = Json::array();
    const std::string old_db = data + "/orrery.db", new_db = data + "/astrala.db";
    if (exists(old_db) && !exists(new_db)) {
        checkpoint(old_db);
        stdfs::rename(old_db, new_db, ec);
        if (ec) return fail("io", std::format("could not rename orrery.db: {}", ec.message()));
        for (const char* suffix : {"-wal", "-shm"}) stdfs::remove(old_db + suffix, ec);
        steps.push_back(Json("renamed orrery.db to astrala.db"));
    }
    const std::string ini = data + "/models.ini";
    if (exists(ini)) {
        auto text = read_text_py(ini, kMaxIniBytes);
        if (!text) return std::unexpected(text.error());
        std::string changed = rename_keys(*text);
        const auto cut = changed.find("\n[");   // only the leading comment block mentions the product
        std::string head = changed.substr(0, cut);
        const std::string rest = cut == std::string::npos ? std::string() : changed.substr(cut);
        head = replace_all(replace_all(head, "`orrery-`", "`astrala-`"), "Orrery", "Astrala");
        changed = head + rest;
        if (changed != *text) {
            if (auto st = fs::write_file_atomic(ini, changed, 0644); !st) return std::unexpected(st.error());
            steps.push_back(Json("renamed orrery-* keys in models.ini"));
        }
    }
    const std::string cfg_path = data + "/config.json";
    if (auto text = fs::read_file(cfg_path, kMaxConfigBytes)) {
        if (auto cfg = Json::parse(*text); cfg && cfg->is_object()) {
            if (Json* settings = cfg->find_mutable("settings"); settings != nullptr && settings->is_object()) {
                if ((*settings)["accent"].is_string() && (*settings)["accent"].str() == "orbit") settings->set("accent", Json("aurora"));
            }
            if (!cfg->contains("migrations")) cfg->set("migrations", Json::array());
            Json* migrations = cfg->find_mutable("migrations");
            Json record = Json::object({{"from", Json("orrery-2")}, {"at", Json(local_time("%Y-%m-%dT%H:%M:%S"))},
                                        {"backup", Json(stdfs::path(*saved).filename().string())}, {"steps", steps}});
            if (!migrations->is_array()) return fail("type", "config.json: migrations is not a list");   // Python: AttributeError
            migrations->push_back(std::move(record));
            PythonDumpOptions o;
            o.ensure_ascii = false;
            o.indent = 1;
            if (auto st = fs::write_file_atomic(cfg_path, python_json_dumps(*cfg, o), 0600); !st) return std::unexpected(st.error());
        }
    }
    return Json::object({{"migrated", Json(true)}, {"backup", Json(*saved)}, {"steps", steps}});
}

}   // namespace orrery

}   // namespace astrala::feat_authx
