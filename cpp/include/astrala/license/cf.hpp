// Move-only owner of a CoreFoundation reference (CFDataRef, SecKeyRef, CFDictionaryRef, CFErrorRef ...): the
// destructor calls CFRelease. Shared by the licensing library and the licence generator.
#pragma once

#include <CoreFoundation/CoreFoundation.h>

#include <cstdint>
#include <climits>
#include <optional>
#include <string_view>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace astrala::license {

template <class T>
class CFRef {
public:
    CFRef() noexcept = default;
    explicit CFRef(T ref) noexcept : ref_(ref) {}   // takes ownership (a "Create"/"Copy" result)
    CFRef(CFRef&& other) noexcept : ref_(std::exchange(other.ref_, nullptr)) {}
    CFRef& operator=(CFRef&& other) noexcept {
        if (this != &other) {
            reset();
            ref_ = std::exchange(other.ref_, nullptr);
        }
        return *this;
    }
    CFRef(const CFRef&) = delete;
    CFRef& operator=(const CFRef&) = delete;
    ~CFRef() { reset(); }

    [[nodiscard]] T get() const noexcept { return ref_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ref_ != nullptr; }
    // Out-parameter for C APIs (`CFErrorRef* error`); releases what was held first.
    [[nodiscard]] T* out() noexcept {
        reset();
        return &ref_;
    }
    void reset() noexcept {
        if (ref_ != nullptr) CFRelease(ref_);
        ref_ = nullptr;
    }

private:
    T ref_ = nullptr;
};

// CFData copy of bytes (nullptr result only on allocation failure or a size above LONG_MAX).
[[nodiscard]] inline CFRef<CFDataRef> cf_data(std::span<const std::uint8_t> bytes) noexcept {
    if (bytes.size() > static_cast<std::size_t>(LONG_MAX)) return CFRef<CFDataRef>();
    return CFRef<CFDataRef>(CFDataCreate(kCFAllocatorDefault, bytes.data(), static_cast<CFIndex>(bytes.size())));
}

// The bytes of a CFData.
[[nodiscard]] inline std::span<const std::uint8_t> cf_bytes(CFDataRef data) noexcept {
    if (data == nullptr) return {};
    const CFIndex n = CFDataGetLength(data);
    if (n <= 0) return {};
    return {CFDataGetBytePtr(data), static_cast<std::size_t>(n)};
}

// CFString from UTF-8 text.
[[nodiscard]] inline CFRef<CFStringRef> cf_string(std::string_view text) noexcept {
    if (text.size() > static_cast<std::size_t>(LONG_MAX)) return CFRef<CFStringRef>();
    // C API boundary: CFStringCreateWithBytes takes UInt8 pointers.
    return CFRef<CFStringRef>(CFStringCreateWithBytes(kCFAllocatorDefault,
                                                      reinterpret_cast<const UInt8*>(text.data()),
                                                      static_cast<CFIndex>(text.size()), kCFStringEncodingUTF8,
                                                      false));
}

// A dictionary from parallel key/value lists (values retained by the dictionary).
[[nodiscard]] inline CFRef<CFDictionaryRef> cf_dict(std::span<const void*> keys,
                                                     std::span<const void*> values) noexcept {
    if (keys.size() != values.size() || keys.size() > 64) return CFRef<CFDictionaryRef>();
    return CFRef<CFDictionaryRef>(CFDictionaryCreate(kCFAllocatorDefault, keys.data(), values.data(),
                                                     static_cast<CFIndex>(keys.size()), &kCFTypeDictionaryKeyCallBacks,
                                                     &kCFTypeDictionaryValueCallBacks));
}

}   // namespace astrala::license
