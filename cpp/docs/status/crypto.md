# crypto — status

Library `astrala_crypto` (namespace `astrala::crypto`), `cpp/src/crypto/`, `cpp/include/astrala/crypto/`, tests in
`cpp/tests/crypto/`. System libraries only: CommonCrypto, Security.framework, CoreFoundation. The core depends only on
`astrala/base/result.hpp`; `jwt.cpp` and `update_feed.cpp` use `astrala::Json` and are compiled only when the `base`
target is configured (`ASTRALA_ONLY="base;crypto"`), in which case the library links `astrala_base`.

## System-provided vs hand-written

| Primitive | Source | Proven with |
|---|---|---|
| SHA-1, SHA-256, SHA-512 (incremental + one-shot) | CommonCrypto `CC_SHA*` | FIPS 180-2 examples ("abc", 448-bit msg, 10^6 × 'a'); split-at-every-offset incremental = one-shot |
| HMAC-SHA-1/256/512 | CommonCrypto `CCHmac` | RFC 4231 TC 1, 2, 6; RFC 2202 TC 1 |
| PBKDF2-HMAC-SHA-256 | CommonCrypto `CCKeyDerivationPBKDF` | RFC 7914 §11 (both vectors) |
| CSPRNG | `SecRandomCopyBytes` | uniqueness / distribution sanity |
| AES-256 block, AES-CTR keystream | CommonCrypto (ECB, CTR big-endian) | via GCM vectors |
| **scrypt** | hand-written (RFC 7914: Salsa20/8 core, BlockMix, ROMix) over CommonCrypto PBKDF2 | RFC 7914 §8 Salsa20/8 vector; §12 vectors 1, 2, 3 **and 4 (N=2^20, 1 GiB) — all four ran in all three configurations** (vector 4 ≈1.2 s release, skip with `ASTRALA_SKIP_BIG_SCRYPT=1`) |
| **GCM** (GHASH + assembly) | hand-written from NIST SP 800-38D; GHASH = carry-less multiply with ARMv8 PMULL (`vmull_p64`, constant time, no tables), portable masked bit-serial fallback when PMULL is absent | McGrew–Viega GCM test cases 13, 14, 15, 16 (AES-256); 201 Python `AESGCM` fixture cases; 100 C++ seals opened by Python |
| ECDSA P-256/SHA-256 sign+verify, RSA PKCS#1 v1.5 + PSS verify | Security.framework `SecKey` (in-memory keys) | 60 Python `cryptography` signatures (20 each ECDSA-DER, RSA-PKCS1, RSA-PSS); 30 C++ ECDSA signatures verified by Python |
| **DER reader/writer, PEM** | hand-written (X.690 strict DER, RFC 5280/5208/5958/5915/8017/7468) | Python-written SPKI/PKCS#8/SEC1/PKCS#1 keys load; C++ `spki_pem()` byte-identical to cryptography's PEM |
| **Ed25519 verify** | hand-written (RFC 8032 §5.1: 5×51-bit limbs, extended coordinates, strict decoding) + CommonCrypto SHA-512 | RFC 8032 §7.1 TEST 1, 2, 3, SHA(abc) (**TEST 1024 not included**: its 1023-byte message is not reproduced); 200 Python-signed messages, each with one-bit flips of message, signature and key, + S+L and small-order/non-canonical edge points (810 rows) |
| HOTP/TOTP | hand-written over CommonCrypto HMAC | RFC 4226 App. D (10 values); RFC 6238 App. B SHA-1 rows (6 times, 8 and 6 digits) + one SHA-256 and one SHA-512 row |
| JWT/JWK | hand-written over SecKey + `astrala::Json` | 18 PyJWT tokens, same verdict as `jwt.decode` with oidc.py's options |

CommonCrypto's public headers in this SDK (`CommonCryptor.h`) declare no GCM mode and no `CCCryptorGCM*` function
(modes: ECB, CBC, CFB, CTR, OFB, XTS, CFB8, RC4) — hence the hand-written GCM over the system AES.

## Public headers and functions

