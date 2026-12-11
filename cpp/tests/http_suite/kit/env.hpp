// Test kit (NP-08): paths, scratch folders, ports, environment and small file helpers for tests that drive the
// Astrala server binary. Port of the module-level parts of tests/harness.py and tests/conftest.py.
//
// Scratch layout (NO_PYTHON.md): every server's data folder is two levels deep under .test-data/<owner>/:
//     <repo>/.test-data/<owner>/<build>-<run>/data
// <owner> is the CMake cache value ASTRALA_KIT_OWNER (default "kit"; a port builder sets np21, np22, ...), or the
// environment variable ASTRALA_KIT_OWNER; <build> is the build folder's name, so debug, ASan, Release and TSan runs
// of the same test never share a folder. The real data/ folder and port 8080 are never used.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace astrala::kit {

namespace stdfs = std::filesystem;

// The repository root (tests/harness.py ROOT).
[[nodiscard]] const stdfs::path& repo_root();

// <repo>/.test-data/<owner> (created on first use). Never inside data/.
[[nodiscard]] const stdfs::path& scratch_owner_dir();

// The run folder <repo>/.test-data/<owner>/<build>-<name>. `fresh` removes and recreates it.
[[nodiscard]] stdfs::path run_dir(std::string_view name, bool fresh = true);

// A new empty folder for the current test (pytest's tmp_path): <owner>/<build>-tmp/<test name>-<n>.
[[nodiscard]] stdfs::path tmp_path();

// Real models: never by default (NO_PYTHON.md "Real models: never"). True only when the lead sets
// ASTRALA_KIT_REAL_MODEL or ASTRALA_REAL_MODEL (non-empty, not "0") and ASTRALA_TEST_OFFLINE is not "1". Otherwise
// lfm_files() finds nothing, servers get ASTRALA_TEST_OFFLINE=1 and a scratch HOME, and require_real_model() skips.
[[nodiscard]] bool real_models_allowed();
void require_real_model(std::string_view what);

// A standalone fake of this build: tool_path("fake-sd-video") -> <build>/src/testkit/astrala-fake-sd-video.
[[nodiscard]] std::string tool_path(std::string_view name);
// cpp/tests/kit/fixtures/<name>.
[[nodiscard]] stdfs::path kit_fixture(std::string_view name);

// The server binary: $ASTRALA_SERVER_BIN, else the astrala-server of this build (compile definition), else "".
[[nodiscard]] std::string server_bin();
// Data-folder safety (NOPY.md rule 2): throws unless a command that starts the astrala-server binary carries
// ASTRALA_DATA inside the .test-data/ scratch tree, so no test can reach the default data folder
// (~/Library/Application Support/Astrala) or ./data.
void require_scratch_data(const std::vector<std::string>& argv, const std::vector<std::pair<std::string, std::string>>& env);

// Port range: ASTRALA_KIT_PORTS="19800-19899" limits free_port() to that range; unset = any ephemeral port.
// free_port() returns a port on 127.0.0.1 that nobody listens on and that this process has not handed out before.
[[nodiscard]] std::uint16_t free_port();
// True when something accepts TCP connections on 127.0.0.1:port.
[[nodiscard]] bool port_open(std::uint16_t port);

// Environment of this process.
[[nodiscard]] std::optional<std::string> getenv_str(std::string_view name);
// The whole environment of this process as (name, value) pairs.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> environ_pairs();

// Files (throw std::runtime_error on failure: a test that cannot write its scratch file fails).
[[nodiscard]] std::string read_file(const stdfs::path& p);
void write_file(const stdfs::path& p, std::string_view content);
[[nodiscard]] bool path_exists(const stdfs::path& p);

// Sleeps `seconds` (fractional).
void sleep_s(double seconds);
// Seconds since an arbitrary fixed point (monotonic); time.time() differences in the Python tests.
[[nodiscard]] double now_s();
// Wall clock seconds since the epoch (time.time()).
[[nodiscard]] double wall_s();

// Result of running a command to completion.
struct CommandResult {
    int returncode = -1;
    std::string output;   // stdout + stderr, interleaved
    bool timed_out = false;
};
// Runs argv (absolute argv[0], or a bare name found on PATH) with exactly `env` (pairs) in `cwd`; `input` goes to
// stdin. Never through a shell. (subprocess.run(..., capture_output=True, text=True) in the Python tests.)
[[nodiscard]] CommandResult run_command(const std::vector<std::string>& argv,
                                        const std::vector<std::pair<std::string, std::string>>& env,
                                        const stdfs::path& cwd = {}, std::string_view input = {},
                                        std::chrono::milliseconds timeout = std::chrono::seconds(120));

// subprocess.run(capture_output=True): stdout and stderr apart (returncode, out, err, timed_out).
struct SplitResult {
    int returncode = -1;
    std::string out, err;
    bool timed_out = false;
};
[[nodiscard]] SplitResult run_command_split(const std::vector<std::string>& argv,
                                            const std::vector<std::pair<std::string, std::string>>& env,
                                            const stdfs::path& cwd = {}, std::string_view input = {},
                                            std::chrono::milliseconds timeout = std::chrono::seconds(120));

// The environment the Python harness gives a server or a CLI child: this process's environment minus every
// ASTRALA_* / ORRERY_* variable, plus `extra` (later entries win).
[[nodiscard]] std::vector<std::pair<std::string, std::string>>
harness_env(const std::vector<std::pair<std::string, std::string>>& extra);

// Sets or replaces one entry in an environment list.
void env_set(std::vector<std::pair<std::string, std::string>>& env, std::string_view name, std::string_view value);

// URL-encodes one query component (application/x-www-form-urlencoded, as httpx / urllib.parse.urlencode).
[[nodiscard]] std::string url_quote(std::string_view s, bool plus_for_space = true);
// Decodes %XX and '+'.
[[nodiscard]] std::string url_unquote(std::string_view s, bool plus_is_space = true);
// Random lowercase hex of `bytes` random bytes (uuid4().hex[:n] style ids).
[[nodiscard]] std::string random_hex(std::size_t bytes);

// The absolute path of this test program (for re-running itself as a child): _NSGetExecutablePath on macOS,
// /proc/self/exe on Linux. Empty when it cannot be found.
[[nodiscard]] std::string self_executable();

}   // namespace astrala::kit
