// WP-16 feat_devtools: agent tools (javascript_run, browser_open, screen_capture, clipboard_read, clipboard_write) and
// feat_mcp::McpxExtras (private; compiled when feat_mcp is part of the build).
#pragma once

#include <memory>
#include <string_view>

#include "astrala/app/services.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_devtools/interpreter.hpp"

namespace astrala::feat_devtools {

// The code interpreter's agent tool (JavaScript through JavaScriptCore). It was "python_run" while the interpreter
// ran Python; role grants and allow rules that name "python_run" no longer match.
inline constexpr std::string_view kInterpreterTool = "javascript_run";

[[nodiscard]] Status register_tools(app::Services& svc, std::shared_ptr<interpreter::Interpreter> interp);

}   // namespace astrala::feat_devtools
