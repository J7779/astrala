// astrala_jinja: Python str semantics over UTF-8 (len, isspace, case mapping, repr). Python reference: CPython 3.14
// unicodeobject.c (str.isspace / isprintable / upper / lower / repr) as jinja2 templates observe it. Non-ASCII
// character classes and case mappings come from CoreFoundation (the macOS Unicode tables); see jinja.md for the
// Unicode-version caveat.
#if ASTRALA_MACOS
#include <CoreFoundation/CoreFoundation.h>
#else
// ICU's C interface: the same Unicode classes and full case mappings as CoreFoundation's (CF is built on ICU).
#define U_SHOW_CPLUSPLUS_API 0
#include <unicode/uchar.h>
#include <unicode/ustring.h>
#endif

#include <array>
#include <format>

#include <memory>
#include <type_traits>

#include "internal.hpp"

namespace astrala::jinja::detail {

std::unexpected<Error> err(std::string_view code, std::string message) {
    return std::unexpected<Error>(Error{std::string(code), std::move(message), 0});
}

std::size_t cp_count(std::string_view s) noexcept {
    std::size_t n = 0;
    for (char c : s) {
        if ((static_cast<unsigned char>(c) & 0xC0U) != 0x80U) ++n;
    }
    return n;
}

bool is_ascii(std::string_view s) noexcept {
    for (char c : s) {
        if (static_cast<unsigned char>(c) >= 0x80U) return false;
    }
    return true;
}

std::u32string decode(std::string_view s) {
    std::u32string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        auto c = static_cast<unsigned char>(s[i]);
        char32_t cp = 0;
        std::size_t n = 1;
        if (c < 0x80U) {
            cp = c;
        } else if ((c & 0xE0U) == 0xC0U) {
            cp = c & 0x1FU;
            n = 2;
        } else if ((c & 0xF0U) == 0xE0U) {
            cp = c & 0x0FU;
            n = 3;
        } else {
            cp = c & 0x07U;
            n = 4;
        }
        for (std::size_t k = 1; k < n && i + k < s.size(); ++k) {
            cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3FU);
        }
        out.push_back(cp);
        i += n;
    }
    return out;
}

