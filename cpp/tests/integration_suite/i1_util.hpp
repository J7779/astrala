// Small helpers shared by the I1 conformance ports (tests/integration test_actions_server ... test_audioin_server).
// Only Python built-ins the tests lean on: list indexing that fails instead of reading past the end, `x in s`,
// list comprehensions over JSON arrays.
#pragma once

#include <algorithm>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "kit/kit.hpp"

namespace i1 {

using astrala::Json;
using namespace astrala::kit;

// Python list[i]: an IndexError (test failure) instead of undefined behaviour.
inline const Json& nth(const std::vector<Json>& v, std::size_t i) {
    if (i >= v.size()) throw std::runtime_error(std::format("IndexError: index {} of a list of {}", i, v.size()));
    return v[i];
}
inline const Json& nth(const Json& v, std::size_t i) {
    if (!v.is_array() || i >= v.size()) throw std::runtime_error(std::format("IndexError: index {} of {}", i, v.dump()));
    return v[i];
}
inline const Json& last(const std::vector<Json>& v) {
    if (v.empty()) throw std::runtime_error("IndexError: [-1] of an empty list");
    return v.back();
}
inline const Json& last(const Json& v) {
    if (!v.is_array() || v.size() == 0) throw std::runtime_error("IndexError: [-1] of " + v.dump());
    return v[v.size() - 1];
}

// `needle in hay` for text.
inline bool has(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }
inline bool has(const std::string& hay, std::string_view needle) { return has(std::string_view(hay), needle); }
inline bool has(const char* hay, std::string_view needle) { return has(std::string_view(hay), needle); }
inline bool has(const Json& hay, std::string_view needle) { return has(std::string_view(hay.str()), needle); }
// `s in list` for a list of strings.
inline bool vin(const std::vector<std::string>& v, std::string_view s) { return std::find(v.begin(), v.end(), s) != v.end(); }

// {"role": role, "content": text}
inline Json msg(std::string_view role, Json content) { return obj({{"role", Json(role)}, {"content", std::move(content)}}); }
inline Json user(std::string_view text) { return arr({msg("user", Json(text))}); }

// [x[key] for x in list] as strings.
inline std::vector<std::string> names(const std::vector<Json>& v, std::string_view key = "name") {
    std::vector<std::string> out;
    for (const auto& x : v) out.push_back(x[key].str());
    return out;
}
inline std::vector<std::string> strs(std::initializer_list<std::string_view> l) { return {l.begin(), l.end()}; }

// Python str.startswith / endswith on JSON strings.
inline bool starts(const Json& j, std::string_view p) { return j.is_string() && j.str().starts_with(p); }
inline bool ends(const Json& j, std::string_view p) { return j.is_string() && j.str().ends_with(p); }

// A key that is in a JSON array of strings.
inline bool in_list(const Json& list, std::string_view s) { return contains(list, Json(s)); }

// Python `(x or default)` truthiness for headers.
inline std::string hdr(const Response& r, std::string_view name) { return r.headers.value(name); }

}   // namespace i1
