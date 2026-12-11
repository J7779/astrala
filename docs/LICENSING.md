# Astrala licensing — how it works and what it protects

## In one paragraph

The company holds a private signing key. A separate program, `astrala-license` (in `licensing/`, never shipped),
writes each customer's licence — who it is for, edition, seats, dates, optional Mac binding — and signs it with that
key (ECDSA P-256). The app contains only the matching **public** key and checks the signature offline: nobody can make
or change a licence without the private key. Staff instructions: `licensing/README.md`.

## The licence

One line of text, also saved as `astrala.lic`:

```
ASTRALA-LICENSE-1.<payload>.<signature>
```

- `payload` = base64url (no padding) of canonical JSON: keys sorted, no spaces, UTF-8, integers only — exactly what
  Python's `json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=False)` writes.
- `signature` = base64url of a DER ECDSA P-256 / SHA-256 signature over the text before the second dot. Only "low-S"
  signatures are accepted, so every licence has exactly one valid spelling.
- Fields: `v`, `id` (UUID), `product`, `key_id`, `customer` {`name`, `email`, `company`}, `edition`
  (personal/team/enterprise), `seats`, `features`, `issued`, `not_before`, `expires` (or null = perpetual),
  `updates_until` (or null), `machine` (null or a fingerprint of one Mac's hardware UUID), `trial`, `note`.
- A **revocation list** uses the same envelope with the prefix `ASTRALA-REVOKED-1.` and travels with the update feed.

The exact rules (strict parsing, limits, the order of checks) are in `cpp/include/astrala/license/license.hpp`.
The former Python reference verifier was removed with the Python app; the C++ tests (`cpp/tests/license/`, including
the ported Python cases and random mutations) cover the same rules.

## What the app does with it

`astrala::license::evaluate()` turns the installed licence, the first-run time, the stored "latest time seen", the
seats in use and the embedded public keys into one state: **licensed**, **trial** (with days left; 14 days by
default, a build-time constant), **trial_expired**, **expired**, **invalid** (with the reason, e.g. revoked, wrong
Mac, forged), or **over_seats** — plus the edition, features and customer name to display, and whether this app
version is covered by the licence's updates.

- **Start date and clock skew:** the app's check of `not_before` has no grace period. Instead the generator sets
  `not_before` to 10 minutes before the moment of issuing (unless staff give `--not-before`), so a customer whose
  clock is a few minutes behind the company's still gets a working licence immediately. `--days N` counts from the
  moment of issuing.
- **Clock rollback:** if the Mac's clock is more than 48 hours behind the latest time the app has seen, the app uses
  the latest time instead (so turning the clock back does not revive a trial or an expired licence) and flags it.
- **Updates:** a licence with `updates_until` keeps working, but app versions released after that date are reported
  as "not covered" (`updates_covered = false`, outcome code `updates_ended`). What the app then does (keep working,
  show a renewal notice, fall back to trial behaviour) is a product decision taken in the app.
- **Seats:** in server mode, more accounts than `seats` gives `over_seats`.

## What this protects against

- **Forged or altered licences.** Without the private key nobody can create a licence or change a single character
  of one (customer, seats, edition, dates, machine) — the signature check fails. This holds even for someone who
  reads all of the app's code.
- **Expiry, seats, edition, features, machine binding, trial length** are enforced by the app from signed data.
- **Clock tricks** against trials and expiry (rollback detection, above).
- **Refunds and chargebacks:** a revoked licence stops working once the app has received the signed revocation list.
- **Mistakes in issuing:** the generator validates every field and verifies each licence with the app's own code
  before handing it out; the ledger records every licence and detects later edits.

## What it cannot protect against (honestly)

- **A patched app.** Anyone who modifies the app's binary to skip the check gets a working copy. No offline
  licensing scheme prevents this. What raises the cost: the hardened runtime, Developer ID signing and notarisation
  (a patched copy loses the company's signature, so macOS warns and it cannot be distributed as genuine), and
  calling the check from several places in the app rather than one. Expect determined crackers to succeed anyway;
  the goal is that honest customers are never inconvenienced and casual copying is not trivial.
- **One licence on many Macs.** An unbound licence file can be copied to any number of Macs. Machine binding
  (`--machine`) ties a licence to one Mac's hardware UUID, but the check runs on the customer's machine. Enforcing
  "N activations" needs an **online activation server** (the app asks the server once, the server counts machines
  and returns a machine-bound licence). That is future work and is not built.
- **Revocation while offline.** An app that never receives the update feed never learns about a revocation, and an
  old revocation list could be replayed to "un-revoke" — the app must keep the newest list's `issued` time and
  ignore older lists.
- **Theft or loss of the private key.** A thief can issue licences at will, with any dates. Retiring a key only
  limits licences that claim to be issued after the retirement date — and the thief chooses that date. After a
  suspected compromise: `rotate`, ship an update with the new key, then ship an update that **removes** the old key
  and re-issue the affected customers' licences. Loss without backup means no new licences for existing app builds
  until an update with a new key ships.
- **The state file.** First-run time and the latest-time-seen are stored on the customer's Mac with an HMAC keyed
  from the Mac's hardware UUID. That is obfuscation, not security (the key derivation is in the app); deleting the
  file restarts the trial. Storing the values in more than one place (e.g. also in the database) makes this harder.

## Keeping the private key safe

`astrala-license init` offers what an unsigned command-line tool can do:

1. **Encrypted key file (default, recommended).** PKCS#8 private key encrypted with AES-256-GCM under a key derived
   from a passphrase with scrypt (N=2^17, r=8, p=1, 128 MiB of memory per attempt, which makes guessing slow). The
   file is written with mode 600; the program refuses locations inside a git repository or in folders other users
   can read; the passphrase is read from the terminal with echo off (or from a file descriptor for scripts, never
   from the command line). The KDF parameters are authenticated, so they cannot be weakened unnoticed. The key can be
   backed up — **do it**.
2. **Login keychain (`--keychain`) — EXPERIMENTAL, UNTESTED, do not use.** The code would generate a permanent,
   non-extractable key in the macOS keychain with an access list that trusts no application, meant to make macOS
   ask before every signing. It is not verified: the approval prompt was never exercised, an early experiment showed
   an export going through without any prompt, and by the owner's rule no test creates or touches any keychain
   (the opt-in test exists but is forced off and must not be run without the owner's say-so). Such a key also
   cannot be backed up. Use the encrypted key file.
3. **Secure Enclave (not available here).** Keys inside the Mac's Secure Enclave can never leave the chip. Apple only
   allows this for a *signed application* with a keychain-access-group entitlement. To get it: enrol in the Apple
   Developer Program, create a Developer ID certificate and an App ID with the Keychain Sharing capability, build a
   small signed helper app (or sign `astrala-license` itself as an app bundle with that entitlement and a
   provisioning profile), and generate the key with `kSecAttrTokenIDSecureEnclave`. A Secure Enclave key cannot be
   backed up either: register two signing keys (two Macs or a key file in a safe as the second) so losing one Mac is
   not fatal. Not implemented now because it cannot be built or tested without the owner's Developer ID.

Process hygiene of the generator: refuses to run as root, umask 077, no core dumps, debugger attachment refused in
Release builds, key material in buffers that are overwritten when freed (copies inside Apple's Security framework
cannot be wiped by us), private key never printed or logged, length limits on every input.

## Operating rules

- Run the generator on a **dedicated Mac**, ideally offline, with FileVault on and a separate user account.
- **Back up** the key file (two offline copies, different places) and, separately, the passphrase (company password
  manager). Back up the licensing home (ledger, licences) after each session.
- **Never commit** the key file, the ledger or licences; never put them in cloud-synced folders or e-mail.
- Run `astrala-license ledger verify` regularly and note the printed head hash.
- Rotate the key if anyone who knew the passphrase leaves, or on suspicion of compromise.

## Files

- `cpp/include/astrala/license/`, `cpp/src/license/` — verification library linked into the app (no network, no
  files, no signing).
- `licensing/` — the generator (`astrala-license`), its tests, `README.md` for staff.
- `cpp/docs/status/license.md` — implementation status and test counts.
