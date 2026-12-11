// `astrala-mcp-stdio`: stdio shim for MCP clients that only launch local commands (port of
// tools/astrala_mcp_stdio.py). Each JSON-RPC message read from stdin (one per line) is POSTed to
// <ASTRALA_URL>/v1/mcp with the key from $ASTRALA_API_KEY; the answer is written to stdout as one line.
// Notifications (no "id") get no answer; anything that is not a JSON-RPC 2.0 answer becomes an error answer
// {"code": -32000, "message": "Astrala answered HTTP <status>: <detail>"}. Ends (exit 0) when stdin closes.
#pragma once

#include <cstddef>
#include <span>
#include <string>

#include "astrala/clitools/common.hpp"

namespace astrala::clitools::mcp_stdio {

inline constexpr std::size_t kMaxMessageBytes = 16 * 1024 * 1024;   // one stdin line; longer lines are skipped
inline constexpr std::size_t kMaxAnswerBytes = 16 * 1024 * 1024;    // one HTTP answer; larger is an error answer
inline constexpr std::size_t kMaxDetail = 300;                      // str(detail)[:300]
inline constexpr long long kRpcServerError = -32000;
inline constexpr int kTimeoutSeconds = 600;                         // urlopen(timeout=600): connect and each read

// Runs the bridge until stdin ends; returns the exit code (0, or 2 for a configuration error). `seams`: tests only.
[[nodiscard]] int run(std::span<const std::string> args, const Env& env, const Io& io, const Seams& seams = {});

}   // namespace astrala::clitools::mcp_stdio
