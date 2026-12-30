// The built-in agent tools. Matches astrala/tools.py: BUILTIN (schemas, labels, approval class), read_file,
// write_file, edit_file, list_directory, glob_files, grep_files, run_command, web_search (DuckDuckGo HTML endpoint
// instead of the ddgs package), web_fetch (netguard.safe_fetch / open_fetch through astrala_netclient), _clip,
// make_diff, _checkpoint, undo_checkpoint, run_builtin.
#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cwctype>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <system_error>

#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_agent/websearch.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/netclient/guard.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"
#include "astrala/textlib/diff.hpp"
#include "astrala/textlib/glob.hpp"
#include "astrala/textlib/regex.hpp"
#include "internal.hpp"

namespace astrala::feat_agent {
namespace fs = std::filesystem;
using detail::tool_error;
using text::repair_utf8;

namespace {

constexpr std::string_view kSkipDirs[] = {".git", "node_modules", ".venv", "venv", "__pycache__", ".cache", "Library", ".Trash"};
constexpr std::size_t kFileReadChunk = 1u << 16;
constexpr std::uint64_t kGrepStepBudget = 50'000'000;   // regex VM steps per line (the engine is linear anyway)

bool skip_dir(std::string_view name) {
    return std::ranges::find(kSkipDirs, name) != std::end(kSkipDirs);
}

bool in_data(const fs::path& p, const ToolEnv& env) {
    if (env.data_dir.empty()) return false;
    return inside_any(p, {env.data_dir});
}

Status guard_read(const fs::path& p, const ToolEnv& env) {
    if (in_data(p, env))
        return tool_error("PermissionError", "Astrala's data folder is not readable through the file tools.", "forbidden");
    return {};
}

Status guard_write(const fs::path& p, const ToolEnv& env) {
    if (in_data(p, env))
        return tool_error("PermissionError",
                          "Astrala's data folder is protected from the file tools. Change settings in the app instead.",
                          "forbidden");
    return {};
}

#if ASTRALA_WINDOWS
// Windows names that are not files: a device name as any component (CON, NUL, COM1, ...: Windows opens the device),
// an alternate data stream ("a:b"), a trailing dot or space, and the \\?\ and \\.\ prefixes that skip normalisation.
bool special_windows_path(const fs::path& p) {
    const std::wstring w = p.wstring();
    if (w.starts_with(L"\\\\?\\") || w.starts_with(L"\\\\.\\") || w.starts_with(L"//?/") || w.starts_with(L"//./")) return true;
    static constexpr std::wstring_view kDevices[] = {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$", L"CLOCK$"};
    for (const auto& part : p.relative_path()) {
        std::wstring c = part.wstring();
        if (c.empty() || c == L"." || c == L"..") continue;
        if (c.find(L':') != std::wstring::npos || c.back() == L'.' || c.back() == L' ') return true;
        std::wstring stem = c.substr(0, c.find(L'.'));
        while (!stem.empty() && stem.back() == L' ') stem.pop_back();
        for (auto& ch : stem) ch = static_cast<wchar_t>(std::towupper(ch));
        if (std::ranges::find(kDevices, std::wstring_view(stem)) != std::end(kDevices)) return true;
        if (stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) &&
            ((stem[3] >= L'1' && stem[3] <= L'9') || stem[3] == 0xB9 || stem[3] == 0xB2 || stem[3] == 0xB3))
            return true;
    }
    return false;
}

// Opens p itself (a reparse point at p is opened, not followed, and then refused).
struct WinFile {
    HANDLE h = INVALID_HANDLE_VALUE;
    WinFile() = default;
    WinFile(const WinFile&) = delete;
    WinFile& operator=(const WinFile&) = delete;
    ~WinFile() {
        if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
    }
};
#endif

// Reads a regular file without following a final symlink swapped in after the check; capped.
Result<std::string> read_bytes(const fs::path& p, std::size_t cap) {
#if ASTRALA_WINDOWS
    if (special_windows_path(p)) return tool_error("OSError", "Not a regular file: " + p.string());
    WinFile f;
    f.h = ::CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (f.h == INVALID_HANDLE_VALUE) return tool_error("FileNotFoundError", "No such file: " + p.string());
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(f.h, &info) == FALSE) return tool_error("OSError", "Not a regular file: " + p.string());
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return tool_error("PermissionError", "Refusing to follow a link: " + p.string());
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 || ::GetFileType(f.h) != FILE_TYPE_DISK)
        return tool_error("OSError", "Not a regular file: " + p.string());
    const std::uint64_t size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    if (std::cmp_greater(size, cap))
        return tool_error("OSError", std::format("{} is too large to read ({} bytes; the limit is {}).", p.string(), size, cap));
    std::string out;
    out.reserve(static_cast<std::size_t>(size));
    std::array<char, kFileReadChunk> buf{};
    for (;;) {
        DWORD n = 0;
        if (::ReadFile(f.h, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) == FALSE)
            return tool_error("OSError", "Could not read " + p.string());
        if (n == 0) break;
        out.append(buf.data(), n);
        if (out.size() > cap) return tool_error("OSError", p.string() + " is too large to read.");
    }
    return out;
#else
    const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ELOOP) return tool_error("PermissionError", "Refusing to follow a link: " + p.string());
        return tool_error("FileNotFoundError", "No such file: " + p.string());
    }
    astrala::fs::Fd guard(fd);
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return tool_error("OSError", "Not a regular file: " + p.string());
    if (std::cmp_greater(st.st_size, cap))
        return tool_error("OSError", std::format("{} is too large to read ({} bytes; the limit is {}).", p.string(),
                                                 st.st_size, cap));
    std::string out;
    out.reserve(static_cast<std::size_t>(st.st_size));
    std::array<char, kFileReadChunk> buf{};
    for (;;) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return tool_error("OSError", "Could not read " + p.string());
        }
        if (n == 0) break;
        out.append(buf.data(), static_cast<std::size_t>(n));
        if (out.size() > cap) return tool_error("OSError", p.string() + " is too large to read.");
    }
    return out;
#endif
}

