// Working folders for the Code page. Python reference: astrala/features/codeenv.py (resolve_dir, _is_repo, browse,
// make_dir, project_kinds, git_info, info, load/describe/view/remember), astrala/devtools.py (detect_commands) and
// astrala/gitops.py (env, config_env, SAFE_CONFIG, DRIVER_KEY, _exec, hardening, _global_settings, git, toplevel).
#include "astrala/feat_workspace/codeenv.hpp"

#if !ASTRALA_WINDOWS
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <format>
#include <mutex>
#include <system_error>

#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_workspace/workspace.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"
#include "internal.hpp"

namespace astrala::feat_workspace::codeenv {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {
constexpr std::string_view kProtected = "That folder is protected (keys, system files or Astrala's own data) and cannot be used.";

Error refused(std::string message, int status = 400) {
    const std::string code = status == 404 ? "not_found" : status == 403 ? "forbidden" : status == 409 ? "conflict" : "invalid";
    return Error{code, std::move(message), status};
}

fs::path home() {
#if ASTRALA_WINDOWS
    const char* h = std::getenv("USERPROFILE");
    return fs::path(h != nullptr ? h : "C:\\");
#else
    const char* h = std::getenv("HOME");
    return fs::path(h != nullptr ? h : "/");
#endif
}

bool denied(const fs::path& p, const std::vector<fs::path>& deny) { return feat_agent::inside_any(p, deny); }

bool is_repo(const fs::path& p) {
    std::error_code ec;
    if (fs::is_symlink(p, ec)) return false;
#if ASTRALA_WINDOWS
    return fs::exists(fs::symlink_status(p / ".git", ec));
#else
    struct stat st {};
    return ::lstat((p / ".git").c_str(), &st) == 0;
#endif
}

std::string name_of(const fs::path& p) {
    std::string n = p.filename().string();
    return n.empty() ? p.string() : n;
}
}   // namespace

Result<fs::path> resolve_dir(const Json& path_in, bool choose, const fs::path& data_dir) {
    Json path = path_in;
    if (path.is_null() || (path.is_string() && path.str().empty())) path = home().string();
    if (!path.is_string() || length(path.str()) > kMaxPathChars || path.str().find('\0') != std::string::npos)
        return std::unexpected(refused("Give a folder path."));
    const fs::path raw(feat_agent::expand_user(detail::py_strip(path.str())));
    if (!raw.is_absolute()) return std::unexpected(refused("Give an absolute folder path (starting with / or ~)."));
    std::error_code ec;
    const fs::path p = fs::canonical(raw, ec);
    if (ec) return std::unexpected(refused(std::format("No such folder: {}", path.str()), 404));
    if (!fs::is_directory(p, ec)) return std::unexpected(refused(std::format("Not a folder: {}", path.str())));
    if (denied(p, feat_agent::deny_list(data_dir))) return std::unexpected(refused(std::string(kProtected), 403));
    if (choose && feat_agent::is_root(p)) return std::unexpected(refused("The file-system root cannot be a working folder."));
    return p;
}

Result<Json> browse(const Json& path, bool hidden, const fs::path& data_dir) {
    auto rp = resolve_dir(path, false, data_dir);
    if (!rp) return std::unexpected(rp.error());
    const fs::path& p = *rp;
    const auto deny = feat_agent::deny_list(data_dir);
    std::error_code ec;
    fs::directory_iterator it(p, fs::directory_options::none, ec);
    if (ec) return std::unexpected(refused("This folder cannot be read.", 403));
    std::vector<std::string> names;
    for (; it != fs::directory_iterator(); it.increment(ec)) {
        if (ec) break;
        names.push_back(it->path().filename().string());
        if (names.size() >= kBrowseScanCap) break;
    }
    std::ranges::stable_sort(names, {}, [](const std::string& n) { return to_lower_ascii(n); });
    Json entries = Json::array();
    bool truncated = false;
    for (const auto& n : names) {
        if (n.starts_with(".") && !hidden) continue;
        const fs::path full = p / n;
        const bool link = fs::is_symlink(full, ec);
        if (ec || !fs::is_directory(full, ec) || ec) continue;
        fs::path target = full;
        if (link) {
            target = fs::weakly_canonical(full, ec);
            if (ec) continue;
        }
        if (denied(target, deny)) continue;
        if (entries.size() >= kMaxEntries) {
            truncated = true;
            break;
        }
        entries.push_back(Json::object({{"name", n}, {"path", full.string()}, {"git", link ? false : is_repo(full)},
                                        {"hidden", n.starts_with(".")}, {"link", link}}));
    }
    std::vector<Json> crumbs;
    fs::path cur = p;
    for (int guard = 0; guard < 4096; ++guard) {
        std::string nm = cur.filename().string();
        if (nm.empty()) nm = cur.root_path().string().empty() ? "/" : cur.root_path().string();
        crumbs.push_back(Json::object({{"name", nm}, {"path", cur.string()}}));
        if (cur.parent_path() == cur) break;
        cur = cur.parent_path();
    }
    std::ranges::reverse(crumbs);
    Json crumb_list = Json::array();
    const std::size_t from = crumbs.size() > kCrumbs ? crumbs.size() - kCrumbs : 0;
    for (std::size_t i = from; i < crumbs.size(); ++i) crumb_list.push_back(crumbs[i]);
    const bool at_top = p.parent_path() == p;
    return Json::object({{"path", p.string()}, {"parent", at_top ? Json() : Json(p.parent_path().string())}, {"home", home().string()},
                         {"crumbs", std::move(crumb_list)}, {"entries", std::move(entries)}, {"truncated", truncated},
                         {"usable", !feat_agent::is_root(p)}, {"git", is_repo(p)}});
}

Result<Json> make_dir(const Json& parent, const Json& name, const fs::path& data_dir) {
    auto base = resolve_dir(parent, false, data_dir);
    if (!base) return std::unexpected(base.error());
    const std::string n = name.is_string() ? std::string(detail::py_strip(name.str())) : std::string();
    if (!name.is_string() || !detail::re_match(R"(^[^/\\\x00]{1,255}$)", n) || n == "." || n == "..")
        return std::unexpected(refused("Give a folder name without slashes."));
    const fs::path target = *base / n;
    if (denied(target, feat_agent::deny_list(data_dir))) return std::unexpected(refused("That folder is protected and cannot be created here.", 403));
#if ASTRALA_WINDOWS
    if (!astrala::fs::is_windows_file_name(n)) return std::unexpected(refused("That name cannot be used for a folder on Windows."));
    if (std::error_code mk; !fs::create_directory(target, mk)) {
        if (!mk || mk == std::errc::file_exists) return std::unexpected(refused("A file or folder with that name already exists.", 409));
        if (mk == std::errc::permission_denied) return std::unexpected(refused("No permission to create a folder here.", 403));
        return std::unexpected(Error{"io", std::format("Could not create the folder: {}", mk.message()), 500});
    }
#else
    if (::mkdir(target.c_str(), 0777) != 0) {
        if (errno == EEXIST) return std::unexpected(refused("A file or folder with that name already exists.", 409));
        if (errno == EACCES || errno == EPERM) return std::unexpected(refused("No permission to create a folder here.", 403));
        return std::unexpected(Error{"io", std::format("Could not create the folder: {}", std::generic_category().message(errno)), 500});
    }
#endif
    std::error_code ec;
    const fs::path resolved = fs::canonical(target, ec);
    return Json::object({{"path", ec ? target.string() : resolved.string()}});
}

Json project_kinds(const fs::path& p) {
    static constexpr std::pair<std::string_view, std::string_view> kMarkers[] = {
        {"package.json", "Node.js"}, {"pyproject.toml", "Python"}, {"requirements.txt", "Python"}, {"setup.py", "Python"},
        {"Cargo.toml", "Rust"},      {"go.mod", "Go"},             {"Gemfile", "Ruby"},            {"pom.xml", "Java"},
        {"build.gradle", "Java"},    {"Package.swift", "Swift"},   {"composer.json", "PHP"},       {"CMakeLists.txt", "C/C++"},
        {"Makefile", "Make"},        {"deno.json", "Deno"},        {"pubspec.yaml", "Dart"},       {"mix.exs", "Elixir"}};
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& [marker, kind] : kMarkers)
        if (fs::is_regular_file(p / marker, ec) && std::ranges::find(out, kind) == out.end()) out.emplace_back(kind);
    fs::directory_iterator it(p, fs::directory_options::none, ec);
    std::size_t seen = 0;
    if (!ec) {
        for (; it != fs::directory_iterator() && seen < kListdirScan; it.increment(ec), ++seen) {
            if (ec) break;
            if (it->path().filename().string().ends_with(".xcodeproj")) {
                out.emplace_back("Xcode");
                break;
            }
        }
    }
    Json a = Json::array();
    for (std::size_t i = 0; i < out.size() && i < 6; ++i) a.push_back(out[i]);
    return a;
}

