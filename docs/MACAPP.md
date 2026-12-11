# Astrala for Mac: the menu bar app and the .dmg

`Astrala.app` is a small menu bar app (like the llama.cpp one) that runs the Astrala server in the background and
shows whether it is running. The web UI stays in your browser: the app only starts, watches and stops the server.
It is self-contained: the Mac it runs on needs no copy of this repository, and there is no Python in it.

**Apple silicon only** (arm64), macOS 27 or newer (the C++ build's deployment target; the bundle check records the
highest minimum of every bundled Mach-O).

## Build

```sh
deploy/macos/build_app.sh                 # dist/Astrala.app and dist/Astrala-<version>.dmg, ad-hoc signed
deploy/macos/build_app.sh /some/out/dir   # elsewhere
```

The script builds, in Release (`cpp/build-release`): the server, the helper programs (interpreter, custom_tool,
template, browser), the command-line programs (`astrala`, `astrala-mcp-stdio`) and `astrala-pack`; then
`engines/build.sh` builds `astrala-engine` from the pinned engine sources; then `astrala-pack` assembles the app. The
version is `project(astrala VERSION x.y.z)` in `cpp/CMakeLists.txt`.

| Environment | Meaning |
|---|---|
| `ASTRALA_SIGN_IDENTITY` | A "Developer ID Application" identity: every Mach-O and the app are signed again with it (hardened runtime, secure timestamp) and the .dmg is made again. Default: ad-hoc signature only. |
| `ASTRALA_BUILD_JOBS` | Parallel build jobs (default 6). |
| `ASTRALA_PACK_ARGS` | Extra `astrala-pack` arguments: `--license-keys FILE --license-required`, `--update-url URL --update-public-key KEY [--update-download-host HOST]`. |

`astrala-pack --check Astrala.app` runs only the bundle check on an existing app (exit 1 on any finding).

What goes into the app:

- `Contents/MacOS/Astrala` (the Swift menu bar app), `Contents/MacOS/astrala-server`, `Contents/MacOS/astrala-engine`,
  `Contents/MacOS/astrala-mcp-stdio` and the command-line program.
- `Contents/Helpers/`: the helper programs the server starts (code interpreter, custom tools, template renderer,
  headless browser).
- `Contents/Resources/app/`: the program files the server reads (`static/`, `resources/templates/`,
  `resources/agent_templates/`, `resources/update_feed.json`, `resources/license_keys.json`); the menu bar app starts
  the server with `ASTRALA_ROOT` pointing here.
- `Contents/Resources/engine-licenses/`: the engine pins (`engines/MANIFEST.md`) and their licence texts.

The bundle check fails the build if any file would bring Python into the app (`.py`, `.pyc`, an interpreter), if a
Mach-O lacks the hardening the build requires, or if a binary loads anything but system libraries and libraries
inside the app.

## Install

Open the .dmg and drag Astrala to Applications. Open it from Applications.

**An ad-hoc build on another Mac** (the default build, not signed with a Developer ID, not notarized): Gatekeeper
refuses to open it the first time ("Astrala” can't be opened because Apple cannot check it for malicious software"
or "…is damaged" if it was downloaded with a browser). `spctl --assess` on the build Mac reports `rejected`.
To open it anyway: System Settings → Privacy & Security → "Open Anyway", or remove the download quarantine with
`xattr -dr com.apple.quarantine /Applications/Astrala.app`. Only do this for a build you made or trust.
On the Mac that built it, it opens normally.

**For distribution**, sign and notarize:

1. A "Developer ID Application" certificate in your keychain (Apple Developer Program).
2. `ASTRALA_SIGN_IDENTITY="Developer ID Application: Your Name (TEAMID)" deploy/macos/build_app.sh`
3. Notarize the .dmg separately: `xcrun notarytool submit dist/Astrala-<version>.dmg --keychain-profile astrala-notary --wait`,
   then `xcrun stapler staple dist/Astrala-<version>.dmg` (credentials stored once with
   `xcrun notarytool store-credentials`; never in this repository).

