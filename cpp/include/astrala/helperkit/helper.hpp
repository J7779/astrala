// NP-02 helperkit: the HELPER side of helper protocol v1 (cpp/docs/HELPER_PROTOCOL.md), in C++. Library
// `astrala_helperkit` (depends on `astrala_base` only). The core side is proc::Helper / feat_helpers::ProcessHelperHost.
//
// Port of cpp/helpers/astrala_helper.py (2026-12-09) without write_raw and without the Python model guard (a C++
// helper never unpickles; it reports "model_guard" in its hello from HelperOptions::model_guard). Same messages, same
// limits, same ending rules:
//
//     #include "astrala/helperkit/helper.hpp"
//     int main() {
//         astrala::helperkit::Helper helper({.name = "speech"});
//         helper.method("synthesize", [](astrala::helperkit::Request& req) -> astrala::Result<astrala::Json> {
//             if (auto s = req.emit("progress", astrala::Json::object({{"done", 0}, {"total", 3}})); !s)
//                 return std::unexpected(s.error());
//             if (auto s = req.check_cancelled(); !s) return std::unexpected(s.error());   // {"cancel": id} arrived
//             auto out = req.temp_path(".wav");                 // large data: a file in the private temp directory
//             if (!out) return std::unexpected(out.error());
//             ...
//             return astrala::Json::object({{"path", out->string()}});
//         });
//         return helper.run();                                  // exits the process (_exit) when the host is done
//     }
//
// Each request runs on a worker thread (at most max_workers at once), so cancellation and heartbeats keep working
// while a method runs. run() moves the protocol stream to a private descriptor and points fd 1 at stderr, so anything
// the helper or a library prints goes to the core's log, never into the protocol stream.
//
// Errors a method returns travel as {"id", "error": {"code", "message"}}: the code is cut to 64 bytes ("failed" if
// empty), the message to 16 KiB (at a UTF-8 boundary). An exception escaping a method becomes code "failed".
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::helperkit {

inline constexpr std::int64_t kProtocol = 1;
inline constexpr std::size_t kDefaultMaxLine = std::size_t{1} << 20;       // bytes without the '\n'
inline constexpr std::size_t kMinMaxLine = 4096;                           // ASTRALA_HELPER_MAX_LINE is clamped
inline constexpr std::size_t kMaxMaxLine = std::size_t{64} << 20;          //   into [kMinMaxLine, kMaxMaxLine]
inline constexpr std::size_t kMaxName = 64;                                // method / event / question / code
inline constexpr std::size_t kMaxErrorMessage = 16 * 1024;
inline constexpr std::int64_t kMaxId = (std::int64_t{1} << 53) - 1;
inline constexpr std::size_t kMaxPendingAsks = 16;                         // per helper process
inline constexpr std::chrono::milliseconds kDefaultAskTimeout{30'000};    // no answer in time = "denied"
inline constexpr std::chrono::milliseconds kHostGoneGrace{5'000};         // ending: then the process exits
inline constexpr std::chrono::milliseconds kParentPoll{2'000};            // parent pid check
inline constexpr std::chrono::milliseconds kDefaultHeartbeat{2'000};
inline constexpr std::chrono::milliseconds kMinHeartbeat{50};             // ASTRALA_HELPER_HEARTBEAT is clamped
inline constexpr std::chrono::milliseconds kMaxHeartbeat{60'000};
inline constexpr std::size_t kMaxWorkers = 64;                             // HelperOptions::max_workers ceiling
inline constexpr std::size_t kMaxQueuedRequests = 1024;                    // accepted but not yet running

class Helper;

// One request being handled: its id, method, params, cancellation and event channel. Only valid inside the method.
class Request {
public:
    Request(Helper& helper, std::int64_t id, std::string method, Json params);
    Request(const Request&) = delete;
    Request& operator=(const Request&) = delete;

    [[nodiscard]] std::int64_t id() const noexcept { return id_; }
    [[nodiscard]] const std::string& method() const noexcept { return method_; }
    [[nodiscard]] const Json& params() const noexcept { return params_; }

    // Sends {"id","event","data"}. Errors: "invalid" (event name empty or over 64 bytes), "too_large" (over the line
    // limit: write the data to a temp file), "io" (the protocol stream is closed: the host is gone).
    [[nodiscard]] Status emit(std::string_view event, const Json& data = {});
    // Asks the core a question tied to this request and waits for the answer's "result". Every error is a refusal:
    // "denied" (the core refused, has no handler, or no answer within `timeout`), "too_many_asks" (16 questions of
    // this process already wait), "cancelled" (the request was cancelled while waiting), "invalid" (bad name).
    [[nodiscard]] Result<Json> ask(std::string_view question, const Json& data = {},
                                   std::chrono::milliseconds timeout = kDefaultAskTimeout);
    // True once the core sent {"cancel": id} (or the helper is ending and cancelled its work).
    [[nodiscard]] bool cancelled() const noexcept { return stop_.stop_requested(); }
    // Error "cancelled" once cancelled; else success.
    [[nodiscard]] Status check_cancelled() const;
    // Sleeps up to `d`; error "cancelled" as soon as the request is cancelled.
    [[nodiscard]] Status sleep(std::chrono::milliseconds d) const;
    // Stopped when the request is cancelled (for loops and callbacks that poll).
    [[nodiscard]] std::stop_token stop_token() const noexcept { return stop_.get_token(); }

    // The private temp directory (ASTRALA_HELPER_TMP).
    [[nodiscard]] const std::filesystem::path& tmpdir() const noexcept;
    // A new unused path "<tmpdir>/<method[:20]>-<32 hex><suffix>". Error "invalid" if suffix holds '/' or NUL.
    [[nodiscard]] Result<std::filesystem::path> temp_path(std::string_view suffix = "") const;
    // A path from params that must lie inside the temp directory after resolving symlinks (the file need not exist;
    // its folder must). Error "bad_request" otherwise (same texts as astrala_helper.py).
    [[nodiscard]] Result<std::filesystem::path> resolve_path(const Json& value) const;

    // Used by Helper.
    void cancel() noexcept { stop_.request_stop(); }

private:
    Helper* helper_;
    std::int64_t id_;
    std::string method_;
    Json params_;
    std::stop_source stop_;
};

using Method = std::function<Result<Json>(Request&)>;

struct HelperOptions {
    std::string name = "helper";        // reported in hello and used in log lines
    std::size_t max_workers = 4;        // requests running at once (1..kMaxWorkers)
    Json capabilities = Json::object(); // reported in hello
    bool model_guard = false;           // reported in hello as "model_guard"
};

// For tests and embedding: where run() reads and writes, and whether it ends the process.
struct RunOptions {
    int in_fd = 0;                      // requests from the core
    int out_fd = 1;                     // protocol stream (duplicated privately when redirect_stdout is set)
    bool redirect_stdout = true;        // dup fd 1 privately for the protocol, then point fd 1 at stderr
    bool exit_process = true;           // _exit(0) at the end (the production path); false: return 0
    bool watch_parent = true;           // end when the parent process id changes (host died, pipe inherited)
    // Read from the environment when unset: ASTRALA_HELPER_MAX_LINE, ASTRALA_HELPER_HEARTBEAT, ASTRALA_HELPER_TMP.
    std::size_t max_line = 0;
    std::chrono::milliseconds heartbeat{0};
    std::filesystem::path tmpdir;
};

// The helper process: registers methods, then serves the protocol until shutdown / end of stdin / parent gone.
// Thread-safe after run() starts (methods run on worker threads and may emit/ask from any thread).
class Helper {
public:
    explicit Helper(HelperOptions options);
    Helper(const Helper&) = delete;
    Helper& operator=(const Helper&) = delete;
    ~Helper();

    // Registers fn under `name` (1..64 bytes). Error "invalid" for a bad name. Call before run().
    [[nodiscard]] Status method(std::string_view name, Method fn);
    // Serves the protocol: hello, heartbeats, requests. Ends on {"shutdown":true} (running requests may finish within
    // kHostGoneGrace, then are cancelled), end of stdin or a changed parent (running requests are cancelled at once;
    // no result can reach a dead host). With exit_process the process leaves with _exit(0) at the latest
    // kHostGoneGrace (+0.5 s) after the decision, whatever the worker threads are doing; otherwise returns 0 after
    // the workers finished (tests). Returns 2 if the protocol stream cannot be set up.
    int run(const RunOptions& options = {});

    [[nodiscard]] const std::string& name() const noexcept { return options_.name; }
    [[nodiscard]] const std::filesystem::path& tmpdir() const noexcept { return tmpdir_; }
    [[nodiscard]] std::size_t max_line() const noexcept { return max_line_; }

    struct State;   // implementation (helper.cpp)

private:
    friend class Request;
    [[nodiscard]] Status send(const Json& message);
    [[nodiscard]] Result<Json> ask(Request& req, std::string_view question, const Json& data,
                                   std::chrono::milliseconds timeout);

    // Wrapped: a bare std::function returning std::expected inside std containers makes libc++ ADL find
    // expected's operator== for the container's iterators (recursive constraint).
    struct MethodSlot {
        Method fn;
    };
    HelperOptions options_;
    std::map<std::string, MethodSlot, std::less<>> methods_;
    std::filesystem::path tmpdir_;
    std::size_t max_line_ = kDefaultMaxLine;
    std::unique_ptr<State> state_;
};

// Cuts `s` to at most `max_bytes` without splitting a UTF-8 sequence (invalid bytes are kept as they are; the JSON
// writer escapes them). Used for error messages and codes.
[[nodiscard]] std::string cut_utf8(std::string_view s, std::size_t max_bytes);

}   // namespace astrala::helperkit
