// Test kit: JSON conveniences.
#include "kit/json.hpp"

#include <stdexcept>

namespace astrala::kit {

Json J(std::string_view text) {
    auto r = Json::parse(text);
    if (!r) throw std::runtime_error(std::format("invalid JSON in test ({}): {}", r.error().message, text.substr(0, 200)));
    return std::move(*r);
}

Json obj(std::initializer_list<Json::Member> members) { return Json::object(members); }

Json arr(std::initializer_list<Json> values) { return Json(Json::Array(values)); }

std::vector<std::string> ids(const Json& list, std::string_view key) {
    std::vector<std::string> out;
    for (const auto& x : list.items()) {
        const Json& v = x[key];
        out.push_back(v.is_string() ? v.str() : v.dump());
    }
    return out;
}

bool contains(const Json& list, const Json& value) {
    for (const auto& x : list.items())
        if (x == value) return true;
    return false;
}

bool has_keys(const Json& object, std::initializer_list<std::string_view> keys) {
    for (auto k : keys)
        if (!object.contains(k)) return false;
    return true;
}

Json merged(const Json& base, const Json& extra) {
    Json out = base.is_object() ? base : Json::object();
    for (const auto& [k, v] : extra.members()) out.set(k, v);
    return out;
}

std::string to_text(const Json& value) { return value.is_string() ? value.str() : dumps(value); }

std::string dumps(const Json& value) { return python_json_dumps(value); }

}   // namespace astrala::kit