// Writes `content` to `p` (created 0666 & umask, truncated); a final symlink is never followed.
Status write_bytes(const fs::path& p, std::string_view content) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
#if ASTRALA_WINDOWS
    // The folder's inherited permissions (the 0666 & umask of POSIX); a reparse point at p is refused, not followed.
    if (special_windows_path(p)) return tool_error("OSError", std::format("Not a regular file: '{}'", p.string()));
    WinFile f;
    f.h = ::CreateFileW(p.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (f.h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        return tool_error("OSError", std::format("[WinError {}] Could not open '{}'", e, p.string()));
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(f.h, &info) == FALSE || ::GetFileType(f.h) != FILE_TYPE_DISK ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        return tool_error("OSError", std::format("Not a regular file: '{}'", p.string()));
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return tool_error("PermissionError", "Refusing to follow a link: " + p.string());
    if (::SetEndOfFile(f.h) == FALSE) return tool_error("OSError", "Could not write " + p.string());
    std::size_t done = 0;
    while (done < content.size()) {
        DWORD n = 0;
        const auto want = static_cast<DWORD>(std::min<std::size_t>(content.size() - done, 1U << 30));
        if (::WriteFile(f.h, content.data() + done, want, &n, nullptr) == FALSE)
            return tool_error("OSError", "Could not write " + p.string());
        done += n;
    }
    return {};
#else
    const int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0666);
    if (fd < 0) {
        if (errno == ELOOP) return tool_error("PermissionError", "Refusing to follow a link: " + p.string());
        return tool_error("OSError", std::format("[Errno {}] {}: '{}'", errno, std::strerror(errno), p.string()));
    }
    astrala::fs::Fd guard(fd);
    std::size_t done = 0;
    while (done < content.size()) {
        const ssize_t n = ::write(fd, content.data() + done, content.size() - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return tool_error("OSError", "Could not write " + p.string());
        }
        done += static_cast<std::size_t>(n);
    }
    return {};
#endif
}

bool is_file(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}
bool is_dir(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(p, ec);
}

std::size_t count_sub(std::string_view text, std::string_view needle) {
    std::size_t n = 0;
    for (std::size_t pos = text.find(needle); pos != std::string_view::npos; pos = text.find(needle, pos + needle.size()))
        ++n;
    return n;
}

std::string replace_text(std::string_view text, std::string_view from, std::string_view to, bool all) {
    std::string out;
    std::size_t start = 0;
    for (std::size_t pos = text.find(from); pos != std::string_view::npos; pos = text.find(from, start)) {
        out.append(text.substr(start, pos - start));
        out.append(to);
        start = pos + from.size();
        if (!all) break;
    }
    out.append(text.substr(start));
    return out;
}

// tools._checkpoint
Json checkpoint(const ToolEnv& env, const fs::path& p, const std::optional<std::string>& before, std::string_view after,
                std::string_view tool) {
    const std::string old_text = before ? repair_utf8(*before) : std::string();
    Json meta = Json::object();
    meta.set("path", p.string());
    const std::string diff = make_diff(old_text, after, p.filename().string());
    meta.set("diff", diff);
    std::int64_t added = 0, removed = 0;
    auto lines = text::split_lines(diff);
    for (std::size_t i = 2; i < lines.size(); ++i) {
        if (lines[i].starts_with("+")) ++added;
        else if (lines[i].starts_with("-")) ++removed;
    }
    meta.set("added", added);
    meta.set("removed", removed);
    meta.set("created", !before.has_value());
    if (env.db != nullptr && (!before || before->size() <= kMaxCheckpointBytes)) {
        db::NamedParams row{{"session_id", env.session_id.empty() ? db::Value() : db::Value(env.session_id)},
                            {"ts", detail::now()},
                            {"path", p.string()},
                            {"existed", before ? 1 : 0},
                            {"before", before ? db::Value::blob(std::span(reinterpret_cast<const std::uint8_t*>(before->data()), before->size()))   // C API boundary: bytes
                                              : db::Value()},
                            {"after_hash", detail::sha1_hex(after)},
                            {"tool", std::string(tool)},
                            {"user_id", env.user.empty() ? std::string("owner") : env.user}};
        if (auto id = env.db->insert("checkpoints", row)) meta.set("checkpoint", *id);
    }
    return meta;
}

std::string_view str_arg(const Json& args, std::string_view key, std::string_view fallback = {}) {
    const Json& v = args[key];
    return v.is_string() ? std::string_view(v.str()) : fallback;
}

// ------------------------------------------------------------------------------------------------- files

Result<app::ToolResult> read_file(const Json& args, const ToolEnv& env) {
    const fs::path p = resolve_path(str_arg(args, "path"), env.cwd);
    if (auto g = guard_read(p, env); !g) return std::unexpected(g.error());
    std::error_code ec;
    if (!fs::exists(p, ec)) return tool_error("FileNotFoundError", "No such file: " + p.string());
    if (is_dir(p)) return tool_error("IsADirectoryError", p.string() + " is a directory; use list_directory.");
    auto data = read_bytes(p, kMaxReadFileBytes);
    if (!data) return std::unexpected(data.error());
    if (data->substr(0, 8192).find('\0') != std::string::npos)
        return app::ToolResult{std::format("[binary file, {} bytes]", data->size()), Json(), false};
    const std::string textv = repair_utf8(*data);
    auto lines = textlib::split_lines(textv);
    const std::int64_t offset = std::max<std::int64_t>(1, args["offset"].truthy() ? args["offset"].int_or(1) : 1);
    const std::int64_t limit = std::max<std::int64_t>(1, args["limit"].truthy() ? args["limit"].int_or(2000) : 2000);
    std::string body;
    const auto first = static_cast<std::size_t>(offset - 1);
    std::size_t shown = 0;
    for (std::size_t i = first; i < lines.size() && std::cmp_less(shown, limit); ++i, ++shown) {
        if (!body.empty() || shown > 0) body.push_back('\n');
        body += std::format("{:>6}\t{}", i + 1, lines[i]);
    }
    std::string note;
    std::int64_t endl = 0;
    if (!__builtin_add_overflow(offset - 1, limit, &endl) && std::cmp_less(endl, lines.size()))
        note = std::format("\n[showing lines {}-{} of {}; pass offset to read more]", offset,
                           offset + static_cast<std::int64_t>(shown) - 1, lines.size());
    return app::ToolResult{clip(body.empty() ? std::string("[empty file]") : body) + note, Json(), false};
}

Result<app::ToolResult> write_file(const Json& args, const ToolEnv& env) {
    const fs::path p = resolve_path(str_arg(args, "path"), env.cwd);
    if (auto g = guard_write(p, env); !g) return std::unexpected(g.error());
    std::optional<std::string> before;
    if (is_file(p)) {
        auto b = read_bytes(p, kMaxReadFileBytes);
        if (!b) return std::unexpected(b.error());
        before = std::move(*b);
    }
    const std::string content = args["content"].is_string() ? args["content"].str() : detail::py_str(args["content"]);
    if (auto w = write_bytes(p, content); !w) return std::unexpected(w.error());
    Json meta = checkpoint(env, p, before, content, "write_file");
    const std::size_t lines = static_cast<std::size_t>(std::ranges::count(content, '\n')) + 1;
    return app::ToolResult{std::format("{} {} ({} characters, {} lines).", before ? "Overwrote" : "Created", p.string(),
                                       detail::cp_len(content), lines),
                           std::move(meta), false};
}

