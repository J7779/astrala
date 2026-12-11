// Untrusted text from MCP servers (astrala/mcpx.py): description sanitising, schema cleaning, tool hashes for
// pinning, model-facing descriptions, collision-free tool names, stdio server definitions.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_mcp {

inline constexpr std::size_t kMaxDesc = 1024;        // mcpx.MAX_DESC
inline constexpr std::size_t kMaxPropDesc = 300;     // mcpx.MAX_PROP_DESC
inline constexpr std::size_t kMaxSchemaDepth = 12;   // sanitize_schema depth
inline constexpr std::size_t kMaxSchemaItems = 200;
inline constexpr std::size_t kMaxToolName = 64;      // full names mcp__<server>__<tool>
inline constexpr std::size_t kMaxArgs = 64, kMaxArgLen = 4096, kMaxEnv = 64, kMaxEnvValue = 8192;
inline constexpr std::size_t kMaxCommand = 1024;

// mcpx.sanitize_text: (clean text, flags). Flags in order: hidden_chars, markup, instruction_like, truncated.
// `limit` counts code points as Python's len().
[[nodiscard]] std::pair<std::string, std::vector<std::string>> sanitize_text(std::string_view text, std::size_t limit = kMaxDesc);
// mcpx.sanitize_schema: nested description/title strings cleaned and capped; 200 items per level; depth 12.
[[nodiscard]] Json sanitize_schema(const Json& schema, std::size_t depth = 0);
// mcpx.tool_hash: sha256 of json.dumps({"name","description","schema"}, sort_keys, ensure_ascii=False, (",",":")).
[[nodiscard]] std::string tool_hash(std::string_view name, std::string_view description, const Json& schema);
// mcpx.model_description: "[Tool 't' from MCP server 's'. ...untrusted...] <clean>" and the flags.
[[nodiscard]] std::pair<std::string, std::vector<std::string>> model_description(std::string_view server, std::string_view tool,
                                                                                 std::string_view description);
// mcp_manager.slug: lower-case, runs of other characters -> '-', stripped, 40 code points, "server" if empty.
[[nodiscard]] std::string server_slug(std::string_view name);
// "mcp__<server>__<tool with [^A-Za-z0-9_.-] -> _>" cut to 64 bytes (Hub._rebuild base name).
[[nodiscard]] std::string base_tool_name(std::string_view server, std::string_view tool);
// Python str.strip() (Unicode whitespace) and str[:n] by code points.
[[nodiscard]] std::string py_strip(std::string_view s);
[[nodiscard]] std::string py_prefix(std::string_view s, std::size_t code_points);
[[nodiscard]] std::size_t py_len(std::string_view s) noexcept;

// mcpx.validate_stdio: the normalised definition {name, command, args, env, cwd, enabled, owner} or "invalid" with
// Python's message.
[[nodiscard]] Result<Json> validate_stdio(const Json& cfg);
// mcpx.SECRET_REF_RE: the secret name of a "{{secret:NAME}}" value, or empty.
[[nodiscard]] std::string secret_ref(std::string_view value);

// The fixed catalog of well-known stdio servers (mcpx.CATALOG).
[[nodiscard]] Json catalog();

}   // namespace astrala::feat_mcp
