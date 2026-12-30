// WP-16 feat_devtools: hardened git. Python reference: astrala/gitops.py (2026-12-09, round-6 AG-1 fix included).
#include "astrala/feat_devtools/gitops.hpp"

#include <fcntl.h>
#include <signal.h>
#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <system_error>

#include "astrala/base/encoding.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/proc/line_reader.hpp"
#include "internal.hpp"

namespace astrala::feat_devtools::git {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using detail::cut_chars;
using detail::resolved;
using detail::under_or_equal;

namespace {

#if ASTRALA_WINDOWS
constexpr std::string_view kKeepEnv[] = {"PATH", "HOME", "USERPROFILE", "HOMEDRIVE", "HOMEPATH", "TEMP", "TMP", "USERNAME"};
#else
constexpr std::string_view kKeepEnv[] = {"PATH", "HOME", "TMPDIR", "USER", "LOGNAME"};
#endif
constexpr std::string_view kGlobalKeep[] = {"user.name", "user.email", "core.excludesFile", "core.autocrlf", "core.eol",
                                            "core.safecrlf", "core.precomposeUnicode", "core.ignoreCase",
                                            "init.defaultBranch"};
constexpr std::string_view kDiffFlags[] = {"--no-ext-diff", "--no-textconv", "--no-color", "-M", "--src-prefix=a/",
                                           "--dst-prefix=b/", kSubmoduleFlag};

Error git_error(std::string message, int status = 400) { return Error{"git", std::move(message), status}; }
std::unexpected<Error> gfail(std::string message, int status = 400) {
    return std::unexpected<Error>(git_error(std::move(message), status));
}

#if ASTRALA_WINDOWS
// A temp file deleted when its last handle closes (FILE_FLAG_DELETE_ON_CLOSE; Windows cannot unlink an open file
// away): the parent's handle and the child's duplicate share the file and its position, as a dup'd descriptor does.
Result<proc::UniqueFd> anonymous_temp() {
    std::array<wchar_t, MAX_PATH + 1> dir{};
    const DWORD n = ::GetTempPathW(static_cast<DWORD>(dir.size()), dir.data());
    if (n == 0 || n > dir.size()) return fail("io", "could not create a temporary file", 500);
    for (int attempt = 0; attempt < 8; ++attempt) {
        const std::wstring name = std::wstring(dir.data(), n) + L"astrala-git-" + fs::path(ids::token_hex(8)).wstring();
        HANDLE h = ::CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h != INVALID_HANDLE_VALUE) return proc::UniqueFd(static_cast<int>(reinterpret_cast<std::intptr_t>(h)));   // C API boundary
        if (::GetLastError() != ERROR_FILE_EXISTS) break;
    }
    return fail("io", "could not create a temporary file", 500);
}

HANDLE handle_of(int fd) { return reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(fd)); }   // C API boundary

void rewind(int fd) {
    LARGE_INTEGER zero{};
    (void)::SetFilePointerEx(handle_of(fd), zero, nullptr, FILE_BEGIN);
}

Status write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        DWORD n = 0;
        if (::WriteFile(handle_of(fd), data.data(), static_cast<DWORD>(std::min<std::size_t>(data.size(), 1U << 30)), &n, nullptr) == FALSE)
            return fail("io", "write failed", 500);
        data.remove_prefix(n);
    }
    return {};
}

