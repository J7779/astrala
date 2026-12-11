// Signature check of the update feed — a port of verify / canonical / load_public_key in astrala/appupdate.py.
// The feed is a JSON object whose "signature" member is standard base64 of an Ed25519 signature (64 bytes) over
// the canonical JSON of the object without "signature": sorted keys, separators "," and ":", UTF-8 (no \u
// escapes beyond control characters), Python float repr — astrala::Json::canonical().
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/crypto/bytes.hpp"

namespace astrala::crypto {

inline constexpr std::size_t kUpdateFeedMaxBytes = 256 * 1024;    // MAX_FEED
inline constexpr std::size_t kUpdateFeedMaxSignatureChars = 200;

// The 32 raw bytes of a standard-base64 Ed25519 public key (surrounding ASCII whitespace ignored), or the
// NO_KEY error.
[[nodiscard]] Result<Bytes> update_feed_public_key(std::string_view base64_key);
// The signed bytes: canonical JSON of `feed` without its "signature" member (Python appupdate.canonical).
[[nodiscard]] std::string update_feed_canonical(const Json& feed);
// Size, JSON (no duplicate keys, no NaN/Infinity), object, signature — in Python's order and with Python's
// messages. Returns the decoded object (still to be checked field by field by the feed parser).
[[nodiscard]] Result<Json> verify_update_feed(std::string_view raw, std::string_view public_key_base64);

}   // namespace astrala::crypto