Json detect_commands(const fs::path& root) {
    Json out = Json::array();
    auto add = [&](std::string_view kind, std::vector<std::string> argv, std::string_view source) {
        for (const auto& c : out.items())
            if (c["kind"].str() == kind) return;
        Json a = Json::array();
        for (const auto& x : argv) a.push_back(x);
        out.push_back(Json::object({{"kind", kind}, {"argv", a}, {"command", join(argv, " ")}, {"source", source}}));
    };
    std::error_code ec;
    const auto exists = [&](const fs::path& x) { return fs::exists(x, ec); };
    const fs::path pkg = root / "package.json";
    if (fs::is_regular_file(pkg, ec) && fs::file_size(pkg, ec) < 1'000'000) {
        Json scripts = Json::object();
        if (auto text = detail::read_small(pkg, 1'000'000)) {
            if (auto j = Json::parse(*text); j && j->is_object() && (*j)["scripts"].truthy()) scripts = (*j)["scripts"];
        }
        const std::string runner = exists(root / "pnpm-lock.yaml") ? "pnpm" : exists(root / "yarn.lock") ? "yarn" : "npm";
        const std::pair<std::string_view, std::vector<std::string_view>> kinds[] = {
            {"test", {"test"}}, {"lint", {"lint", "check"}}, {"build", {"build"}}, {"typecheck", {"typecheck", "tsc"}}};
        for (const auto& [kind, names] : kinds) {
            for (auto n : names) {
                if (scripts.is_object() && scripts.contains(n) && detail::rx(R"([\w:.\-]{1,60})").fullmatch(n).value_or(std::nullopt)) {
                    add(kind, {runner, "run", std::string(n)}, "package.json");
                    break;
                }
            }
        }
    }
    const fs::path py = root / "pyproject.toml";
    std::string pytxt;
    if (fs::is_regular_file(py, ec)) {
        if (auto t = detail::read_small(py, 64u << 20)) pytxt = cut(*t, 200'000);
    }
    bool any_py = false;
    if (fs::is_directory(root / "tests", ec)) {
        fs::directory_iterator it(root, fs::directory_options::none, ec);
        std::size_t seen = 0;
        for (; !ec && it != fs::directory_iterator() && seen < 100'000; it.increment(ec), ++seen)
            if (it->path().filename().string().ends_with(".py")) {
                any_py = true;
                break;
            }
    }
    if (!pytxt.empty() || exists(root / "pytest.ini") || exists(root / "setup.cfg") || (fs::is_directory(root / "tests", ec) && any_py)) {
        const std::string python = exists(root / ".venv" / "bin" / "python") ? ".venv/bin/python" : "python3";
        if (pytxt.find("pytest") != std::string::npos || exists(root / "pytest.ini") || fs::is_directory(root / "tests", ec))
            add("test", {python, "-m", "pytest", "-q"}, pytxt.empty() ? "tests/" : "pyproject.toml");
        if (pytxt.find("[tool.ruff") != std::string::npos) add("lint", {python, "-m", "ruff", "check", "."}, "pyproject.toml");
    }
    const fs::path mk = root / "Makefile";
    if (fs::is_regular_file(mk, ec) && fs::file_size(mk, ec) < 500'000) {
        static const auto target_re = textlib::Regex::compile(R"(^([A-Za-z][\w\-]*)\s*:(?!=))", textlib::RegexOptions{8, true});
        std::vector<std::string> targets;
        if (auto text = detail::read_small(mk, 500'000); text && target_re) {
            (void)target_re->for_each(*text, [&](const textlib::Match& m) {
                targets.emplace_back(*m.group(1));
                return true;
            });
        }
        const std::pair<std::string_view, std::vector<std::string_view>> kinds[] = {
            {"test", {"test", "check"}}, {"lint", {"lint"}}, {"build", {"build", "all"}}};
        for (const auto& [kind, names] : kinds) {
            for (auto n : names) {
                if (std::ranges::find(targets, n) != targets.end()) {
                    add(kind, {"make", std::string(n)}, "Makefile");
                    break;
                }
            }
        }
    }
    if (fs::is_regular_file(root / "Cargo.toml", ec)) {
        add("test", {"cargo", "test"}, "Cargo.toml");
        add("lint", {"cargo", "clippy"}, "Cargo.toml");
        add("build", {"cargo", "build"}, "Cargo.toml");
    }
    if (fs::is_regular_file(root / "go.mod", ec)) {
        add("test", {"go", "test", "./..."}, "go.mod");
        add("lint", {"go", "vet", "./..."}, "go.mod");
        add("build", {"go", "build", "./..."}, "go.mod");
    }
    return out;
}

// ------------------------------------------------------------------ hardened git (gitops subset)
namespace {
struct GitRun {
    int code = -1;
    std::string out;
    bool truncated = false;
};

constexpr std::pair<std::string_view, std::string_view> kSafeConfig[] = {
    {"core.hooksPath", "/dev/null"}, {"core.fsmonitor", "false"}, {"core.pager", "cat"}, {"core.editor", "true"},
    {"sequence.editor", "true"}, {"core.sshCommand", "false"}, {"core.askPass", "true"}, {"credential.helper", ""},
    {"protocol.allow", "never"}, {"commit.gpgSign", "false"}, {"tag.gpgSign", "false"}, {"gpg.program", "false"},
    {"log.showSignature", "false"}, {"core.untrackedCache", "false"}, {"submodule.recurse", "false"},
    {"diff.submodule", "short"}, {"status.submoduleSummary", "false"}, {"color.ui", "false"}, {"core.quotePath", "false"},
    {"core.alternateRefsCommand", ""}, {"core.gitProxy", ""}, {"diff.renames", "true"}, {"advice.detachedHead", "false"},
    {"diff.ignoreSubmodules", "all"}, {"diff.external", ""}, {"gc.auto", "0"}, {"maintenance.auto", "false"},
    {"fetch.recurseSubmodules", "false"}, {"push.recurseSubmodules", "no"}, {"interactive.diffFilter", ""},
};
using Pairs = std::vector<std::pair<std::string, std::string>>;

std::string git_binary() {
    const char* path = std::getenv("PATH");
    if (auto p = proc::resolve_executable("git", proc::Lookup::path_lookup, path != nullptr ? path : ""); p) return p->string();
#if ASTRALA_WINDOWS
    return "C:\\Program Files\\Git\\cmd\\git.exe";   // where Git for Windows installs itself
#else
    return "/usr/bin/git";
#endif
}

proc::Environment git_env(bool literal, bool global) {
#if ASTRALA_WINDOWS
    auto e = proc::Environment::from_parent({"PATH", "HOME", "USERPROFILE", "HOMEDRIVE", "HOMEPATH", "TEMP", "TMP", "USERNAME"});
#else
    auto e = proc::Environment::from_parent({"PATH", "HOME", "TMPDIR", "USER", "LOGNAME"});
#endif
    for (const auto& [k, v] : std::initializer_list<std::pair<std::string_view, std::string_view>>{
             {"LC_ALL", "C"}, {"LANG", "C"}, {"GIT_TERMINAL_PROMPT", "0"}, {"GIT_CONFIG_NOSYSTEM", "1"},
             {"GIT_CONFIG_GLOBAL", "/dev/null"}, {"GIT_PAGER", "cat"}, {"PAGER", "cat"}, {"GIT_EDITOR", "true"},
             {"GIT_SEQUENCE_EDITOR", "true"}, {"GIT_ASKPASS", "true"}, {"SSH_ASKPASS", "true"}, {"GIT_OPTIONAL_LOCKS", "0"},
             {"GIT_LITERAL_PATHSPECS", "1"}, {"GIT_NO_REPLACE_OBJECTS", "1"}, {"GIT_ATTR_NOSYSTEM", "1"}, {"GIT_MERGE_AUTOEDIT", "no"}})
        e.set(k, v);
    if (!literal) e.remove("GIT_LITERAL_PATHSPECS");
    if (global) e.remove("GIT_CONFIG_GLOBAL");
    return e;
}

// gitops._exec: stdout read as it arrives (stderr discarded), stopped at the cap or the time limit.
std::optional<GitRun> exec_git(const fs::path& cwd, const std::vector<std::string>& args, const Pairs& config, bool global = false) {
    proc::SpawnOptions o;
    o.argv.push_back(git_binary());
    o.argv.insert(o.argv.end(), args.begin(), args.end());
    o.env = git_env(true, global);
    o.env.set("GIT_CONFIG_COUNT", std::to_string(config.size()));
    for (std::size_t i = 0; i < config.size(); ++i) {
        o.env.set(std::format("GIT_CONFIG_KEY_{}", i), config[i].first);
        o.env.set(std::format("GIT_CONFIG_VALUE_{}", i), config[i].second);
    }
    if (o.env.error()) return std::nullopt;
    o.cwd = cwd;
    o.out = proc::Stdio::pipe();
    o.err = proc::Stdio::null();
    o.group = proc::Group::new_session;
    auto child = proc::Process::spawn(o);
    if (!child) return std::nullopt;
    GitRun r;
    proc::UniqueFd fd = child->take_stdout();
    const auto deadline = Clock::now() + std::chrono::seconds(kGitTimeoutSeconds);
    std::array<char, 65536> buf{};
    bool timed_out = false;
    while (fd.valid()) {
        if (Clock::now() >= deadline) {
            timed_out = true;
            break;
        }
#if ASTRALA_WINDOWS
        auto ready = proc::wait_readable(fd.get(), std::chrono::milliseconds(200));
        if (!ready) break;
        if (!*ready) continue;
        auto got = proc::read_some(fd.get(), buf);
        if (!got) break;
        if (!*got) continue;
        if (**got == 0) break;
        r.out.append(buf.data(), **got);
#else
        pollfd p{fd.get(), POLLIN, 0};
        const int pr = ::poll(&p, 1, 200);
        if (pr < 0 && errno != EINTR) break;
        if (pr <= 0) continue;
        const ssize_t n = ::read(fd.get(), buf.data(), buf.size());
        if (n == 0) break;
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            break;
        }
        r.out.append(buf.data(), static_cast<std::size_t>(n));
#endif
        if (r.out.size() > kGitMaxOutput) {
            r.out.resize(kGitMaxOutput);
            r.truncated = true;
            break;
        }
    }
    fd.reset();
    if (timed_out) {
        child->kill_tree();
        (void)child->wait();
        return std::nullopt;   // GitError("git ... timed out")
    }
    if (r.truncated) child->kill_tree();
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
    auto st = child->wait_for(std::max(left, std::chrono::milliseconds(0)));
    if (!st) {
        child->kill_tree();
        (void)child->wait();
        return std::nullopt;
    }
    r.code = st->returncode();
    return r;
}

Pairs safe_config() {
    Pairs p;
    for (const auto& [k, v] : kSafeConfig) p.emplace_back(k, v);
    return p;
}

// gitops._global_settings: harmless keys of the account's global config (cached for a minute).
Pairs global_settings() {
    static std::mutex mutex;   // guards cache
    static std::optional<std::pair<Clock::time_point, Pairs>> cache;
    std::lock_guard lock(mutex);
    if (cache && cache->first > Clock::now()) return cache->second;
    Pairs out;
    for (std::string_view key : {"user.name", "user.email", "core.excludesFile", "core.autocrlf", "core.eol", "core.safecrlf",
                                 "core.precomposeUnicode", "core.ignoreCase", "init.defaultBranch"}) {
        auto r = exec_git("/", {"config", "--global", "--get", std::string(key)}, safe_config(), true);
        if (!r || r->code != 0) continue;
        std::string val = detail::decode_replace(r->out);
        while (val.ends_with("\n")) val.pop_back();
        if (!val.empty() && val.find('\n') == std::string::npos && val.find('\0') == std::string::npos) out.emplace_back(key, val);
    }
    cache = std::make_pair(Clock::now() + std::chrono::seconds(60), out);
    return out;
}

// gitops.hardening: the fixed overrides plus a no-op for every filter / diff / merge driver command the
// repository's config defines. nullopt = GitError (config unreadable or cannot be made safe).
std::optional<Pairs> hardening(const fs::path& cwd) {
    Pairs pairs = safe_config();
    auto r = exec_git(cwd, {"config", "--list", "-z"}, pairs);
    if (!r || r->code != 0 || r->truncated) return std::nullopt;
    std::vector<std::pair<std::string, std::string>> seen;
    static const auto driver = textlib::Regex::compile(R"(^(filter|diff|merge)\.(.*)\.(clean|smudge|process|textconv|command|driver)$)",
                                                       textlib::RegexOptions{2 | 16, false});
    if (!driver) return std::nullopt;
    for (std::string_view entry : split(r->out, '\0')) {
        const std::string key(entry.substr(0, entry.find('\n')));
        auto m = driver->match(key);
        if (!m || !m->has_value()) continue;
        const std::string kind = to_lower_ascii(*(*m)->group(1));
        const std::string name(*(*m)->group(2));
        if (std::ranges::find(seen, std::make_pair(kind, name)) != seen.end()) continue;
        seen.emplace_back(kind, name);
        if (kind == "filter") {
            for (std::string_view s : {"clean", "smudge", "process"}) pairs.emplace_back(std::format("filter.{}.{}", name, s), "");
            pairs.emplace_back(std::format("filter.{}.required", name), "false");
        } else if (kind == "diff") {
            pairs.emplace_back(std::format("diff.{}.textconv", name), "cat");
            pairs.emplace_back(std::format("diff.{}.command", name), "false");
        } else {
            pairs.emplace_back(std::format("merge.{}.driver", name), "false");
        }
    }
    for (const auto& [k, v] : pairs)
        if (!is_valid_utf8(k) || !is_valid_utf8(v) || k.find('\0') != std::string::npos || v.find('\0') != std::string::npos)
            return std::nullopt;
    const Pairs base = pairs;
    for (const auto& kv : global_settings())
        if (std::ranges::find_if(base, [&](const auto& x) { return x.first == kv.first; }) == base.end()) pairs.push_back(kv);
    return pairs;
}
}   // namespace

Json git_info(const fs::path& p) {
    std::error_code ec;
#if ASTRALA_WINDOWS
    // The way up from the folder ("" or "../"), not --show-toplevel: the Git of MSYS2 prints its own paths ("/c/...").
    auto top = exec_git(p, {"rev-parse", "--show-cdup"}, safe_config());
    if (!top || top->code != 0) return Json();
    const std::string top_text = (p / std::string(detail::py_strip(detail::decode_replace(top->out)))).string();
#else
    auto top = exec_git(p, {"rev-parse", "--show-toplevel"}, safe_config());
    if (!top || top->code != 0) return Json();
    const std::string top_text(detail::py_strip(detail::decode_replace(top->out)));
#endif
    const fs::path root = fs::weakly_canonical(fs::path(top_text), ec);
    const std::string root_s = ec ? top_text : root.string();
    auto unknown = Json::object({{"root", root_s}, {"branch", ""}, {"dirty", nullptr}});
    auto config = hardening(p);
    if (!config) return unknown;
    auto r = exec_git(p, {"--no-pager", "--literal-pathspecs", "status", "--porcelain=v1", "--branch", "--untracked-files=normal"}, *config);
    if (!r || r->code != 0) return unknown;
    const std::string text = detail::decode_replace(r->out);
    std::vector<std::string_view> lines;
    for (auto l : split_lines(text)) lines.push_back(l);
    std::string head = !lines.empty() && lines[0].starts_with("## ") ? std::string(lines[0].substr(3)) : std::string();
    std::string branch = head.substr(0, head.find("..."));
    branch = replace_all(branch, "No commits yet on ", "");
    std::int64_t dirty = 0;
    for (auto l : lines)
        if (!l.empty() && !l.starts_with("## ")) ++dirty;
    return Json::object({{"root", root_s}, {"branch", std::string(detail::py_strip(branch))}, {"dirty", dirty}});
}

Result<Json> info(const Json& path, const fs::path& data_dir) {
    auto p = resolve_dir(path, true, data_dir);
    if (!p) return std::unexpected(p.error());
    Json commands = Json::array();
    for (const auto& c : detect_commands(*p).items()) commands.push_back(Json::object({{"kind", c["kind"]}, {"command", c["command"]}}));
    return Json::object({{"path", p->string()}, {"name", name_of(*p)}, {"git", git_info(*p)}, {"project", project_kinds(*p)},
                         {"commands", std::move(commands)}});
}

// ------------------------------------------------------------------ recent and favourite folders
namespace {
std::string key_of(std::string_view user) { return std::format("codeenv:{}", user); }

Json clean_list(const Json& xs, std::size_t limit) {
    Json out = Json::array();
    for (const auto& x : xs.items()) {
        if (out.size() >= limit) break;
        if (x.is_string()) out.push_back(x);
    }
    return out;
}

Json describe(const std::string& path, const std::vector<fs::path>& deny) {
    const fs::path p(path);
    std::error_code ec;
    bool ok = fs::is_directory(p, ec);
    if (ok) {
        const fs::path r = fs::weakly_canonical(p, ec);
        ok = !ec && !denied(r, deny);
    }
    return Json::object({{"path", path}, {"name", p.filename().string().empty() ? path : p.filename().string()}, {"exists", ok},
                         {"git", ok && is_repo(p)}});
}
}   // namespace

Json load(db::Database& db, std::string_view user) {
    Json raw = detail::kv_get(db, key_of(user));
    if (!raw.is_object()) raw = Json::object();
    return Json::object({{"recent", clean_list(raw["recent"], kMaxRecent)}, {"favourites", clean_list(raw["favourites"], kMaxFavourites)},
                         {"last", raw["last"].is_string() ? raw["last"] : Json("")}});
}

Json view(db::Database& db, std::string_view user, const fs::path& data_dir) {
    const Json s = load(db, user);
    const auto deny = feat_agent::deny_list(data_dir);
    Json recent = Json::array(), fav = Json::array();
    for (const auto& x : s["recent"].items()) recent.push_back(describe(x.str(), deny));
    for (const auto& x : s["favourites"].items()) fav.push_back(describe(x.str(), deny));
    return Json::object({{"recent", std::move(recent)}, {"favourites", std::move(fav)}, {"last", s["last"]}});
}

Result<Json> remember(db::Database& db, std::string_view user, const Json& path, std::string_view action, const fs::path& data_dir) {
    Json s = load(db, user);
    auto without = [](const Json& list, const Json& v) {
        Json out = Json::array();
        for (const auto& x : list.items())
            if (!(x == v)) out.push_back(x);
        return out;
    };
    if (action == "forget") {
        const Json v = path.is_string() ? path : Json("");
        s.set("recent", without(s["recent"], v));
        s.set("favourites", without(s["favourites"], v));
        if (s["last"] == v) s.set("last", "");
    } else if (action == "unfavourite") {
        s.set("favourites", without(s["favourites"], path));
    } else if (action == "use" || action == "favourite") {
        auto p = resolve_dir(path, true, data_dir);
        if (!p) return std::unexpected(p.error());
        const Json v = p->string();
        if (action == "use") {
            Json recent = Json::array();
            recent.push_back(v);
            for (const auto& x : without(s["recent"], v).items())
                if (recent.size() < kMaxRecent) recent.push_back(x);
            s.set("recent", std::move(recent));
            s.set("last", v);
        } else {
            const auto& favs = s["favourites"].items();
            if (std::ranges::find(favs, v) == favs.end()) {
                if (favs.size() >= kMaxFavourites) return std::unexpected(refused(std::format("At most {} favourite folders.", kMaxFavourites)));
                Json f = s["favourites"];
                f.push_back(v);
                s.set("favourites", std::move(f));
            }
        }
    } else {
        return std::unexpected(refused("Unknown action."));
    }
    s.set("updated", detail::now());
    if (auto st = detail::kv_set(db, key_of(user), s); !st) return std::unexpected(st.error());
    return view(db, user, data_dir);
}

}   // namespace astrala::feat_workspace::codeenv
