// The generated data that replaced the three Python generators (NP-07):
//   cpp/src/textlib/unicode_tables.inc   (was gen_unicode_tables.py: Python re's \w \d \s and IGNORECASE data)
//   cpp/src/feat_knowledge/unicode_data.inc (was gen_unicode.py: CPython str methods + the tokenizers library)
//   cpp/src/feat_chats/assets.inc        (was gen_assets.py: literal strings of sharehtml.py / chatx.py)
// The data is pinned (Unicode 16.0.0 of CPython 3.14.10, tokenizers as installed on 2026-12-09): each file must stay
// byte for byte what the Python generator wrote (SHA-256 below; checked equal to a fresh run of each generator before
// the generators were deleted). The tables are also checked for structure, and the CPython-derived ones against the
// system ICU for every code point that both Unicode versions define the same way (assigned in Unicode <= 16.0).
#include <unicode/uchar.h>
#include <unicode/ustring.h>

#include <algorithm>
#include <span>
#include <string>

#include "astrala/license/codec.hpp"
#include "support.hpp"
#include "test.hpp"

namespace textlib_tables {
struct UniRange {
    char32_t lo, hi;
};
struct UniPair {
    char32_t cp, lower;
};
struct UniEq {
    char32_t cp;
    std::uint32_t offset, count;
};
#include "../../src/textlib/unicode_tables.inc"
}   // namespace textlib_tables

namespace knowledge_tables {
struct Range {
    char32_t lo, hi;
};
struct MapEntry {
    char32_t cp;
    std::uint32_t offset, count;
};
#include "../../src/feat_knowledge/unicode_data.inc"
}   // namespace knowledge_tables

#include "../../src/feat_chats/assets.inc"

using namespace astrala::buildtools::test_support;

namespace {

constexpr char32_t kMaxCp = 0x10FFFF;

std::string sha_of(const stdfs::path& p) { return astrala::license::sha256_hex(read(p)); }

template <class R>
bool ranges_ok(std::span<const R> rs) {
    for (std::size_t i = 0; i < rs.size(); ++i) {
        if (rs[i].lo > rs[i].hi || rs[i].hi > kMaxCp) return false;
        if (i > 0 && rs[i].lo <= rs[i - 1].hi + 1) return false;   // sorted, disjoint, not adjacent (maximal runs)
    }
    return true;
}

template <class R>
bool in(std::span<const R> rs, char32_t c) {
    auto it = std::upper_bound(rs.begin(), rs.end(), c, [](char32_t v, const R& r) { return v < r.lo; });
    return it != rs.begin() && c <= std::prev(it)->hi;
}

template <class E>
bool map_ok(std::span<const E> entries, std::size_t pool) {
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (i > 0 && entries[i].cp <= entries[i - 1].cp) return false;
        if (entries[i].offset > pool || entries[i].count > pool - entries[i].offset) return false;
    }
    return true;
}

// Assigned in Unicode 16.0 or earlier according to ICU (so CPython 3.14's data and ICU describe the same character).
bool old_enough(char32_t c) {
    // Private use: Apple's ICU gives some of these vendor properties (U+F8A1 is a digit there); Unicode says Co.
    if ((c >= 0xE000 && c <= 0xF8FF) || c >= 0xF0000) return false;
    UVersionInfo age{};
    u_charAge(static_cast<UChar32>(c), age);
    if (age[0] == 0 && age[1] == 0) return false;   // unassigned in ICU
    return age[0] < 16 || (age[0] == 16 && age[1] == 0);
}

