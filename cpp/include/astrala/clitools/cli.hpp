// `astrala`: talk to a running Astrala from the command line (port of tools/astrala_cli.py; same commands, flags,
// output formats, exit codes and environment variables).
//
//   astrala "Explain this repository"            run a prompt, stream the reply to stdout
//   git diff | astrala "review this"             stdin is attached to the prompt
//   astrala models | chats | status
//
// Secrets: the API key comes from $ASTRALA_API_KEY or a key file only the owner can read (mode 0600); never from the
// command line, never printed, never logged, never sent over plain http to anything but loopback.
#pragma once

#include <cstddef>
#include <span>
#include <stop_token>
#include <string>

#include "astrala/clitools/common.hpp"

namespace astrala::clitools::cli {

inline constexpr int kExitOk = 0;
inline constexpr int kExitFail = 1;       // the run failed or the server refused the request
inline constexpr int kExitUsage = 2;      // usage or local configuration error
inline constexpr int kExitConn = 3;       // cannot reach the server
inline constexpr int kExitAuth = 4;       // not signed in / key refused
inline constexpr int kExitCancel = 130;   // cancelled (Ctrl-C cancels the run on the server)

inline constexpr std::size_t kMaxStdin = 1'000'000;                    // astrala_cli.MAX_STDIN
inline constexpr std::size_t kMaxResponseBytes = 16 * 1024 * 1024;     // one buffered API answer
inline constexpr std::size_t kMaxEventLineBytes = 4 * 1024 * 1024;     // one line of the run's event stream
inline constexpr std::size_t kMaxKeyFileBytes = 64 * 1024;             // a key file larger than this is refused
inline constexpr std::size_t kMaxErrorDetail = 300;                    // r.text[:300]
inline constexpr std::size_t kMaxRunIdBytes = 128;                     // a run id from the server is [A-Za-z0-9_-]
inline constexpr int kMaxReconnects = 5;                               // follow(): tries > 5 -> lost
inline constexpr double kDefaultTimeoutSeconds = 30;                   // --timeout default (connect timeout)
inline constexpr double kStreamStallFloorSeconds = 45;                 // 3 x the server's 15 s keep-alive

// Runs the program with `args` (argv without argv[0]) and returns the exit code. `interrupt` is requested when the
// user presses Ctrl-C: during a run it cancels the run on the server and returns 130. `seams` is for tests only.
[[nodiscard]] int run(std::span<const std::string> args, const Env& env, const Io& io, std::stop_token interrupt,
                      const Seams& seams = {});

// The --help text (argparse layout).
[[nodiscard]] std::string help_text();

// True when a run id given by the server may be placed in a URL path: 1..kMaxRunIdBytes of [A-Za-z0-9_-].
[[nodiscard]] bool valid_run_id(std::string_view id) noexcept;

}   // namespace astrala::clitools::cli
