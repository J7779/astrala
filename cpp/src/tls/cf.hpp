// Internal: owning wrappers for CoreFoundation, Network.framework and dispatch objects (release in the destructor).
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <Network/Network.h>
#include <dispatch/dispatch.h>

#include <utility>

namespace astrala::tls::detail {

// Owns one CoreFoundation reference (CFRelease when destroyed).
template <class T>
class Cf {
public:
    Cf() noexcept = default;
    explicit Cf(T ref) noexcept : ref_(ref) {}   // takes ownership of a +1 reference
    Cf(Cf&& o) noexcept : ref_(std::exchange(o.ref_, nullptr)) {}
    Cf& operator=(Cf&& o) noexcept {
        if (this != &o) {
            reset();
            ref_ = std::exchange(o.ref_, nullptr);
        }
        return *this;
    }
    Cf(const Cf&) = delete;
    Cf& operator=(const Cf&) = delete;
    ~Cf() { reset(); }
    void reset() noexcept {
        if (ref_ != nullptr) CFRelease(ref_);
        ref_ = nullptr;
    }
    [[nodiscard]] T get() const noexcept { return ref_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ref_ != nullptr; }

private:
    T ref_ = nullptr;
};

// Owns one Network.framework / Security protocol object reference (nw_release / sec_release are os_release).
template <class T>
class Nw {
public:
    Nw() noexcept = default;
    explicit Nw(T ref) noexcept : ref_(ref) {}   // takes ownership of a +1 reference
    Nw(Nw&& o) noexcept : ref_(std::exchange(o.ref_, nullptr)) {}
    Nw& operator=(Nw&& o) noexcept {
        if (this != &o) {
            reset();
            ref_ = std::exchange(o.ref_, nullptr);
        }
        return *this;
    }
    Nw(const Nw&) = delete;
    Nw& operator=(const Nw&) = delete;
    ~Nw() { reset(); }
    void reset() noexcept {
        if (ref_ != nullptr) nw_release(ref_);
        ref_ = nullptr;
    }
    [[nodiscard]] T get() const noexcept { return ref_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ref_ != nullptr; }

private:
    T ref_ = nullptr;
};

// Owns one dispatch object reference (dispatch_release).
template <class T>
class Dispatch {
public:
    Dispatch() noexcept = default;
    explicit Dispatch(T ref) noexcept : ref_(ref) {}
    Dispatch(Dispatch&& o) noexcept : ref_(std::exchange(o.ref_, nullptr)) {}
    Dispatch& operator=(Dispatch&& o) noexcept {
        if (this != &o) {
            reset();
            ref_ = std::exchange(o.ref_, nullptr);
        }
        return *this;
    }
    Dispatch(const Dispatch&) = delete;
    Dispatch& operator=(const Dispatch&) = delete;
    ~Dispatch() { reset(); }
    void reset() noexcept {
        if (ref_ != nullptr) dispatch_release(ref_);
        ref_ = nullptr;
    }
    [[nodiscard]] T get() const noexcept { return ref_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ref_ != nullptr; }

private:
    T ref_ = nullptr;
};

}   // namespace astrala::tls::detail
