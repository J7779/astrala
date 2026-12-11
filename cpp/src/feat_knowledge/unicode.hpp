// Private: lookups in the generated tables (unicode_data.inc, from CPython 3.14 and the `tokenizers` library).
#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <string>

namespace astrala::feat_knowledge::uni {

struct Range {
    char32_t lo, hi;
};
struct MapEntry {
    char32_t cp;
    std::uint32_t offset, count;
};

#include "unicode_data.inc"

// True if c lies in one of the sorted, disjoint ranges.
[[nodiscard]] inline bool in_ranges(std::span<const Range> table, char32_t c) noexcept {
    auto it = std::upper_bound(table.begin(), table.end(), c, [](char32_t v, const Range& r) { return v < r.lo; });
    if (it == table.begin()) return false;
    --it;
    return c >= it->lo && c <= it->hi;
}

// The mapping of c, or nullptr when the table has no entry (the code point maps to itself).
[[nodiscard]] inline const MapEntry* find_map(std::span<const MapEntry> table, char32_t c) noexcept {
    auto it = std::lower_bound(table.begin(), table.end(), c, [](const MapEntry& e, char32_t v) { return e.cp < v; });
    if (it == table.end() || it->cp != c) return nullptr;
    return &*it;
}

// Appends the mapping of c (or c itself) from a table and its pool.
inline void append_mapped(std::u32string& out, std::span<const MapEntry> table, std::span<const char32_t> pool,
                          char32_t c) {
    if (const MapEntry* e = find_map(table, c)) {
        const auto first = pool.subspan(e->offset, e->count);
        out.append(first.begin(), first.end());
    } else {
        out.push_back(c);
    }
}

}   // namespace astrala::feat_knowledge::uni
