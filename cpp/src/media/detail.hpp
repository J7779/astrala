// Internal helpers of astrala_media: bounds-checked byte readers and (macOS) an owning wrapper for CoreFoundation objects.
#pragma once

#include <astrala/media/sniff.hpp>

#if ASTRALA_MACOS
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace astrala::media::detail {

// Bytes [off, off+n) if they are inside `d`, else nullopt (no overflow: compares against the remaining size).
[[nodiscard]] inline std::optional<Bytes> slice(Bytes d, std::size_t off, std::size_t n) noexcept {
    if (off > d.size() || n > d.size() - off) return std::nullopt;
    return d.subspan(off, n);
}

[[nodiscard]] inline bool has_at(Bytes d, std::size_t off, std::string_view magic) noexcept {
    const auto s = slice(d, off, magic.size());
    if (!s) return false;
    for (std::size_t i = 0; i < magic.size(); ++i) {
        if ((*s)[i] != static_cast<std::uint8_t>(magic[i])) return false;
    }
    return true;
}

[[nodiscard]] inline std::optional<std::uint32_t> be32(Bytes d, std::size_t off) noexcept {
    const auto s = slice(d, off, 4);
    if (!s) return std::nullopt;
    return (std::uint32_t{(*s)[0]} << 24) | (std::uint32_t{(*s)[1]} << 16) | (std::uint32_t{(*s)[2]} << 8) | (*s)[3];
}
[[nodiscard]] inline std::optional<std::uint16_t> be16(Bytes d, std::size_t off) noexcept {
    const auto s = slice(d, off, 2);
    if (!s) return std::nullopt;
    return static_cast<std::uint16_t>((std::uint32_t{(*s)[0]} << 8) | (*s)[1]);
}
[[nodiscard]] inline std::optional<std::uint32_t> le32(Bytes d, std::size_t off) noexcept {
    const auto s = slice(d, off, 4);
    if (!s) return std::nullopt;
    return (std::uint32_t{(*s)[3]} << 24) | (std::uint32_t{(*s)[2]} << 16) | (std::uint32_t{(*s)[1]} << 8) | (*s)[0];
}
[[nodiscard]] inline std::optional<std::uint32_t> le24(Bytes d, std::size_t off) noexcept {
    const auto s = slice(d, off, 3);
    if (!s) return std::nullopt;
    return (std::uint32_t{(*s)[2]} << 16) | (std::uint32_t{(*s)[1]} << 8) | (*s)[0];
}
[[nodiscard]] inline std::optional<std::uint16_t> le16(Bytes d, std::size_t off) noexcept {
    const auto s = slice(d, off, 2);
    if (!s) return std::nullopt;
    return static_cast<std::uint16_t>((std::uint32_t{(*s)[1]} << 8) | (*s)[0]);
}
[[nodiscard]] inline std::optional<std::uint8_t> u8(Bytes d, std::size_t off) noexcept {
    if (off >= d.size()) return std::nullopt;
    return d[off];
}

#if ASTRALA_MACOS
// Owns one CoreFoundation reference (CFRelease on destruction). Move-only.
template <class T>
class CfRef {
public:
    CfRef() noexcept = default;
    explicit CfRef(T ref) noexcept : ref_(ref) {}
    CfRef(const CfRef&) = delete;
    CfRef& operator=(const CfRef&) = delete;
    CfRef(CfRef&& o) noexcept : ref_(std::exchange(o.ref_, nullptr)) {}
    CfRef& operator=(CfRef&& o) noexcept {
        if (this != &o) {
            reset();
            ref_ = std::exchange(o.ref_, nullptr);
        }
        return *this;
    }
    ~CfRef() { reset(); }
    void reset() noexcept {
        if (ref_ != nullptr) CFRelease(ref_);
        ref_ = nullptr;
    }
    [[nodiscard]] T get() const noexcept { return ref_; }
    explicit operator bool() const noexcept { return ref_ != nullptr; }

private:
    T ref_ = nullptr;
};

// A CFData that refers to `d` without copying; valid only while `d` is alive.
[[nodiscard]] inline CfRef<CFDataRef> borrow_data(Bytes d) noexcept {
    return CfRef<CFDataRef>(CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, d.data(), static_cast<CFIndex>(d.size()),
                                                        kCFAllocatorNull));
}
#endif

}   // namespace astrala::media::detail