Result<app::ToolResult> edit_file(const Json& args, const ToolEnv& env) {
    const fs::path p = resolve_path(str_arg(args, "path"), env.cwd);
    if (auto g = guard_write(p, env); !g) return std::unexpected(g.error());
    if (!is_file(p)) return tool_error("FileNotFoundError", "No such file: " + p.string());
    const std::string old_s = std::string(str_arg(args, "old_string"));
    const std::string new_s = std::string(str_arg(args, "new_string"));
    if (old_s == new_s) return tool_error("ValueError", "old_string and new_string are identical.");
    if (old_s.empty()) return tool_error("ValueError", "old_string is empty. Give the exact text to replace.");
    auto before = read_bytes(p, kMaxReadFileBytes);
    if (!before) return std::unexpected(before.error());
    if (!text::is_valid_utf8(*before))
        return tool_error("UnicodeDecodeError", "'utf-8' codec can't decode the file: it is not valid UTF-8 text.");
    const std::size_t count = count_sub(*before, old_s);
    const bool all = args["replace_all"].truthy();
    if (count == 0)
        return tool_error("ValueError",
                          "old_string was not found in the file. Read the file and match it exactly, including whitespace.");
    if (count > 1 && !all)
        return tool_error("ValueError", std::format("old_string occurs {} times. Add surrounding context to make it unique, "
                                                    "or set replace_all.", count));
    const std::string after = replace_text(*before, old_s, new_s, all);
    if (auto w = write_bytes(p, after); !w) return std::unexpected(w.error());
    Json meta = checkpoint(env, p, *before, after, "edit_file");
    return app::ToolResult{std::format("Edited {} ({} replacement{}).", p.string(), all ? count : 1,
                                       count > 1 && all ? "s" : ""),
                           std::move(meta), false};
}

Result<app::ToolResult> list_directory(const Json& args, const ToolEnv& env) {
    const fs::path p = resolve_path(str_arg(args, "path", "."), env.cwd);
    if (auto g = guard_read(p, env); !g) return std::unexpected(g.error());
    if (!is_dir(p)) return tool_error("NotADirectoryError", "Not a directory: " + p.string());
    struct Entry {
        std::string name;
        bool dir = false;
        std::optional<std::uintmax_t> size;
    };
    std::vector<Entry> entries;
    std::error_code ec;
    for (fs::directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec)) {
        Entry e{it->path().filename().string(), false, std::nullopt};
        std::error_code e2;
        e.dir = it->is_directory(e2);
        if (!e.dir) {
            const auto sz = it->file_size(e2);
            if (!e2) e.size = sz;
        }
        entries.push_back(std::move(e));
        if (entries.size() > 100'000) break;   // a directory this large is cut (the listing shows 500)
    }
    std::ranges::sort(entries, [](const Entry& a, const Entry& b) {
        if (a.dir != b.dir) return a.dir;
        return text::to_lower_ascii(a.name) < text::to_lower_ascii(b.name);
    });
    std::string rows;
    for (std::size_t i = 0; i < entries.size() && i < kMaxListEntries; ++i) {
        if (!rows.empty()) rows.push_back('\n');
        const auto& e = entries[i];
        if (e.dir) rows += e.name + "/";
        else if (e.size) rows += std::format("{}  ({} bytes)", e.name, *e.size);
        else rows += e.name;
    }
    std::string extra = entries.size() > kMaxListEntries
                            ? std::format("\n[... {} more entries]", entries.size() - kMaxListEntries) : std::string();
    return app::ToolResult{p.string() + ":\n" + (rows.empty() ? std::string("[empty]") : rows) + extra, Json(), false};
}

Result<app::ToolResult> glob_files(const Json& args, const ToolEnv& env) {
    const fs::path base = resolve_path(str_arg(args, "path", "."), env.cwd);
    if (auto g = guard_read(base, env); !g) return std::unexpected(g.error());
    const std::string pattern(str_arg(args, "pattern"));
    std::vector<std::pair<fs::file_time_type, std::string>> found;
    const auto deadline = std::chrono::steady_clock::now() + kGlobDeadline;
    auto st = textlib::glob(base, pattern, [&](const fs::path& f) {
        if (env.stop.stop_requested()) return false;
        const fs::path rel = f.lexically_relative(base);
        std::vector<std::string> parts;
        for (const auto& part : rel) parts.push_back(part.string());
        for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
            if (skip_dir(parts[i])) return true;
        }
        if (in_data(f, env)) return true;
        std::error_code ec;
        auto t = fs::last_write_time(f, ec);
        found.emplace_back(ec ? fs::file_time_type::min() : t, f.string());
        return found.size() < kGlobMaxFound && std::chrono::steady_clock::now() <= deadline;
    });
    if (!st) return tool_error("ValueError", st.error().message);
    std::ranges::stable_sort(found, [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string out;
    for (std::size_t i = 0; i < found.size() && i < kGlobShown; ++i) {
        if (!out.empty()) out.push_back('\n');
        out += found[i].second;
    }
    return app::ToolResult{out.empty() ? std::string("No files matched.") : out, Json(), false};
}

Result<app::ToolResult> grep_files(const Json& args, const ToolEnv& env) {
    const fs::path base = resolve_path(str_arg(args, "path", "."), env.cwd);
    if (auto g = guard_read(base, env); !g) return std::unexpected(g.error());
    textlib::RegexOptions ro;
    if (args["case_insensitive"].truthy()) ro.flags |= textlib::kIgnoreCase;
    auto rx = textlib::Regex::compile(str_arg(args, "pattern"), ro);
    if (!rx) return tool_error("PatternError", rx.error().message);
    const std::string name_glob(str_arg(args, "glob"));
    std::optional<textlib::FnPattern> fnp;
    if (!name_glob.empty()) {
        auto c = textlib::FnPattern::compile(name_glob);
        if (!c) return tool_error("ValueError", c.error().message);
        fnp = std::move(*c);
    }
    std::vector<std::string> hits;
    const auto deadline = std::chrono::steady_clock::now() + kGrepDeadline;
    auto joined = [&] {
        std::string s;
        for (const auto& h : hits) {
            if (!s.empty()) s.push_back('\n');
            s += h;
        }
        return s;
    };
    // Searches one file; returns a final text when the search must end.
    auto search_file = [&](const fs::path& fp) -> std::optional<std::string> {
        std::error_code ec;
        if (fs::is_symlink(fs::symlink_status(fp, ec)) && in_data(fp, env)) return std::nullopt;
        const auto sz = fs::file_size(fp, ec);
        if (ec || sz > kGrepMaxFileBytes) return std::nullopt;
        auto data = read_bytes(fs::canonical(fp, ec), kGrepMaxFileBytes);
        if (ec || !data) return std::nullopt;
        if (data->substr(0, 4096).find('\0') != std::string::npos) return std::nullopt;
        const std::string textv = repair_utf8(*data);
        auto lines = textlib::split_lines(textv);
        for (std::size_t i = 0; i < lines.size(); ++i) {
            auto m = rx->search(lines[i], 0, lines[i].size(), textlib::MatchLimits{kGrepStepBudget});
            if (m && m->has_value()) {
                hits.push_back(std::format("{}:{}: {}", fp.string(), i + 1, detail::cp_head(detail::py_strip(lines[i]), kGrepLineChars)));
                if (hits.size() >= kGrepMaxHits) return joined() + "\n[stopped at 200 matches]";
            }
        }
        if (std::chrono::steady_clock::now() > deadline || env.stop.stop_requested())
            return joined() + "\n[search timed out; narrow the path]";
        return std::nullopt;
    };
    if (is_file(base)) {
        if (!fnp || fnp->match(base.filename().string())) {
            if (auto done = search_file(base)) return app::ToolResult{*done, Json(), false};
        }
        return app::ToolResult{hits.empty() ? std::string("No matches.") : joined(), Json(), false};
    }
    // os.walk(top-down, no following of directory links)
    std::vector<fs::path> stack{base};
    while (!stack.empty()) {
        const fs::path root = stack.back();
        stack.pop_back();
        std::vector<std::string> dirs, names;
        std::error_code ec;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            const bool d = it->is_directory(e2);
            (d ? dirs : names).push_back(it->path().filename().string());
        }
        std::ranges::sort(dirs);
        std::ranges::sort(names);
        for (const auto& n : names) {
            if (fnp && !fnp->match(n)) continue;
            if (auto done = search_file(root / n)) return app::ToolResult{*done, Json(), false};
        }
        for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) {
            const fs::path d = root / *it;
            std::error_code e3;
            if (skip_dir(*it) || fs::is_symlink(fs::symlink_status(d, e3)) || in_data(d, env)) continue;
            stack.push_back(d);
        }
    }
    return app::ToolResult{hits.empty() ? std::string("No matches.") : joined(), Json(), false};
}

