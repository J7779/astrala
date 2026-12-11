// Client of the helper-process protocol: a long-lived child (a Python helper for what exists only as Python
// libraries) speaking JSON lines on stdin/stdout. The exact protocol is cpp/docs/HELPER_PROTOCOL.md; the Python side
// is cpp/helpers/astrala_helper.py.
//
// Python reference: astrala/audiogen.py (_run_worker: JSON-lines progress, stderr tail, cancel kills the group),
// astrala/threed.py (worker events), astrala/providers/llamacpp.py (log rotated to .1 at each start, guardian),
// astrala/modelsafety.py (harden_env for every child that loads a model).
#pragma once

#include <sys/types.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/proc/process.hpp"

namespace astrala::proc {

inline constexpr std::int64_t kHelperProtocol = 1;
inline constexpr std::size_t kHelperMaxLine = 1024 * 1024;          // both directions, bytes without the '\n'
inline constexpr std::size_t kHelperMaxLogBytes = 10 * 1024 * 1024; // stderr log rotated to <log>.1 beyond this
inline constexpr std::size_t kHelperMaxQueuedEvents = 4096;         // per call; the oldest are dropped beyond it
inline constexpr std::int64_t kHelperMaxId = (std::int64_t{1} << 53) - 1;
inline constexpr std::size_t kHelperMaxPendingAsks = 64;            // per call; further questions are denied at once

// One message from a helper, after strict validation.
struct HelperMessage {
    enum class Kind { hello, heartbeat, event, result, error, ask };
    Kind kind = Kind::heartbeat;
    std::int64_t id = 0;      // event/result/error/ask: the request id; the sequence number of a heartbeat
    std::int64_t ask = 0;     // ask: the question's own id (answered with {"answer": ask, ...})
    std::string name;         // event name, error code, or question name
    std::string message;      // error message
    Json data;                // hello object, event data, or result
};
// Parses and validates one line from a helper (without the '\n'). Error "protocol" for anything that is not exactly
// one of the message shapes of the protocol. Never crashes on any input.
[[nodiscard]] Result<HelperMessage> parse_helper_line(std::string_view line);

struct HelperConfig {
    std::string name = "helper";                 // for logs and error messages
    std::vector<std::string> argv;               // e.g. {"/…/python", "-I", "-u", "/…/my_helper.py"}
    Environment env;                             // the helper's environment; ASTRALA_HELPER_* are added
    std::filesystem::path cwd;                   // empty: the private temp directory
    std::filesystem::path log_path;              // stderr goes here (rotated); empty: stderr is discarded
    std::filesystem::path temp_root;             // where the private 0700 temp directory is made (default $TMPDIR)
    std::size_t max_line = kHelperMaxLine;
    std::size_t max_log_bytes = kHelperMaxLogBytes;
    std::chrono::milliseconds start_timeout{60'000};       // spawn until hello
    std::chrono::milliseconds heartbeat_interval{2'000};   // asked of the helper
    std::chrono::milliseconds heartbeat_timeout{20'000};   // silence this long = hung: the helper is restarted
    std::chrono::milliseconds request_timeout{600'000};    // default per call
    std::chrono::milliseconds backoff_initial{500};        // wait before a restart after a crash, doubled per crash
    std::chrono::milliseconds backoff_max{30'000};
    std::chrono::milliseconds shutdown_grace{5'000};       // after {"shutdown":true} before the group is killed
    // Resident-memory probe (proc_pid_rusage of the helper process: max(footprint, resident)). With a limit > 0 the
    // helper is killed when it holds more; pending calls then fail with "limit". The probe runs only with a limit.
    std::uint64_t memory_limit = 0;
    std::chrono::milliseconds memory_poll{250};
    bool guardian = false;                       // start a guardian (guardian.hpp) beside each helper process
    std::filesystem::path guardian_exe;          // default: current_executable()
    // Files opened read-only in the helper at 3, 4, ... (SpawnOptions::child_files; the Linux sandbox's filter).
    std::vector<std::filesystem::path> child_files;
#if ASTRALA_WINDOWS
    // The sandbox wrap_in_sandbox() put on the SpawnOptions (Windows confines the process itself, not through a
    // wrapper program): copy it here or the helper runs unconfined.
    std::shared_ptr<const SandboxPolicy> sandbox;
#endif
};

struct CallOptions {
    std::chrono::milliseconds timeout{0};        // 0: HelperConfig::request_timeout
    // Called on the calling thread, in order, for each event of this request (progress, tokens).
    std::function<void(std::string_view event, const Json& data)> on_event;
    std::stop_token stop;                        // a stop request sends {"cancel": id} and returns "cancelled"
    // Answers a question the helper asks while handling this request ({"id","ask","question","data"}), on the
    // calling thread. A value is sent as {"answer": ask, "result": value}, an error as {"answer": ask, "error": {...}}.
    // Without on_ask every question is answered with error "denied". Questions after the call ended are denied.
    std::function<Result<Json>(std::string_view question, const Json& data)> on_ask;
};

struct HelperStatus {
    bool running = false;
    pid_t pid = -1;
    std::uint64_t starts = 0;
    std::uint64_t crashes = 0;                   // deaths and protocol violations
    std::string last_error;
    Json hello;                                  // the hello object of the running helper
    std::uint64_t resident = 0;                  // last probe (only with HelperConfig::memory_limit)
    std::uint64_t peak_resident = 0;             // largest probe of the running helper
};

// A supervised helper process. Thread-safe: any number of threads may call() at once; requests are multiplexed by
// id. The helper starts lazily on the first call (or start()), is restarted with backoff after a crash, a protocol
// violation (invalid JSON, a line over max_line, an unknown message shape) or missing heartbeats, and is shut down
// in order by shutdown() / the destructor (then its whole process group is killed).
class Helper {
public:
    explicit Helper(HelperConfig config);
    Helper(const Helper&) = delete;
    Helper& operator=(const Helper&) = delete;
    ~Helper();

    // Starts the helper if it is not running and waits for its hello. Errors: "unavailable", "shutdown".
    [[nodiscard]] Status start();
    // Sends one request and waits for its result. Errors: the helper's own {code, message}; "timeout";
    // "cancelled"; "unavailable" (could not start, or died during the call); "shutdown"; "invalid" (request line
    // over max_line: pass large data by file path in temp_dir()).
    [[nodiscard]] Result<Json> call(std::string_view method, Json params, const CallOptions& options = {});
    // Orderly stop: {"shutdown":true}, stdin closed, shutdown_grace, then the group is killed; pending calls fail
    // with "shutdown"; the temp directory is removed. Idempotent; later calls fail with "shutdown".
    void shutdown();
    // Kills the helper's process group now (the next call restarts it, after the backoff).
    void kill();

    [[nodiscard]] HelperStatus status() const;
    // The private temp directory (0700) shared with the helper for large data (created at the first start).
    [[nodiscard]] std::filesystem::path temp_dir() const;

    struct Instance;
    struct Pending;

private:
    friend struct Instance;
    [[nodiscard]] Status start_until(std::chrono::steady_clock::time_point deadline);
    // Returns the id of a question to deny at once (unknown request, too many questions), if any.
    [[nodiscard]] std::optional<std::int64_t> on_message(std::uint64_t generation, HelperMessage&& message);
    void on_died(std::uint64_t generation, std::string reason, std::string code = "unavailable");
    void fail_pending_locked(std::uint64_t generation, const Error& error);   // generation 0: all

    HelperConfig config_;
    std::mutex start_mu_;                          // serialises starts
    mutable std::mutex mu_;                        // guards everything below
    std::condition_variable cv_;                   // hello received / instance died
    std::shared_ptr<Instance> instance_;
    std::map<std::int64_t, std::shared_ptr<Pending>> pending_;
    std::int64_t next_id_ = 0;
    std::uint64_t generation_ = 0;
    std::uint64_t starts_ = 0;
    std::uint64_t crashes_ = 0;
    std::string last_error_;
    std::chrono::milliseconds backoff_{0};
    std::chrono::steady_clock::time_point next_start_{};
    bool shut_ = false;
    std::filesystem::path temp_dir_;
};

}   // namespace astrala::proc
