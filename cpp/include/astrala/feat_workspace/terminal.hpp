// WP-15 feat_workspace: the workbench command runner. Python reference: astrala/terminal.py.
//
// Not a TTY and not a WebSocket: the Python application has no interactive terminal; its "terminal" is this runner,
// used by the devtools routes (/api/devtools/term..., WP-16). One command per request as an argument list (no
// shell), in a working folder, with a scrubbed environment, a time limit, an output cap and a stop button. Jobs
// belong to one account: every lookup takes the account and another account's job is "not found".
//
// The feature "workspace" provides one Runner with Services::provide<feat_workspace::Runner>() during install;
// it stops every job when the server stops and an account's jobs when that account is disabled or deleted.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_workspace {

inline constexpr std::size_t kMaxJobsPerUser = 4;        // terminal.MAX_JOBS_PER_USER
inline constexpr std::size_t kJobHistory = 50;           // terminal.HISTORY (finished jobs kept per account)
inline constexpr std::size_t kMaxCommandLength = 8000;   // terminal.split
inline constexpr std::size_t kReadChunk = 16384;
// C++ only: refuse a job whose output cap is absurd (the devtools settings cap it far lower).
inline constexpr std::size_t kMaxJobOutputBytes = 64u << 20;
inline constexpr std::chrono::seconds kMaxJobTimeout{24 * 3600};

// terminal.split: the argument list of a command line (shlex rules, no shell). Errors carry Python's texts:
// "Type a command (at most 8000 characters).", "Could not parse the command: <shlex message>", "Type a command.".
[[nodiscard]] Result<std::vector<std::string>> split_command(const Json& command);

// terminal.decide, with the rule engine's answers passed in: `rule_effect` = rules.evaluate(...) ("deny" | "allow"
// | ""), `verdict` = tools.command_blocked(...) first element ("deny" | "unresolved" | ""). Returns (run | confirm
// | deny, how).
[[nodiscard]] std::pair<std::string, std::string> decide(std::string_view rule_effect, std::string_view verdict,
                                                         std::string_view mode, bool confirmed);

class Runner {
public:
    struct StartOptions {
        std::chrono::seconds timeout{120};
        std::size_t max_bytes = 512 * 1024;
        std::string kind = "command";
        std::function<void(const Json& view)> on_done;   // called once on the job's thread, without runner locks
    };

    // `data_dir`: the working-folder rules (deny list, root, data folder) are checked again at start.
    explicit Runner(std::filesystem::path data_dir);
    ~Runner();   // shutdown()
    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;

    // Runner.start: the job id. "limit" (429) "At most 4 commands can run at once. Stop one first."; "forbidden"
    // (403) when `cwd` breaks the working-folder rules; "invalid" for an empty argv or bad limits. A program that
    // cannot be started gives a finished job with code 127 and Python's message, as Python does.
    [[nodiscard]] Result<std::string> start(std::string_view user, std::string_view cwd, std::string_view command,
                                            std::vector<std::string> argv, StartOptions options);
    // Job.view(offset) for the account's own job; nullopt for an unknown id or another account's job.
    [[nodiscard]] std::optional<Json> view(std::string_view user, std::string_view job_id, std::int64_t offset = 0) const;
    // The raw output bytes so far (for the test-summary parser); nullopt as view().
    [[nodiscard]] std::optional<std::string> output(std::string_view user, std::string_view job_id) const;
    // Views of the account's jobs (newest first) without "out" (GET /api/devtools/term).
    [[nodiscard]] Json list(std::string_view user) const;
    // Runner.stop for the account's own job: false when unknown or another account's (nothing is touched).
    bool stop(std::string_view user, std::string_view job_id);
    // Stops every running job of one account (account disabled, set aside or deleted).
    void stop_user(std::string_view user);
    // Stops every job and waits for their threads (server shutdown). New starts are refused afterwards.
    void shutdown();
    // Number of jobs of the account still running.
    [[nodiscard]] std::size_t running(std::string_view user) const;

    struct Job;

private:
    // With mutex_ held: drops the oldest finished jobs past kJobHistory; returns them to be joined unlocked.
    [[nodiscard]] std::vector<std::shared_ptr<Job>> trim(std::string_view user);
    [[nodiscard]] std::size_t running_locked(std::string_view user) const;   // with mutex_ held
    std::filesystem::path data_dir_;
    mutable std::mutex mutex_;          // guards jobs_ and closed_ (each Job has its own mutex for its state)
    std::map<std::string, std::shared_ptr<Job>, std::less<>> jobs_;
    bool closed_ = false;
};

}   // namespace astrala::feat_workspace