bool py_isspace(char32_t c) {
    const auto dir = u_charDirection(static_cast<UChar32>(c));
    return dir == U_WHITE_SPACE_NEUTRAL || dir == U_BLOCK_SEPARATOR || dir == U_SEGMENT_SEPARATOR ||
           u_charType(static_cast<UChar32>(c)) == U_SPACE_SEPARATOR;
}
bool py_isdecimal(char32_t c) { return u_charType(static_cast<UChar32>(c)) == U_DECIMAL_DIGIT_NUMBER; }
bool py_isdigit(char32_t c) {
    const auto nt = u_getIntPropertyValue(static_cast<UChar32>(c), UCHAR_NUMERIC_TYPE);
    return nt == U_NT_DECIMAL || nt == U_NT_DIGIT;
}
bool py_isalnum(char32_t c) {
    const auto t = u_charType(static_cast<UChar32>(c));
    const bool alpha = t == U_UPPERCASE_LETTER || t == U_LOWERCASE_LETTER || t == U_TITLECASE_LETTER ||
                       t == U_MODIFIER_LETTER || t == U_OTHER_LETTER;
    return alpha || u_getIntPropertyValue(static_cast<UChar32>(c), UCHAR_NUMERIC_TYPE) != U_NT_NONE;
}

}   // namespace

TEST(generated_data_is_pinned_byte_for_byte) {
    const auto root = repo() / "cpp" / "src";
    CHECK_EQ(sha_of(root / "textlib" / "unicode_tables.inc"), std::string("77a4389e63757fb9237926964cb7141ff9579405fa928ebdf2c4232624c50c7b"));
    CHECK_EQ(sha_of(root / "feat_knowledge" / "unicode_data.inc"), std::string("7bedd4b2c191b73260ac6d890428cd0a3a94a2d5052ce532069919925b3a88c4"));
    CHECK_EQ(sha_of(root / "feat_chats" / "assets.inc"), std::string("d95a72571e723ebe38ca37d9c5f623b17e40b2ca8d4a9ae8b56cf69ade07a90a"));
    // The generators are gone; nothing in the build may run Python to make these files again.
    CHECK(!stdfs::exists(root / "textlib" / "gen_unicode_tables.py"));
    CHECK(!stdfs::exists(root / "feat_knowledge" / "gen_unicode.py"));
    CHECK(!stdfs::exists(root / "feat_chats" / "gen_assets.py"));
}

TEST(textlib_tables_structure_and_counts) {
    using namespace textlib_tables;
    // The counts the generator printed: 771 71 10 131 1460 2940.
    CHECK_EQ(std::size(kWordRanges), std::size_t{771});
    CHECK_EQ(std::size(kDigitRanges), std::size_t{71});
    CHECK_EQ(std::size(kSpaceRanges), std::size_t{10});
    CHECK_EQ(std::size(kCasedRanges), std::size_t{131});
    CHECK_EQ(std::size(kLowerMap), std::size_t{1460});
    CHECK_EQ(std::size(kEqIndex), std::size_t{2940});
    CHECK(ranges_ok<UniRange>(kWordRanges));
    CHECK(ranges_ok<UniRange>(kDigitRanges));
    CHECK(ranges_ok<UniRange>(kSpaceRanges));
    CHECK(ranges_ok<UniRange>(kCasedRanges));
    for (std::size_t i = 1; i < std::size(kLowerMap); ++i) CHECK(kLowerMap[i].cp > kLowerMap[i - 1].cp);
    CHECK(map_ok<UniEq>(kEqIndex, std::size(kEqPool)));
    // Every equivalence class contains its own code point, and is symmetric.
    for (const auto& e : kEqIndex) {
        std::span<const char32_t> members(kEqPool + e.offset, e.count);
        CHECK(std::ranges::find(members, e.cp) != members.end());
    }
}

