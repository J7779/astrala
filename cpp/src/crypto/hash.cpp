// One-shot SHA-1/256/512 and HMAC over the incremental classes (hash_apple.cpp: CommonCrypto on macOS;
// hash_openssl.cpp: OpenSSL 3 elsewhere; nothing hand-written).
// Python reference: hashlib.sha256/sha1/sha512, hmac.new (astrala/auth/sessions.py, users.py, triggers.py,
// publish.py, totp.py, store.py, ...).
#include "astrala/crypto/hash.hpp"

#include "astrala/crypto/codec.hpp"

namespace astrala::crypto {

Sha256Digest sha256(ByteView data) noexcept {
    Sha256 h;
    h.update(data);
    return h.finish();
}
Sha512Digest sha512(ByteView data) noexcept {
    Sha512 h;
    h.update(data);
    return h.finish();
}
Sha1Digest sha1(ByteView data) noexcept {
    Sha1 h;
    h.update(data);
    return h.finish();
}
std::string sha256_hex(std::string_view s) { return codec::hex_encode(sha256(s)); }

Sha256Digest hmac_sha256(ByteView key, ByteView message) noexcept {
    HmacSha256 h(key);
    h.update(message);
    return h.finish();
}
Sha512Digest hmac_sha512(ByteView key, ByteView message) noexcept {
    HmacSha512 h(key);
    h.update(message);
    return h.finish();
}
std::string webhook_signature(std::string_view secret, ByteView body, std::optional<std::string_view> timestamp) {
    HmacSha256 h(secret);
    if (timestamp) {
        h.update(*timestamp);
        h.update(".");
    }
    h.update(body);
    return "sha256=" + codec::hex_encode(h.finish());
}

Sha1Digest hmac_sha1(ByteView key, ByteView message) noexcept {
    HmacSha1 h(key);
    h.update(message);
    return h.finish();
}

}   // namespace astrala::crypto