- `bytes.hpp` — `Bytes`, `ByteView`, `as_bytes`, `to_string`, `to_bytes`, `constant_time_equal`, `secure_wipe`,
  `SecureBytes` (memset_s on destruction/move, no implicit copy, `clone()`), `random_fill`, `random_bytes`,
  `random_secure`, `token_urlsafe`, `token_hex`, `random_below` (Python `secrets.*`).
- `codec.hpp` (`crypto::codec`) — strict `base64_*`, `base64url_*`, `hex_*`, `base32_*` for the crypto formats.
- `hash.hpp` — `Sha1/Sha256/Sha512` classes, `sha1/sha256/sha512`, `sha256_hex`, `Hmac<HashAlg>` (`HmacSha1/256/512`),
  `hmac_sha1/256/512`, `webhook_signature` (triggers.py `sign`). SHA-1 documented as protocol-only.
- `kdf.hpp` — `pbkdf2_hmac_sha256`, `ScryptParams`, `validate_scrypt_params`, `scrypt`, `detail::salsa20_8`.
- `password.hpp` — `parse_password_hash`, `hash_password`, `verify_password`, `password_needs_rehash`,
  `check_password_policy`, `utf8_length` (port of `astrala/auth/passwords.py`).
- `aead.hpp` — `Aes256Gcm::create/seal/open`, `vault_seal`, `vault_open` (vault.py blob: nonce‖ct‖tag),
  `detail::gf128_mul`.
- `export_envelope.hpp` — `ExportSealer`, `ExportOpener`, `is_encrypted_export`, `encrypt_export`, `decrypt_export`,
  `encrypt_export_file`, `decrypt_export_file` (dataops.py `.zip.enc`, byte-identical format, same messages).
- `der.hpp` (`crypto::der`) — `Reader`, `unsigned_integer`, `parse_spki`, `parse_pkcs8`, `parse_sec1`,
  `parse_rsa_public`, `ecdsa_der_to_raw`, `ecdsa_raw_to_der`, `tlv`, `unsigned_integer_tlv`, `concat`, `parse_pem`, `to_pem`.
- `signature.hpp` — `PublicKey` (`from_spki_der`, `from_pem`, `ec_p256_from_x963`, `ec_p256_from_coordinates`,
  `rsa_from_components`, `spki_der/pem`, `verify_ecdsa_sha256`, `verify_ecdsa_sha256_raw`, `verify_rsa_pkcs1_sha256`,
  `verify_rsa_pss_sha256`), `EcPrivateKey` (`generate_p256`, `from_pem`, `sign_ecdsa_sha256[_raw]`, `public_key`,
  `pkcs8_der/pem`). No keychain: no `kSecAttrIsPermanent`, no `SecItem*`, no keychain names anywhere.