void append_cp(std::string& out, char32_t c) {
    auto u = static_cast<std::uint32_t>(c);
    if (u < 0x80U) {
        out.push_back(static_cast<char>(u));
    } else if (u < 0x800U) {
        out.push_back(static_cast<char>(0xC0U | (u >> 6)));
        out.push_back(static_cast<char>(0x80U | (u & 0x3FU)));
    } else if (u < 0x10000U) {
        out.push_back(static_cast<char>(0xE0U | (u >> 12)));
        out.push_back(static_cast<char>(0x80U | ((u >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (u & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (u >> 18)));
        out.push_back(static_cast<char>(0x80U | ((u >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((u >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (u & 0x3FU)));
    }
}

std::string encode(std::u32string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char32_t c : s) append_cp(out, c);
    return out;
}

bool py_isspace(char32_t c) noexcept {
    switch (static_cast<std::uint32_t>(c)) {
        case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x1C: case 0x1D: case 0x1E: case 0x1F: case 0x20:
        case 0x85: case 0xA0: case 0x1680: case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000:
            return true;
        default:
            return c >= 0x2000 && c <= 0x200A;
    }
}

namespace {

#if ASTRALA_MACOS
bool cf_member(CFCharacterSetPredefinedSet set, char32_t c) noexcept {
    CFCharacterSetRef s = CFCharacterSetGetPredefined(set);   // owned by CoreFoundation, never released
    return s != nullptr && CFCharacterSetIsLongCharacterMember(s, static_cast<UTF32Char>(c)) != 0;
}

#else
// The predefined CFCharacterSets by their documented Unicode general categories.
enum CfSet {
    kCFCharacterSetControl,           // Cc, Cf
    kCFCharacterSetIllegal,           // Cn (unassigned)
    kCFCharacterSetLetter,            // L*, M*
    kCFCharacterSetDecimalDigit,      // Nd
    kCFCharacterSetLowercaseLetter,   // Ll
    kCFCharacterSetUppercaseLetter,   // Lu, Lt
    kCFCharacterSetNonBase,           // M*
};

bool cf_member(CfSet set, char32_t c) noexcept {
    if (c > 0x10FFFF) return false;
    const std::uint32_t m = U_GET_GC_MASK(static_cast<UChar32>(c));
    switch (set) {
        case kCFCharacterSetControl: return (m & (U_GC_CC_MASK | U_GC_CF_MASK)) != 0;
        case kCFCharacterSetIllegal: return (m & U_GC_CN_MASK) != 0;
        case kCFCharacterSetLetter: return (m & (U_GC_L_MASK | U_GC_M_MASK)) != 0;
        case kCFCharacterSetDecimalDigit: return (m & U_GC_ND_MASK) != 0;
        case kCFCharacterSetLowercaseLetter: return (m & U_GC_LL_MASK) != 0;
        case kCFCharacterSetUppercaseLetter: return (m & (U_GC_LU_MASK | U_GC_LT_MASK)) != 0;
        case kCFCharacterSetNonBase: return (m & U_GC_M_MASK) != 0;
    }
    return false;
}

#endif

bool private_use(char32_t c) noexcept {
    return (c >= 0xE000 && c <= 0xF8FF) || (c >= 0xF0000 && c <= 0xFFFFD) || (c >= 0x100000 && c <= 0x10FFFD);
}

#if ASTRALA_MACOS
// One CFString round trip for case mapping (CoreFoundation applies the full mappings and final-sigma context).
enum class CaseOp { upper, lower, capitalize };

struct CfRelease {
    void operator()(const void* p) const noexcept { CFRelease(p); }
};
template <class T>
using CfOwned = std::unique_ptr<std::remove_pointer_t<T>, CfRelease>;

std::string cf_case(std::string_view s, CaseOp op) {
    CfOwned<CFStringRef> src(CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(s.data()),   // C API boundary
                                              static_cast<CFIndex>(s.size()), kCFStringEncodingUTF8, false));
    if (!src) return std::string(s);
    CfOwned<CFMutableStringRef> owned(CFStringCreateMutableCopy(kCFAllocatorDefault, 0, src.get()));
    CFMutableStringRef m = owned.get();
    if (m == nullptr) return std::string(s);
    switch (op) {
        case CaseOp::upper: CFStringUppercase(m, nullptr); break;
        case CaseOp::lower: CFStringLowercase(m, nullptr); break;
        case CaseOp::capitalize: CFStringCapitalize(m, nullptr); break;
    }
    CFIndex len = CFStringGetLength(m);
    CFIndex need = 0;
    CFStringGetBytes(m, CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false, nullptr, 0, &need);
    std::string out(static_cast<std::size_t>(need), '\0');
    CFStringGetBytes(m, CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false, reinterpret_cast<UInt8*>(out.data()),   // C API boundary
                     need, &need);
    out.resize(static_cast<std::size_t>(need));
    return out;
}
#else
// Full, locale-independent case mappings through ICU (root locale), as CFStringUppercase/Lowercase/Capitalize with a
// null locale apply them. Text that is not valid UTF-8 is returned unchanged (as when CF cannot take it).
enum class CaseOp { upper, lower, capitalize };

std::string cf_case(std::string_view s, CaseOp op) {
    if (!std::in_range<std::int32_t>(s.size())) return std::string(s);
    UErrorCode st = U_ZERO_ERROR;
    std::int32_t n16 = 0;
    u_strFromUTF8(nullptr, 0, &n16, s.data(), static_cast<std::int32_t>(s.size()), &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return std::string(s);
    std::u16string src(static_cast<std::size_t>(n16), u'\0');
    st = U_ZERO_ERROR;
    u_strFromUTF8(src.data(), n16, nullptr, s.data(), static_cast<std::int32_t>(s.size()), &st);
    if (U_FAILURE(st)) return std::string(s);
    const auto map = [&](char16_t* dst, std::int32_t cap, UErrorCode* e) -> std::int32_t {
        switch (op) {
            case CaseOp::upper: return u_strToUpper(dst, cap, src.data(), n16, "", e);
            case CaseOp::lower: return u_strToLower(dst, cap, src.data(), n16, "", e);
            case CaseOp::capitalize: return u_strToTitle(dst, cap, src.data(), n16, nullptr, "", e);
        }
        return 0;
    };
    st = U_ZERO_ERROR;
    const std::int32_t need = map(nullptr, 0, &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return std::string(s);
    std::u16string mapped(static_cast<std::size_t>(need), u'\0');
    st = U_ZERO_ERROR;
    (void)map(mapped.data(), need, &st);
    if (U_FAILURE(st)) return std::string(s);
    std::int32_t n8 = 0;
    st = U_ZERO_ERROR;
    u_strToUTF8(nullptr, 0, &n8, mapped.data(), need, &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return std::string(s);
    std::string out(static_cast<std::size_t>(n8), '\0');
    st = U_ZERO_ERROR;
    u_strToUTF8(out.data(), n8, nullptr, mapped.data(), need, &st);
    if (U_FAILURE(st)) return std::string(s);
    return out;
}

#endif

}   // namespace

bool py_isprintable(char32_t c) noexcept {
    if (c < 0x80) return c >= 0x20 && c < 0x7F;
    if (c == 0x20) return true;
    if (c < 0xA0) return false;                                   // C1 controls
    if (py_isspace(c)) return false;                              // Zs / Zl / Zp (and the C0 spaces)
    if (c >= 0xD800 && c <= 0xDFFF) return false;                 // Cs
    if (private_use(c)) return false;                             // Co
    if (cf_member(kCFCharacterSetControl, c)) return false;       // Cc + Cf
    if (cf_member(kCFCharacterSetIllegal, c)) return false;       // Cn
    return true;
}

bool py_isalpha(char32_t c) noexcept {
    if (c < 0x80) return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    return cf_member(kCFCharacterSetLetter, c);
}

bool py_isdecimal(char32_t c) noexcept {
    if (c < 0x80) return c >= '0' && c <= '9';
    return cf_member(kCFCharacterSetDecimalDigit, c);
}

bool py_isdigit(char32_t c) noexcept {
    if (c < 0x80) return c >= '0' && c <= '9';
    if (c == 0xB2 || c == 0xB3 || c == 0xB9) return true;          // superscripts are digits, not decimals
    return cf_member(kCFCharacterSetDecimalDigit, c);
}

bool py_isalnum(char32_t c) noexcept {
    if (c < 0x80) return py_isalpha(c) || py_isdecimal(c);
    return py_isalpha(c) || py_isdigit(c) || cf_member(kCFCharacterSetDecimalDigit, c);
}

bool py_islower_cp(char32_t c) noexcept {
    if (c < 0x80) return c >= 'a' && c <= 'z';
    return cf_member(kCFCharacterSetLowercaseLetter, c);
}

bool py_isupper_cp(char32_t c) noexcept {
    if (c < 0x80) return c >= 'A' && c <= 'Z';
    return cf_member(kCFCharacterSetUppercaseLetter, c);
}

bool py_isword(char32_t c) noexcept {
    if (c < 0x80) return py_isalpha(c) || py_isdecimal(c) || c == '_';
    return py_isalnum(c) || cf_member(kCFCharacterSetNonBase, c);
}

std::string py_upper(std::string_view s) {
    if (is_ascii(s)) {
        std::string out(s);
        for (char& c : out) {
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
        }
        return out;
    }
    return cf_case(s, CaseOp::upper);
}

std::string py_lower(std::string_view s) {
    if (is_ascii(s)) {
        std::string out(s);
        for (char& c : out) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        }
        return out;
    }
    return cf_case(s, CaseOp::lower);
}

std::string py_titlecase_cp(char32_t c) {
    std::string one;
    append_cp(one, c);
    if (c < 0x80) {
        if (c >= 'a' && c <= 'z') one[0] = static_cast<char>(one[0] - 32);
        return one;
    }
    return cf_case(one, CaseOp::capitalize);
}

std::string py_str_repr(std::string_view s) {
    bool has_single = s.find('\'') != std::string_view::npos;
    bool has_double = s.find('"') != std::string_view::npos;
    char q = (has_single && !has_double) ? '"' : '\'';
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back(q);
    for (char32_t c : decode(s)) {
        if (c == static_cast<char32_t>(q) || c == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c == '\t') {
            out += "\\t";
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (py_isprintable(c)) {
            append_cp(out, c);
        } else if (c < 0x100) {
            out += std::format("\\x{:02x}", static_cast<unsigned>(c));
        } else if (c < 0x10000) {
            out += std::format("\\u{:04x}", static_cast<unsigned>(c));
        } else {
            out += std::format("\\U{:08x}", static_cast<unsigned>(c));
        }
    }
    out.push_back(q);
    return out;
}

}   // namespace astrala::jinja::detail
