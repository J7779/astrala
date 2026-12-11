// NP-02: the contract of the JavaScript custom_tool helper, shared by the helper program and the core (library
// astrala_helperkit, depends on base only: safe to link into the server). Replaces cpp/helpers/custom_tool.py and the
// Python parts of astrala/customtools.py (validate's compile, the `def run(` rule).
//
// Helper methods (protocol v1, one call per process):
//   run   {code, args}  -> {ok: true, result, log_path} | {ok: false, error, traceback, log_path}
//   check {code}        -> {python: bool, problem: null | {lineno, msg}, has_run: bool}   (never runs the code)
// The tool code is JavaScript and defines `function run(args) { ... }` (args = the JSON object of arguments; the
// return value must be JSON-representable; a returned promise is awaited). console.log/print go to the log file.
// Network: `http.request({method, url, headers, body, timeout_ms})`, `http.get(url, headers)`,
// `http.post(url, body, headers)` -> {status, url, headers, body, truncated}; each is a question "http" to the core
// (validate_http_request below), answered by the guarded network client (feat_helpers::answer_custom_tool_http).
#pragma once

#include <chrono>
#include <cstddef>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::helperkit::customtool {

// What a stored Python tool answers instead of running (the list route marks such tools with "python": true).
inline constexpr std::string_view kPythonToolMessage =
    "This tool was written in Python, which this version does not include. Rewrite it in JavaScript.";
inline constexpr std::string_view kOnePerProcess = "This helper runs one tool call per process.";

inline constexpr std::string_view kHttpQuestion = "http";
inline constexpr std::size_t kMaxHttpRequests = 50;                   // per tool call
inline constexpr std::size_t kMaxUrlBytes = 8192;
inline constexpr std::size_t kMaxHttpHeaders = 32;
inline constexpr std::size_t kMaxHeaderBytes = 8192;                  // name + value
inline constexpr std::size_t kMaxRequestBody = 256 * 1024;
inline constexpr std::size_t kMaxResponseBody = 512 * 1024;           // larger bodies are cut (truncated: true)
inline constexpr std::chrono::milliseconds kDefaultHttpTimeout{15'000};
inline constexpr std::chrono::milliseconds kMaxHttpTimeout{30'000};
inline constexpr std::size_t kMaxResultBytes = 512 * 1024;            // the tool's JSON result
inline constexpr std::size_t kMaxLogBytes = 1024 * 1024;              // console output kept in the log file
inline constexpr std::string_view kHttpMethods[] = {"GET", "HEAD", "POST"};   // the server-mode client allows these

// True if `code` is (most likely) a Python tool: a line `def name(...):`, `from x import y` or a bare `import x`.
// None of these is valid in a JavaScript script, so a JavaScript tool is never mistaken for Python.
[[nodiscard]] bool looks_like_python(std::string_view code) noexcept;
// True if the code visibly defines a top-level `run`: `function run(`, `async function run(`, `run = ` (let/const/var).
[[nodiscard]] bool defines_run(std::string_view code) noexcept;
// The checked form of an http question's data: {method, url, headers: [[name, value]...], body, timeout_ms}.
// Errors "invalid" with a sentence safe to show to the tool author. The core applies it again before any request.
[[nodiscard]] Result<Json> validate_http_request(const Json& data);

}   // namespace astrala::helperkit::customtool
