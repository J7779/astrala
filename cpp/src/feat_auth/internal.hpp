// Private helpers of the auth package (not installed for other packages).
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/db/value.hpp"
#include "astrala/feat_auth/auth.hpp"

namespace astrala::feat_auth::detail {

// A database value as Python's sqlite3 hands it to json.dumps (BLOB -> null; the auth tables hold none).
[[nodiscard]] Json value_json(const db::Value& v);
// Number of code points of UTF-8 text (continuation bytes not counted), as Python len().
[[nodiscard]] std::size_t utf8_len(std::string_view s) noexcept;
// The first `n` code points (Python s[:n]).
[[nodiscard]] std::string utf8_prefix(std::string_view s, std::size_t n);
// Every byte taken as a Latin-1 character, written as UTF-8 (how Starlette decodes header values).
[[nodiscard]] std::string latin1_to_utf8(std::string_view s);
// urllib.parse.quote(s, safe="") of the UTF-8 bytes.
[[nodiscard]] std::string quote_all(std::string_view s);
// Python str.isprintable() for one code point.
[[nodiscard]] bool py_printable(char32_t cp) noexcept;
// Text of a JSON value when it is a string (routes._str), else `fallback`.
[[nodiscard]] std::string json_str(const Json& data, std::string_view key, std::string_view fallback = {});
// Python str(value) of a JSON value as the TOTP code path uses it (strings as is, integers in decimal).
[[nodiscard]] std::string py_str(const Json& v);
// Seconds rounded up as Retry-After (str(max(1, int(retry_after + 0.999)))).
[[nodiscard]] std::string retry_after_header(double seconds);
// "astrala.auth" log line helper target name.
inline constexpr std::string_view kLogger = "astrala.auth";

}   // namespace astrala::feat_auth::detail
