# license — status

## Flaws / ambiguities found in the format brief (implemented as specified; resolutions the Python side must match)

1. **Key retirement cannot contain a stolen key.** "valid only under a key not retired before `issued`" — but
   `issued` is written by whoever holds the key, so a thief backdates it. Retirement only serves orderly rotation;
   after a compromise the key must be **removed** from the app (and its licences re-issued). Documented in
   docs/LICENSING.md and licensing/README.md.
2. **Revocation-list rollback.** The list has no sequence rule: an older signed list can be replayed to un-revoke.
   The app must store the highest accepted `issued` and ignore older lists (stated in license.hpp and
   reference_verify.py). Also: the 8 KB licence limit cannot hold a growing list — lists use 1 MiB / 10 000 entries.
3. **Canonical JSON was under-specified.** Fixed as exactly Python's
   `json.dumps(o, sort_keys=True, separators=(",",":"), ensure_ascii=False)`: keys sorted by code point (= UTF-8 byte
   order, not RFC 8785's UTF-16 order), escapes only `\" \\ \b \f \n \r \t` and lowercase `\u00xx` for other
   characters < 0x20, DEL and non-ASCII raw.
4. **base64url strictness.** Python's `base64.urlsafe_b64decode` silently drops non-alphabet characters and accepts
   non-zero trailing bits; a verifier must re-encode and compare (C++ rejects both directly).
5. **Low-S chosen: required.** Python `cryptography` signs with random S (about half high-S), so any Python signer
   must normalise `s = min(s, n-s)`; verifiers check `0 < s <= n/2` and that DER re-encodes identically.
6. Other resolutions: optional `customer.email`/`company`/`note` may be absent or null (generator omits);
   `expires`/`updates_until`/`machine` keys must be present (null allowed); `expires > not_before` required; lengths
   are Unicode code points; `id` is a lowercase UUID v4 (version and variant nibbles checked); surrounding ASCII
   whitespace (a file's newline) is ignored; one extra error code `retired_key`; check order (decides which code is
   reported): size/envelope → JSON + canonical + schema (`malformed`) → key lookup → signature → retired → product →
   revoked → not_yet_valid → expired → wrong_machine → updates_ended.

## Implemented

Public headers `cpp/include/astrala/license/` (namespace `astrala::license`):
- `license.hpp` — `verify_license(VerifyInput) -> Outcome` (code, detail, licence whenever the signature verified,
  updates_covered); `parse_and_verify(text, keys, now, machine_uuid, app_release_time, revoked) -> Result<Verified>`
  (`Error::code` = code name; value for ok and updates_ended); `parse_and_verify_revocations`; `decode_unverified`
  (for `show`); `machine_fingerprint`; `is_uuid_v4`; generator side `license_payload_json`,
  `revocation_payload_json`, `signing_input`, `assemble`. Codes: malformed, too_large, unknown_key, retired_key,
  bad_signature, wrong_product, not_yet_valid, expired, wrong_machine, revoked, updates_ended.
  **updates_ended** = signature valid and in force, but `updates_until != null && app_release_time > updates_until`;
  `parse_and_verify` returns a value with `updates_covered == false`; `evaluate` reports `licensed` +
  `updates_covered == false`.
- `state.hpp` — `evaluate(StateInput) -> LicenseState` (pure): licensed / trial(days_left) / trial_expired /
  expired / invalid(reason) / over_seats, display fields, `clock_rollback`, `effective_now`, `new_high_water`,
  `first_run`. Rollback: floor = max(high_water, first_run); if now < floor − 48 h, effective_now = floor.
  Constants `kTrialDays` (`ASTRALA_TRIAL_DAYS`, default 14), `kRollbackTolerance` 48 h, `kDefaultTrialSeats` 5.
  `seal_state` / `open_state`: HMAC-SHA-256 keyed from the hardware UUID — documented as obfuscation, not security.
- `keys.hpp` — `PublicKey{key_id, point, retired_after}`, `public_key_from_pem`, `spki_der/pem`, `key_id_of`,
  strict `parse_signature_der` (minimal DER, no trailing bytes, 1 ≤ r < n, 1 ≤ s ≤ n/2), `encode_signature_der`,
  `normalize_signature_der`, `verify_p256`.
- `codec.hpp` — strict base64url/base64, hex, SHA-256 / HMAC (CommonCrypto), constant-time compare, `wipe`
  (memset_s), UTF-8 validation, `SecureBytes`. `cjson.hpp` — private strict JSON (rejects floats, duplicate keys,
  lone surrogates, invalid UTF-8; depth/size limits) and `parse_canonical`. `cf.hpp` — `CFRef<T>` RAII.
- **Crypto:** `cpp/include/astrala/crypto/` did not exist → Security.framework directly (`SecKeyCreateWithData` from
  the X9.63 point + `SecKeyVerifySignature`, `kSecKeyAlgorithmECDSASignatureMessageX962SHA256`). **JSON:**
  `cpp/src/base/json.cpp` did not exist → private parser `cjson` (keep it even when base lands: `astrala::Json` lets
  duplicate keys win, which two verifiers could read differently).
- No network, no files, no signing key material in the library. Python reference: `licensing/reference_verify.py`.

Generator `licensing/` → `astrala-license` (own CMake project reusing `cpp/cmake/Hardening.cmake` and building
`cpp/src/license` by path): init (encrypted key file or `--keychain`), issue, verify, show, list, revoke,
export-public (json/pem/cpp), rotate, ledger verify, selftest; `--json`, `--passphrase-fd`, documented exit codes
0–7. Own crypto: PBKDF2-HMAC-SHA-256 (RFC 8018 on CCHmac), scrypt (RFC 7914), AES-256-GCM (SP 800-38D on CCCryptor
AES-ECB, branch-free GHASH). Key file: PKCS#8 → AES-256-GCM, scrypt N=2^17 r=8 p=1, all header fields as AAD, weaker
parameters refused, 0600, O_EXCL. Ledger: canonical JSON lines, `prev` = SHA-256 of the previous line, flock,
refuses to append to a broken chain; `ledger verify` also matches each licence file's SHA-256. Hygiene: umask 077,
RLIMIT_CORE 0, refuses root, PT_DENY_ATTACH in Release (compile definition verified), refuses key/home inside a git
repository or with group/other permissions, every flag ≤ 2048 bytes plus field limits, passphrase confirmation
compared in constant time, secrets in `SecureBytes`.

## Tests

| Configuration | cpp/build-license* (`test_license`) | licensing/build* (ctest: license + unit + e2e) |
|---|---|---|
| default (RelWithDebInfo) | 27 tests, 0 failed | 3/3: 27 library tests, 9 unit tests (keychain test skipped), 88 e2e checks |
| ASan + UBSan | 27 tests, 0 failed | 3/3 (same counts) |
| Release | 27 tests, 0 failed | 3/3 (same counts) |

All builds zero warnings (-Werror). Library: error-code table, canonical rejections (whitespace, reordered keys,
escaped ASCII / slash / non-ASCII, uppercase escape, floats, exponent, −0, leading zero, duplicate keys), schema
rejections, envelope rejections (prefix case/version, extra dot, padding, revocation prefix), high-S twin, wrong
key, retired key, machine binding, 8 KB limit, revocation list, truncation at every offset of two samples,
**mutation loop 4000 iterations** (fixed seed; 4 accepted, all byte-identical after whitespace trim), a
Python-signed vector verified in C++, `evaluate` table of 21 rows incl. rollback cases, seal tamper cases.
Generator unit: RFC 8018/7914 vectors (incl. production N=2^17 cross-checked with Python hashlib), GCM test cases
13–16 with every-byte tamper, PKCS#8 strictness, key file wrong passphrase / KDF downgrade / AAD change / truncation,
ledger edit / delete / swap / torn line / junk / refuse-append, permission and repository checks, dates.
E2E (Python, scratch `mkdtemp` in $TMPDIR, removed afterwards): selftest, init refusals (short passphrase, home in
the repository, world-readable dirs, relative path, no `--passphrase` flag), 0600/0700 modes, issue → Python
reference verifies, low-S, wrong passphrase exit 5, machine binding, updates_ended, expiry, 12 input-validation
refusals, list, revoke (C++ and Python verify the list), ledger tamper exit 6, altered licence file detected, rotate
(new key used, old licence valid, list re-signed, export without storage details, cpp export), cross-implementation:
Python-signed licence with non-ASCII/escapes/unknown field verified in C++; high-S, non-canonical, \u-escaped,
duplicate key, float, padding refused by both; 150 random mutations judged identically by C++ and Python.
Thread sanitizer: not run — no concurrent code (the ledger uses flock between processes).

## Follow-up changes (coordinator request)

- `issue` default `not_before` is now `issued - 600` s (clock-skew allowance; constant `kNotBeforeSkew` in
  licensing/src/cli.cpp); an explicit `--not-before` is used as given; `--days N` now counts from `issued` (before:
  from `not_before`). Verifiers unchanged and strict (no grace). No rule in reference_verify.py or the C++ library
  required `not_before >= issued`, so **no verifier rule changed** - nothing to forward to the Python worker.
- E2E adds 6 checks (default skew, --days from issued, 5-min-behind clock verifies, 601 s behind is still
  not_yet_valid, explicit --not-before used as given, --days ending before a later --not-before refused): 88 checks.
- Keychain mode marked EXPERIMENTAL / UNTESTED in `--help`, licensing/README.md and docs/LICENSING.md. The opt-in
  keychain test is forced off under ctest (`ENVIRONMENT_MODIFICATION ASTRALA_LICENSE_KEYCHAIN_TEST=unset:`); the
  default run never calls keychain APIs (in-memory keys only: SecKeyCreateRandomKey without kSecAttrIsPermanent).
  The test was not run again; no keychain was created.
- Hardware UUID comes from `astrala::proc::hardware_uuid()` in the app; the library keeps taking it as input.
  `cjson` stays (duplicate keys refused).

## Not tested / not implemented

- **Keychain mode is EXPERIMENTAL and UNTESTED; must not be run without the owner's say-so.** Signing (the per-use approval dialog) is not exercised: it needs a person. The opt-in test
  (`ASTRALA_LICENSE_KEYCHAIN_TEST=1 test_licensing keychain`) creates a temporary keychain file under
  `.test-data/cpp-license/`, creates the key, checks it is non-extractable (attribute and export refusal) and
  reloadable, deletes the keychain; run once on macOS 27, passed; the user's keychain search list was compared before
  and after (unchanged). First attempt found the key extractable when the flags were only in the private-key
  dictionary — fixed (top level). In that attempt the empty-trusted-list access list did not stop an export without a
  prompt, so whether macOS really prompts per signing is unverified. Uses deprecated SecAccessCreate /
  SecKeychainOpen / SecKeychainCreate / SecKeychainDelete, each wrapped in a one-statement pragma push/pop.
- Secure Enclave: not implemented (needs a signed app with a keychain-access-group entitlement; documented).
- Root refusal and PT_DENY_ATTACH are not exercised by tests (no sudo; debugger not attached).
- Online activation server: future work (documented, not built).

## Requests for the lead

- **Embedding public keys:** keep a public `public-keys.json` from `astrala-license export-public --format json` in
  the repository (public keys only), and generate `cpp/include/astrala/license/embedded_keys.hpp` from it with
  `--format cpp` (or a CMake step) — `astrala::license::embedded::kKeys` {key_id, pem, retired_after (−1 = active)};
  convert with `public_key_from_pem` at start-up. The Python app reads the same JSON.
- **Build constants:** define `ASTRALA_RELEASE_TIME` (unix seconds of the release, e.g. from the release tag) for
  `app_release_time`, and optionally `ASTRALA_TRIAL_DAYS`.
- **Where to call `evaluate`:** at start-up before serving routes; when a licence is installed (route that stores
  `astrala.lic` in the data dir); hourly (moves the high-water mark, catches expiry); before creating an account in
  server mode (seats). Gate edition/features in several code paths, not one. Persist `first_run` and
  `new_high_water` via `seal_state` in the data dir and also in the database.
- **Hardware UUID:** resolved — the app passes `astrala::proc::hardware_uuid()`.
- **Revocation list:** deliver `revoked.txt` in the update feed; store the highest accepted `issued`.
- No files outside my ownership were changed; `cpp/CMakeLists.txt` picks up `src/license` automatically
  (`-DASTRALA_ONLY="license"` builds it alone; it needs no other library).

## Files

cpp/include/astrala/license/{license,state,keys,codec,cjson,cf}.hpp; cpp/src/license/{CMakeLists.txt,codec,cjson,
keys,license,state}.cpp; cpp/tests/license/{main,codec_test,cjson_test,keys_test,license_test,state_test}.cpp,
signer.hpp; licensing/{CMakeLists.txt,README.md,reference_verify.py}; licensing/src/{main,cli,selftest,crypto,
keystore,keychain,system,ledger}.cpp + {cli,crypto,keystore,system,ledger,vectors}.hpp;
licensing/tests/{main.cpp,unit_test.cpp,e2e_test.py}; docs/LICENSING.md; this file.