std::string read_capped(int fd, std::size_t cap) {
    std::string out;
    rewind(fd);
    std::array<char, 8192> buf{};
    while (out.size() < cap) {
        DWORD n = 0;
        if (::ReadFile(handle_of(fd), buf.data(), static_cast<DWORD>(std::min(buf.size(), cap - out.size())), &n, nullptr) == FALSE || n == 0)
            break;
        out.append(buf.data(), n);
    }
    return out;
}
#else
// A temp file that is already unlinked: only the descriptor remains (tempfile.TemporaryFile).
Result<proc::UniqueFd> anonymous_temp() {
    const char* t = std::getenv("TMPDIR");
    std::string dir = (t && *t) ? std::string(t) : std::string("/tmp");
    if (!dir.empty() && dir.back() != '/') dir += '/';
    std::string templ = dir + "astrala-git-XXXXXX";
    const int fd = ::mkstemp(templ.data());
    if (fd < 0) return fail("io", "could not create a temporary file", 500);
    ::unlink(templ.c_str());
    (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    return proc::UniqueFd(fd);
}

Status write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = ::write(fd, data.data(), data.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return fail("io", "write failed", 500);
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return {};
}

std::string read_capped(int fd, std::size_t cap) {
    std::string out;
    (void)::lseek(fd, 0, SEEK_SET);
    std::array<char, 8192> buf{};
    while (out.size() < cap) {
        const ssize_t n = ::read(fd, buf.data(), std::min(buf.size(), cap - out.size()));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        out.append(buf.data(), static_cast<std::size_t>(n));
    }
    return out;
}
#endif

std::string first_non_option(const std::vector<std::string>& argv) {
    for (const auto& a : argv) {
        if (!a.starts_with("-")) return a;
    }
    return {};
}

// Python str.splitlines over the decoded text (enough for git's messages: \n, \r\n, \r).
std::vector<std::string> split_lines(std::string_view s) {
    std::vector<std::string> out;
    std::string cur;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\n' || c == '\r') {
            out.push_back(std::move(cur));
            cur.clear();
            if (c == '\r' && i + 1 < s.size() && s[i + 1] == '\n') ++i;
            continue;
        }
        cur += c;
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

std::string strip(std::string_view s) { return std::string(trim(s)); }

struct GlobalCache {
    std::mutex mu;   // guards entries
    std::map<std::string, std::pair<std::chrono::steady_clock::time_point, ConfigPairs>> entries;
};
GlobalCache& global_cache() {
    static GlobalCache c;
    return c;
}

// _global_settings: plain `git config --global --get <key>` (reading config runs nothing), cached for a minute.
ConfigPairs global_settings() {
#if ASTRALA_WINDOWS
    const char* h = std::getenv("USERPROFILE");
#else
    const char* h = std::getenv("HOME");
#endif
    const std::string home = h ? h : "";
    auto& cache = global_cache();
    {
        std::lock_guard lock(cache.mu);
        auto it = cache.entries.find(home);
        if (it != cache.entries.end() && it->second.first > std::chrono::steady_clock::now()) return it->second.second;
    }
    ConfigPairs out;
    for (auto key : kGlobalKeep) {
        proc::Environment e = env(true);
        e.remove("GIT_CONFIG_GLOBAL");
        proc::SpawnOptions o;
        o.argv = {program().string(), "config", "--global", "--get", std::string(key)};
        o.env = std::move(e);
        o.cwd = "/";
        proc::CaptureLimits lim;
        lim.timeout = 10s;
        lim.head_bytes = 64 * 1024;
        lim.tail_bytes = 0;
        // stdout only matters; run_capture merges stderr, so a failing call (code != 0) is skipped as Python does.
        auto r = proc::run_capture(std::move(o), lim);
        if (!r || r->timed_out || !r->status.success()) continue;
        std::string val = r->head;
        while (!val.empty() && val.back() == '\n') val.pop_back();
        if (!val.empty() && val.find('\n') == std::string::npos && val.find('\0') == std::string::npos)
            out.emplace_back(std::string(key), repair_utf8(val));
    }
    std::lock_guard lock(cache.mu);
    cache.entries[home] = {std::chrono::steady_clock::now() + kGlobalCacheFor, out};
    return out;
}

bool is_hex(std::string_view s) {
    return std::ranges::all_of(s, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
}

}   // namespace

// ------------------------------------------------------------------------------------------------ environment

const ConfigPairs& safe_config() {
    static const ConfigPairs pairs = {
        {"core.hooksPath", "/dev/null"}, {"core.fsmonitor", "false"}, {"core.pager", "cat"}, {"core.editor", "true"},
        {"sequence.editor", "true"}, {"core.sshCommand", "false"}, {"core.askPass", "true"}, {"credential.helper", ""},
        {"protocol.allow", "never"}, {"commit.gpgSign", "false"}, {"tag.gpgSign", "false"}, {"gpg.program", "false"},
        {"log.showSignature", "false"}, {"core.untrackedCache", "false"}, {"submodule.recurse", "false"},
        {"diff.submodule", "short"}, {"status.submoduleSummary", "false"}, {"color.ui", "false"}, {"core.quotePath", "false"},
        {"core.alternateRefsCommand", ""}, {"core.gitProxy", ""}, {"diff.renames", "true"}, {"advice.detachedHead", "false"},
        {"diff.ignoreSubmodules", "all"}, {"diff.external", ""}, {"gc.auto", "0"}, {"maintenance.auto", "false"},
        {"fetch.recurseSubmodules", "false"}, {"push.recurseSubmodules", "no"}, {"interactive.diffFilter", ""},
    };
    return pairs;
}

std::span<const std::string_view> global_keep() noexcept { return kGlobalKeep; }
std::span<const std::string_view> diff_flags() noexcept { return kDiffFlags; }

proc::Environment env(bool literal) {
    proc::Environment e;
    for (auto k : kKeepEnv) e.inherit(k);
    e.set("LC_ALL", "C").set("LANG", "C").set("GIT_TERMINAL_PROMPT", "0").set("GIT_CONFIG_NOSYSTEM", "1")
        .set("GIT_CONFIG_GLOBAL", "/dev/null").set("GIT_PAGER", "cat").set("PAGER", "cat").set("GIT_EDITOR", "true")
        .set("GIT_SEQUENCE_EDITOR", "true").set("GIT_ASKPASS", "true").set("SSH_ASKPASS", "true")
        .set("GIT_OPTIONAL_LOCKS", "0");
    if (literal) e.set("GIT_LITERAL_PATHSPECS", "1");
    e.set("GIT_NO_REPLACE_OBJECTS", "1").set("GIT_ATTR_NOSYSTEM", "1").set("GIT_MERGE_AUTOEDIT", "no");
    return e;
}

void add_config_env(proc::Environment& e, const ConfigPairs& pairs) {
    e.set("GIT_CONFIG_COUNT", std::to_string(pairs.size()));
    for (std::size_t i = 0; i < pairs.size(); ++i) {
        e.set(std::format("GIT_CONFIG_KEY_{}", i), pairs[i].first);
        e.set(std::format("GIT_CONFIG_VALUE_{}", i), pairs[i].second);
    }
}

fs::path program() {
    const char* path = std::getenv("PATH");
    if (auto p = proc::resolve_executable("git", proc::Lookup::path_lookup, path ? path : "")) return *p;
#if ASTRALA_WINDOWS
    return "C:\\Program Files\\Git\\cmd\\git.exe";   // where Git for Windows installs itself
#else
    return "/usr/bin/git";
#endif
}

void clear_global_cache() {
    auto& cache = global_cache();
    std::lock_guard lock(cache.mu);
    cache.entries.clear();
}

// ------------------------------------------------------------------------------------------------ exec

Result<ExecResult> exec(const fs::path& cwd, std::vector<std::string> argv, const ExecOptions& options) {
    if (!options.config) {
        const std::string sub = first_non_option(argv);
        if (sub != "rev-parse" && sub != "config")
            return gfail(std::format("git {} needs the repository hardening.", sub), 500);
    }
    proc::Environment e = env(options.literal);
    add_config_env(e, options.config ? *options.config : safe_config());
    if (e.error()) return gfail("This repository's configuration cannot be made safe (a driver name is not valid text).", 409);
    const std::size_t cap = options.max_output.value_or(kMaxOutput);

    auto fin = anonymous_temp();
    if (!fin) return std::unexpected(fin.error());
    auto ferr = anonymous_temp();
    if (!ferr) return std::unexpected(ferr.error());
    if (auto st = write_all(fin->get(), options.stdin_data); !st) return std::unexpected(st.error());
#if ASTRALA_WINDOWS
    rewind(fin->get());
#else
    (void)::lseek(fin->get(), 0, SEEK_SET);
#endif

    proc::SpawnOptions so;
    so.argv.reserve(argv.size() + 1);
    so.argv.push_back(program().string());
    for (auto& a : argv) so.argv.push_back(std::move(a));
    so.env = std::move(e);
    so.cwd = cwd;
    so.in = proc::Stdio::from_fd(fin->get());
    so.out = proc::Stdio::pipe();
    so.err = proc::Stdio::from_fd(ferr->get());
    so.group = proc::Group::new_session;
    so.kill_group_on_exit = true;
    auto child = proc::Process::spawn(so);
    if (!child) {
        if (child.error().code == "not_found") return gfail("git is not installed on this machine.", 501);
        return gfail(std::format("git could not be started: {}", child.error().message), 500);
    }
    fin->reset();
    proc::UniqueFd out = child->take_stdout();
    const std::string last_arg = so.argv.size() > 1 ? so.argv.back() : std::string();
    const auto deadline = std::chrono::steady_clock::now() + options.timeout;

    std::string data;
    bool truncated = false;
    bool timed_out = false;
    std::array<char, 65536> buf{};
    while (true) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left <= 0ms) {
            timed_out = true;
            break;
        }
#if ASTRALA_WINDOWS
        auto ready = proc::wait_readable(out.get(), std::chrono::milliseconds(std::min<std::int64_t>(left.count(), 1000)));
        if (!ready) break;
        if (!*ready) continue;
        auto got = proc::read_some(out.get(), buf);
        if (!got) break;
        if (!*got) continue;
        if (**got == 0) break;
        const auto len = **got;
#else
        pollfd p{out.get(), POLLIN, 0};
        const int rc = ::poll(&p, 1, static_cast<int>(std::min<std::int64_t>(left.count(), 1000)));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) continue;
        const ssize_t n = ::read(out.get(), buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            break;
        }
        if (n == 0) break;
        const auto len = static_cast<std::size_t>(n);
