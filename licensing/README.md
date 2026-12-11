# astrala-license — issuing Astrala licences (company staff only)

This program creates and signs the licence keys sold to customers. **It is never shipped with Astrala.** Run it only
on the company's dedicated licensing Mac (ideally one that is offline and used for nothing else).

## Build

```
cmake -S licensing -B licensing/build -DCMAKE_BUILD_TYPE=Release
cmake --build licensing/build -j4
ctest --test-dir licensing/build --output-on-failure      # unit tests, app library tests, end-to-end tests
licensing/build/astrala-license selftest                   # checks the program's own cryptography
```

The Release build refuses debugger attachment. The program refuses to run as root.

## The licensing home

All state lives in one folder, the *licensing home* (default `~/AstralaLicensing`, or `--home DIR`, or the
environment variable `ASTRALA_LICENSING_HOME`). It must belong to you and be closed to other users (mode 700), and
it must **not** be inside a git repository (the program refuses — this stops keys and customer data from ever
being committed).

| File | What it is | Secret? |
|---|---|---|
| `public-keys.json` | public keys, which one is active, where the private key is stored | no (but keep it intact) |
| `ledger.jsonl` | every init / issue / revoke / rotate, hash-chained | customer data — keep private |
| `licenses/<id>.lic` | every licence issued | customer data |
| `revoked.txt` | the signed revocation list, shipped to apps with the update feed | no |
| the key file (you choose where) | the encrypted private signing key | **yes** |

## First time: create the signing key

```
astrala-license init --key-file /Volumes/LicensingUSB/astrala-signing.key
```

You are asked twice for a passphrase (at least 12 characters; use a long random phrase and store it in the
company password manager). The private key is encrypted with it (scrypt N=2^17, r=8, p=1 → AES-256-GCM) and
written with mode 600. The command prints the **public key** and its `key_id`: this is what the developers embed in
the app (`astrala-license export-public --format json|pem|cpp`).

The key file's folder must be closed to other users and outside any repository. Back up **the key file and the
passphrase separately** (see "Backups" below). Without both, no new licences can ever be issued for the current app
builds.

**Do not use `--keychain`.** It is EXPERIMENTAL and UNTESTED: it would create a key in your login keychain, and the
owner's rule is that nothing creates or modifies keychains without the owner's explicit say-so. Whether macOS really
asks for approval before each signing was never verified, and such a key cannot be backed up. Use the key file.

## Issue a licence

```
astrala-license issue --customer "Acme GmbH" --email it@acme.example --company "Acme GmbH" \
    --edition team --seats 10 --expires 2027-12-31 --updates-until 2027-12-31 --feature sso
```

Flags: `--customer NAME` (required, ≤200 characters), `--email`, `--company`, `--edition personal|team|enterprise`
(default personal), `--seats N` (accounts in server mode, default 1), exactly one of `--days N`,
`--expires YYYY-MM-DD` (valid through that whole day, UTC) or `--perpetual` (`--days N` counts from the moment of
issuing), `--updates-until YYYY-MM-DD` (app
versions released after that day are not covered; default: all versions), `--not-before YYYY-MM-DD` (default: 10 minutes before issuing, so a customer whose Mac clock is a few minutes behind
does not get "not yet valid" on a fresh licence; an explicit date is used as given, from 00:00 UTC),
`--machine HARDWARE-UUID` (binds the licence to one Mac; the customer finds the UUID in System Information →
Hardware → Hardware UUID), `--feature NAME` (repeatable), `--trial` (a time-limited evaluation licence), `--note`,
`--out DIR`.

The program checks every value, signs, **verifies its own output with the app's verification code**, writes
`licenses/<id>.lic` and appends a ledger line. Send the customer the `.lic` file or the one-line text.

## Other commands

| Command | Does |
|---|---|
| `verify FILE [--machine UUID] [--at DATE] [--release-date DATE] [--public-keys FILE] [--revoked FILE]` | the app's own check of a licence |
| `show FILE` | prints the contents, then verifies |
| `list` | all issued licences from the ledger, revoked ones marked |
| `revoke ID --reason TEXT` | adds the licence to the signed revocation list `revoked.txt` (ship it with the next update feed) |
| `export-public [--format json\|pem\|cpp]` | public keys for the app build |
| `rotate --key-file NEW [--retire-after DATE\|now]` (not `--keychain`: experimental, untested) | new signing key; old keys stay valid for licences issued up to the retirement date |
| `ledger verify` | checks the hash chain and that every licence file matches its ledger entry; prints the head hash |
| `selftest` | crypto test vectors and a sign/verify round trip |

Common flags: `--home DIR`, `--json` (machine-readable output), `--passphrase-fd N` (read the passphrase from an
open file descriptor, for scripts; passphrases are never accepted as command-line arguments).

Exit codes: 0 ok · 1 licence not valid · 2 usage error · 3 invalid input · 4 file/permission refusal ·
5 key or crypto error (e.g. wrong passphrase) · 6 ledger tampering detected · 7 internal / selftest failure.

## Backups (do this the day you run `init`)

1. Copy the key file to two offline media (e.g. two encrypted USB drives) kept in different places.
2. Store the passphrase in the company password manager — never next to the key file.
3. Back up the whole licensing home (ledger, licences) after every working session.
4. After `ledger verify`, write down the head hash (e.g. in the password manager entry). Cutting lines off the end of
   the ledger is only detectable against a recorded head hash or a backup.
5. Never commit any of these files, never e-mail the key file, never copy it to a cloud-synced folder.

## If the key file or passphrase may be compromised

Run `rotate`, embed the new public key in an app update, and **remove the compromised key from the app** in a
following update (re-issue the affected customers' licences under the new key). Retiring a key does not stop a thief:
the `issued` date inside a licence is chosen by whoever holds the key. See docs/LICENSING.md.
