// Test kit (NP-08): starts real Astrala servers (the C++ binary) on scratch data — the port of tests/harness.py.
//
//   auto data = make_data("pub-smoke", {.providers = fake_provider_config({{"ollama", port}}), .lfm = false});
//   Server srv(data);                 // local mode; Server(data, {.args = {"--config", toml}}) etc.
//   srv.start();                      // waits for GET /healthz == 200 (40 s), throws with the log tail otherwise
//   Http c(srv.base());
//   srv.stop();                       // SIGTERM, wait 20 s, SIGKILL; then checks nothing is left (see below)
//
// The server binary is $ASTRALA_SERVER_BIN, else this build's astrala-server. Its environment is the harness's:
// this process's environment minus ASTRALA_* / ORRERY_*, plus ASTRALA_DATA=<data>, ASTRALA_MODELS=<repo>/models,
// HF_HOME=<run>/hf (scratch) and the Server's `env`. stdout+stderr are appended to <data>/server.log.
//
// "Nothing left behind" (checked by stop(), recorded as a runner failure "LEFT BEHIND ..." otherwise):
//   - every process that descended from the server while it ran has exited within kLeftoverGrace after it;
//   - nothing listens on the server's port any more;
//   - no llama.cpp server of this data folder runs (llama_pids).
// kill9() is the deliberate crash: it skips none of these checks, but waits kCrashGrace for guardians first.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "kit/env.hpp"
#include "kit/json.hpp"

namespace astrala::kit {

inline constexpr std::string_view LFM = "llamacpp::ggml-org/LFM3-Omni-2B-GGUF:Q4_K_M";
inline constexpr std::string_view LFM_SECTION = "ggml-org/LFM3-Omni-2B-GGUF:Q4_K_M";
inline constexpr double kStartWait = 40.0;       // seconds (Server.start(wait=40))
inline constexpr double kStopWait = 20.0;        // seconds (Server.stop(wait=20))
inline constexpr double kLeftoverGrace = 10.0;   // seconds children of a stopped server may take to exit
inline constexpr double kCrashGrace = 10.0;      // seconds guardians may take after kill9()

// Paths of the small test model and its projector in the Hugging Face cache, if present (harness.lfm_files).
[[nodiscard]] std::optional<std::pair<std::string, std::string>> lfm_files();

struct DataOptions {
    Json settings = Json::object();   // merged over {"idle_unload_seconds": 5}
    Json providers;                   // null = the two disabled defaults (ollama, lmstudio on 127.0.0.1:1)
    bool lfm = true;                  // add the LFM section to models.ini when the model is in the cache
    std::string extra_ini;
};

// A fresh scratch data folder <owner>/<build>-<name>/data with config.json (+ "llama_app_imported": true) and
// models.ini (harness.make_data).
[[nodiscard]] stdfs::path make_data(std::string_view name, const DataOptions& o = {});

// Provider entries for fake backends: keys "ollama", "lmstudio", "custom" -> ports (harness.fake_provider_config).
[[nodiscard]] Json fake_provider_config(const std::map<std::string, std::uint16_t>& ports);

// The command that starts the server with `args` (harness.server_cmd).
[[nodiscard]] std::vector<std::string> server_cmd(const std::vector<std::string>& args);

struct ServerOptions {
    std::vector<std::string> args;                            // after "--no-load --port <p>"
    std::vector<std::pair<std::string, std::string>> env;     // extra environment
    std::optional<std::uint16_t> port;                        // default: free_port()
    bool no_load = true;                                      // pass --no-load (the harness always does)
};

// One Astrala server process (harness.Server). Stops itself when destroyed.
class Server {
public:
    explicit Server(stdfs::path data, ServerOptions o = {});
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    ~Server();

    // Starts the binary and waits until /healthz answers 200 (throws with the log tail if it exits or times out).
    Server& start(double wait = kStartWait);
    // SIGTERM (or `sig`), waits `wait` seconds, then SIGKILL; then the leftover checks. Returns the exit code
    // (negative signal number when killed). No-op (returns 0) when not running.
    int stop(int sig = 15, double wait = kStopWait);
    // Dies without any chance to clean up (kill -9), then the leftover checks after kCrashGrace.
    void kill9();

    [[nodiscard]] bool running() const;
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    [[nodiscard]] std::string base() const { return "http://127.0.0.1:" + std::to_string(port_); }
    [[nodiscard]] const stdfs::path& data() const noexcept { return data_; }
    [[nodiscard]] stdfs::path log() const { return data_ / "server.log"; }
    [[nodiscard]] int pid() const;
    // Extra environment and arguments; change before start() (s.server.env.update(...) in Python).
    std::vector<std::pair<std::string, std::string>>& env() noexcept { return opts_.env; }
    std::vector<std::string>& args() noexcept { return opts_.args; }
    // The full environment start() gives the process.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> full_env() const;
    // What the last stop()/kill9() found still alive or listening (also reported to the runner).
    [[nodiscard]] const std::vector<std::string>& leftovers() const noexcept { return leftovers_; }

private:
    void check_leftovers(const std::vector<int>& descendants, double grace);
    struct Proc;
    stdfs::path data_;
    ServerOptions opts_;
    std::uint16_t port_;
    std::unique_ptr<Proc> proc_;
    std::uint64_t live_id_ = 0;
    std::vector<std::string> leftovers_;
};

// Running llama.cpp servers that belong to a data folder (matched by the key-file path on their command line).
[[nodiscard]] std::vector<int> llama_pids(const stdfs::path& data);
// Every live descendant of `pid` (by parent pid, transitively).
[[nodiscard]] std::vector<int> descendants(int pid);
// True while a process with this pid exists.
[[nodiscard]] bool pid_alive(int pid);

// Polls `cond` every `step` seconds until it returns a truthy value or `timeout` passes; returns the last value
// (harness.wait_for). T must convert to bool.
template <class F>
auto wait_for(F&& cond, double timeout = 20, double step = 0.2) -> decltype(cond()) {
    const double t0 = now_s();
    while (now_s() - t0 < timeout) {
        auto v = cond();
        if (static_cast<bool>(v)) return v;
        sleep_s(step);
    }
    return cond();
}

// The server log of a data folder or "" (helpers.read_log).
[[nodiscard]] std::string read_log(const stdfs::path& data);

}   // namespace astrala::kit
