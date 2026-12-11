// Internal (OpenSSL builds): what an Identity holds (shared with listener_openssl.cpp).
#pragma once

#include <cstddef>
#include <vector>

#include "astrala/tls/tls.hpp"
#include "ossl.hpp"

namespace astrala::tls {

struct Identity::Impl {
    detail::X509Ptr leaf;                       // the server certificate
    std::vector<detail::X509Ptr> chain;         // the intermediates to send, leaf's issuer first
    detail::PkeyPtr key;                        // the private key (in memory only)
    pem::KeyType key_type = pem::KeyType::rsa;
    std::size_t key_bits = 0;
    std::size_t chain_length = 0;
};

}   // namespace astrala::tls