// ------------------------------------------------------------------------------------------------- terminal

std::string seatbelt_quote(std::string_view s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

Result<app::ToolResult> run_command(const Json& args, const ToolEnv& env) {
    const std::string command(str_arg(args, "command"));
    if (env.command_verdict) {
        auto [verdict, pattern] = env.command_verdict(command);
        if (verdict == "deny")
            return tool_error("PermissionError", "Blocked by a deny rule (" + pattern + "). Do not try to run this another way.");
        if (verdict == "unresolved")
            return tool_error("PermissionError",
                              "Not run: deny rules are set for commands, and this line does not name its program plainly "
                              "(a variable, a substitution or a pattern decides what runs). Write the command out literally.");
    }
    std::int64_t timeout = kCommandDefaultTimeout;
    if (args["timeout"].truthy()) timeout = args["timeout"].int_or(kCommandDefaultTimeout);
    timeout = std::clamp<std::int64_t>(timeout, 1, kCommandMaxTimeout);
    const fs::path cwd = resolve_path(str_arg(args, "cwd", "."), env.cwd);
    if (!is_dir(cwd)) return tool_error("FileNotFoundError", "[Errno 2] No such file or directory: '" + cwd.string() + "'");
    const char* sh = std::getenv("SHELL");
#if ASTRALA_WINDOWS
    // No cmd.exe (its quoting cannot be made safe) and no PowerShell (the deny rules read the line as a POSIX shell
    // line): a POSIX shell named by SHELL (Git for Windows' sh.exe or bash.exe) runs the command, else the tool is
    // unavailable.
    std::string shell;
    if (sh != nullptr && *sh != '\0' && fs::path(sh).is_absolute()) {
        if (auto r = proc::resolve_executable(sh, proc::Lookup::path_lookup, "")) shell = r->string();
    }
    if (shell.empty())
        return tool_error("OSError", "Commands are not available on Windows without a POSIX shell: set SHELL to the full path "
                                     "of sh.exe or bash.exe (for example from Git for Windows).", "unavailable");
#elif ASTRALA_MACOS
    std::string shell = sh != nullptr && *sh == '/' ? std::string(sh) : std::string("/bin/zsh");
#else
    std::string shell = sh != nullptr && *sh == '/' ? std::string(sh) : std::string("/bin/sh");
#endif
    proc::SpawnOptions so;
    so.argv = {shell, "-c", command};
    so.env = proc::Environment::command();
    so.cwd = cwd;
    so.group = proc::Group::new_session;
    std::optional<fs::path> profile_path;
    if (env.shell_sandbox && !env.data_dir.empty()) {
        // C++ addition: the shell cannot read or write Astrala's data folder (both spellings of the volume path).
        std::error_code ec;
        const fs::path real = fs::weakly_canonical(env.data_dir, ec);
        const std::string d = (ec ? env.data_dir : real).string();
        std::string profile = "(version 1)\n(allow default)\n(deny file-read* file-write* (subpath " + seatbelt_quote(d) +
                              ") (subpath " + seatbelt_quote("/System/Volumes/Data" + d) + "))\n";
        const fs::path dir = env.sandbox_dir.empty() ? env.data_dir / "runtime" : env.sandbox_dir;
        fs::create_directories(dir, ec);
        profile_path = dir / ("shell-" + ids::token_hex(8) + ".sb");
        // Linux (bubblewrap): the same rule, the whole file system as usual with the data folder masked.
        proc::SandboxPolicy policy;
        policy.seatbelt = std::move(profile);
        policy.files = proc::SandboxPolicy::Files::write_all;
        policy.network = proc::SandboxPolicy::Network::full;
        policy.hide = {fs::path(d)};
        if (env.data_dir != fs::path(d)) policy.hide.push_back(env.data_dir);
        auto wrapped = proc::wrap_in_sandbox(std::move(so), policy, *profile_path);
        if (!wrapped) return tool_error("OSError", "The command could not be started: " + wrapped.error().message);
        so = std::move(*wrapped);
    }
    proc::CaptureLimits lim;
    lim.timeout = std::chrono::seconds(timeout);
    lim.head_bytes = kCommandHead;
    lim.tail_bytes = kCommandTail;
    auto r = proc::run_capture(std::move(so), lim, env.stop);
    if (profile_path) {
        std::error_code ec;
        fs::remove(*profile_path, ec);
    }
    if (!r) return tool_error("OSError", "The command could not be started: " + r.error().message);
    if (r->cancelled) return tool_error("CancelledError", "The command was stopped.", "cancelled");
    std::string out = repair_utf8(r->head);
    if (!r->tail.empty()) {
        if (r->omitted_bytes > 0) out += std::format("\n[... {} bytes omitted ...]\n", r->omitted_bytes);
        out += repair_utf8(r->tail);
    }
    if (r->timed_out)
        return app::ToolResult{std::format("{}\n[command timed out after {}s and was killed]", out, timeout), Json(), false};
    std::string res = std::format("{}\n[exit code {}]", detail::py_rstrip(out), r->status.returncode());
    return app::ToolResult{std::string(detail::py_lstrip(res)), Json(), false};
}

// ------------------------------------------------------------------------------------------------- web

netclient::ClientOptions client_options(const ToolEnv& env) {
    netclient::ClientOptions o;
    o.user_agent = "Mozilla/5.0 (Macintosh) Astrala/4.0";
    o.resolver = env.resolver;
    if (env.net_test) o.test = *env.net_test;
    return o;
}

std::string header_lower(const netclient::ResponseHead& h, std::string_view name) {
    auto v = h.header(name);
    return v ? text::to_lower_ascii(*v) : std::string();
}

std::string decode_body(std::string_view body, std::string_view ctype) {
    // Python decodes with the named charset; the charsets handled here are UTF-8 (default) and Latin-1 family.
    static const auto rx = textlib::Regex::compile(R"(charset="?([\w.:-]+))", {textlib::kIgnoreCase});
    std::string cs;
    if (rx) {
        if (auto m = rx->search(ctype); m && m->has_value()) cs = text::to_lower_ascii((*m)->group(1).value_or(""));
    }
    if (cs == "iso-8859-1" || cs == "latin-1" || cs == "latin1" || cs == "windows-1252" || cs == "cp1252" ||
        cs == "us-ascii" || cs == "ascii") {
        std::string out;
        for (char c : body) text::append_utf8(out, static_cast<char32_t>(static_cast<unsigned char>(c)));
        return out;
    }
    return repair_utf8(body);
}

Result<app::ToolResult> web_fetch(const Json& args, const ToolEnv& env) {
    const std::string url(str_arg(args, "url"));
    if (!text::istarts_with(url, "http://") && !text::istarts_with(url, "https://"))
        return tool_error("ValueError", "Only http(s) URLs can be fetched.");
    std::int64_t limit = kFetchDefaultChars;
    if (args["max_chars"].truthy()) limit = args["max_chars"].int_or(kFetchDefaultChars);
    limit = std::clamp<std::int64_t>(limit, kFetchMinChars, kFetchMaxChars);
    netclient::Request req;
    req.url = url;
    req.headers = {{"User-Agent", "Mozilla/5.0 (Macintosh) Astrala/4.0"},
                   {"Accept", "text/html,text/plain,application/json;q=0.9,*/*;q=0.5"}};
    netclient::Limits lim;
    lim.total_timeout = kFetchTimeout;
    lim.connect_timeout = std::chrono::seconds(10);
    netclient::Policy policy;
    if (env.ssrf_guard) {
        // Not an admin (or a published agent): never this machine, the local network or metadata services; every
        // hop resolved and checked again, the address pinned (netguard.safe_fetch).
        policy = netclient::Policy::public_only();
        lim.max_body = kFetchMaxGuarded;
        lim.max_redirects = 5;
    } else {
        // The local owner / an admin: private addresses on purpose, never this app's own listeners (open_fetch).
        policy = netclient::Policy::local_owner();
        lim.max_body = kFetchMaxOpen;
        lim.max_redirects = kFetchMaxRedirects;
    }
    netclient::Client client(policy, client_options(env));
    auto r = client.fetch(req, lim, env.stop);
    if (!r) {
        if (r.error().code == "cancelled") return tool_error("CancelledError", "The request was stopped.", "cancelled");
        return tool_error("ValueError", "That address is not allowed: " + r.error().message);
    }
    const std::string ctype = header_lower(*r, "content-type");
    if (!ctype.empty() && ctype.find("text") == std::string::npos && ctype.find("json") == std::string::npos &&
        ctype.find("xml") == std::string::npos && ctype.find("javascript") == std::string::npos)
        return app::ToolResult{std::format("[{}] Non-text content ({}, {} bytes) was not fetched as text.", r->status, ctype,
                                           r->body.size()),
                               Json(), false};
    std::string textv = decode_body(r->body, ctype);
    std::string title;
    const std::string head15 = text::to_lower_ascii(detail::cp_head(detail::py_lstrip(textv), 15));
    if (ctype.find("html") != std::string::npos || head15.starts_with("<!doctype") || head15.starts_with("<html")) {
        auto [t, body] = html_to_text(textv);
        title = std::move(t);
        textv = std::move(body);
    }
    std::string header = std::format("URL: {}\nStatus: {}\n", r->url, r->status);
    if (!title.empty()) header += "Title: " + title + "\n";
    const std::size_t n = detail::cp_len(textv);
    std::string more = std::cmp_greater(n, limit) ? std::format("\n[truncated at {} of {} characters]", limit, n) : std::string();
    return app::ToolResult{header + "\n" + std::string(detail::cp_head(textv, static_cast<std::size_t>(limit))) + more,
                           Json(), false};
}

Result<app::ToolResult> web_search(const Json& args, const ToolEnv& env) {
    const std::string query(str_arg(args, "query"));
    std::int64_t n = kSearchDefaultResults;
    if (args["max_results"].truthy()) n = args["max_results"].int_or(kSearchDefaultResults);
    n = std::clamp<std::int64_t>(n, 1, kSearchMaxResults);
    if (detail::py_strip(query).empty()) return tool_error("ValueError", "The search query is empty.");
    // Astrala's metasearch (websearch.hpp): every engine at once, merged SearXNG-style.
    websearch::SearchOptions opt;
    opt.client = client_options(env);
    opt.stop = env.stop;
    opt.endpoints = env.search_endpoints;
    if (opt.endpoints.empty() && !env.search_url.empty()) opt.endpoints.emplace("duckduckgo", env.search_url);
    const auto res = websearch::search(query, static_cast<std::size_t>(n), opt);
    if (res.cancelled) return tool_error("CancelledError", "The search was stopped.", "cancelled");
    std::string status;
    for (const auto& a : res.answers) {
        if (a.error == "not used") continue;
        if (!status.empty()) status += "; ";
        status += a.engine + ": ";
        if (a.skipped || a.blocked) status += a.error;
        else if (!a.error.empty()) status += a.error;
        else status += std::format("{} results", a.hits.size());
    }
    if (res.hits.empty())
        return tool_error("RuntimeError", "Web search found nothing: no engine returned results (" +
                                              std::string(detail::cp_head(status, 600)) + "). Try other words, or web_fetch a page you know.");
    std::string out;
    std::size_t i = 0;
    for (const auto& h : res.hits) {
        if (!out.empty()) out += "\n\n";
        out += std::format("{}. {}\n   {}\n   {}", ++i, h.title, h.url, h.snippet);
    }
    out += "\n\n[engines: " + status + "]";
    return app::ToolResult{out, Json(), false};
}

Json props(std::initializer_list<Json::Member> members) { return Json::object(members); }
Json typed(std::string_view type, std::string_view description = {}) {
    Json j = Json::object({{"type", std::string(type)}});
    if (!description.empty()) j.set("description", std::string(description));
    return j;
}

std::vector<std::pair<std::string, BuiltinTool>> make_builtins() {
    std::vector<std::pair<std::string, BuiltinTool>> v;
    v.push_back({"read_file", {function_schema("read_file", "Read a text file. Returns numbered lines. Use offset/limit for large files.",
                                               props({{"path", typed("string", "Absolute path, or relative to the working directory.")},
                                                      {"offset", typed("integer", "First line to read (1-based).")},
                                                      {"limit", typed("integer", "Maximum number of lines (default 2000).")}}),
                                               {"path"}),
                               "Read file", false, true, read_file}});
    v.push_back({"write_file", {function_schema("write_file", "Create a file or overwrite it completely with the given content. Parent folders are created.",
                                                props({{"path", typed("string")}, {"content", typed("string", "Full file content.")}}),
                                                {"path", "content"}),
                                "Write file", true, false, write_file}});
    v.push_back({"edit_file", {function_schema("edit_file", "Replace an exact string in a file. old_string must match exactly and be unique unless replace_all is true. Read the file first.",
                                               props({{"path", typed("string")}, {"old_string", typed("string")}, {"new_string", typed("string")},
                                                      {"replace_all", typed("boolean", "Replace every occurrence (default false).")}}),
                                               {"path", "old_string", "new_string"}),
                               "Edit file", true, false, edit_file}});
    v.push_back({"list_directory", {function_schema("list_directory", "List the files and folders in a directory.",
                                                    props({{"path", typed("string", "Directory path (default: working directory).")}}), {}),
                                    "List directory", false, true, list_directory}});
    v.push_back({"glob", {function_schema("glob", "Find files by glob pattern, e.g. '**/*.py'. Newest first.",
                                          props({{"pattern", typed("string")}, {"path", typed("string", "Directory to search (default: working directory).")}}),
                                          {"pattern"}),
                          "Find files", false, true, glob_files}});
    v.push_back({"grep", {function_schema("grep", "Search file contents with a regular expression. Returns file:line: text.",
                                          props({{"pattern", typed("string", "Python regular expression.")},
                                                 {"path", typed("string", "File or directory to search (default: working directory).")},
                                                 {"glob", typed("string", "Only search file names matching this glob, e.g. '*.ts'.")},
                                                 {"case_insensitive", typed("boolean")}}),
                                          {"pattern"}),
                          "Search files", false, true, grep_files}});
    v.push_back({"run_command", {function_schema("run_command", "Run a shell command on the user's Mac and return its combined output and exit code. Not interactive: never run commands that wait for input.",
                                                 props({{"command", typed("string")},
                                                        {"timeout", typed("integer", "Seconds before the command is killed (default 120).")},
                                                        {"cwd", typed("string", "Directory to run in (default: working directory).")}}),
                                                 {"command"}),
                                 "Terminal", true, false, run_command}});
    v.push_back({"web_search", {function_schema("web_search", "Search the web. Returns titles, URLs and snippets. Follow up with web_fetch to read a page.",
                                                props({{"query", typed("string")}, {"max_results", typed("integer", "1-20 (default 8).")}}),
                                                {"query"}),
                                "Web search", false, true, web_search}});
    v.push_back({"web_fetch", {function_schema("web_fetch", "Fetch a web page and return its readable text.",
                                               props({{"url", typed("string")}, {"max_chars", typed("integer", "Maximum characters to return (default 20000).")}}),
                                               {"url"}),
                               "Web fetch", true, true, web_fetch}});
    return v;
}

// ------------------------------------------------------------------------------------------------- HTML

std::string unescape_html(std::string_view s) {
    static const std::map<std::string, std::string, std::less<>> named = {
        {"amp", "&"}, {"lt", "<"}, {"gt", ">"}, {"quot", "\""}, {"apos", "'"}, {"nbsp", "\xc2\xa0"}, {"#39", "'"},
        {"mdash", "\xe2\x80\x94"}, {"ndash", "\xe2\x80\x93"}, {"hellip", "\xe2\x80\xa6"}, {"copy", "\xc2\xa9"},
        {"rsquo", "\xe2\x80\x99"}, {"lsquo", "\xe2\x80\x98"}, {"ldquo", "\xe2\x80\x9c"}, {"rdquo", "\xe2\x80\x9d"}};
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        if (s[i] != '&') {
            out.push_back(s[i++]);
            continue;
        }
        const std::size_t semi = s.find(';', i);
        if (semi == std::string_view::npos || semi - i > 12) {
            out.push_back(s[i++]);
            continue;
        }
        std::string_view ent = s.substr(i + 1, semi - i - 1);
        if (ent.starts_with("#")) {
            std::string_view num = ent.substr(1);
            int base = 10;
            if (!num.empty() && (num[0] == 'x' || num[0] == 'X')) {
                base = 16;
                num.remove_prefix(1);
            }
            auto v = text::parse_int<std::uint32_t>(num, base);
            if (v && *v > 0 && *v <= 0x10FFFF) {
                text::append_utf8(out, *v);
                i = semi + 1;
                continue;
            }
        } else if (auto it = named.find(ent); it != named.end()) {
            out += it->second;
            i = semi + 1;
            continue;
        }
        out.push_back(s[i++]);
    }
    return out;
}

