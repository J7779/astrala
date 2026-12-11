// HelperHost over proc::Helper (ARCHITECTURE §8). The MLX provider and the one-job model workers (audiogen, threed)
// were removed with MLX (2026-12-10): models run in the C++ engines (llama.cpp, whisper.cpp, stable-diffusion.cpp,
// acestep.cpp). Python matched: astrala/modelsafety.py harden_env, astrala/tools.py inside_any.
#include "astrala/feat_helpers/host.hpp"

#if ASTRALA_WINDOWS
#include <process.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cwctype>
#include <cerrno>
#include <cstdlib>
#include <format>
#include <set>
#include <system_error>
#include <utility>

#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/platform/paths.hpp"
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"

namespace astrala::feat_helpers {

namespace stdfs = std::filesystem;
using Clock = std::chrono::steady_clock;

struct ProcessHelperHost::Entry {
    app::HelperSpec spec;
    std::shared_ptr<proc::Helper> helper;
    stdfs::path profile;                 // sandbox profile file of this helper (removed with it)
    Clock::time_point last_use{};
    std::uint64_t crashes_seen = 0;
};

namespace {

bool valid_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > kMaxHelperNameBytes) return false;
    return std::ranges::all_of(name, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

bool absolute_path(const std::string& p) {
#if ASTRALA_WINDOWS
    return stdfs::path(p).is_absolute();
#else
    return p.front() == '/';
#endif
}

bool is_executable_file(const stdfs::path& p) {
    std::error_code ec;
#if ASTRALA_WINDOWS
    // Windows has no execute bit: a regular file (not a reparse point) named .exe.
    std::wstring ext = p.extension().wstring();
    for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    return stdfs::is_regular_file(stdfs::symlink_status(p, ec)) && ext == L".exe";
#else
    // The mode bits too: some file systems (Docker Desktop's shared folders) answer access(X_OK) with yes for every file.
    const auto perms = stdfs::status(p, ec).permissions();
    const bool any_x = (perms & (stdfs::perms::owner_exec | stdfs::perms::group_exec | stdfs::perms::others_exec)) != stdfs::perms::none;
    return stdfs::is_regular_file(p, ec) && any_x && ::access(p.c_str(), X_OK) == 0;
#endif
}

// A path is placed in an SBPL string literal: refuse anything that could end or bend the literal.
bool sbpl_safe(const std::string& s) noexcept {
#if ASTRALA_WINDOWS
    // No SBPL on Windows: an absolute path (drive or UNC) without control characters or quotes.
    if (s.empty() || !stdfs::path(s).is_absolute()) return false;
    return std::ranges::none_of(s, [](char c) { return c == '"' || static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
#else
    if (s.empty() || s.front() != '/') return false;
    return std::ranges::none_of(s, [](char c) {
        return c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
    });
#endif
}

#if !ASTRALA_WINDOWS
[[maybe_unused]] Status write_new_file(const stdfs::path& path, std::string_view text) {   // macOS: the SBPL file
    int raw = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (raw < 0) return fail("io", std::format("Cannot write {}: {}", path.string(), std::strerror(errno)));
    proc::UniqueFd fd(raw);
    return proc::write_all(fd.get(), text, std::chrono::milliseconds{5'000});
}
#endif

long long self_pid() noexcept {
#if ASTRALA_WINDOWS
    return static_cast<long long>(::_getpid());
#else
    return static_cast<long long>(::getpid());
#endif
}

std::string helper_unavailable(std::string_view name, std::string_view why) {
    return std::format("The {} helper is not available: {}", name, why);
}

}   // namespace

ProcessHelperHost::ProcessHelperHost(HostOptions options) : options_(std::move(options)) {
    if (!options_.work.empty()) {
        (void)fs::create_directories(options_.work / "tmp", 0700);
        (void)fs::create_directories(options_.work / "profiles", 0700);
    }
    sweeper_ = std::jthread([this](std::stop_token st) { sweep(st); });
}

ProcessHelperHost::~ProcessHelperHost() {
    sweeper_.request_stop();
    if (sweeper_.joinable()) sweeper_.join();
    stop_all();
}

Clock::time_point ProcessHelperHost::now() const { return options_.now ? options_.now() : Clock::now(); }

stdfs::path ProcessHelperHost::helpers_dir() const {
    if (!options_.helpers_dir.empty()) return options_.helpers_dir;
    if (options_.read_environment) {
        if (const char* v = std::getenv(std::string(kHelpersDirEnv).c_str()); v != nullptr && *v != '\0' && absolute_path(v)) return stdfs::path(v);
    }
    auto exe = proc::current_executable();
    if (!exe) return {};
    const stdfs::path dir = exe->parent_path();
    std::error_code ec;
    if (stdfs::is_directory(dir.parent_path() / "Helpers", ec)) return dir.parent_path() / "Helpers";
    return dir.parent_path().parent_path() / "helpers";
}

std::string ProcessHelperHost::program(std::string_view name) const {
    const stdfs::path dir = helpers_dir();
#if ASTRALA_WINDOWS
    return dir.empty() ? std::string() : (dir / (std::string(name) + ".exe")).string();
#else
    return dir.empty() ? std::string() : (dir / std::string(name)).string();
#endif
}

std::string ProcessHelperHost::sandbox_profile(const stdfs::path& temp_root, const std::optional<stdfs::path>& writable,
                                               bool network, bool fork) {
    std::string out = "(version 1)\n(allow default)\n";
    if (!network) out += "(deny network*)\n";
    if (!fork) out += "(deny process-fork)\n";
    // Writes only inside the helper's temp root, the caller's writable folder, /dev/null and the system's per-user
    // temp/cache folders (Metal shader cache). Everything else on disk is read-only for a helper.
    out += "(deny file-write*)\n(allow file-write*\n";
    out += std::format("  (subpath \"{}\")\n", temp_root.string());
    if (writable) out += std::format("  (subpath \"{}\")\n", writable->string());
    out += "  (subpath \"/private/var/folders\")\n  (literal \"/dev/null\")\n  (literal \"/dev/dtracehelper\")\n"
           "  (regex #\"^/dev/tty\"))\n";
    return out;
}

Result<proc::HelperConfig> ProcessHelperHost::build(const app::HelperSpec& spec, bool for_once, bool write_profile) const {
    if (!valid_name(spec.name)) return fail("invalid", "Invalid helper name.");
#if !ASTRALA_MACOS
    if (std::ranges::find(kJavaScriptHelpers, std::string_view(spec.name)) != std::end(kJavaScriptHelpers))
        return fail("unavailable", helper_unavailable(spec.name, kNoJavaScript), 503);
#endif
    if (spec.env.size() > kMaxHelperEnv || spec.extra_args.size() > kMaxHelperExtraArgs)
        return fail("invalid", "Too many helper arguments.");
    std::string prog = spec.program.empty() ? program(spec.name) : spec.program;
    std::error_code ec;
    if (prog.empty() || !absolute_path(prog) || !stdfs::is_regular_file(prog, ec))
        return fail("unavailable", helper_unavailable(spec.name, "its program is missing."), 503);
    if (!is_executable_file(prog)) return fail("unavailable", helper_unavailable(spec.name, "its program is not executable."), 503);

    proc::HelperConfig cfg;
    cfg.name = spec.name;
    cfg.argv = {prog};   // a C++ helper program (no interpreter)
    for (const auto& a : spec.extra_args) {
        if (!proc::is_safe_argument(a, {.allow_leading_dash = true, .allow_empty = true}))
            return fail("invalid", "Unsafe helper argument.");
        cfg.argv.push_back(a);
    }
    proc::Environment env = proc::Environment::engine();
    env.set("HF_HOME", platform::child_hf_home()).set("HF_HUB_CACHE", platform::child_hf_hub_cache());   // Astrala's cache, never the user's
    env.harden_for_models();
    env.set("HF_HUB_OFFLINE", "1").set("TRANSFORMERS_OFFLINE", "1").set("HF_DATASETS_OFFLINE", "1");
    env.set("DO_NOT_TRACK", "1");
    env.set("TOKENIZERS_PARALLELISM", "false");
    std::optional<stdfs::path> writable;
    for (const auto& [k, v] : spec.env) {
        if (proc::env_name_looks_secret(k) || (text::istarts_with(k, "ASTRALA_HELPER_") && k != kWritableDirEnv))
            return fail("invalid", std::format("The helper environment may not carry {}.", k));
        if (k == kWritableDirEnv) {
            stdfs::path w(v);
            if (!w.is_absolute() || !stdfs::is_directory(w, ec) || stdfs::is_symlink(w, ec) || !sbpl_safe(v))
                return fail("invalid", "The helper's writable folder must be an existing absolute folder.");
            writable = stdfs::canonical(w, ec);
            if (ec) return fail("invalid", "The helper's writable folder cannot be resolved.");
        }
        env.set(k, v);
    }
    if (env.error()) return std::unexpected(*env.error());
    cfg.env = std::move(env);
    if (!options_.logs.empty()) cfg.log_path = options_.logs / std::format("helper-{}.log", spec.name);
    stdfs::path temp_root = options_.work.empty() ? stdfs::path{} : options_.work / "tmp";
    if (!temp_root.empty()) {
        if (auto st = fs::create_directories(temp_root, 0700); !st) return std::unexpected(st.error());
        temp_root = stdfs::canonical(temp_root, ec);
        if (ec) return fail("io", "The helper temp folder cannot be resolved.");
    }
    cfg.temp_root = temp_root;
    cfg.request_timeout = std::chrono::duration_cast<std::chrono::milliseconds>(spec.request_timeout);
    if (spec.max_resident_bytes) cfg.memory_limit = *spec.max_resident_bytes;
    (void)for_once;

    const bool self_sandboxed = std::ranges::find(kSelfSandboxedHelpers, std::string_view(spec.name)) !=
                                std::end(kSelfSandboxedHelpers);
    if (options_.sandbox && !self_sandboxed) {
        if (temp_root.empty()) return fail("unavailable", helper_unavailable(spec.name, "no work folder."), 503);
#if ASTRALA_MACOS
        if (!is_executable_file(std::string(kSandboxExec)))
            return fail("unavailable", helper_unavailable(spec.name, "sandbox-exec is missing."), 503);
#else
        if (auto st = proc::sandbox_available(); !st)
            return fail("unavailable", helper_unavailable(spec.name, st.error().message), 503);
#endif
        if (!sbpl_safe(temp_root.string())) return fail("invalid", "The helper temp folder has an unsafe name.");
        // No helper opens connections itself (custom_tool asks the core: helperkit/customtool_http.hpp); the helpers
        // that run code written by the model or the customer may not create processes either.
        const bool fork = std::ranges::find(kNoForkHelpers, std::string_view(spec.name)) == std::end(kNoForkHelpers);
        std::string profile = sandbox_profile(temp_root, writable, /*network=*/false, fork);
        stdfs::path file;
        {
            std::lock_guard lk(mu_);
            file = options_.work / "profiles" / std::format("{}-{}-{}.sb", spec.name, self_pid(), ++profile_counter_);
        }
#if ASTRALA_MACOS
        if (write_profile) {
            if (auto st = write_new_file(file, profile); !st) return std::unexpected(st.error());
        }
        std::vector<std::string> argv = {std::string(kSandboxExec), "-f", file.string()};
        argv.insert(argv.end(), cfg.argv.begin(), cfg.argv.end());
        cfg.argv = std::move(argv);
#else
        // bubblewrap: the program, the helper's temp root and writable folder, the model caches named in its
        // environment; nothing else of the disk, no network, and for kNoForkHelpers no new processes.
        proc::SandboxPolicy policy;
        policy.seatbelt = std::move(profile);
        policy.files = proc::SandboxPolicy::Files::listed;
        policy.network = proc::SandboxPolicy::Network::none;
        policy.fork = fork;
        policy.write.push_back(temp_root);
        if (writable) policy.write.push_back(*writable);
        for (const auto& c : {platform::child_hf_home(), platform::child_hf_hub_cache()}) {
            if (!c.empty() && absolute_path(c)) policy.read.emplace_back(c);
        }
        if (write_profile) {
            std::error_code mk;
            stdfs::create_directories(file.parent_path(), mk);
        }
        proc::SpawnOptions so;
        so.argv = cfg.argv;
        so.env = cfg.env;
        auto wrapped = proc::wrap_in_sandbox(std::move(so), policy, file, write_profile);
        if (!wrapped) return fail("unavailable", helper_unavailable(spec.name, wrapped.error().message), 503);
        cfg.argv = std::move(wrapped->argv);
        cfg.child_files = std::move(wrapped->child_files);
#if ASTRALA_WINDOWS
        cfg.sandbox = std::move(wrapped->sandbox);   // Windows confines the process itself (proc/sandbox_windows.cpp)
#endif
#endif
    }
    if (options_.tune) options_.tune(cfg);
    return cfg;
}

Result<proc::HelperConfig> ProcessHelperHost::config_for(const app::HelperSpec& spec, bool for_once) const {
    return build(spec, for_once, false);
}

namespace {
stdfs::path profile_of(const proc::HelperConfig& cfg) {
    if (cfg.argv.size() > 3 && cfg.argv[0] == kSandboxExec && cfg.argv[1] == "-f") return cfg.argv[2];
    if (!cfg.argv.empty() && cfg.argv[0] == proc::kBubblewrap && !cfg.child_files.empty()) return cfg.child_files.back();
    return {};
}
void remove_quietly(const stdfs::path& p) {
    if (p.empty()) return;
    std::error_code ec;
    stdfs::remove(p, ec);
}
}   // namespace

Result<std::shared_ptr<proc::Helper>> ProcessHelperHost::shared(const app::HelperSpec& spec) {
    if (!valid_name(spec.name)) return fail("invalid", "Invalid helper name.");
    std::shared_ptr<Entry> drop;   // shut down outside the lock
    {
        std::lock_guard lk(mu_);
        const auto t = now();
        if (auto b = blocked_until_.find(spec.name); b != blocked_until_.end()) {
            if (t < b->second)
                return fail("unavailable", helper_unavailable(spec.name,
                            "it stopped working several times in a row and is paused for a few minutes."), 503);
            blocked_until_.erase(b);
            crash_times_.erase(std::string(spec.name));
        }
        if (auto it = entries_.find(spec.name); it != entries_.end()) {
            auto& e = *it->second;
            const auto st = e.helper->status();
            auto& times = crash_times_[spec.name];
            for (std::uint64_t i = e.crashes_seen; i < st.crashes; ++i) times.push_back(t);
            e.crashes_seen = st.crashes;
            std::erase_if(times, [&](Clock::time_point x) { return t - x > app::kHelperRestartWindow; });
            if (times.size() > static_cast<std::size_t>(app::kHelperMaxRestarts)) {
                blocked_until_[spec.name] = t + kHelperBlockedFor;
                drop = it->second;
                entries_.erase(it);
            } else {
                e.last_use = t;
                return e.helper;
            }
        }
    }
    if (drop) {
        drop->helper->shutdown();
        remove_quietly(drop->profile);
        return fail("unavailable", helper_unavailable(spec.name,
                    "it stopped working several times in a row and is paused for a few minutes."), 503);
    }
    auto cfg = build(spec, false, true);
    if (!cfg) return std::unexpected(cfg.error());
    auto entry = std::make_shared<Entry>();
    entry->spec = spec;
    entry->profile = profile_of(*cfg);
    entry->helper = std::make_shared<proc::Helper>(std::move(*cfg));
    entry->last_use = now();
    std::lock_guard lk(mu_);
    auto [it, inserted] = entries_.try_emplace(spec.name, entry);
    if (!inserted) {          // another thread made it first: theirs wins (its spec too)
        remove_quietly(entry->profile);
        it->second->last_use = now();
        return it->second->helper;
    }
    return entry->helper;
}

Result<std::unique_ptr<proc::Helper>> ProcessHelperHost::once(const app::HelperSpec& spec) {
    auto cfg = build(spec, true, true);
    if (!cfg) return std::unexpected(cfg.error());
    stdfs::path profile = profile_of(*cfg);
    auto helper = std::make_unique<proc::Helper>(std::move(*cfg));
    auto st = helper->start();
    // The profile is read by sandbox-exec when the process starts; a one-job helper never restarts.
    remove_quietly(profile);
    if (!st) {
        helper->shutdown();
        return std::unexpected(st.error());
    }
    return helper;
}

Json ProcessHelperHost::status() const {
    std::vector<std::pair<std::string, std::shared_ptr<Entry>>> list;
    std::map<std::string, bool, std::less<>> blocked;
    {
        std::lock_guard lk(mu_);
        for (const auto& [k, v] : entries_) list.emplace_back(k, v);
        const auto t = now();
        for (const auto& [k, v] : blocked_until_) blocked[k] = t < v;
    }
    Json out = Json::array();
    for (const auto& [name, e] : list) {
        const auto st = e->helper->status();
        out.push_back(Json::object({{"name", name}, {"running", st.running},
                                    {"pid", st.running ? Json(static_cast<long long>(st.pid)) : Json()},
                                    {"starts", static_cast<unsigned long long>(st.starts)},
                                    {"crashes", static_cast<unsigned long long>(st.crashes)},
                                    {"last_error", st.last_error.empty() ? Json() : Json(st.last_error)}}));
    }
    for (const auto& [name, on] : blocked) {
        if (!on) continue;
        out.push_back(Json::object({{"name", name}, {"running", false}, {"pid", Json()}, {"starts", 0},
                                    {"crashes", 0}, {"last_error", "paused after repeated crashes"}}));
    }
    return out;
}

void ProcessHelperHost::stop_all() noexcept {
    std::map<std::string, std::shared_ptr<Entry>, std::less<>> all;
    {
        std::lock_guard lk(mu_);
        all.swap(entries_);
    }
    for (auto& [name, e] : all) {
        e->helper->shutdown();
        remove_quietly(e->profile);
    }
}

void ProcessHelperHost::reset(std::string_view name) {
    std::lock_guard lk(mu_);
    if (auto it = blocked_until_.find(name); it != blocked_until_.end()) blocked_until_.erase(it);
    if (auto it = crash_times_.find(name); it != crash_times_.end()) crash_times_.erase(it);
}

void ProcessHelperHost::sweep(std::stop_token stop) {
    std::mutex wait_mu;
    std::condition_variable_any cv;
    while (!stop.stop_requested()) {
        {
            std::unique_lock lk(wait_mu);
            cv.wait_for(lk, stop, kIdleSweep, [] { return false; });
        }
        if (stop.stop_requested()) return;
        std::vector<std::shared_ptr<Entry>> idle;
        {
            std::lock_guard lk(mu_);
            const auto t = now();
            for (auto it = entries_.begin(); it != entries_.end();) {
                auto& e = *it->second;
                // Idle = not used for idle_stop and nobody but the host holds the helper (no call in flight).
                if (e.helper.use_count() == 1 && t - e.last_use >= e.spec.idle_stop) {
                    idle.push_back(it->second);
                    it = entries_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto& e : idle) {
            e->helper->shutdown();
            remove_quietly(e->profile);
        }
    }
}

// ------------------------------------------------------------------------------------------- contained_file

Result<stdfs::path> contained_file(const stdfs::path& root, std::string_view path) {
#if ASTRALA_WINDOWS
    // Same rules with Windows identities: the file itself must be a regular file (a reparse point is refused, as lstat
    // refuses a symlink), and one ancestor of its resolved path must be the root folder itself (fs::equivalent compares
    // volume serial and file index, as st_dev/st_ino do).
    if (path.empty() || path.size() > 4096 || path.find('\0') != std::string_view::npos ||
        !stdfs::path(std::string(path)).is_absolute())
        return fail("forbidden", "The helper returned a path outside its folder.", 403);
    std::error_code ec;
    if (!stdfs::is_directory(stdfs::symlink_status(root, ec))) return fail("forbidden", "The helper's folder is gone.", 403);
    const stdfs::path p{std::string(path)};
    const auto ls = stdfs::symlink_status(p, ec);
    if (ec || !stdfs::exists(ls)) return fail("not_found", "The helper's output file is missing.", 404);
    if (!stdfs::is_regular_file(ls)) return fail("forbidden", "The helper's output is not a regular file.", 403);
    stdfs::path real = stdfs::canonical(p, ec);
    if (ec) return fail("forbidden", "The helper returned a path that cannot be resolved.", 403);
    for (stdfs::path q = real.parent_path();; q = q.parent_path()) {
        std::error_code qe;
        const bool same = stdfs::equivalent(q, root, qe);
        if (qe) return fail("forbidden", "The helper returned a path that cannot be checked.", 403);
        if (same) return real;
        if (q == q.parent_path()) break;
    }
    return fail("forbidden", "The helper returned a path outside its folder.", 403);
#else
    if (path.empty() || path.size() > 4096 || path.find('\0') != std::string_view::npos || path.front() != '/')
        return fail("forbidden", "The helper returned a path outside its folder.", 403);
    struct stat rs{};
    if (::stat(root.c_str(), &rs) != 0 || !S_ISDIR(rs.st_mode))
        return fail("forbidden", "The helper's folder is gone.", 403);
    const stdfs::path p{std::string(path)};
    struct stat ls{};
    if (::lstat(p.c_str(), &ls) != 0) return fail("not_found", "The helper's output file is missing.", 404);
    if (!S_ISREG(ls.st_mode)) return fail("forbidden", "The helper's output is not a regular file.", 403);
    std::error_code ec;
    stdfs::path real = stdfs::canonical(p, ec);
    if (ec) return fail("forbidden", "The helper returned a path that cannot be resolved.", 403);
    // Every ancestor of the resolved file, judged by identity: one of them must be the root itself.
    for (stdfs::path q = real.parent_path();; q = q.parent_path()) {
        struct stat qs{};
        if (::stat(q.c_str(), &qs) != 0) return fail("forbidden", "The helper returned a path that cannot be checked.", 403);
        if (qs.st_dev == rs.st_dev && qs.st_ino == rs.st_ino) return real;
        if (q == q.parent_path()) break;
    }
    return fail("forbidden", "The helper returned a path outside its folder.", 403);
#endif
}

}   // namespace astrala::feat_helpers
