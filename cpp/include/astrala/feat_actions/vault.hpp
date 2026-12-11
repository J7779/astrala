// WP-12 feat_actions: the secrets vault (port of astrala/vault.py). Named secrets per account ("user" scope) and per
// deployment ("deployment" scope, owner "*"), AES-256-GCM at rest with a random 96-bit nonce per value and the
// associated data "astrala-vault:v1:<scope>:<owner>:<name>", so a row copied to another account or name does not
// decrypt. The key is 32 random bytes in <data>/vault.key (0600), created atomically under <key>.lock. Blob format:
// nonce(12) || ciphertext || tag(16) — byte-compatible with the Python app in both directions.
//
// Values never leave this library except through Secret::reveal(), which only the request layer of feat_actions
// calls (to put a credential on the wire). Listings carry name, times, last four characters; every create, rotate,
// delete and use is written to act_audit (never the value).
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/crypto/bytes.hpp"

namespace astrala::db {
class Database;
}

namespace astrala::feat_actions {

inline constexpr std::size_t kMaxSecretValue = 8192;      // vault.MAX_VALUE (characters)
inline constexpr std::size_t kMaxSecretsPerOwner = 200;   // vault.MAX_PER_OWNER
inline constexpr std::size_t kMaskMin = 8;                // vault.MASK_MIN: shorter values cannot be masked reliably
inline constexpr std::size_t kMaskFloor = 4;              // vault.MASK_FLOOR: shorter values are not masked at all
inline constexpr std::size_t kVaultKeySize = 32;
inline constexpr std::size_t kAuditTargetMax = 200, kAuditDetailMax = 500;   // vault.audit truncation (characters)

// vault.SHORT_WARNING
inline constexpr std::string_view kShortWarning =
    "This value is shorter than 8 characters, so it cannot be masked: if the service echoes it, it will appear in "
    "results the model and you see. Use a longer credential if you can.";

// A resolved secret value (vault.Secret). Move-only; the bytes are wiped when it is destroyed. There is no
// formatter, stream operator or conversion: the only way to the value is reveal().
class Secret {
public:
    Secret(std::string name, crypto::SecureBytes value) noexcept : name_(std::move(name)), value_(std::move(value)) {}
    Secret(Secret&&) noexcept = default;
    Secret& operator=(Secret&&) noexcept = default;
    Secret(const Secret&) = delete;
    Secret& operator=(const Secret&) = delete;
    ~Secret() = default;
    [[nodiscard]] const std::string& name() const noexcept { return name_; }
    // The plaintext (valid while this Secret lives). Only for putting it on the wire and for masking.
    [[nodiscard]] std::string_view reveal() const noexcept;
    // "Secret(NAME=****)" — what Python's repr shows.
    [[nodiscard]] std::string describe() const;

private:
    std::string name_;
    crypto::SecureBytes value_;
};

// Where audit rows go (act_audit columns ts, user_id, kind, target, detail). The feature passes svc.audit().
using AuditSink = std::function<void(const Json& row)>;

// The vault of one data folder. Thread-safe (the key is loaded once under a mutex; the database is thread-safe).
class Vault {
public:
    // `audit` empty: rows are inserted into act_audit of `db` directly (what vault.Vault.audit does).
    Vault(db::Database& db, std::filesystem::path key_path, AuditSink audit = {});
    Vault(const Vault&) = delete;
    Vault& operator=(const Vault&) = delete;
    ~Vault() = default;

    // vault.list: [{name, scope, last4, created, updated, used, maskable}] sorted by name. Never a value.
    [[nodiscard]] Result<Json> list(std::string_view scope, std::string_view owner);
    // vault.put: create or rotate; the public description (+ "warning" for a value too short to mask).
    // `value` is the JSON the client sent (anything but a 1..8192-character string without CR/LF/NUL is refused).
    [[nodiscard]] Result<Json> put(std::string_view scope, std::string_view owner, std::string_view name, const Json& value,
                                   std::string_view actor = {});
    // vault.delete: true when a row was removed.
    [[nodiscard]] Result<bool> remove(std::string_view scope, std::string_view owner, std::string_view name,
                                      std::string_view actor = {});
    [[nodiscard]] Result<bool> exists(std::string_view scope, std::string_view owner, std::string_view name);
    // vault.get: decrypts, marks used, audits "secret.use" with `purpose`. Errors never contain the value.
    [[nodiscard]] Result<Secret> get(std::string_view scope, std::string_view owner, std::string_view name,
                                     std::string_view actor = {}, std::string_view purpose = {});
    // vault.delete_owner: every user-scope secret of an account; deployment secrets stay. Returns the count.
    [[nodiscard]] Result<std::int64_t> delete_owner(std::string_view owner, std::string_view actor = {});

    // nonce(12) || AES-256-GCM(value, aad) with a fresh random nonce (vault.encrypt).
    [[nodiscard]] Result<std::string> encrypt(std::string_view value, std::string_view aad);
    // The plaintext of a blob, or "vault" error "A secret could not be decrypted (...)." (vault.decrypt).
    [[nodiscard]] Result<crypto::SecureBytes> decrypt(std::string_view blob, std::string_view aad);
    // One act_audit row (vault.audit); failures are swallowed as in Python.
    void audit(std::string_view user, std::string_view kind, std::string_view target, std::string_view detail = {}) noexcept;

    // "astrala-vault:v1:<scope>:<owner>:<name>" (vault._aad).
    [[nodiscard]] static std::string aad(std::string_view scope, std::string_view owner, std::string_view name);

private:
    [[nodiscard]] Result<const crypto::SecureBytes*> key();
    [[nodiscard]] Result<crypto::SecureBytes> load_or_create_key() const;
    [[nodiscard]] Status migrate();

    db::Database& db_;
    std::filesystem::path key_path_;
    AuditSink audit_;
    std::mutex mu_;                 // guards key_ and migrated_
    crypto::SecureBytes key_;       // empty until first use
    bool migrated_ = false;
};

// vault.NAME_RE: a letter, then letters, digits and _ (at most 64 characters).
[[nodiscard]] bool valid_secret_name(std::string_view name) noexcept;
// One {{secret:NAME}} occurrence: byte range [begin, end) and the name.
struct SecretRef {
    std::size_t begin = 0, end = 0;
    std::string name;
};
// Every reference in `text`, left to right, non-overlapping (REF_RE.finditer).
[[nodiscard]] std::vector<SecretRef> find_secret_refs(std::string_view text);
// vault.refs: names of every {{secret:NAME}} (spaces allowed inside the braces) in `text`, in order.
[[nodiscard]] std::vector<std::string> secret_refs(std::string_view text);
// REF_RE.fullmatch(text.strip()): the text is exactly one reference.
[[nodiscard]] bool is_ref_only(std::string_view text);
// REF_RE.search(text) is not None.
[[nodiscard]] bool has_ref(std::string_view text);
// vault.maskable: at least kMaskMin characters.
[[nodiscard]] bool maskable(std::string_view value) noexcept;
// vault.mask_forms: the value as is, URL-encoded (both styles, both hex cases, '+' for spaces), base64 (std and
// url-safe), JSON-escaped (ASCII and UTF-8, also with "\/"), HTML-escaped. Empty under kMaskFloor characters.
[[nodiscard]] std::vector<std::string> mask_forms(std::string_view raw);
// vault.mask: every form of every value replaced by "****", longest form first.
[[nodiscard]] std::string mask(std::string_view text, const std::vector<std::string>& values);

}   // namespace astrala::feat_actions
