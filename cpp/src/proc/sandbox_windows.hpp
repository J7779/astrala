// Private (Windows only): what Process::spawn needs from the sandbox (sandbox_windows.cpp) to start one program in it.
#pragma once

#if !ASTRALA_WINDOWS
#error "sandbox_windows.hpp is for Windows builds only"
#endif

#include <windows.h>

#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/proc/sandbox.hpp"

namespace astrala::proc::detail {

// Everything one sandboxed run changed (access entries, integrity labels, the AppContainer profile, the token); the
// deleter undoes it. Kept by the Process until the program and its job have ended.
struct SandboxRun;
struct SandboxRunDeleter {
    void operator()(SandboxRun* run) const noexcept;
};
using SandboxRunPtr = std::unique_ptr<SandboxRun, SandboxRunDeleter>;

struct SandboxLaunch {
    SandboxRunPtr run;
    HANDLE token = nullptr;                   // restricted token: CreateProcessAsUserW (owned by run)
    SECURITY_CAPABILITIES* capabilities = nullptr;   // AppContainer: PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES (owned by run)
    bool deny_children = false;               // policy.fork == false: active-process limit 1 + child-process policy
    std::vector<std::pair<std::string, std::string>> env;   // variables to set in the child (TEMP/TMP of the container)
    std::filesystem::path cwd;                // working directory to use when the caller gave none
};

// Sets the sandbox of `policy` up for running `program` (already resolved; `cwd` as the caller gave it). Fails closed:
// any step that cannot be done is an error and nothing stays changed. Errors "invalid", "unavailable", "io".
[[nodiscard]] Result<SandboxLaunch> prepare_sandbox(const SandboxPolicy& policy, const std::filesystem::path& program,
                                                    const std::filesystem::path& cwd);

}   // namespace astrala::proc::detail
