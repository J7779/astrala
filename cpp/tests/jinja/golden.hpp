// Feature cases where the C++ interpreter deliberately refuses (error "unsupported") while jinja2 produces output.
// Each is a construct whose Python output depends on object identity, randomness, addresses or big integers.
#pragma once
#include <algorithm>
#include <cstdint>
#include <string_view>

namespace golden {

inline bool refusal_allowed(std::string_view set, std::int64_t id) {
    // big integers (97 98 500), memory addresses of bound methods or generators (153 154 355 437), the self reference
    // (184), autoescape (281), random output (285 363), Markup joins (351), unported filters pprint wordwrap striptags
    // urlize xmlattr (362 384-387), str.encode / translate (441 442), dict.fromkeys (551)
    static constexpr std::int64_t features[] = {97, 98, 153, 154, 281, 285, 351, 355, 362, 363, 384, 385, 386, 387, 437, 441, 442, 500, 551};
    if (set != "features") return false;
    return std::find(std::begin(features), std::end(features), id) != std::end(features);
}

}   // namespace golden
