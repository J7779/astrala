# Publishing an Astrala update

Astrala checks for updates of itself only (Settings → Updates). The open-source components ship inside the app
and are updated by shipping a new Astrala build. Astrala never downloads or installs an update by itself: it shows
the new version, its notes and a **Download** button that opens your .dmg in the browser; the person opens it and
drags Astrala to Applications.

What you host: one small JSON file, the **feed**, signed with your private key. What ships in the app: the feed's
address and your **public** key.

## 1. Once: make a signing key

```sh
cpp/build-release/src/buildtools/astrala-sign-update-feed keygen --out ~/Keys/astrala-update.key
```

- The private key goes to `--out` with mode 0600. The tool refuses to write it inside the repository and never
  overwrites an existing file. Keep it offline (encrypted disk or password manager) and back it up: if you lose it,
  apps already installed can no longer be offered updates (they trust only that key).
- The tool prints the **public key** (base64, 32 bytes). `astrala-sign-update-feed pubkey --key …` prints it again.

## 2. Once per build: tell the app where the feed is

`astrala/update_feed.json` is empty in the source tree (no update checks). For a release build it must contain:

```json
{
  "url": "https://updates.example.com/astrala/feed.json",
  "public_key": "<the public key printed by keygen>",
  "download_hosts": ["downloads.example.com"]
}
```

- `url`: https only, standard port. Host it where it does **not redirect** (Astrala refuses every redirect).
- `download_hosts`: optional. The .dmg must be on the feed's own host or on one of these.
- These values are never settable from the web UI. For testing you can override them with `[updates] feed_url`,
  `feed_public_key`, `feed_download_hosts` in astrala.toml, or `ASTRALA_UPDATE_URL`, `ASTRALA_UPDATE_PUBKEY`,
  `ASTRALA_UPDATE_DOWNLOAD_HOSTS` in the environment (environment wins). Only an environment URL may point at
  `http://127.0.0.1:<port>` (a local test server), and never in the Mac app.

## 3. Each release: write, sign, upload

1. Build and notarize `Astrala-3.1.0.dmg`, upload it, and note its SHA-256 and size:
   `shasum -a 256 Astrala-3.1.0.dmg` and `stat -f %z Astrala-3.1.0.dmg`.
2. Write `feed.json`:

```json
{
  "version": "3.1.0",
  "released": "2027-01-15",
  "notes": "Faster model loading.\n- Fixes the export of long chats.\n- New: …",
  "minimum_os": "27.0",
  "downloads": {
    "macos-arm64": {
      "url": "https://downloads.example.com/Astrala-3.1.0.dmg",
      "sha256": "9f2c…64 lowercase hex characters…",
      "size": 334512345
    }
  },
  "critical": false
}
```

3. Sign it (the tool sets `"issued"` to the current UTC time and, with `--expires-days`, `"expires"`; it then
   checks the feed exactly as the app will and adds `"signature"`):

```sh
cpp/build-release/src/buildtools/astrala-sign-update-feed sign feed.json --key ~/Keys/astrala-update.key \
    --feed-url https://updates.example.com/astrala/feed.json --download-host downloads.example.com \
    --expires-days 90
cpp/build-release/src/buildtools/astrala-sign-update-feed verify feed.json --public-key <public key> \
    --feed-url https://updates.example.com/astrala/feed.json --download-host downloads.example.com
```

4. Upload `feed.json` to the feed address. Upload the .dmg **before** the feed.

Any edit after signing (even one character) invalidates the signature: sign again. Every signing is a new issue
(new `issued` time). An app remembers the highest version and issue time it has accepted and refuses any feed that is
older, so a copy of an earlier feed cannot be served again to hide a later release or move the offer back. To
withdraw a release, publish a higher version; never publish a lower version than one already published. If you sign
with `--expires-days`, sign and upload again before it expires: an expired feed shows "the update information is out
of date" and is not used. Whitespace and key order do not
matter (the signature covers the canonical form, below).

## The feed format (what the app accepts)

| field | rule |
|---|---|
| `version` | `X.Y.Z` or `X.Y.Z-pre.release` (semantic versioning; numbers without leading zeros, ≤ 4 digits). Offered only when newer than the running version. |
| `released` | `YYYY-MM-DD`, a real date. |
| `notes` | Plain text, ≤ 20 000 characters. Shown as text: line breaks are kept; Markdown and HTML are **not** rendered. |
| `minimum_os` | Optional, e.g. `"27.0"`. Older Macs see "needs macOS 27.0 or later" and no Download button. |
| `downloads` | 1–20 entries keyed by platform (`macos-arm64` for the Mac app). Each: `url` (https, port 443, no user/password, on the feed host or a `download_hosts` host), `sha256` (64 lowercase hex), `size` (bytes, integer > 0). |
| `critical` | Optional boolean. A critical update cannot be skipped (it can be postponed for a day). |
| `issued` | Required. UTC date-time `YYYY-MM-DDTHH:MM:SSZ` (set by the tool). Refused when more than a day in the future, or earlier than the issue time of a feed the app already accepted. |
| `expires` | Optional, same format, later than `issued` (set by `--expires-days`). After it, the feed is refused as out of date. |
| `signature` | Base64 Ed25519 signature (64 bytes) of the canonical JSON of every other field. |

Canonical JSON = Python's `json.dumps(feed_without_signature, sort_keys=True, separators=(",", ":"), ensure_ascii=False)`
encoded as UTF-8. Whole file ≤ 256 KB; duplicate keys, `NaN` and unknown types are refused; unknown extra fields
are ignored but covered by the signature.

## What the app does

- Settings → Updates (admins and the local owner): current version, **Check for updates**, last checked time, the
  offer (version, date, notes, Download, expected SHA-256 with a copy button, Skip this version, Remind me later),
  errors in plain words, and the switch "Check for updates automatically" (default on). A dot on the Settings button
  shows a waiting update.
- Automatic check: at most once a day (first try 2 minutes after start, then hourly to see whether a day has passed).
- The request: `GET <feed url>` with `User-Agent: Astrala/<version> (<platform>)` and `Accept: application/json`.
  No cookies, no identifiers, no query string. The server naturally sees the IP address.
- Safety: https only; every address the host resolves to must be public (no private/loopback/link-local); no
  redirects; 10 s timeout; 256 KB cap; no proxy from the environment. Without a public key nothing is fetched.
- Server mode: only admins can check / skip / postpone and see the prompt; other accounts read the last result
  (versions and time only).

## Not done

No automatic download or install. Doing that safely needs a Developer ID signed and notarized app and an updater
framework such as Sparkle (EdDSA-signed appcast, replaces the app bundle and relaunches it), or an equivalent
helper that verifies the code signature of the new bundle before swapping it in.
