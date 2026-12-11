// Saturating integer arithmetic: the result is clamped to the type's range instead of overflowing.
// The C++26 standard functions were renamed while compilers shipped them (std::add_sat / std::mul_sat in libc++ up to
// LLVM 22, std::saturating_add / std::saturating_mul from LLVM 23), so Astrala uses these portable equivalents instead.
// Header-only (also used by the standalone licensing build).
#pragma once

#include <concepts>
#include <limits>
#include <type_traits>

namespace astrala::sat {

template <std::integral T>
    requires(!std::same_as<std::remove_cv_t<T>, bool>)
[[nodiscard]] constexpr T add(T x, T y) noexcept {
    T r{};
    if (!__builtin_add_overflow(x, y, &r)) return r;
    if constexpr (std::is_signed_v<T>) return x < 0 ? std::numeric_limits<T>::min() : std::numeric_limits<T>::max();
    return std::numeric_limits<T>::max();
}

template <std::integral T>
    requires(!std::same_as<std::remove_cv_t<T>, bool>)
[[nodiscard]] constexpr T mul(T x, T y) noexcept {
    T r{};
    if (!__builtin_mul_overflow(x, y, &r)) return r;
    if constexpr (std::is_signed_v<T>)
        return (x < 0) != (y < 0) ? std::numeric_limits<T>::min() : std::numeric_limits<T>::max();
    return std::numeric_limits<T>::max();
}

static_assert(add(std::numeric_limits<int>::max(), 1) == std::numeric_limits<int>::max());
static_assert(add(std::numeric_limits<int>::min(), -1) == std::numeric_limits<int>::min());
static_assert(add(2u, 3u) == 5u && add(std::numeric_limits<unsigned>::max(), 1u) == std::numeric_limits<unsigned>::max());
static_assert(mul(std::numeric_limits<int>::max(), 2) == std::numeric_limits<int>::max());
static_assert(mul(std::numeric_limits<int>::max(), -2) == std::numeric_limits<int>::min());
static_assert(mul(-3, -4) == 12 && mul(std::numeric_limits<unsigned>::max(), 2u) == std::numeric_limits<unsigned>::max());

}   // namespace astrala::sat