#endif
        const std::size_t room = cap - data.size();
        if (len >= room) {
            data.append(buf.data(), room);
            truncated = len > room;
            if (!truncated) {
                // Exactly at the cap: is more coming? (Python's os.read(fd, 1) blocks until data or EOF.)
                const auto left2 = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
#if ASTRALA_WINDOWS
                const auto wait = std::chrono::milliseconds(std::max<std::int64_t>(0, std::min<std::int64_t>(left2.count(), 30'000)));
                if (auto more = proc::wait_readable(out.get(), wait); more && *more) {
                    std::array<char, 1> one{};
                    if (auto extra = proc::read_some(out.get(), one); extra && *extra && **extra > 0) truncated = true;
                }
#else
                pollfd q{out.get(), POLLIN, 0};
                if (::poll(&q, 1, static_cast<int>(std::max<std::int64_t>(0, std::min<std::int64_t>(left2.count(), 30'000)))) > 0) {
                    char one = 0;
                    if (::read(out.get(), &one, 1) > 0) truncated = true;
                }
#endif
            }
            break;
        }
        data.append(buf.data(), len);
    }
    out.reset();
    if (timed_out || truncated) child->kill_tree();
    std::optional<proc::ExitStatus> status;
    if (!timed_out) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        auto w = child->wait_for(std::max(left, std::chrono::milliseconds(100)));
        if (w) status = *w;
        else timed_out = !truncated;
    }
    if (!status) {
        child->kill_tree();
        status = child->wait();
    }
    if (timed_out) {
        return gfail(std::format("git {} took longer than {}s and was stopped.", last_arg,
                                 std::chrono::duration_cast<std::chrono::seconds>(options.timeout).count()), 504);
    }
    ExecResult r;
    r.code = truncated ? 0 : status->returncode();
    r.out = std::move(data);
    r.err = repair_utf8(read_capped(ferr->get(), kMaxStderr));
    r.truncated = truncated;
    return r;
}

Result<ConfigPairs> hardening(const fs::path& cwd) {
    ConfigPairs pairs = safe_config();
    auto r = exec(cwd, {"config", "--list", "-z"});
    if (!r || r->code != 0 || r->truncated) {
        if (!r && r.error().status == 501) return std::unexpected(r.error());
        return gfail("This repository's configuration could not be read, so Git is not used on it.", 409);
    }
    std::set<std::pair<std::string, std::string>> seen;
    bool bad_text = false;
    std::string_view rest = r->out;
    while (!rest.empty()) {
        const auto z = rest.find('\0');
        std::string_view entry = rest.substr(0, z);
        rest = z == std::string_view::npos ? std::string_view() : rest.substr(z + 1);
        const std::string_view key = entry.substr(0, entry.find('\n'));
        // DRIVER_KEY: ^(filter|diff|merge)\.(.*)\.(clean|smudge|process|textconv|command|driver)$ (re.I | re.S)
        const auto first = key.find('.');
        const auto last = key.rfind('.');
        if (first == std::string_view::npos || last == first) continue;
        const std::string kind = to_lower_ascii(key.substr(0, first));
        const std::string suffix = to_lower_ascii(key.substr(last + 1));
        if (kind != "filter" && kind != "diff" && kind != "merge") continue;
        static constexpr std::string_view kSuffixes[] = {"clean", "smudge", "process", "textconv", "command", "driver"};
        if (std::ranges::find(kSuffixes, suffix) == std::end(kSuffixes)) continue;
        const std::string name(key.substr(first + 1, last - first - 1));
        if (!seen.emplace(kind, name).second) continue;
        if (!is_valid_utf8(name)) bad_text = true;
        if (kind == "filter") {
            pairs.emplace_back(std::format("filter.{}.clean", name), "");
            pairs.emplace_back(std::format("filter.{}.smudge", name), "");
            pairs.emplace_back(std::format("filter.{}.process", name), "");
            pairs.emplace_back(std::format("filter.{}.required", name), "false");
        } else if (kind == "diff") {
            pairs.emplace_back(std::format("diff.{}.textconv", name), "cat");
            pairs.emplace_back(std::format("diff.{}.command", name), "false");
        } else {
            pairs.emplace_back(std::format("merge.{}.driver", name), "false");
        }
    }
    for (const auto& [k, v] : pairs) {
        if (!is_valid_utf8(k) || !is_valid_utf8(v) || k.find('\0') != std::string::npos) bad_text = true;
    }
    if (bad_text) return gfail("This repository's configuration cannot be made safe (a driver name is not valid text).", 409);
    std::set<std::string> keys;
    for (const auto& [k, v] : pairs) keys.insert(k);
    for (auto& kv : global_settings()) {
        if (!keys.contains(kv.first)) pairs.push_back(kv);
    }
    return pairs;
}

Result<ExecResult> git(const fs::path& cwd, std::vector<std::string> args, const GitOptions& options) {
    std::vector<std::string> argv{"--no-pager"};
    if (options.literal) argv.emplace_back("--literal-pathspecs");
    const std::string sub = args.empty() ? std::string() : args.front();
    for (auto& a : args) argv.push_back(std::move(a));
    auto cfg = hardening(cwd);
    if (!cfg) return std::unexpected(cfg.error());
    ExecOptions eo;
    eo.stdin_data = options.stdin_data;
    eo.timeout = options.timeout;
    eo.literal = options.literal;
    eo.config = std::move(*cfg);
    auto r = exec(cwd, std::move(argv), eo);
    if (!r) return r;
    if (options.check && r->code != 0) {
        std::string msg = strip(r->err);
        if (msg.empty()) msg = strip(repair_utf8(r->out));
        if (msg.empty()) msg = std::format("git {} failed", sub);
        auto lines = split_lines(msg);
        const std::size_t from = lines.size() > 6 ? lines.size() - 6 : 0;
        std::string joined;
        for (std::size_t i = from; i < lines.size(); ++i) {
            if (i > from) joined += '\n';
            joined += lines[i];
        }
        return gfail(cut_chars(joined, kMaxErrorText));
    }
    return r;
}

// ------------------------------------------------------------------------------------------------ validation

Result<std::string> valid_ref(const Json& name) {
    auto bad = [] { return gfail("That is not a valid branch name."); };
    if (!name.is_string()) return bad();
    const std::string& s = name.str();
    if (s.empty() || s.size() > 120 || !std::isalnum(static_cast<unsigned char>(s[0]))) return bad();
    for (char c : s) {
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '/' || c == '-';
        if (!ok || static_cast<unsigned char>(c) >= 0x80) return bad();
    }
    if (s.find("..") != std::string::npos || s.find("//") != std::string::npos || s.ends_with("/") ||
        s.ends_with(".") || s.ends_with(".lock") || s.find("/.") != std::string::npos || s.find("@{") != std::string::npos ||
        s == "HEAD" || s == "FETCH_HEAD" || s == "ORIG_HEAD" || s == "MERGE_HEAD")
        return bad();
    return s;
}

Result<std::string> valid_rev(const Json& rev) {
    if (rev.is_string() && rev.str().size() >= 4 && rev.str().size() <= 64 && is_hex(rev.str())) return rev.str();
    return valid_ref(rev);
}

Result<std::string> rel_path(const fs::path& root, const Json& p, const fs::path& data_dir) {
    if (!p.is_string() || p.str().empty() || p.str().find('\0') != std::string::npos || p.str().size() > kMaxPathBytes)
        return gfail("Bad path.");
    const std::string& s = p.str();
    // pathlib semantics: "" and "." components dropped, an absolute path replaces the root.
    std::vector<std::string> comps;
    for (std::size_t i = 0; i <= s.size();) {
        const auto j = std::min(s.find('/', i), s.size());
        std::string c = s.substr(i, j - i);
        if (!c.empty() && c != ".") comps.push_back(std::move(c));
        i = j + 1;
    }
    fs::path lex = s.starts_with("/") ? fs::path("/") : root;
    for (const auto& c : comps) lex /= c;
    const fs::path full = resolved(lex);
    if (!under_or_equal(full, root) || feat_agent::inside_any(full, {data_dir}))
        return gfail("That path is outside the working directory.", 403);
    // Keep the name git knows (a symlink is a file to git): only the parent is resolved.
    const fs::path parent = resolved(lex.has_relative_path() ? lex.parent_path() : lex);
    if (!under_or_equal(parent, root)) return gfail("That path is outside the working directory.", 403);
    const std::string name = comps.empty() ? std::string() : comps.back();
    // A nested repository has its own config, which this repository's hardening does not cover.
    fs::path probe = name.empty() ? parent : parent / name;
    while (probe != root && under_or_equal(probe, root) && probe != probe.parent_path()) {
#if ASTRALA_WINDOWS
        std::error_code gec;
        if (fs::exists(fs::symlink_status(probe / ".git", gec)))
#else
        struct stat st {};
        if (::lstat((probe / ".git").c_str(), &st) == 0)
#endif
            return gfail("That path is in a nested repository. Open that folder itself to use Git on it.", 409);
        probe = probe.parent_path();
    }
    if (name.empty()) return std::string(".");
    const fs::path rel = (parent / name).lexically_relative(root);
    return rel.empty() ? std::string(".") : rel.generic_string();
}

// ------------------------------------------------------------------------------------------------ repository

std::optional<fs::path> toplevel(const fs::path& root) {
#if ASTRALA_WINDOWS
    // The way up from `root` ("" or "../"), not --show-toplevel: the Git of MSYS2 prints its own paths ("/c/...").
    auto r = exec(root, {"rev-parse", "--show-cdup"});
    if (!r || r->code != 0) return std::nullopt;
    return resolved(resolved(root) / strip(r->out));
#else
    auto r = exec(root, {"rev-parse", "--show-toplevel"});
    if (!r || r->code != 0) return std::nullopt;
    return resolved(fs::path(strip(r->out)));
#endif
}

Result<fs::path> require_repo(const fs::path& root) {
    auto top = toplevel(root);
    if (!top) return gfail("This folder is not a Git repository.", 409);
    if (*top != resolved(root))
        return gfail(std::format("This folder is inside the repository {}. Open that folder to use the Git panel.",
                                 top->string()), 409);
    return *top;
}

bool has_commits(const fs::path& root) {
    auto r = exec(root, {"rev-parse", "--verify", "-q", "HEAD"});
    return r && r->code == 0;
}

Result<Json> status(const fs::path& root) {
    if (auto t = require_repo(root); !t) return std::unexpected(t.error());
    auto r = git(root, {"status", "--porcelain=v1", "-z", "--branch", "--untracked-files=all", std::string(kSubmoduleFlag)});
    if (!r) return std::unexpected(r.error());
    std::vector<std::string_view> parts;
    {
        std::string_view rest = r->out;
        while (true) {
            const auto z = rest.find('\0');
            parts.push_back(rest.substr(0, z));
            if (z == std::string_view::npos) break;
            rest = rest.substr(z + 1);
        }
    }
    Json files = Json::array();
    std::size_t count = 0;
    std::string branch_line;
    for (std::size_t i = 0; i < parts.size();) {
        const std::string e = repair_utf8(parts[i]);
        ++i;
        if (e.empty()) continue;
        if (e.starts_with("## ")) {
            branch_line = e.substr(3);
            continue;
        }
        if (e.size() < 3) continue;
        const char x = e[0], y = e[1];
        const std::string path = e.substr(3);
        Json orig;
        if ((x == 'R' || x == 'C') && i < parts.size()) {
            orig = Json(repair_utf8(parts[i]));
            ++i;
        }
        ++count;
        if (files.size() >= kMaxStatusFiles) continue;
        auto in = [](char c, std::string_view set) { return set.find(c) != std::string_view::npos; };
        files.push_back(Json::object({{"path", path}, {"orig", orig}, {"x", std::string(1, x)}, {"y", std::string(1, y)},
                                      {"untracked", x == '?'}, {"staged", !in(x, " ?!")},
                                      {"unstaged", !in(y, " ?!") || x == '?'},
                                      {"conflicted", x == 'U' || y == 'U' || (x == 'A' && y == 'A') || (x == 'D' && y == 'D')}}));
    }
    std::string head = branch_line.substr(0, branch_line.find("..."));
    constexpr std::string_view kNoCommits = "No commits yet on ";
    if (head.starts_with(kNoCommits)) head = head.substr(kNoCommits.size());
    return Json::object({{"repo", true}, {"branch", head}, {"tracking", branch_line}, {"files", files},
                         {"truncated", count > kMaxStatusFiles}});
}

// ------------------------------------------------------------------------------------------------ diffs

std::int64_t Hunk::added() const {
    return static_cast<std::int64_t>(std::ranges::count_if(lines, [](const std::string& l) { return l.starts_with("+"); }));
}
std::int64_t Hunk::removed() const {
    return static_cast<std::int64_t>(std::ranges::count_if(lines, [](const std::string& l) { return l.starts_with("-"); }));
}

std::string FileDiff::path() const {
    if (new_path && !new_path->empty()) return *new_path;
    if (old_path && !old_path->empty()) return *old_path;
    return {};
}

std::string FileDiff::text() const {
    std::string out;
    bool first = true;
    auto add = [&](const std::string& l) {
        if (!first) out += '\n';
        out += l;
        first = false;
    };
    for (const auto& h : header) add(h);
    for (const auto& h : hunks) {
        add(h.header);
        for (const auto& l : h.lines) add(l);
    }
    return out + "\n";
}

std::string FileDiff::digest() const {
    const auto d = crypto::sha1(text());
    std::string raw(reinterpret_cast<const char*>(d.data()), d.size());   // byte array -> string (C API boundary)
    return hex_encode(raw).substr(0, 16);
}

Result<std::string> FileDiff::hunk_patch(std::int64_t index) const {
    if (binary || rename) return gfail("Binary files and renames are staged or restored as a whole file.");
    if (index < 0 || std::cmp_greater_equal(index, hunks.size())) return gfail("No such hunk.", 404);
    const Hunk& h = hunks[static_cast<std::size_t>(index)];
    std::string out;
    for (const auto& l : header) out += l + "\n";
    out += h.header + "\n";
    for (const auto& l : h.lines) out += l + "\n";
    return out;
}

Json FileDiff::to_json() const {
    std::int64_t added = 0, removed = 0;
    Json hs = Json::array();
    for (std::size_t i = 0; i < hunks.size(); ++i) {
        const auto& h = hunks[i];
        added += h.added();
        removed += h.removed();
        if (i >= kMaxHunks) continue;
        Json lines = Json::array();
        for (std::size_t k = 0; k < h.lines.size() && k < kMaxHunkLines; ++k) lines.push_back(repair_utf8(h.lines[k]));
        hs.push_back(Json::object({{"header", repair_utf8(h.header)}, {"lines", lines}, {"old_start", h.old_start},
                                   {"new_start", h.new_start}, {"added", h.added()}, {"removed", h.removed()}}));
    }
    auto opt = [](const std::optional<std::string>& s) { return s ? Json(repair_utf8(*s)) : Json(); };
    return Json::object({{"path", repair_utf8(path())}, {"old", opt(old_path)}, {"new", opt(new_path)}, {"binary", binary},
                         {"rename", rename}, {"new_file", new_file}, {"deleted", deleted}, {"hash", digest()},
                         {"added", added}, {"removed", removed}, {"hunks", hs}});
}

std::string unquote(std::string_view name) {
    if (!(name.size() >= 2 && name.front() == '"' && name.back() == '"')) return std::string(name);
    const std::string_view body = name.substr(1, name.size() - 2);
    std::string out;
    for (std::size_t i = 0; i < body.size();) {
        const char c = body[i];
        if (c == '\\' && i + 1 < body.size()) {
            const char n = body[i + 1];
            static constexpr std::pair<char, char> kEsc[] = {{'n', 10}, {'t', 9}, {'r', 13}, {'"', 34}, {'\\', 92},
                                                             {'a', 7},  {'b', 8}, {'f', 12}, {'v', 11}};
            bool done = false;
            for (auto [k, v] : kEsc) {
                if (n == k) {
                    out += v;
                    i += 2;
                    done = true;
                    break;
                }
            }
            if (done) continue;
            if (i + 3 < body.size() + 0 && i + 4 <= body.size()) {
                const std::string_view o = body.substr(i + 1, 3);
                if (std::ranges::all_of(o, [](char d) { return d >= '0' && d <= '7'; })) {
                    const int v = (o[0] - '0') * 64 + (o[1] - '0') * 8 + (o[2] - '0');
                    out += static_cast<char>(static_cast<unsigned char>(v & 0xFF));
                    i += 4;
                    continue;
                }
            }
        }
        out += c;
        ++i;
    }
    return out;
}

namespace {

std::optional<std::string> strip_prefix(std::string_view p) {
    std::string s = p.starts_with("\"") ? unquote(p) : unquote(p.substr(0, p.find('\t')));
    if (s == "/dev/null") return std::nullopt;
    if (s.starts_with("a/") || s.starts_with("b/")) return s.substr(2);
    return s;
}

struct HunkHead {
    bool ok = false;
    std::int64_t old_start = 0, new_start = 0, old_len = 1, new_len = 1;
};

// HUNK_RE = ^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@
HunkHead parse_hunk_header(std::string_view s) {
    HunkHead h;
    std::size_t i = 0;
    auto lit = [&](std::string_view t) {
        if (s.substr(i, t.size()) != t) return false;
        i += t.size();
        return true;
    };
    auto num = [&](std::int64_t& v) {
        const std::size_t b = i;
        std::int64_t acc = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            if (acc < (std::int64_t{1} << 50)) acc = acc * 10 + (s[i] - '0');
            ++i;
        }
        v = acc;
        return i > b;
    };
    if (!lit("@@ -") || !num(h.old_start)) return h;
    if (i < s.size() && s[i] == ',') {
        ++i;
        if (!num(h.old_len)) return h;
    }
    if (!lit(" +") || !num(h.new_start)) return h;
    if (i < s.size() && s[i] == ',') {
        ++i;
        if (!num(h.new_len)) return h;
    }
    if (!lit(" @@")) return h;
    h.ok = true;
    return h;
}

bool hunk_done(const Hunk& h) {
    const HunkHead m = parse_hunk_header(h.header);
    if (!m.ok) return true;
    std::int64_t old = 0, neu = 0;
    for (const auto& l : h.lines) {
        const char c = l.empty() ? '\0' : l[0];
        if (c == ' ' || c == '-') ++old;
        if (c == ' ' || c == '+') ++neu;
    }
    return old >= m.old_len && neu >= m.new_len;
}

// ^diff --git (".*?"|\S+) (".*?"|\S+)$
bool parse_git_line(std::string_view ln, std::string& a, std::string& b) {
    std::string_view rest = ln.substr(11);
    auto token = [](std::string_view r, std::size_t& used, bool lazy_quote) -> std::optional<std::string_view> {
        if (r.empty()) return std::nullopt;
        if (r[0] == '"' && lazy_quote) {
            const auto e = r.find('"', 1);
            if (e != std::string_view::npos) {
                used = e + 1;
                return r.substr(0, used);
            }
        }
        std::size_t k = 0;
        while (k < r.size() && !std::isspace(static_cast<unsigned char>(r[k]))) ++k;
        if (k == 0) return std::nullopt;
        used = k;
        return r.substr(0, k);
    };
    // Try the regex's alternatives with backtracking over the first token's lazy quote.
    for (int alt = 0; alt < 2; ++alt) {
        std::size_t u1 = 0;
        auto t1 = token(rest, u1, alt == 0);
        if (!t1) continue;
        if (u1 >= rest.size() || rest[u1] != ' ') {
            if (alt == 0 && rest[0] == '"') {
                // ".*?" may extend to a later quote: scan quotes in order.
                for (std::size_t e = rest.find('"', 1); e != std::string_view::npos; e = rest.find('"', e + 1)) {
                    if (e + 1 < rest.size() && rest[e + 1] == ' ') {
                        std::string_view r2 = rest.substr(e + 2);
                        std::size_t u2 = 0;
                        auto t2 = token(r2, u2, true);
                        if (t2 && u2 == r2.size()) {
                            a = std::string(rest.substr(0, e + 1));
                            b = std::string(*t2);
                            return true;
                        }
                    }
                }
            }
            continue;
        }
        std::string_view r2 = rest.substr(u1 + 1);
        for (int alt2 = 0; alt2 < 2; ++alt2) {
            std::size_t u2 = 0;
            auto t2 = token(r2, u2, alt2 == 0);
            if (t2 && u2 == r2.size()) {
                a = std::string(*t1);
                b = std::string(*t2);
                return true;
            }
            if (alt2 == 0 && !r2.empty() && r2[0] == '"') {
                const auto e = r2.rfind('"');
                if (e == r2.size() - 1 && e > 0) {
                    a = std::string(*t1);
                    b = std::string(r2);
                    return true;
                }
            }
        }
    }
    return false;
}

}   // namespace

std::vector<FileDiff> parse_diff(std::string_view text) {
    std::vector<FileDiff> files;
    std::vector<std::string_view> lines;
    {
        std::string_view rest = text;
        while (true) {
            const auto n = rest.find('\n');
            lines.push_back(rest.substr(0, n));
            if (n == std::string_view::npos) break;
            rest = rest.substr(n + 1);
        }
        if (!lines.empty() && lines.back().empty()) lines.pop_back();
    }
    FileDiff* cur = nullptr;
    Hunk* hunk = nullptr;
    for (std::string_view ln : lines) {
        if (ln.starts_with("diff --git ")) {
            files.emplace_back();
            cur = &files.back();
            hunk = nullptr;
            cur->header.emplace_back(ln);
            std::string a, b;
            if (parse_git_line(ln, a, b)) {
                cur->old_path = strip_prefix(a);
                cur->new_path = strip_prefix(b);
            }
            continue;
        }
        if (cur == nullptr) continue;
        const char c0 = ln.empty() ? '\0' : ln[0];
        if (hunk != nullptr && (c0 == ' ' || c0 == '+' || c0 == '-' || c0 == '\\') &&
            !(ln.starts_with("--- ") && hunk_done(*hunk))) {
            hunk->lines.emplace_back(ln);
            continue;
        }
        if (ln.starts_with("@@")) {
            const HunkHead m = parse_hunk_header(ln);
            cur->hunks.push_back(Hunk{std::string(ln), {}, m.ok ? m.old_start : 0, m.ok ? m.new_start : 0});
            hunk = &cur->hunks.back();
            continue;
        }
        hunk = nullptr;
        cur->header.emplace_back(ln);
        if (ln.starts_with("--- ")) cur->old_path = strip_prefix(ln.substr(4));
        else if (ln.starts_with("+++ ")) cur->new_path = strip_prefix(ln.substr(4));
        else if (ln.starts_with("rename from ")) {
            cur->rename = true;
            cur->old_path = unquote(ln.substr(12));
        } else if (ln.starts_with("rename to ")) {
            cur->rename = true;
            cur->new_path = unquote(ln.substr(10));
        } else if (ln.starts_with("new file mode")) cur->new_file = true;
        else if (ln.starts_with("deleted file mode")) cur->deleted = true;
        else if (ln.starts_with("Binary files ") || ln == "GIT binary patch") cur->binary = true;
    }
    for (auto& f : files) {
        if (f.new_file) f.old_path.reset();
        if (f.deleted) f.new_path.reset();
    }
    return files;
}

namespace {
std::vector<std::string> diff_args(std::string_view first) {
    std::vector<std::string> a{std::string(first)};
    for (auto f : kDiffFlags) a.emplace_back(f);
    return a;
}
}   // namespace

Result<std::vector<FileDiff>> diff(const fs::path& root, bool staged, const std::optional<std::string>& path,
                                   const fs::path& data_dir) {
    if (auto t = require_repo(root); !t) return std::unexpected(t.error());
    auto args = diff_args("diff");
    if (staged) args.emplace_back("--cached");
    args.emplace_back("--");
    if (path && !path->empty()) {
        auto rp = rel_path(root, Json(*path), data_dir);
        if (!rp) return std::unexpected(rp.error());
        args.push_back(*rp);
    }
    auto r = git(root, std::move(args));
    if (!r) return std::unexpected(r.error());
    return parse_diff(r->out);
}

Result<Json> hunk_action(const fs::path& root, const Json& path_in, std::int64_t index, const Json& action,
                         const Json& expect_hash, const fs::path& data_dir) {
    auto path = rel_path(root, path_in, data_dir);
    if (!path) return std::unexpected(path.error());
    const std::string act = action.is_string() ? action.str() : std::string();
    if (act != "stage" && act != "unstage" && act != "discard") return gfail("Unknown action.");
    const bool staged = act == "unstage";
    auto files = diff(root, staged, *path, data_dir);
    if (!files) return std::unexpected(files.error());
    const FileDiff* found = nullptr;
    for (const auto& f : *files) {
        if ((f.new_path && *f.new_path == *path) || (f.old_path && *f.old_path == *path)) {
            found = &f;
            break;
        }
    }
    if (found == nullptr) return gfail("That file has no changes any more. Refresh.", 409);
    if (expect_hash.truthy() && (!expect_hash.is_string() || found->digest() != expect_hash.str()))
        return gfail("The file changed since the diff was shown. Refresh and try again.", 409);
    auto patch = found->hunk_patch(index);
    if (!patch) return std::unexpected(patch.error());
    std::vector<std::string> args;
    if (act == "stage") args = {"apply", "--cached"};
    else if (act == "unstage") args = {"apply", "--cached", "-R"};
    else args = {"apply", "-R"};
    args.emplace_back("--whitespace=nowarn");
    args.emplace_back("-");
    GitOptions o;
    o.stdin_data = *patch;
    if (auto r = git(root, std::move(args), o); !r) return std::unexpected(r.error());
    return Json::object({{"ok", true}, {"path", repair_utf8(*path)}});
}

Result<Json> file_action(const fs::path& root, const Json& paths, const Json& action, const fs::path& data_dir) {
    if (auto t = require_repo(root); !t) return std::unexpected(t.error());
    if (!paths.is_array() || paths.size() == 0 || paths.size() > kMaxFileActionPaths)
        return gfail("Choose at least one file.");
    std::vector<std::string> rels;
    for (const auto& p : paths.items()) {
        auto r = rel_path(root, p, data_dir);
        if (!r) return std::unexpected(r.error());
        rels.push_back(*r);
    }
    const std::string act = action.is_string() ? action.str() : std::string();
    auto with = [&](std::vector<std::string> head, const std::vector<std::string>& tail) {
        head.emplace_back("--");
        head.insert(head.end(), tail.begin(), tail.end());
        return head;
    };
    if (act == "stage") {
        if (auto r = git(root, with({"add", "-A"}, rels)); !r) return std::unexpected(r.error());
    } else if (act == "unstage") {
        auto r = has_commits(root) ? git(root, with({"reset", "-q", "HEAD"}, rels))
                                   : git(root, with({"rm", "--cached", "-q", "-r"}, rels));
        if (!r) return std::unexpected(r.error());
    } else if (act == "discard") {
        auto st = git::status(root);
        if (!st) return std::unexpected(st.error());
        std::map<std::string, bool> untracked_of;
        for (const auto& f : (*st)["files"].items()) untracked_of[f["path"].str()] = f["untracked"].bool_or(false);
        std::vector<std::string> tracked, untracked;
        for (const auto& p : rels) {
            auto it = untracked_of.find(p);
            if (it == untracked_of.end()) continue;
            (it->second ? untracked : tracked).push_back(p);
        }
        if (!tracked.empty()) {
            auto r = has_commits(root) ? git(root, with({"checkout", "-q", "HEAD"}, tracked))
                                       : git(root, with({"rm", "--cached", "-q"}, tracked));
            if (!r) return std::unexpected(r.error());
        }
        for (const auto& p : untracked) {
            const fs::path full = root / p;
#if ASTRALA_WINDOWS
            std::error_code rec;
            const auto sb = fs::symlink_status(full, rec);
            const DWORD a = ::GetFileAttributesW(full.c_str());
            if (fs::is_regular_file(sb) || (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0)) {
                if (!fs::remove(full, rec) || rec) return fail("io", rec.message(), 400);   // a link is removed itself
            }
#else
            struct stat sb {};
            if (::lstat(full.c_str(), &sb) == 0 && (S_ISREG(sb.st_mode) || S_ISLNK(sb.st_mode))) {
                if (::unlink(full.c_str()) != 0) return fail("io", std::format("{}", std::strerror(errno)), 400);
            }
#endif
        }
    } else {
        return gfail("Unknown action.");
    }
    Json out = Json::array();
    for (const auto& r : rels) out.push_back(repair_utf8(r));
    return Json::object({{"ok", true}, {"paths", out}});
}

Result<Json> commit(const fs::path& root, const Json& message) {
    if (auto t = require_repo(root); !t) return std::unexpected(t.error());
    if (!message.is_string() || trim(message.str()).empty() || utf8_length(message.str()) > kMaxCommitMessage)
        return gfail("Write a commit message (at most 20 000 characters).");
    GitOptions o;
    o.stdin_data = message.str();
    if (auto r = git(root, {"commit", "--no-verify", "--no-gpg-sign", "-q", "-F", "-"}, o); !r)
        return std::unexpected(r.error());
    auto sha = git(root, {"rev-parse", "HEAD"});
    if (!sha) return std::unexpected(sha.error());
    return Json::object({{"ok", true}, {"commit", strip(sha->out)}});
}

Result<Json> branches(const fs::path& root) {
    if (auto t = require_repo(root); !t) return std::unexpected(t.error());
    auto r = git(root, {"for-each-ref", "--format=%(refname:short)%00%(objectname:short)%00%(HEAD)", "refs/heads"});
    if (!r) return std::unexpected(r.error());
    Json out = Json::array();
    for (const auto& ln : split_lines(r->out)) {
        std::vector<std::string_view> p;
        std::string_view rest = ln;
        while (true) {
            const auto z = rest.find('\0');
            p.push_back(rest.substr(0, z));
            if (z == std::string_view::npos) break;
            rest = rest.substr(z + 1);
        }
        if (p.size() == 3 && out.size() < kMaxBranches)
            out.push_back(Json::object({{"name", repair_utf8(p[0])}, {"commit", repair_utf8(p[1])}, {"current", p[2] == "*"}}));
    }
    auto st = git::status(root);
    if (!st) return std::unexpected(st.error());
    return Json::object({{"branches", out}, {"current", (*st)["branch"]}});
}

Result<Json> branch(const fs::path& root, const Json& name_in, const Json& action) {
    if (auto t = require_repo(root); !t) return std::unexpected(t.error());
    auto name = valid_ref(name_in);
    if (!name) return std::unexpected(name.error());
    GitOptions nocheck;
    nocheck.check = false;
    auto chk = git(root, {"check-ref-format", "--branch", *name}, nocheck);
    if (!chk) return std::unexpected(chk.error());
    if (chk->code != 0) return gfail("That is not a valid branch name.");
    const std::string act = action.is_string() ? action.str() : std::string();
    if (act == "create") {
        if (auto r = git(root, {"branch", *name}); !r) return std::unexpected(r.error());
        if (auto r = git(root, {"switch", "-q", *name}); !r) return std::unexpected(r.error());
    } else if (act == "switch") {
        auto bs = branches(root);
        if (!bs) return std::unexpected(bs.error());
        bool found = false;
        for (const auto& b : (*bs)["branches"].items()) found = found || b["name"].str() == *name;
        if (!found) return gfail("No such branch.", 404);
        if (auto r = git(root, {"switch", "-q", *name}); !r) return std::unexpected(r.error());
    } else {
        return gfail("Unknown action.");
    }
    return Json::object({{"ok", true}, {"branch", *name}});
}

Result<Json> log(const fs::path& root, std::int64_t n, const std::optional<std::string>& rev) {
    if (auto t = require_repo(root); !t) return std::unexpected(t.error());
    if (!has_commits(root)) return Json::array();
    std::vector<std::string> args{"log", "--no-color", std::format("-n{}", std::clamp<std::int64_t>(n, 1, 500)),
                                  "--format=%H%x00%an%x00%at%x00%s%x1e"};
    if (rev) {
        auto v = valid_rev(Json(*rev));
        if (!v) return std::unexpected(v.error());
        args.push_back(*v);
    }
    args.emplace_back("--");
    auto r = git(root, std::move(args));
    if (!r) return std::unexpected(r.error());
    Json out = Json::array();
    std::string_view rest = r->out;
    while (true) {
        const auto e = rest.find('\x1e');
        std::string_view rec = rest.substr(0, e);
        while (!rec.empty() && rec.front() == '\n') rec.remove_prefix(1);
        while (!rec.empty() && rec.back() == '\n') rec.remove_suffix(1);
        std::vector<std::string_view> p;
        std::string_view rr = rec;
        while (true) {
            const auto z = rr.find('\0');
            p.push_back(rr.substr(0, z));
            if (z == std::string_view::npos) break;
            rr = rr.substr(z + 1);
        }
        if (p.size() == 4) {
            std::int64_t ts = 0;
            for (char c : p[2]) {
                if (c >= '0' && c <= '9' && ts < (std::int64_t{1} << 50)) ts = ts * 10 + (c - '0');
            }
            out.push_back(Json::object({{"commit", repair_utf8(p[0])}, {"author", repair_utf8(p[1])}, {"ts", ts},
                                        {"subject", repair_utf8(p[3])}}));
        }
        if (e == std::string_view::npos) break;
        rest = rest.substr(e + 1);
    }
    return out;
}

Result<Json> show(const fs::path& root, const Json& rev_in) {
    if (auto t = require_repo(root); !t) return std::unexpected(t.error());
    auto rev = valid_rev(rev_in);
    if (!rev) return std::unexpected(rev.error());
    auto meta = git(root, {"show", "-s", "--format=%H%x00%an%x00%at%x00%B", *rev, "--"});
    if (!meta) return std::unexpected(meta.error());
    auto args = diff_args("show");
    args.emplace_back("--format=");
    args.push_back(*rev);
    args.emplace_back("--");
    auto d = git(root, std::move(args));
    if (!d) return std::unexpected(d.error());
    std::vector<std::string> m;
    {
        std::string_view rest = meta->out;
        while (true) {
            const auto z = rest.find('\0');
            m.emplace_back(rest.substr(0, z));
            if (z == std::string_view::npos) break;
            rest = rest.substr(z + 1);
        }
    }
    std::int64_t ts = 0;
    if (m.size() > 2 && !m[2].empty() && std::ranges::all_of(m[2], [](char c) { return c >= '0' && c <= '9'; })) {
        for (char c : m[2]) {
            if (ts < (std::int64_t{1} << 50)) ts = ts * 10 + (c - '0');
        }
    }
    Json files = Json::array();
    const auto parsed = parse_diff(d->out);
    for (std::size_t i = 0; i < parsed.size() && i < kMaxDiffFiles; ++i) files.push_back(parsed[i].to_json());
    return Json::object({{"commit", repair_utf8(m[0])}, {"author", m.size() > 1 ? repair_utf8(m[1]) : std::string()},
                         {"ts", ts}, {"message", m.size() > 3 ? strip(repair_utf8(m[3])) : std::string()}, {"files", files}});
}

Result<Json> stash_list(const fs::path& root) {
    if (auto t = require_repo(root); !t) return std::unexpected(t.error());
    auto r = git(root, {"stash", "list", "--format=%gd%x00%s"});
    if (!r) return std::unexpected(r.error());
    Json out = Json::array();
    for (const auto& ln : split_lines(r->out)) {
        const auto z = ln.find('\0');
        if (z == std::string::npos || ln.find('\0', z + 1) != std::string::npos) continue;
        const std::string_view head = std::string_view(ln).substr(0, z);
        if (!head.starts_with("stash@{")) continue;
        std::size_t i = 7;
        std::int64_t idx = 0;
        const std::size_t b = i;
        while (i < head.size() && head[i] >= '0' && head[i] <= '9') {
            if (idx < (std::int64_t{1} << 40)) idx = idx * 10 + (head[i] - '0');
            ++i;
        }
        if (i == b || i >= head.size() || head[i] != '}') continue;
        out.push_back(Json::object({{"index", idx}, {"message", repair_utf8(ln.substr(z + 1))}}));
    }
    return out;
}

bool has_gitlinks(const fs::path& root) {
    auto cfg = hardening(root);
    if (!cfg) return true;
    ExecOptions o;
    o.config = std::move(*cfg);
    o.max_output = kGitlinkScanOutput;
    auto r = exec(root, {"ls-files", "--stage", "-z"}, o);
    if (!r || r->code != 0 || r->truncated) return true;   // cannot tell: treat as "yes"
    std::string_view rest = r->out;
    while (!rest.empty()) {
        if (rest.starts_with("160000 ")) return true;
        const auto z = rest.find('\0');
        if (z == std::string_view::npos) break;
        rest = rest.substr(z + 1);
    }
    return false;
}

Result<Json> stash(const fs::path& root, const Json& action, const Json& index, const Json& message, bool untracked) {
    if (auto t = require_repo(root); !t) return std::unexpected(t.error());
    const std::string act = action.is_string() ? action.str() : std::string();
    if (act == "push") {
        if (has_gitlinks(root))
            return gfail("Stash is not available here: this repository contains nested repositories (submodules), "
                         "and stashing would run Git inside them.", 409);
        std::vector<std::string> args{"stash", "push", "-q"};
        if (untracked) args.emplace_back("-u");
        if (message.truthy()) {
            if (!message.is_string() || utf8_length(message.str()) > kMaxStashMessage ||
                message.str().find('\n') != std::string::npos)
                return gfail("The stash message is one line of at most 500 characters.");
            args.emplace_back("-m");
            args.push_back(message.str());
        }
        if (auto r = git(root, std::move(args)); !r) return std::unexpected(r.error());
        return Json::object({{"ok", true}});
    }
    if (act != "pop" && act != "apply" && act != "drop") return gfail("Unknown action.");
    std::int64_t idx = 0;
    if (index.is_int() || (index.is_number() && index.double_or(0.5) == static_cast<double>(index.int_or(0)))) {
        idx = index.int_or(0);
    } else if (index.is_bool()) {
        idx = index.bool_or(false) ? 1 : 0;
    } else if (index.is_number()) {
        idx = static_cast<std::int64_t>(index.double_or(0));   // int(1.7) == 1
    } else if (index.is_string()) {
        const std::string t = strip(index.str());
        std::size_t i = (t.starts_with("-") || t.starts_with("+")) ? 1 : 0;
        if (i >= t.size() || !std::ranges::all_of(t.substr(i), [](char c) { return (c >= '0' && c <= '9') || c == '_'; }))
            return gfail("Bad stash index.");
        if (t.size() > 12) return gfail("No such stash.", 404);
        for (; i < t.size(); ++i) {
            if (t[i] != '_') idx = idx * 10 + (t[i] - '0');
        }
        if (t.starts_with("-")) idx = -idx;
    } else if (!index.is_null()) {
        return gfail("Bad stash index.");
    }
    if (idx < 0 || idx >= 10'000) return gfail("No such stash.", 404);
    auto list = stash_list(root);
    if (!list) return std::unexpected(list.error());
    bool found = false;
    for (const auto& s : list->items()) found = found || s["index"].int_or(-1) == idx;
    if (!found) return gfail("No such stash.", 404);
    if (auto r = git(root, {"stash", act, "-q", std::format("stash@{{{}}}", idx)}); !r) return std::unexpected(r.error());
    return Json::object({{"ok", true}});
}

Result<std::string> staged_patch(const fs::path& root, std::size_t limit) {
    std::vector<std::string> args{"diff", "--cached"};
    for (auto f : kDiffFlags) args.emplace_back(f);
    args.emplace_back("--stat");
    args.emplace_back("-p");
    args.emplace_back("--");
    auto r = git(root, std::move(args));
    if (!r) return std::unexpected(r.error());
    std::string text = repair_utf8(r->out);
    if (utf8_length(text) <= limit) return text;
    return cut_chars(text, limit) + "\n[... diff truncated ...]";
}

}   // namespace astrala::feat_devtools::git
