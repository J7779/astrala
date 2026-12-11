// Private: move-only owner of a CoreFoundation reference (CFRelease in the destructor), plus CFData helpers.
#pragma once

#include <CoreFoundation/CoreFoundation.h>

#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "astrala/crypto/bytes.hpp"

namespace astrala::crypto::cf {

template <class T>
class Ref {
public:
    Ref() noexcept = default;
    explicit Ref(T ref) noexcept : ref_(ref) {}   // takes ownership (a +1 reference from a Create/Copy call)
    Ref(const Ref&) = delete;
    Ref& operator=(const Ref&) = delete;
    Ref(Ref&& o) noexcept : ref_(std::exchange(o.ref_, nullptr)) {}
    Ref& operator=(Ref&& o) noexcept {
        if (this != &o) {
            reset();
            ref_ = std::exchange(o.ref_, nullptr);
        }
        return *this;
    }
    ~Ref() { reset(); }
    void reset() noexcept {
        if (ref_ != nullptr) CFRelease(ref_);
        ref_ = nullptr;
    }
    [[nodiscard]] T get() const noexcept { return ref_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ref_ != nullptr; }
    [[nodiscard]] T* out() noexcept {   // for "CFErrorRef* error" style out parameters
        reset();
        return &ref_;
    }

private:
    T ref_ = nullptr;
};

// A CFData copy of `bytes` (C API boundary: CFDataCreate takes const UInt8*).
[[nodiscard]] inline Ref<CFDataRef> data(ByteView bytes) noexcept {
    return Ref<CFDataRef>(CFDataCreate(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(bytes.data()),
                                       static_cast<CFIndex>(bytes.size())));
}

// A view of a CFData's bytes (valid while the CFData lives).
[[nodiscard]] inline ByteView view(CFDataRef d) noexcept {
    if (d == nullptr) return {};
    const auto len = CFDataGetLength(d);
    if (len <= 0) return {};
    return {reinterpret_cast<const std::byte*>(CFDataGetBytePtr(d)), static_cast<std::size_t>(len)};
}

}   // namespace astrala::crypto::cf