std::string attr_value(std::string_view tag, std::string_view name) {
    // tag is the inside of <...>; finds name="value" / name='value' / name=value (case-insensitive name).
    const std::string low = text::to_lower_ascii(tag);
    for (std::size_t pos = low.find(name); pos != std::string::npos; pos = low.find(name, pos + 1)) {
        if (pos > 0 && !text::is_ascii_space(low[pos - 1])) continue;
        std::size_t i = pos + name.size();
        while (i < tag.size() && text::is_ascii_space(tag[i])) ++i;
        if (i >= tag.size() || tag[i] != '=') continue;
        ++i;
        while (i < tag.size() && text::is_ascii_space(tag[i])) ++i;
        if (i >= tag.size()) return {};
        if (tag[i] == '"' || tag[i] == '\'') {
            const char q = tag[i];
            const std::size_t end = tag.find(q, i + 1);
            return unescape_html(tag.substr(i + 1, end == std::string_view::npos ? std::string_view::npos : end - i - 1));
        }
        std::size_t end = i;
        while (end < tag.size() && !text::is_ascii_space(tag[end]) && tag[end] != '>') ++end;
        return unescape_html(tag.substr(i, end - i));
    }
    return {};
}

}   // namespace

std::pair<std::string, std::string> html_to_text(std::string_view html) {
    static constexpr std::string_view kSkip[] = {"script", "style", "noscript", "svg", "head", "template", "iframe"};
    static constexpr std::string_view kBlock[] = {"p", "div", "br", "li", "tr", "h1", "h2", "h3", "h4", "h5", "h6",
                                                  "section", "article", "pre", "blockquote"};
    auto in = [](auto& set, std::string_view t) { return std::ranges::find(set, t) != std::end(set); };
    std::string parts, title, href;
    bool have_href = false, in_title = false;
    int skip = 0;
    auto data = [&](std::string_view d) {
        const std::string u = unescape_html(d);
        if (in_title) title += u;
        else if (skip == 0) parts += u;
    };
    std::size_t i = 0;
    while (i < html.size()) {
        const std::size_t lt = html.find('<', i);
        if (lt == std::string_view::npos) {
            data(html.substr(i));
            break;
        }
        if (lt > i) data(html.substr(i, lt - i));
        if (html.substr(lt).starts_with("<!--")) {
            const std::size_t end = html.find("-->", lt + 4);
            i = end == std::string_view::npos ? html.size() : end + 3;
            continue;
        }
        const std::size_t gt = html.find('>', lt + 1);
        if (gt == std::string_view::npos) {
            data(html.substr(lt));
            break;
        }
        std::string_view inner = html.substr(lt + 1, gt - lt - 1);
        i = gt + 1;
        if (inner.empty() || inner[0] == '!' || inner[0] == '?') continue;
        const bool closing = inner[0] == '/';
        if (closing) inner.remove_prefix(1);
        std::size_t ne = 0;
        while (ne < inner.size() && (std::isalnum(static_cast<unsigned char>(inner[ne])) != 0 || inner[ne] == '-' || inner[ne] == ':')) ++ne;
        const std::string tag = text::to_lower_ascii(inner.substr(0, ne));
        if (tag.empty()) {
            data(html.substr(lt, gt - lt + 1));
            continue;
        }
        const bool self_closing = !closing && inner.ends_with("/");
        auto start = [&] {
            if (tag == "title") in_title = true;
            if (in(kSkip, tag)) ++skip;
            else if (in(kBlock, tag)) parts += "\n";
            if (tag == "h1" || tag == "h2" || tag == "h3") parts += std::string(static_cast<std::size_t>(tag[1] - '0'), '#') + " ";
            if (tag == "a") {
                href = attr_value(inner.substr(ne), "href");
                have_href = !href.empty() || text::to_lower_ascii(inner).find("href") != std::string::npos;
            }
        };
        auto end = [&] {
            if (tag == "title") in_title = false;
            if (in(kSkip, tag)) skip = std::max(0, skip - 1);
            else if (in(kBlock, tag)) parts += "\n";
            if (tag == "a" && have_href && href.starts_with("http") && skip == 0) {
                parts += " (" + href + ")";
                have_href = false;
                href.clear();
            }
        };
        if (closing) {
            end();
        } else {
            start();
            if (self_closing) end();
            if (!self_closing && (tag == "script" || tag == "style")) {   // raw text until the end tag
                const std::string endtag = "</" + tag;
                std::size_t pos = i;
                for (;;) {
                    pos = html.find("</", pos);
                    if (pos == std::string_view::npos || text::istarts_with(html.substr(pos), endtag)) break;
                    pos += 2;
                }
                if (pos == std::string_view::npos) {
                    i = html.size();
                } else {
                    const std::size_t g2 = html.find('>', pos);
                    i = g2 == std::string_view::npos ? html.size() : g2 + 1;
                    end();
                }
            }
        }
    }
    // re.sub(r"[ \t\r\f\v]+", " ") then re.sub(r"\n\s*\n\s*", "\n\n") then strip()
    std::string a;
    for (std::size_t k = 0; k < parts.size(); ++k) {
        const char c = parts[k];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
            if (a.empty() || a.back() != ' ' || (k > 0 && !(parts[k - 1] == ' ' || parts[k - 1] == '\t' || parts[k - 1] == '\r' || parts[k - 1] == '\f' || parts[k - 1] == '\v')))
                a.push_back(' ');
            continue;
        }
        a.push_back(c);
    }
    static const auto blank = textlib::Regex::compile(R"(\n\s*\n\s*)");
    std::string b = blank ? blank->sub("\n\n", a).value_or(a) : a;
    return {std::string(detail::py_strip(unescape_html(detail::py_strip(title)))), std::string(detail::py_strip(b))};
}

