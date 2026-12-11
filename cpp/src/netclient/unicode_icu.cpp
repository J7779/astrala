// Case folding and NFKC with ICU (Linux, Windows). See unicode.hpp. Full case folding (u_strFoldCase with the default
// option, as CFStringFold with kCFCompareCaseInsensitive), then NFKC (unorm2_getNFKCInstance).
#include <unicode/unorm2.h>
#include <unicode/ustring.h>
#include <unicode/utypes.h>

#include <limits>
#include <vector>

#include "unicode.hpp"

namespace astrala::netclient::detail {

Result<std::u32string> fold_nfkc(std::string_view utf8) {
    if (utf8.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max() / 4))
        return fail("invalid", "The host name is too long.");
    const auto in_len = static_cast<std::int32_t>(utf8.size());
    // UTF-8 -> UTF-16; ill-formed UTF-8 (including encoded surrogates) is refused, as CFStringCreateWithBytes does.
    UErrorCode st = U_ZERO_ERROR;
    std::int32_t u16_len = 0;
    u_strFromUTF8(nullptr, 0, &u16_len, utf8.data(), in_len, &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return fail("invalid", "The host name is not valid UTF-8.");
    std::vector<UChar> u16(static_cast<std::size_t>(u16_len) + 1);
    st = U_ZERO_ERROR;
    u_strFromUTF8(u16.data(), static_cast<std::int32_t>(u16.size()), &u16_len, utf8.data(), in_len, &st);
    if (U_FAILURE(st)) return fail("invalid", "The host name is not valid UTF-8.");

    // Full case folding (a character can fold to up to three).
    std::vector<UChar> folded(static_cast<std::size_t>(u16_len) * 3 + 1);
    st = U_ZERO_ERROR;
    const std::int32_t folded_len = u_strFoldCase(folded.data(), static_cast<std::int32_t>(folded.size()), u16.data(),
                                                  u16_len, U_FOLD_CASE_DEFAULT, &st);
    if (U_FAILURE(st)) return fail("invalid", "The host name could not be converted.");

    // NFKC.
    st = U_ZERO_ERROR;
    const UNormalizer2* nfkc = unorm2_getNFKCInstance(&st);
    if (U_FAILURE(st) || nfkc == nullptr) return fail("invalid", "The host name could not be converted.");
    std::int32_t norm_len = unorm2_normalize(nfkc, folded.data(), folded_len, nullptr, 0, &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return fail("invalid", "The host name could not be converted.");
    std::vector<UChar> norm(static_cast<std::size_t>(norm_len) + 1);
    st = U_ZERO_ERROR;
    norm_len = unorm2_normalize(nfkc, folded.data(), folded_len, norm.data(), static_cast<std::int32_t>(norm.size()), &st);
    if (U_FAILURE(st)) return fail("invalid", "The host name could not be converted.");

    // UTF-16 -> code points.
    std::u32string out;
    out.reserve(static_cast<std::size_t>(norm_len));
    for (std::int32_t i = 0; i < norm_len;) {
        const char16_t hi = norm[static_cast<std::size_t>(i)];
        if (hi >= 0xD800 && hi <= 0xDBFF && i + 1 < norm_len) {
            const char16_t lo = norm[static_cast<std::size_t>(i) + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                out.push_back(0x10000 + ((static_cast<char32_t>(hi) - 0xD800) << 10) + (static_cast<char32_t>(lo) - 0xDC00));
                i += 2;
                continue;
            }
        }
        out.push_back(static_cast<char32_t>(hi));
        ++i;
    }
    return out;
}

}   // namespace astrala::netclient::detail
