// Internal: what an Identity holds (shared with listener.cpp).
#pragma once

#include <Security/Security.h>

#include <cstddef>
#include <utility>

#include "astrala/tls/tls.hpp"

namespace astrala::tls {

// Owns one sec_identity_t reference (sec_release).
class SecIdentityHandle {
public:
    SecIdentityHandle() noexcept = default;
    explicit SecIdentityHandle(sec_identity_t ref) noexcept : ref_(ref) {}
    SecIdentityHandle(SecIdentityHandle&& o) noexcept : ref_(std::exchange(o.ref_, nullptr)) {}
    SecIdentityHandle& operator=(SecIdentityHandle&& o) noexcept {
        if (this != &o) {
            if (ref_ != nullptr) sec_release(ref_);
            ref_ = std::exchange(o.ref_, nullptr);
        }
        return *this;
    }
    SecIdentityHandle(const SecIdentityHandle&) = delete;
    SecIdentityHandle& operator=(const SecIdentityHandle&) = delete;
    ~SecIdentityHandle() {
        if (ref_ != nullptr) sec_release(ref_);
    }
    [[nodiscard]] sec_identity_t get() const noexcept { return ref_; }

private:
    sec_identity_t ref_ = nullptr;
};

struct Identity::Impl {
    SecIdentityHandle identity;   // the leaf identity plus the intermediates to send
    pem::KeyType key_type = pem::KeyType::rsa;
    std::size_t key_bits = 0;
    std::size_t chain_length = 0;
};

}   // namespace astrala::tls