Json parse_search_results(std::string_view html, std::size_t limit) {
    Json out = Json::array();
    std::size_t pos = 0;
    while (out.size() < limit) {
        const std::size_t a = html.find("result__a", pos);
        if (a == std::string_view::npos) break;
        const std::size_t tag_start = html.rfind('<', a);
        const std::size_t tag_end = html.find('>', a);
        if (tag_start == std::string_view::npos || tag_end == std::string_view::npos) break;
        const std::size_t close = html.find("</a>", tag_end);
        if (close == std::string_view::npos) break;
        std::string href = attr_value(html.substr(tag_start + 1, tag_end - tag_start - 1), "href");
        auto [t1, title] = html_to_text(html.substr(tag_end + 1, close - tag_end - 1));
        pos = close + 4;
        // DuckDuckGo wraps targets as //duckduckgo.com/l/?uddg=<encoded>&...
        if (auto q = href.find("uddg="); q != std::string::npos) {
            std::string_view rest = std::string_view(href).substr(q + 5);
            rest = rest.substr(0, rest.find('&'));
            href = encoding::percent_decode_text(rest);
        }
        std::string body;
        const std::size_t next = html.find("result__a", pos);
        const std::size_t snip = html.find("result__snippet", pos);
        if (snip != std::string_view::npos && (next == std::string_view::npos || snip < next)) {
            const std::size_t s_end = html.find('>', snip);
            const std::size_t s_close = s_end == std::string_view::npos ? s_end : html.find("</", s_end);
            if (s_close != std::string_view::npos) {
                const std::size_t real_close = html.find("</a>", s_end) < html.find("</div>", s_end) ? html.find("</a>", s_end)
                                                                                                    : html.find("</div>", s_end);
                const std::size_t endp = real_close == std::string_view::npos ? s_close : real_close;
                body = html_to_text(html.substr(s_end + 1, endp - s_end - 1)).second;
            }
        }
        if (!href.starts_with("http")) continue;
        out.push_back(Json::object({{"title", title}, {"href", href}, {"body", body}}));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------- public

std::string clip(std::string_view text, std::size_t limit) {
    const std::size_t n = detail::cp_len(text);
    if (n <= limit) return std::string(text);
    const std::size_t head = limit * 7 / 10, tail = limit * 3 / 10;
    return std::format("{}\n\n[... {} characters omitted ...]\n\n{}", detail::cp_head(text, head), n - head - tail,
                       detail::cp_tail(text, tail));
}

std::string make_diff(std::string_view before, std::string_view after, std::string_view name, std::size_t limit) {
    auto a = textlib::split_lines(before);
    auto b = textlib::split_lines(after);
    auto lines = textlib::unified_diff(a, b, "a/" + std::string(name), "b/" + std::string(name), "", "", 3, "");
    if (lines.size() > limit) {
        const std::size_t more = lines.size() - limit;
        lines.resize(limit);
        lines.push_back(std::format("... diff truncated ({} more lines)", more));
    }
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i) out.push_back('\n');
        out += lines[i];
    }
    return out;
}