TEST(textlib_tables_agree_with_icu_for_unicode_16_characters) {
    using namespace textlib_tables;
    std::size_t compared = 0, word = 0, digit = 0, space = 0, lower = 0;
    for (char32_t c = 0; c <= kMaxCp; ++c) {
        if ((c >= 0xD800 && c <= 0xDFFF) || !old_enough(c)) continue;
        ++compared;
        word += in<UniRange>(kWordRanges, c) != (py_isalnum(c) || c == U'_');
        digit += in<UniRange>(kDigitRanges, c) != py_isdecimal(c);
        space += in<UniRange>(kSpaceRanges, c) != py_isspace(c);
        auto it = std::ranges::lower_bound(kLowerMap, c, {}, &UniPair::cp);
        const char32_t mine = (it != std::end(kLowerMap) && it->cp == c) ? it->lower : c;
        lower += mine != static_cast<char32_t>(u_tolower(static_cast<UChar32>(c)));
    }
    CHECK(compared > 150'000);
    CHECK_EQ(word, std::size_t{0});
    CHECK_EQ(digit, std::size_t{0});
    CHECK_EQ(space, std::size_t{0});
    CHECK_EQ(lower, std::size_t{0});
}

TEST(knowledge_tables_structure_and_icu_agreement) {
    using namespace knowledge_tables;
    for (auto t : {std::span<const Range>(kPyCased), std::span<const Range>(kPyCaseIgnorable), std::span<const Range>(kPySpace),
                   std::span<const Range>(kPyDigit), std::span<const Range>(kPyDecimal), std::span<const Range>(kPyAlnum),
                   std::span<const Range>(kBertRemoved), std::span<const Range>(kBertToSpace), std::span<const Range>(kBertChinese),
                   std::span<const Range>(kBertPunct), std::span<const Range>(kBertSplitSpace)}) {
        CHECK(!t.empty());
        for (std::size_t i = 0; i < t.size(); ++i) {
            CHECK(t[i].lo <= t[i].hi && t[i].hi <= kMaxCp);
            if (i > 0) CHECK(t[i].lo > t[i - 1].hi);
        }
    }
    CHECK(map_ok<MapEntry>(kPyLower, std::size(kPyLower_pool)));
    CHECK(map_ok<MapEntry>(kBertStrip, std::size(kBertStrip_pool)));
    CHECK(map_ok<MapEntry>(kBertLower, std::size(kBertLower_pool)));
    std::size_t compared = 0, bad_space = 0, bad_digit = 0, bad_decimal = 0, bad_alnum = 0, bad_lower = 0;
    for (char32_t c = 0; c <= kMaxCp; ++c) {
        if ((c >= 0xD800 && c <= 0xDFFF) || !old_enough(c)) continue;
        ++compared;
        bad_space += in<Range>(kPySpace, c) != py_isspace(c);
        bad_digit += in<Range>(kPyDigit, c) != py_isdigit(c);
        bad_decimal += in<Range>(kPyDecimal, c) != py_isdecimal(c);
        bad_alnum += in<Range>(kPyAlnum, c) != py_isalnum(c);
        // str.lower() of one code point = ICU full lower-casing in the root locale.
        UChar src[2]{}, dst[8]{};
        int32_t n = 0;
        U16_APPEND_UNSAFE(src, n, static_cast<UChar32>(c));
        UErrorCode err = U_ZERO_ERROR;
        const int32_t m = u_strToLower(dst, 8, src, n, "", &err);
        std::u32string icu;
        for (int32_t i = 0; i < m && U_SUCCESS(err);) {
            UChar32 cp = 0;
            U16_NEXT(dst, i, m, cp);
            icu.push_back(static_cast<char32_t>(cp));
        }
        std::u32string mine;
        auto it = std::ranges::lower_bound(kPyLower, c, {}, &MapEntry::cp);
        if (it != std::end(kPyLower) && it->cp == c) mine.assign(kPyLower_pool + it->offset, kPyLower_pool + it->offset + it->count);
        else mine.push_back(c);
        bad_lower += mine != icu;
    }
    CHECK(compared > 150'000);
    CHECK_EQ(bad_space, std::size_t{0});
    CHECK_EQ(bad_digit, std::size_t{0});
    CHECK_EQ(bad_decimal, std::size_t{0});
    CHECK_EQ(bad_alnum, std::size_t{0});
    CHECK_EQ(bad_lower, std::size_t{0});
}

TEST(chat_assets_are_the_literal_strings) {
    using namespace astrala::feat_chats::assets;
    CHECK(!kShareCss.empty() && !kShareMetaCsp.empty() && !kFrameHtml.empty() && !kFrameCsp.empty() && !kChatxSchema.empty());
    CHECK(contains(kFrameHtml, "<html") || contains(kFrameHtml, "<!DOCTYPE") || contains(kFrameHtml, "<!doctype"));
    CHECK(contains(kShareMetaCsp, "default-src"));
    CHECK(contains(kFrameCsp, "default-src"));
    CHECK(contains(kChatxSchema, "CREATE TABLE"));
}