The app uses the hardened runtime with the entitlements in `macapp/app.entitlements`.


## The menu

Click the Astrala star in the menu bar. The small badge shows the state: a dot = running, a ring = starting or
stopping, a cross = needs attention, a dimmed icon without badge = stopped.

- **Open Astrala** (⌘O): opens `http://127.0.0.1:<port>/` in your default browser.
- The state line: "Astrala is running on http://127.0.0.1:8080", "Starting…", "Stopped",
  "Stopped unexpectedly — see log", or "Port 8080 is used by another program" with **Choose Another Port…**.
- The loaded model and "generating" while a reply is being written (from `/api/status`, read-only).
- **Start Server / Stop Server / Restart Server.**
- **Settings**: Port… (1024–65535; the server restarts to apply it) · Start the server when Astrala opens ·
  Load the default model at start · Open at Login (macOS Login Items; works when the app is in /Applications) ·
  Open the browser when the server is ready · Keep the Mac awake while a model is generating ·
  Allow other devices on my network… (opens the web UI; see Limits).
- **Show Data Folder**, **Show Log**, **About Astrala** (app and server versions),
  **Check for Updates…** (opens the web UI; see Limits), **Quit Astrala** (⌘Q).

If the server stops on its own, the app restarts it after 2, 4 and 8 seconds, then gives up, shows
"Stopped unexpectedly — see log" and posts a notification. Quit (and Stop) sends SIGTERM to the server's process
group, waits up to 10 seconds, then SIGKILLs anything the server started that is still running (including
processes it started in their own session, such as the engine children), so nothing is left behind.

## Where things are

| What | Where |
|---|---|
| Data (chats, settings, database, uploads; `ASTRALA_DATA`) | `~/Library/Application Support/Astrala/` |
| Engine versions installed from the Engines page | `~/Library/Application Support/Astrala/engines/` |
| Downloaded models (Hugging Face hub layout) and embedding models (`ASTRALA_MODELS`) | `~/Library/Application Support/Astrala/models/` |
| Logs: `server.log` (server output), `app.log` (the menu bar app) | `~/Library/Logs/Astrala/` (5 MB per file, 3 old files kept) |
| App preferences | `UserDefaults` for `app.astrala.desktop` |

Nothing is written inside the app at run time: it works from a read-only /Applications and when macOS runs it
from a randomised (translocated) location.

## Security

The app always starts the server with `--host 127.0.0.1` (local mode, this Mac only); it never passes a token and
never opens network listeners of its own; it registers no URL schemes and opens only `http://127.0.0.1:<port>/…`
URLs it builds itself. The server gets a minimal environment (PATH, HOME, USER, LANG, TMPDIR, HF_HOME if set, and
the `ASTRALA_*` folders) — nothing else from your login environment. If the chosen port is used by another
program, the app says so and never stops that program.

## Limits

- Apple silicon and macOS 27+ only.
- **Allow other devices on my network** and **Check for Updates** open the web UI at `#/settings/network` and
  `#/settings/engines`; until the web UI routes those addresses to its Settings sections, they open the home page.
  The app never binds the server to the network itself.
- The engines ship inside the app (`astrala-engine`); engine versions installed from the Engines page go into the
  data folder (`engines/`).
- The menu bar app is English only.

## For developers: test hooks

Environment variables read by the menu bar app (none are set when it is opened from Finder):
`ASTRALA_APP_SUPPORT` (use this folder for data, logs (`Logs/`) and preferences (`app-preferences.plist`) instead
of the real ones), `ASTRALA_APP_PORT` (port override), `ASTRALA_APP_TEST=1` (writes `app-state.json` to the data
folder on every change; SIGUSR1 stops, SIGUSR2 starts, SIGHUP restarts the server; no notifications, no browser,
no login item). SIGTERM always quits cleanly. Tests: `cpp/tests/buildtools/pack_test.cpp` (builds a bundle with
stand-ins and checks its layout, signature and contents) and `cpp/tests/integration_suite/test_protect_bundle.cpp`
(runs against a built app when `ASTRALA_PROTECT_APP` names one).