Json function_schema(std::string_view name, std::string_view description, Json properties, std::vector<std::string> required) {
    Json req = Json::array();
    for (auto& r : required) req.push_back(std::move(r));
    return Json::object({{"type", "function"},
                         {"function", Json::object({{"name", std::string(name)},
                                                    {"description", std::string(description)},
                                                    {"parameters", Json::object({{"type", "object"},
                                                                                 {"properties", std::move(properties)},
                                                                                 {"required", std::move(req)}})}})}});
}

const std::vector<std::pair<std::string, BuiltinTool>>& builtin_tools() {
    static const auto tools = make_builtins();
    return tools;
}

const BuiltinTool* builtin(std::string_view name) {
    for (const auto& [n, t] : builtin_tools()) {
        if (n == name) return &t;
    }
    return nullptr;
}

const Json& todo_schema() {
    static const Json s = function_schema(
        "todo_write",
        "Record or update your task list for a multi-step job. Send the whole list every time. "
        "Mark exactly one item in_progress while you work on it and completed as soon as it is done.",
        Json::object({{"todos", Json::object({{"type", "array"}, {"description", "The full, current list."},
                                              {"items", Json::object({{"type", "object"},
                                                                      {"properties", Json::object({{"content", Json::object({{"type", "string"}, {"description", "What needs doing."}})},
                                                                                                   {"status", Json::object({{"type", "string"}, {"enum", Json(Json::Array{"pending", "in_progress", "completed"})}})}})},
                                                                      {"required", Json(Json::Array{"content", "status"})}})}})}}),
        {"todos"});
    return s;
}

