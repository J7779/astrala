// Private helpers of feat_agent (not part of the public surface).
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "astrala/app/policy.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/app/provider.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_agent::detail {

// Python len(str) of UTF-8 text (invalid bytes count one each).
[[nodiscard]] std::size_t cp_len(std::string_view s) noexcept;
// Byte offset of code point `n` (or s.size()).
[[nodiscard]] std::size_t cp_offset(std::string_view s, std::size_t n) noexcept;
// text[:n] / text[-n:] in code points.
[[nodiscard]] std::string_view cp_head(std::string_view s, std::size_t n) noexcept;
[[nodiscard]] std::string_view cp_tail(std::string_view s, std::size_t n) noexcept;
// str.strip() / rstrip() / lstrip() for ASCII and the common Unicode spaces.
[[nodiscard]] std::string_view py_strip(std::string_view s) noexcept;
[[nodiscard]] std::string_view py_rstrip(std::string_view s) noexcept;
[[nodiscard]] std::string_view py_lstrip(std::string_view s) noexcept;
// Python str(value) for scalars as f-strings print them (None, True, 1.5, text).
[[nodiscard]] std::string py_str(const Json& v);
// Python's int(x) for a JSON value: int, integral float, decimal string (with surrounding spaces, sign, '_').
[[nodiscard]] Result<std::int64_t> py_int(const Json& v);
// An error whose message is the text the model sees ("<Type>: <message>").
[[nodiscard]] inline std::unexpected<Error> tool_error(std::string_view type, std::string_view message,
                                                      std::string code = "tool") {
    return std::unexpected<Error>(Error{std::move(code), std::string(type) + ": " + std::string(message), 0});
}
// json.dumps(value, sort_keys=True, default=str) as agent.py's repeat signature uses.
[[nodiscard]] std::string sorted_dump(const Json& v);
// Lower-case hex SHA-1 of bytes.
[[nodiscard]] std::string sha1_hex(std::string_view bytes);
// The ToolPolicy a policy JSON describes ("_policy" of a prepared request).
[[nodiscard]] app::ToolPolicy policy_from_json(const Json& j);
// Private copies of provider.hpp's free functions (implemented by WP-04's library, which feat_agent does not link):
// providers.base.parse_arguments, new_call_id, GenerationStats::to_json, split_id(model)[0].
[[nodiscard]] Json parse_arguments(const Json& raw);
[[nodiscard]] std::string new_call_id();
[[nodiscard]] Json stats_json(const app::GenerationStats& s);
[[nodiscard]] std::string provider_of(std::string_view model_id);
// The "_principal" of a prepared request: written by prepare_for, read back when the run starts (and by compaction).
// via_from: Via 0..4 (local, session, api_key, web_key, run) round-trip; anything else is Via::run (fails closed).
[[nodiscard]] Json principal_json(const app::Principal& p);
[[nodiscard]] std::optional<app::Principal> principal_from(const Json& j);
[[nodiscard]] app::Via via_from(const Json& v) noexcept;
// time.time()
[[nodiscard]] double now();

}   // namespace astrala::feat_agent::detail
