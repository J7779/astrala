// macOS sandbox: Seatbelt through /usr/bin/sandbox-exec (see sandbox.hpp).
#include <signal.h>
#include <unistd.h>

#include <format>

#include "astrala/proc/sandbox.hpp"
#include "platform.hpp"

namespace astrala::proc {
namespace {

Result<SpawnOptions> seatbelt(SpawnOptions options, std::string_view profile, const std::filesystem::path& profile_path,
                              bool write_profile) {
    if (profile.empty() || profile.size() > kMaxSandboxProfile || profile.find('\0') != std::string_view::npos) {
        return fail("invalid", "invalid sandbox profile");
    }
    if (options.argv.empty()) return fail("invalid", "empty argument vector");
    if (!profile_path.is_absolute()) return fail("invalid", "the profile path must be absolute");
    auto sandbox = resolve_executable(kSandboxExec, Lookup::absolute_only);
    if (!sandbox) return std::unexpected(sandbox.error());
    auto exe = resolve_executable(options.argv.front(), options.lookup, options.env.get("PATH").value_or(""));
    if (!exe) return std::unexpected(exe.error());
    if (write_profile) {
        if (auto st = detail::write_new_private_file(profile_path, profile); !st) return std::unexpected(st.error());
    }
    std::vector<std::string> argv = {sandbox->string(), "-f", profile_path.string(), exe->string()};
    argv.insert(argv.end(), options.argv.begin() + 1, options.argv.end());
    options.argv = std::move(argv);
    options.lookup = Lookup::absolute_only;
    return options;
}

}   // namespace

Result<SpawnOptions> wrap_in_sandbox(SpawnOptions options, std::string_view profile,
                                     const std::filesystem::path& profile_path) {
    return seatbelt(std::move(options), profile, profile_path, true);
}

Result<SpawnOptions> wrap_in_sandbox(SpawnOptions options, const SandboxPolicy& policy,
                                     const std::filesystem::path& profile_path, bool write_profile) {
    return seatbelt(std::move(options), policy.seatbelt, profile_path, write_profile);
}

Status sandbox_available() {
    if (::access(std::string(kSandboxExec).c_str(), X_OK) != 0) return fail("unavailable", "sandbox-exec is missing.");
    return {};
}

Result<std::vector<std::string>> bubblewrap_arguments(const SandboxPolicy&, const std::filesystem::path&,
                                                      const std::filesystem::path&, int) {
    return fail("unavailable", "bubblewrap is the Linux sandbox; macOS uses Seatbelt.");
}

int signal_sandboxed(pid_t pid, int sig) noexcept { return ::kill(pid, sig); }

}   // namespace astrala::proc
