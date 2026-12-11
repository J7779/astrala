// Astrala licences, format version 1 (contract: docs/LICENSING.md, licensing/reference_verify.py).
//
//   ASTRALA-LICENSE-1.<P>.<S>      P = base64url(canonical JSON payload), S = base64url(DER ECDSA P-256/SHA-256
//                                  signature over the ASCII bytes "ASTRALA-LICENSE-1.<P>")
//   ASTRALA-REVOKED-1.<P>.<S>      the signed revocation list, same envelope
//
// Verification never uses the network and never reads files: the caller passes the text, the embedded keys, the
// time, the machine's hardware UUID, the app's release time and an already verified revocation list.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/license/keys.hpp"

namespace astrala::license {

inline constexpr std::string_view kLicensePrefix = "ASTRALA-LICENSE-1.";
inline constexpr std::string_view kRevokedPrefix = "ASTRALA-REVOKED-1.";
inline constexpr std::string_view kProduct = "astrala";
inline constexpr std::string_view kMachinePrefix = "astrala-machine-v1:";
inline constexpr std::size_t kMaxLicenseBytes = 8 * 1024;           // whole licence text (after trimming)
inline constexpr std::size_t kMaxRevocationBytes = 1024 * 1024;     // whole revocation list text
inline constexpr std::size_t kMaxRevocations = 10000;
inline constexpr std::size_t kMaxDepth = 4;
inline constexpr std::size_t kMaxNameChars = 200;
inline constexpr std::size_t kMaxEmailChars = 254;
inline constexpr std::size_t kMaxCompanyChars = 200;
inline constexpr std::size_t kMaxNoteChars = 500;
inline constexpr std::size_t kMaxFeatures = 64;
inline constexpr std::size_t kMaxFeatureChars = 64;
inline constexpr std::size_t kMaxReasonChars = 200;
inline constexpr std::int64_t kMaxSeats = 1'000'000;
inline constexpr std::int64_t kMaxTime = 253'402'300'799;           // 9999-12-31T23:59:59Z

// Outcome codes. Error::code of a failed parse_and_verify is code_name() of one of these.
enum class Code {
    ok,
    malformed,       // envelope, base64url, JSON, canonical form or a field's type/range is wrong
    too_large,       // more than kMaxLicenseBytes (kMaxRevocationBytes for lists)
    unknown_key,     // key_id is not one of the embedded keys
    retired_key,     // the key was retired before the licence's `issued` time
    bad_signature,   // signature DER invalid, high-S, or does not verify
    wrong_product,   // product != "astrala"
    not_yet_valid,   // now < not_before
    expired,         // expires != null and now >= expires
    wrong_machine,   // machine-bound and the fingerprint of this Mac differs
    revoked,         // id is in the verified revocation list
    updates_ended,   // NOT a failure: valid licence, but the app was released after updates_until (see Verified)
};
[[nodiscard]] std::string_view code_name(Code code) noexcept;

enum class Edition { personal, team, enterprise };
[[nodiscard]] std::string_view edition_name(Edition edition) noexcept;
[[nodiscard]] std::optional<Edition> parse_edition(std::string_view name) noexcept;

struct Customer {
    std::string name;
    std::optional<std::string> email;
    std::optional<std::string> company;
};

struct License {
    std::string id;                               // lowercase UUID v4
    std::string product{kProduct};
    std::string key_id;
    Customer customer;
    Edition edition = Edition::personal;
    std::int64_t seats = 1;
    std::vector<std::string> features;
    std::int64_t issued = 0;
    std::int64_t not_before = 0;
    std::optional<std::int64_t> expires;          // nullopt = perpetual
    std::optional<std::int64_t> updates_until;    // nullopt = all versions
    std::optional<std::string> machine;           // lowercase hex SHA-256 fingerprint
    bool trial = false;
    std::optional<std::string> note;
    std::string payload_json;                     // the signed canonical payload (filled by the parser)

    // True if `name` is among the features (unknown feature names are simply never asked for).
    [[nodiscard]] bool has_feature(std::string_view name) const noexcept;
};

struct RevocationEntry {
    std::string id;
    std::string reason;
    std::int64_t at = 0;
};

struct RevocationList {
    std::string key_id;
    std::int64_t issued = 0;
    std::vector<RevocationEntry> revoked;

    [[nodiscard]] bool contains(std::string_view licence_id) const noexcept;
};

// A licence that verified. updates_covered is false exactly when updates_until != null and
// app_release_time > updates_until: the licence is genuine and in force, but this app version is newer than the
// licence's update entitlement (status updates_ended); the app decides what that means (LicenseState reports it).
struct Verified {
    License license;
    bool updates_covered = true;
};

struct VerifyInput {
    std::string_view text;                        // licence text; surrounding ASCII whitespace is ignored
    std::span<const PublicKey> keys;              // embedded keys
    std::int64_t now = 0;                         // unix seconds (the caller's rollback-corrected time)
    std::string_view machine_uuid;                // hardware UUID of this Mac (any case); empty = unknown
    std::int64_t app_release_time = 0;            // unix seconds, a build-time constant
    const RevocationList* revoked = nullptr;      // an already verified list, or nullptr
};

// Full outcome: `license` is set whenever the signature verified (also for expired / revoked / wrong_machine ...),
// so the app can still show who the licence belongs to.
struct Outcome {
    Code code = Code::malformed;
    std::string detail;                           // for people; never contains key material
    std::optional<License> license;
    bool updates_covered = false;
};

// Verifies a licence; never throws, never reads files or the network.
[[nodiscard]] Outcome verify_license(const VerifyInput& input);
// The same as a Result: a value only for Code::ok / Code::updates_ended.
[[nodiscard]] Result<Verified> parse_and_verify(std::string_view text, std::span<const PublicKey> keys,
                                                std::int64_t now, std::string_view machine_uuid,
                                                std::int64_t app_release_time, const RevocationList* revoked);

// Verifies a signed revocation list under the embedded keys (same envelope rules; the signing key must not be
// retired before the list's `issued`). The caller must keep the highest `issued` it has accepted and ignore older
// lists, or an old list could be replayed to un-revoke a licence.
[[nodiscard]] Result<RevocationList> parse_and_verify_revocations(std::string_view text,
                                                                  std::span<const PublicKey> keys);

// Decodes a licence WITHOUT checking its signature (for display in the generator's `show`); strict otherwise.
[[nodiscard]] Result<License> decode_unverified(std::string_view text);

// lowercase hex SHA-256 of "astrala-machine-v1:" + the hardware UUID in upper case; error if not a UUID.
[[nodiscard]] Result<std::string> machine_fingerprint(std::string_view hardware_uuid);
// True if text is a lowercase UUID v4 (8-4-4-4-12, version 4, variant 8/9/a/b).
[[nodiscard]] bool is_uuid_v4(std::string_view text) noexcept;

// ---- for the generator (signing happens outside the app)
// Validates every field and returns the canonical payload JSON.
[[nodiscard]] Result<std::string> license_payload_json(const License& license);
[[nodiscard]] Result<std::string> revocation_payload_json(const RevocationList& list);
// prefix + base64url(payload) - the exact bytes that are signed.
[[nodiscard]] std::string signing_input(std::string_view prefix, std::string_view payload_json);
// signing_input + "." + base64url(der).
[[nodiscard]] std::string assemble(std::string_view signing_input, ByteView signature_der);

}   // namespace astrala::license
