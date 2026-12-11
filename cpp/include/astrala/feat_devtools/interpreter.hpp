// WP-16 feat_devtools: the code interpreter, core side. Python reference: astrala/interpreter.py (2026-12-09); the
// language is JavaScript since the no-Python move (2026-12-10).
//
// The program is the C++ `interpreter` helper (cpp/src/helperkit/interpreter_main.cpp: JavaScript through the
// system JavaScriptCore, a bare context with console/print and a job-folder-only `fs`), run as
// `sandbox-exec -f <profile> <interpreter>` in a fresh 0700 job folder, one job per process, the job JSON on stdin.
// It does not speak the helper protocol on purpose (inside the profile it can do nothing but compute and write its
// folder). Everything that confines it is here: the deny-default Seatbelt profile, rlimits (CPU, file
// size, open files, no core), the wall-clock timeout, the memory watchdog (resident size polled), the cap on the
// folder's total size, the output caps; each kills the whole process group. Code and output are data: nothing here
// interprets them. Interpreter::shutdown() kills every running job (server stop).
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_devtools::interpreter {

inline constexpr std::string_view kSandboxExec = "/usr/bin/sandbox-exec";
inline constexpr double kDefaultTimeout = 30, kMaxTimeout = 120;
inline constexpr std::int64_t kMemoryMb = 1024;
inline constexpr std::size_t kMaxOutput = 64'000;
inline constexpr std::uint64_t kMaxFileBytes = 20u * 1024 * 1024;          // RLIMIT_FSIZE
inline constexpr std::size_t kMaxReturnFiles = 8, kMaxReturnBytes = 5u * 1024 * 1024;
inline constexpr std::size_t kMaxInputFiles = 10, kMaxInputBytes = 5u * 1024 * 1024;
inline constexpr std::size_t kMaxCodeChars = 200'000;
inline constexpr std::uint64_t kWorkdirMaxBytes = 200u * 1024 * 1024;
inline constexpr std::uint64_t kOpenFiles = 64;
inline constexpr std::chrono::milliseconds kWatchInterval{200};
inline constexpr std::size_t kSummaryStdout = 20'000, kSummaryStderr = 6'000;

// What the profile is built from.
struct ProfileInputs {
    std::string home;                        // the user's home folder (denied)
    std::string exe_path;                    // the interpreter program started (read and exec allowed, nothing else of its folder)
    std::string data_dir;                    // paths.DATA (denied)
    std::string config_env;                  // ASTRALA_CONFIG ("" when unset; denied)
};
// Deny by default, then exactly what the JavaScript interpreter program needs: its own binary, the system
// frameworks (JavaScriptCore), the job folder. No network, no process creation, no mach-lookup, no other files.
[[nodiscard]] std::string profile(std::string_view workdir, const ProfileInputs& in);
// os.path.realpath (posixpath: symlinks resolved component by component, spelling kept).
[[nodiscard]] std::string py_realpath(std::string_view path);

// interpreter.validate_files: {name: text}; "invalid" with Python's ValueError texts.
[[nodiscard]] Result<Json> validate_files(const Json& files);

struct Runtime {
    std::string program;                     // absolute path of the `interpreter` helper program (JavaScriptCore)
    std::string data_dir;
    std::filesystem::path temp_root;         // job folders are made here (default: $TMPDIR)
    std::filesystem::path profile_dir;       // server-owned 0700 folder for profile files
    std::uint64_t workdir_max_bytes = kWorkdirMaxBytes;
};

// One job's outcome, the dict of interpreter.run():
// {ok, exit_code, error, timed_out, killed, stdout, stderr, duration, files: [{name, path, size, mime}], workdir}.
// The caller copies what it keeps out of `workdir`, then calls cleanup().

class Interpreter {
public:
    Interpreter() = default;
    ~Interpreter();   // shutdown()
    Interpreter(const Interpreter&) = delete;
    Interpreter& operator=(const Interpreter&) = delete;

    // interpreter.available(): (false, why) off macOS or without sandbox-exec.
    [[nodiscard]] static std::pair<bool, std::string> available();
    // interpreter.run. Never throws; refusals come back as {ok: false, error}. `stop` kills the job ("cancelled").
    [[nodiscard]] Json run(const Runtime& rt, const Json& code, const Json& files, double timeout, std::int64_t memory_mb,
                           std::stop_token stop = {});
    // Kills every running job's process group and refuses new jobs (server stop).
    void shutdown();
    [[nodiscard]] std::size_t running() const;

private:
    mutable std::mutex mu_;                  // guards jobs_ and closed_
    std::map<std::uint64_t, int> jobs_;      // job number -> process group
    [[maybe_unused]] std::uint64_t next_ = 0;   // unused on Windows (no interpreter there)
    bool closed_ = false;
};

// Removes the job folder of a result.
void cleanup(const Json& result);
// interpreter.summary: what the model sees, and whether it is an error.
[[nodiscard]] std::pair<std::string, bool> summary(const Json& result, const std::vector<std::string>& links = {});

}   // namespace astrala::feat_devtools::interpreter
