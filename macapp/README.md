# macapp — the Astrala menu bar app

Sources of `Astrala.app`. Build it with `deploy/macos/build_app.sh` (C++ server, helpers, engines, this app, .dmg).

- `Sources/main.swift` — starts NSApplication as an accessory (menu bar only, no Dock icon).
- `Sources/App.swift` — the status item, the menu, the server state machine (start, health checks every 4 s,
  restart with backoff 2/4/8 s then give up, quit), settings, About, notifications, the test hooks.
- `Sources/Server.swift` — starts the bundled C++ server (`Contents/MacOS/astrala-server`) with `posix_spawn` in its own process group with a minimal
  environment, pipes its output to the log, and stops it and every process it started (SIGTERM, wait, SIGKILL).
- `Sources/Support.swift` — folders (`ASTRALA_APP_SUPPORT` override), preferences, rotating logs, single-instance
  lock, port check.
- `Sources/StatusIcon.swift` — the template icon drawn from `static/brand/mark.svg` plus the state badge.
- `Sources/Strings.swift` — every English string.
- `Info.plist` — template; the build fills in id, version, minimum macOS.
- `app.entitlements` — hardened-runtime entitlements for the app.

Compile check only (no bundle): `swiftc -swift-version 5 -target arm64-apple-macos27.0 -framework AppKit
-framework ServiceManagement -framework UserNotifications macapp/Sources/*.swift -o /tmp/Astrala`.