Result<Json> check_arguments(const Json& parameters, const Json& args) {
    if (!args.is_object()) return fail("invalid", "The tool arguments must be a JSON object.");
    if (args.dump().size() > kMaxArgumentBytes) return fail("invalid", "The tool arguments are too large.");
    std::vector<std::string> missing;
    for (const auto& r : parameters["required"].items()) {
        if (r.is_string() && !args.contains(r.str())) missing.push_back(r.str());
    }
    if (!missing.empty()) {
        std::string m;
        for (const auto& s : missing) m += (m.empty() ? "" : ", ") + s;
        return fail("invalid", "Missing required parameter(s): " + m);
    }
    Json out = args;
    for (const auto& [key, spec] : parameters["properties"].members()) {
        const Json* v = args.find(key);
        const std::string_view type = spec["type"].string_or("");
        if (v != nullptr && v->is_null() && type == "string") {
            // A required text argument sent as null (Python fails on it inside the tool); optional ones are absent.
            for (const auto& r : parameters["required"].items()) {
                if (r.is_string() && r.str() == key) return fail("invalid", "Argument '" + key + "' must be a string.");
            }
        }
        if (v == nullptr || v->is_null()) continue;
        if (type == "string") {
            if (v->is_string()) {
                if (v->str().find('\0') != std::string::npos && (key == "path" || key == "cwd" || key == "url"))
                    return fail("invalid", "Argument '" + key + "' contains a NUL character.");
            } else if (v->is_number() || v->is_bool()) {
                out.set(key, detail::py_str(*v));
            } else {
                return fail("invalid", "Argument '" + key + "' must be a string.");
            }
        } else if (type == "integer") {
            if (!v->truthy()) {   // Python: int(args.get(k) or default)
                out.set(key, Json());
                continue;
            }
            auto i = detail::py_int(*v);
            if (!i) return fail("invalid", "Argument '" + key + "': " + i.error().message);
            out.set(key, *i);
        } else if (type == "number") {
            if (!v->is_number()) return fail("invalid", "Argument '" + key + "' must be a number.");
        } else if (type == "boolean") {
            out.set(key, v->truthy());
        } else if (type == "array") {
            if (!v->is_array()) return fail("invalid", "Argument '" + key + "' must be a list.");
        } else if (type == "object") {
            if (!v->is_object()) return fail("invalid", "Argument '" + key + "' must be an object.");
        }
        if (const Json* en = spec.find("enum"); en != nullptr && en->is_array()) {
            bool ok = false;
            for (const auto& e : en->items()) ok = ok || e == out[key];
            if (!ok) return fail("invalid", "Argument '" + key + "' is not one of the allowed values.");
        }
    }
    for (std::string_view k : {"path", "cwd"}) {
        if (out[k].is_string() && out[k].str().size() > kMaxPathBytes) return fail("invalid", "The path is too long.");
    }
    return out;
}

Result<app::ToolResult> run_builtin(std::string_view name, const Json& args, const ToolEnv& env) {
    const BuiltinTool* t = builtin(name);
    if (t == nullptr) return tool_error("KeyError", std::string(name));
    auto checked = check_arguments(t->schema["function"]["parameters"], args);
    if (!checked) return tool_error("ValueError", checked.error().message, "invalid");
    try {
        auto r = t->run(*checked, env);
        if (!r) return r;
        r->text = clip(r->text);
        return r;
    } catch (const fs::filesystem_error& e) {   // a path this system cannot express (Windows: text that is not UTF-8)
        return tool_error("OSError", e.code().message());
    }
}

Result<Json> undo_checkpoint(db::Database& db, std::int64_t checkpoint_id, bool force,
                             const std::optional<std::string>& user, const fs::path& data_dir) {
    auto row = db.one("SELECT * FROM checkpoints WHERE id=?", {checkpoint_id});
    if (!row) return std::unexpected(row.error());
    if (!*row || (user && (**row)["user_id"].as_text() != nullptr && *(**row)["user_id"].as_text() != *user))
        return fail("not_found", "That checkpoint no longer exists.", 404);
    const auto& r = **row;
    const std::string path = r["path"].as_text() ? *r["path"].as_text() : std::string();
    if (r["undone"].truthy()) return Json::object({{"ok", true}, {"already", true}, {"path", path}});
    const fs::path p(path);
    if (!data_dir.empty() && inside_any(p, {data_dir}))
        return fail("forbidden", "Astrala's data folder is protected from the file tools. Change settings in the app instead.", 403);
    std::optional<std::string> current;
    if (is_file(p)) {
        auto b = read_bytes(p, kMaxReadFileBytes);
        if (b) current = std::move(*b);
    }
    const std::string after_hash = r["after_hash"].as_text() ? *r["after_hash"].as_text() : std::string();
    if (!force && (!current || detail::sha1_hex(*current) != after_hash))
        return Json::object({{"ok", false}, {"conflict", true}, {"path", path},
                             {"message", "The file changed after this edit. Undo anyway to restore the earlier content."}});
    if (r["existed"].truthy()) {
        const db::Blob* b = r["before"].as_blob();
        std::string bytes = b ? std::string(b->bytes.begin(), b->bytes.end())
                              : (r["before"].as_text() ? *r["before"].as_text() : std::string());
        if (auto w = write_bytes(p, bytes); !w) return fail("io", w.error().message, 500);
    } else {
        std::error_code ec;
        if (fs::exists(fs::symlink_status(p, ec))) fs::remove(p, ec);
    }
    if (auto u = db.execute("UPDATE checkpoints SET undone=1 WHERE id=?", {checkpoint_id}); !u) return std::unexpected(u.error());
    return Json::object({{"ok", true}, {"path", path}, {"restored", r["existed"].truthy()}});
}

}   // namespace astrala::feat_agent
