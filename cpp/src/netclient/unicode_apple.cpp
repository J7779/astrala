// Case folding and NFKC with CoreFoundation (macOS). See unicode.hpp.
#include <CoreFoundation/CoreFoundation.h>

#include <memory>
#include <type_traits>
#include <vector>

#include "unicode.hpp"

namespace astrala::netclient::detail {
namespace {

// RAII for CF objects
struct CfRelease {
    void operator()(CFTypeRef ref) const noexcept {
        if (ref != nullptr) CFRelease(ref);
    }
};
template <class T>
using CfPtr = std::unique_ptr<std::remove_pointer_t<T>, CfRelease>;

}   // namespace

Result<std::u32string> fold_nfkc(std::string_view utf8) {
    // C API boundary: CoreFoundation takes the UTF-8 bytes as const UInt8*.
    CfPtr<CFStringRef> s(CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(utf8.data()),
                                                 static_cast<CFIndex>(utf8.size()), kCFStringEncodingUTF8, false));
    if (!s) return fail("invalid", "The host name is not valid UTF-8.");
    CfPtr<CFMutableStringRef> m(CFStringCreateMutableCopy(kCFAllocatorDefault, 0, s.get()));
    if (!m) return fail("invalid", "Out of memory.");
    CFStringFold(m.get(), kCFCompareCaseInsensitive, nullptr);
    CFStringNormalize(m.get(), kCFStringNormalizationFormKC);
    const CFIndex len = CFStringGetLength(m.get());
    CFIndex needed = 0;
    CFStringGetBytes(m.get(), CFRangeMake(0, len), kCFStringEncodingUTF32LE, 0, false, nullptr, 0, &needed);
    if (needed < 0 || needed % 4 != 0) return fail("invalid", "The host name could not be converted.");
    std::vector<UInt8> buf(static_cast<std::size_t>(needed));
    CFIndex used = 0;
    CFStringGetBytes(m.get(), CFRangeMake(0, len), kCFStringEncodingUTF32LE, 0, false, buf.data(), needed, &used);
    if (used != needed) return fail("invalid", "The host name could not be converted.");
    std::u32string out;
    for (std::size_t i = 0; i + 3 < buf.size(); i += 4) {
        out.push_back(static_cast<char32_t>(buf[i]) | (static_cast<char32_t>(buf[i + 1]) << 8) |
                      (static_cast<char32_t>(buf[i + 2]) << 16) | (static_cast<char32_t>(buf[i + 3]) << 24));
    }
    return out;
}

}   // namespace astrala::netclient::detail
