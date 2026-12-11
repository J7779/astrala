// Small helpers shared by the I4 conformance ports (test_mcpx_server, test_media*, test_memory_real,
// test_modelsx_server, test_protect_bundle): Python built-ins the tests lean on.
#pragma once

#include <format>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "kit/kit.hpp"

// Python `assert expr`: fails and leaves the test.
#define PY_ASSERT(expr) ASSERT_MSG(expr, std::string(#expr))

namespace i4 {

using astrala::Json;
using namespace astrala::kit;

// Python list[i]: an IndexError (test failure) instead of reading past the end.
inline const Json& nth(const Json& v, std::size_t i) {
    if (!v.is_array() || i >= v.size()) throw std::runtime_error(std::format("IndexError: index {} of {}", i, v.dump()));
    return v[i];
}
inline const Json& nth(const std::vector<Json>& v, std::size_t i) {
    if (i >= v.size()) throw std::runtime_error(std::format("IndexError: index {} of a list of {}", i, v.size()));
    return v[i];
}
inline const Json& last(const std::vector<Json>& v) {
    if (v.empty()) throw std::runtime_error("IndexError: [-1] of an empty list");
    return v.back();
}
// dict[key]: a KeyError instead of a silent null.
inline const Json& key(const Json& o, std::string_view k) {
    const Json* f = o.find(k);
    if (!f) throw std::runtime_error(std::format("KeyError: '{}' in {}", k, o.dump().substr(0, 500)));
    return *f;
}
inline bool has(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }
// Python `s in container`: a key of a dict, an element of a list, a substring of a str.
inline bool py_in(const Json& container, std::string_view s) {
    if (container.is_object()) return container.contains(s);
    if (container.is_array()) return contains(container, Json(s));
    if (container.is_string()) return has(container.str(), s);
    throw std::runtime_error("TypeError: argument of type " + container.dump() + " is not iterable");
}
// {x[k] for x in list}
inline std::set<std::string> name_set(const Json& list, std::string_view k = "name") {
    std::set<std::string> out;
    for (const auto& x : list.items()) out.insert(x[k].is_string() ? x[k].str() : x[k].dump());
    return out;
}
inline std::set<std::string> str_set(std::initializer_list<std::string_view> l) { return {l.begin(), l.end()}; }
inline Json user_msg(std::string_view text) {
    return arr({obj({{"role", Json("user")}, {"content", Json(text)}})});
}
inline bool status_in(int s, std::initializer_list<int> l) {
    for (int x : l)
        if (s == x) return true;
    return false;
}

}   // namespace i4