- `ed25519.hpp` — `ed25519_verify` (verification only; variable time by design, public data only — stated in the header).
- `totp.hpp` — `totp_new_secret`, `totp_key`, `hotp`, `totp_code_at`, `totp_match_step`, `totp_verify`,
  `totp_verify_now`, `totp_uri` (port of `astrala/auth/totp.py`; URI byte-identical to Python's).
- `jwt.hpp` (needs base) — `jws_alg_from_name`, `jws_alg_name`, `jwt_decode_unverified`, `jwk_public_key`,
  `JwtVerifyOptions`, `jwt_verify`.
- `update_feed.hpp` (needs base) — `update_feed_public_key`, `update_feed_canonical`, `verify_update_feed`
  (port of appupdate.py `load_public_key` / `canonical` / `verify`, with its duplicate-key refusal and messages).

## Every cryptographic use in the Python app and its C++ replacement

| Python use | Where | C++ |
|---|---|---|
| `hashlib.scrypt` password hashes `scrypt$n=..,r=..,p=..$salt$key`, `hmac.compare_digest`, dummy-hash equaliser, `needs_rehash`, `check_policy` | auth/passwords.py | `hash_password`, `verify_password`, `password_needs_rehash`, `check_password_policy` |
| session token `secrets.token_urlsafe(32)`, stored as `sha256(raw).hexdigest()`; CSRF `token_urlsafe(32)` | auth/sessions.py | `token_urlsafe(32)`, `sha256_hex`; compare with `constant_time_equal` |
| CSRF header / form-token compare (`hmac.compare_digest`), form token `token_urlsafe(32)`, rate-limit bucket `sha256(..)[:32]` | auth/service.py | `constant_time_equal`, `token_urlsafe`, `sha256_hex` |
| API keys `API_KEY_PREFIX + token_urlsafe(32)`, ids `token_hex`, sha256 hashes | auth/users.py | `token_urlsafe`, `token_hex`, `sha256_hex` |
| TOTP (HMAC-SHA-1, base32 secrets, ±window, otpauth URI) | auth/totp.py | `totp_*`, `hotp` |
| OIDC: state/nonce/verifier `token_urlsafe`, PKCE `b64url(sha256(verifier))`, nonce hash sha256, ID token RS256/PS256/ES256 via PyJWT, JWK import (`_usable_key`), leeway 60 s | auth/oidc.py | `token_urlsafe`, `sha256`, `codec::base64url_encode`, `jwt_verify`, `jwk_public_key`, `kJwtDefaultLeeway` |
| Webhooks: token hash `sha256("astrala-trigger:"+token)`, `X-Astrala-Signature: sha256=<hex HMAC-SHA256(secret, ts.body)>` with `X-Astrala-Timestamp`, `compare_digest` | triggers.py, features/actions.py | `sha256_hex`, `webhook_signature`, `constant_time_equal` (timestamp window / replay cache: triggers port) |
| Web keys `wk_<kid>_<token_urlsafe(32)>`, `hash_key` sha256, publish secret `token_hex(32)`, MAC = b64url(HMAC-SHA256(secret, purpose.body.id.hash)) | publish.py | `token_hex`, `token_urlsafe`, `sha256_hex`, `hmac_sha256`, `codec::base64url_encode`, `constant_time_equal` |
| Vault: AES-256-GCM, random 96-bit nonce, blob nonce‖ct, AAD `astrala-vault:v1:scope:owner:name` | vault.py | `vault_seal`, `vault_open` (key-file handling is the vault port's) |
| Encrypted export `.zip.enc` (scrypt 2^15/8/1 → AES-256-GCM STREAM) | dataops.py | `ExportSealer`, `ExportOpener`, `encrypt_export[_file]`, `decrypt_export[_file]` |
| Ed25519-signed update feed over canonical JSON | appupdate.py, tools/sign_update_feed.py | `verify_update_feed`, `update_feed_canonical`, `ed25519_verify` (signing stays offline in Python) |
| CSP nonce `token_urlsafe(16)` | security.py | `token_urlsafe(16)` |
| LAN token `token_urlsafe(18)`, `secrets.compare_digest` | server.py | `token_urlsafe(18)`, `constant_time_equal` |
| api-compat token compare `secrets.compare_digest` | features/apicompat.py | `constant_time_equal` |
| ids / seeds `token_urlsafe(12/18/24)`, `token_hex`, `randbelow(2**31-1)` | imagegen, videogen, audiogen, threed, media, icons, modelsx, llamacpp | `token_urlsafe`, `token_hex`, `random_below` |
| non-security digests: `sha1` upload names, knowledge/gitops/crawler/devtools/tools/convert/extract ids; `sha256` file hashes, mcpx/appx/studiotest/media fingerprints | store.py, knowledgex.py, gitops.py, crawler.py, devtools.py, tools.py, convert.py, extract.py, engines.py, hub.py, mcpx.py, media.py, features/* | `sha1`, `sha256`, `Sha256` (incremental) + `codec::hex_encode` |
| `base64` of images/audio/data URLs | store.py, audioin.py, media.py, ... | not crypto: `base`'s `astrala/base/encoding.hpp` |
| WebSocket handshake (C++ server) | — | `sha1` (+ base64) |
| MD5 | not used anywhere | not provided |
| passkeys / WebAuthn | not present in the Python app | not provided |

## Behaviour differences from Python (all fail closed)

- Stored password hashes: C++ parses strictly — exactly `n=<d>,r=<d>,p=<d>` in that order, plain digits (no sign,
  leading zero, `_`, spaces), canonical padded base64. Python's `int()`/`dict` parsing also accepts spellings it never
  writes. All 20 Python-written hashes verify. Additional cap n·r ≤ 2^23 (1 GiB): Python's separate bounds admit
  n=2^20, r=32 (4 GiB).
- Base64 decoders refuse non-zero trailing bits (Python `validate=True` accepts them; Python never writes them).
- Ed25519: refuses small-order and non-canonically encoded public keys / R (OpenSSL accepts small-order and
  non-canonical A). Fixture: 8 rows Python accepts and C++ refuses, all among the edge rows; no row is accepted by
  C++ and refused by Python; all 200 valid signatures and all flips agree.
- JWT: strict base64url (PyJWT's decoder is lenient), any `crit` header refused, boolean `iat`/`exp`/`nbf` refused
  (PyJWT's `int(True)` = 1), string numeric claims accepted only as `[+-]?digits` with ASCII whitespace.
- Password policy lower-casing uses CoreFoundation `CFStringLowercase` (Python `str.lower()`); TOTP secret
  normalisation removes ASCII whitespace only (Python's `split()` also removes Unicode spaces).
- Export file helpers remove the partial output file on error (Python leaves it).
- `random_below` uses rejection sampling over `bit_width(bound-1)` bits (distribution equal to Python's).

## Limits and constants

`kMaxRandomRequest` 1 MiB; `kPbkdf2MaxIterations` 10^7; `kKdfMaxOutput` 4096; `kScryptMaxNTimesR` 2^23 (1 GiB V);
`kScryptMaxR` 32; `kScryptMaxP` 16; `kKdfMaxPasswordBytes` 64 KiB; `kKdfMaxSaltBytes` 1024; `kPbkdf2MaxSaltBytes` 1 MiB;
password: `kPasswordScrypt` {2^15, 8, 3}, salt 16, key 32, `kMaxPasswordChars` 1024 code points, verify bounds
n ≤ 2^20, r ≤ 32, p ≤ 16, salt 8..64, key 16..64, `kMaxStoredHashChars` 512; GCM: 12-byte nonces only, 16-byte tags,
`kGcmMaxPlaintext` 2^36−32, `kGcmMaxAad` 2^32; export: header 42 bytes, chunk 1 MiB, scrypt {2^15, 8, 1}, read bounds
2^10 ≤ n ≤ 2^20, r ≤ 32, p ≤ 16, ≤ 2^32 chunks; DER ≤ 64 KiB, PEM ≤ 96 KiB, lines ≤ 76; RSA 1024..8192 bits for
import, JWK RSA ≥ 2048 (oidc.py); signed message ≤ 64 MiB; JWT ≤ 64 KiB, JSON depth ≤ 32, leeway 60 s; update feed
≤ 256 KiB, signature string ≤ 200 chars; TOTP window ≤ 10, secret ≤ 256 chars, 1..64-byte new secrets.

## Tests

`test_crypto`: **55 tests** in the default (RelWithDebInfo), ASan+UBSan and Release builds (`ASTRALA_ONLY="base;crypto"`),
all passing, zero warnings (`-Werror`). Without `base` (`ASTRALA_ONLY=crypto`) the library and 49 tests build and pass
(JWT/feed tests excluded). Times: ≈16 s (default / release), ≈83 s (ASan).
`crypto_python_crosscheck` (ctest, runs after `crypto` when `.venv` exists): Python verifies the C++ outputs —
5 password hashes, 4 export containers (0, 100, 1 MiB, 1 MiB+1 bytes), 30 ECDSA signatures + the SPKI PEM,
100 AES-GCM seals: 139 checks, passing after each of the three configurations.

Python → C++ fixtures (`cpp/tests/crypto/fixtures/`, regenerate with `make_fixtures.py`): 20 password hashes from
`astrala.auth.passwords`; 201 AES-GCM cases; 3 `dataops.encrypt_file` containers (empty, 100 B, 1 MiB+1 = two chunks);
810 Ed25519 rows; 10 update-feed rows judged by `appupdate.verify` (valid UTF-8 and \u-escaped forms, tampered,
duplicate key, short/missing signature, non-object, NaN, float canonical forms); keys/60 signatures/18 JWTs.

Hostile input (all under ASan/UBSan too): truncation at every offset for stored hashes, DER (5 structures × 4 parsers),
PEM texts, JWTs, update feeds, export containers, GCM ciphertexts (plus every single-bit flip of a GCM ciphertext+tag);
fixed-seed mutation loops: stored hashes 5000, DER/PEM 7500, Ed25519 2000, JWT 3000, update feed 3000, export
container 2000 — **22 500 iterations**, no crash, no false accept. Wrong key / tag / AAD / nonce, chunk reorder,
append and truncation of the export stream, hostile scrypt parameters (refused before allocation).

Thread sanitizer: one run of a crypto-only build with `-fsanitize=thread` (`cpp/build-crypto-tsan`): the concurrent
first-use test (4 `std::jthread`s initialising the Ed25519 constants and the password dummy hash at once) and the
whole suite (with `ASTRALA_SKIP_BIG_SCRYPT=1`) clean. The library has no other shared mutable state.

Constant time is not measured; by construction every secret comparison goes through `constant_time_equal`
(listed in `bytes.hpp`): `verify_password` (derived key, also on the dummy path), `Aes256Gcm::open` (tag, before
decryption), `totp_match_step` (every window candidate compared). GHASH uses PMULL (no tables, no secret branches).

## Not implemented

- Ed25519 signing (feed signing stays in `tools/sign_update_feed.py`); RFC 8032 TEST 1024 vector not included.
- EC private keys whose SEC1 structure lacks the public point (`EcPrivateKey::from_pem` refuses them; cryptography
  and OpenSSL always write it).
- GCM nonces other than 96 bits; RSA signing; ECDSA curves other than P-256; JWS algorithms other than
  RS256/PS256/ES256 (by design); MD5 (unused by the app); WebAuthn (not in the app).

## Files

`cpp/include/astrala/crypto/{bytes,codec,hash,kdf,password,aead,export_envelope,der,signature,ed25519,totp,jwt,update_feed}.hpp`,
`cpp/src/crypto/{CMakeLists.txt,cf.hpp,bytes,codec,hash,kdf,password,aead,export_envelope,der,signature,ed25519,totp,jwt,update_feed}.cpp`,
`cpp/tests/crypto/{main,hash_test,kdf_test,aead_test,password_test,signature_test,ed25519_test,totp_test,jwt_test}.cpp`, `util.hpp`,
`cpp/tests/crypto/fixtures/` (`make_fixtures.py`, `check_cpp_outputs.py`, `*.tsv`, `sig_jwt_py.json`, `export_py_*.zip.enc`).
Build folders: `cpp/build-crypto`, `cpp/build-crypto-asan`, `cpp/build-crypto-rel`, `cpp/build-crypto-tsan`. Scratch: `.test-data/cpp-crypto/`.

## Requests for the lead

1. `crypto` links `astrala_base` when `base` is configured (JWT + update feed need `Json`). If every consumer is
   expected to configure `base`, the `if(TARGET astrala_base)` in `src/crypto/CMakeLists.txt` can become a plain `DEPS base`.
2. The `base` test `json_python_dumps_compat` currently fails (`python_json_dumps` escapes `é` as `é`) — another
   worker's code, seen while running ctest on `ASTRALA_ONLY="base;crypto"`; `crypto` uses only `Json::parse` and
   `Json::canonical`, which agree with Python on the update-feed fixture (non-ASCII, control characters, floats).
3. Fixtures include a ~1 MiB `export_py_twochunks.zip.enc` (needed to cross-check multi-chunk Python containers).
4. Ports that consume this library: the vault port owns key-file handling; the triggers port owns the timestamp
   window/replay cache around `webhook_signature`; the dataops port wraps `encrypt_export_file`/`decrypt_export_file`.
