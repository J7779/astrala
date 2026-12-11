// Test kit (NP-08): JSON conveniences for ported tests (astrala::Json is the value type).
//
//   Json body = J(R"({"effect": "allow", "tool": "run_command", "pattern": "git status*"})");   // parse literal
//   Json o = obj({{"name", "Fetcher"}, {"tools", arr({"web_fetch"})}});                          // build
//   CHECK_EQ(resp.json()["rules"], J("[]"));                                                     // compare (1 == 1.0)
//   ids(list, "id")  -> vector<string> of a member over an array ([x["id"] for x in list])
#pragma once

#include <format>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"

namespace astrala::kit {

using astrala::Json;

// Parses JSON text; throws std::runtime_error (the test fails) on invalid text.
[[nodiscard]] Json J(std::string_view text);
// An object from members (Json::object).
[[nodiscard]] Json obj(std::initializer_list<Json::Member> members);
// An array from values.
[[nodiscard]] Json arr(std::initializer_list<Json> values);
// The values of `key` across an array of objects, as strings (str() of each; non-strings are dumped).
[[nodiscard]] std::vector<std::string> ids(const Json& list, std::string_view key = "id");
// Python `x in list` for a JSON array (Json equality).
[[nodiscard]] bool contains(const Json& list, const Json& value);
// Python `set(keys) <= set(obj)`: every key is a member of the object.
[[nodiscard]] bool has_keys(const Json& object, std::initializer_list<std::string_view> keys);
// Merges the members of `extra` into a copy of `base` (Python {**base, **extra}).
[[nodiscard]] Json merged(const Json& base, const Json& extra);
// Python str(value) for strings (the text) and json.dumps for the rest; used in messages.
[[nodiscard]] std::string to_text(const Json& value);
// Python json.dumps(value) (", " and ": " separators, ensure_ascii).
[[nodiscard]] std::string dumps(const Json& value);

}   // namespace astrala::kit

// Lets CHECK_EQ print JSON values on failure (define ASTRALA_KIT_NO_JSON_FORMATTER if another header provides one).
#ifndef ASTRALA_KIT_NO_JSON_FORMATTER
template <>
struct std::formatter<astrala::Json, char> {
    constexpr auto parse(std::format_parse_context& ctx) { return ctx.begin(); }
    auto format(const astrala::Json& j, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "{}", j.dump());
    }
};
#endif
