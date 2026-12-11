// Child processes and file copies for astrala-pack (build_macapp.py run(), copytree(), size_of(), human()).
#include "run.hpp"

#include <cstdlib>
#include <format>

#include "astrala/proc/process.hpp"
#include "keyfile.hpp"

namespace astrala::buildtools {
namespace stdfs = std::filesystem;

Result<RunOutput> run_tool(const std::vector<std::string>& argv, std::chrono::milliseconds timeout, const stdfs::path& cwd,
                           const std::vector<std::pair<std::string, std::string>>& extra_env) {
    proc::SpawnOptions o;
    o.argv = argv;
    o.lookup = proc::Lookup::absolute_only;
#if ASTRALA_WINDOWS
    // Windows: the variables a Windows program needs to start (SystemRoot above all) and a PATH of the system folders
    // only, as the fixed POSIX PATH below.
    o.env = proc::Environment::from_parent({"SystemRoot", "SystemDrive", "windir", "ComSpec", "TEMP", "TMP", "USERPROFILE",
                                            "USERNAME", "LOCALAPPDATA", "APPDATA", "PATHEXT"});
    const char* root = std::getenv("SystemRoot");
    const std::string sys = root != nullptr && *root != '\0' ? std::string(root) : std::string("C:\\Windows");
    o.env.set("PATH", sys + "\\System32;" + sys + ";" + sys + "\\System32\\Wbem");
#else
    o.env = proc::Environment::from_parent({"HOME", "TMPDIR", "USER", "LOGNAME"});
    o.env.set("PATH", "/usr/bin:/bin:/usr/sbin:/sbin").set("LANG", "en_US.UTF-8");
#endif
    for (const auto& [k, v] : extra_env) o.env.set(k, v);
    o.cwd = cwd;
    proc::CaptureLimits lim;
    lim.timeout = timeout;
    lim.head_bytes = 256 * 1024;
    lim.tail_bytes = 64 * 1024;
    auto r = proc::run_capture(std::move(o), lim);
    if (!r) return fail("io", std::format("cannot run {}: {}", argv.empty() ? "" : argv[0], r.error().message));
    if (r->timed_out) return fail("timeout", std::format("{} did not finish in time", argv[0]));
    RunOutput out;
    out.code = r->status.exited ? r->status.code : 128 + r->status.signal;
    out.output = r->head + (r->omitted_bytes ? "\n[...]\n" : "") + r->tail;
    return out;
}

Result<std::string> run_ok(const std::vector<std::string>& argv, std::chrono::milliseconds timeout, const stdfs::path& cwd) {
    auto r = run_tool(argv, timeout, cwd);
    if (!r) return std::unexpected(r.error());
    if (r->code != 0) {
        std::string cmd;
        for (const auto& a : argv) cmd += (cmd.empty() ? "" : " ") + a;
        const std::string tail = r->output.size() > 3000 ? r->output.substr(r->output.size() - 3000) : r->output;
        return fail("failed", std::format("command failed ({}): {}\n{}", r->code, cmd, tail));
    }
    return std::move(r->output);
}

Status copy_tree(const stdfs::path& src, const stdfs::path& dst, const std::function<bool(std::string_view, bool)>& skip,
                 std::vector<std::string>* skipped) {
    std::error_code ec;
    stdfs::create_directories(dst, ec);
    if (ec) return fail("io", std::format("cannot create {}: {}", dst.string(), ec.message()));
    const stdfs::path base = stdfs::weakly_canonical(src, ec);
    std::size_t entries = 0;
    stdfs::recursive_directory_iterator it(src, stdfs::directory_options::none, ec), end;
    if (ec) return fail("io", std::format("cannot read {}: {}", src.string(), ec.message()));
    for (; it != end; it.increment(ec)) {
        if (ec) return fail("io", std::format("cannot read {}: {}", src.string(), ec.message()));
        if (++entries > kMaxCopyEntries) return fail("too_large", std::format("{} has too many entries", src.string()));
        const stdfs::path& p = it->path();
        const stdfs::path rel = p.lexically_relative(src);
        const auto st = it->symlink_status(ec);
        const bool is_dir = stdfs::is_directory(st);
        if (skip && skip(p.filename().string(), is_dir)) {
            if (skipped) skipped->push_back(rel.string());
            if (is_dir) it.disable_recursion_pending();
            continue;
        }
        const stdfs::path out = dst / rel;
        if (stdfs::is_symlink(st)) {
            const stdfs::path target = stdfs::read_symlink(p, ec);
            const stdfs::path joined = (stdfs::weakly_canonical(p.parent_path(), ec) / target).lexically_normal();
            if (target.is_absolute() || !inside_tree(base, joined)) {
                return fail("invalid", std::format("{} is a link that points outside {} ({})", rel.string(), src.string(),
                                                   target.string()));
            }
            stdfs::create_symlink(target, out, ec);
        } else if (is_dir) {
            stdfs::create_directories(out, ec);
        } else if (stdfs::is_regular_file(st)) {
            stdfs::copy_file(p, out, stdfs::copy_options::overwrite_existing, ec);
            if (!ec) stdfs::permissions(out, stdfs::status(p, ec).permissions(), ec);
        } else {
            if (skipped) skipped->push_back(rel.string() + " (not a file)");
            continue;
        }
        if (ec) return fail("io", std::format("cannot copy {}: {}", p.string(), ec.message()));
    }
    return {};
}

std::uint64_t tree_size(const stdfs::path& p) noexcept {
    std::error_code ec;
    const auto st = stdfs::symlink_status(p, ec);
    if (stdfs::is_regular_file(st)) return stdfs::file_size(p, ec);
    std::uint64_t total = 0;
    for (stdfs::recursive_directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec) && !it->is_symlink(ec)) total += it->file_size(ec);
    }
    return total;
}

std::string human_size(std::uint64_t n) {
    double v = static_cast<double>(n);
    for (const char* unit : {"B", "KB", "MB", "GB"}) {
        if (v < 1024 || std::string_view(unit) == "GB") {
            return std::string_view(unit) == "B" ? std::format("{:.0f} {}", v, unit) : std::format("{:.1f} {}", v, unit);
        }
        v /= 1024;
    }
    return std::to_string(n);
}

}   // namespace astrala::buildtools
