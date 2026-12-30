<p align="center">
  <img src="docs/assets/banner.svg" alt="Astrala: a local model observatory" width="100%">
</p>

# Astrala

[![macOS](https://github.com/J7779/astrala/actions/workflows/macos.yml/badge.svg?branch=main)](https://github.com/J7779/astrala/actions/workflows/macos.yml?query=branch%3Amain)
[![Linux](https://github.com/J7779/astrala/actions/workflows/linux.yml/badge.svg?branch=main)](https://github.com/J7779/astrala/actions/workflows/linux.yml?query=branch%3Amain)
[![Windows](https://github.com/J7779/astrala/actions/workflows/windows.yml/badge.svg?branch=main)](https://github.com/J7779/astrala/actions/workflows/windows.yml?query=branch%3Amain)
[![Download](https://img.shields.io/badge/download-latest%20build-2f6feb)](#download)

> **A note from the author**
>
> I care a lot about the open-source community, and I built Astrala because I believe locally hosted AI should be
> something everyone can benefit from: your models, on your own hardware, under your own control. This harness is here
> for you to use, learn from, change and build on. Please share what you make with it.
>
> Astrala is provided as-is, without any warranty. I am not liable for anything that comes from how it is used,
> including what you or anyone else does with it, the models you run in it, or what those models produce. You are
> responsible for how you use it. See [LICENSE](LICENSE) (sections 15 and 16) for the full terms.

**A local model observatory.** Astrala is a web UI, agent harness and OpenAI-compatible server for models running on
this Mac. It is one native C++ program, `astrala-server`, plus `astrala-engine`, which runs the models: llama.cpp
(chat, vision, embeddings, reranking), whisper.cpp (speech to text), stable-diffusion.cpp (images, including
Qwen-Image 2.1 and its Turbo, and Wan video) and acestep.cpp (music), compiled from pinned sources into one program
and started as sandboxed child processes. Astrala also talks to **Ollama**, **LM Studio** and any
**OpenAI-compatible** endpoint, all behind one model list, and gives the models tools (files, terminal, web, MCP
servers), subagents, purpose-built agents with knowledge bases, and records every reply so you can see how your models
actually perform. There is no Python anywhere in the app, its build or its tests.

Everything stays on this Mac. The web UI (`static/`) is plain JavaScript served by the server and works offline. A
menu bar app (`macapp/`, Swift) starts and stops the server in the packaged `Astrala.app`.

What is finished, what is not, and known issues: [docs/STATUS.md](docs/STATUS.md). Server mode, accounts and
sign-in providers: [docs/DEPLOYMENT.md](docs/DEPLOYMENT.md). Publishing agents: [docs/PUBLISHING.md](docs/PUBLISHING.md).
Licences: [docs/LICENSING.md](docs/LICENSING.md). Security: [docs/SECURITY.md](docs/SECURITY.md).

## Download

Every change on `main` is built and tested on GitHub for macOS, Linux and Windows. When a system's tests pass, its
download here is replaced by the new build:

| System | Download | Checksum |
| --- | --- | --- |
| macOS 27, Apple Silicon | [Astrala-macos-arm64.dmg](https://github.com/J7779/astrala/releases/latest/download/Astrala-macos-arm64.dmg) | [sha256](https://github.com/J7779/astrala/releases/latest/download/Astrala-macos-arm64.dmg.sha256) |
| Windows 10 / 11, x86-64 | [Astrala-windows-x86_64.zip](https://github.com/J7779/astrala/releases/latest/download/Astrala-windows-x86_64.zip) | [sha256](https://github.com/J7779/astrala/releases/latest/download/Astrala-windows-x86_64.zip.sha256) |
| Linux, x86-64 | [Astrala-linux-x86_64.tar.gz](https://github.com/J7779/astrala/releases/latest/download/Astrala-linux-x86_64.tar.gz) | [sha256](https://github.com/J7779/astrala/releases/latest/download/Astrala-linux-x86_64.tar.gz.sha256) |
| Linux, ARM64 | [Astrala-linux-aarch64.tar.gz](https://github.com/J7779/astrala/releases/latest/download/Astrala-linux-aarch64.tar.gz) | [sha256](https://github.com/J7779/astrala/releases/latest/download/Astrala-linux-aarch64.tar.gz.sha256) |

The builds are not signed by a registered developer, so the system asks once before the first start:

- **macOS**: open the disk image, drag Astrala to Applications and open it. When macOS refuses, go to System Settings >
  Privacy & Security and choose **Open Anyway**.
- **Windows**: unpack the zip and run `Astrala.cmd`. When SmartScreen appears, choose **More info**, then **Run anyway**.
- **Linux**: unpack the archive and run `./astrala`. It needs `bubblewrap` and the shared libraries of Ubuntu 26.04 or
  newer; the list is at the top of [deploy/linux/package.sh](deploy/linux/package.sh).

Then open <http://127.0.0.1:8080>. The models themselves are not included; you choose and download them in the app.

## Build

Requirements: macOS 27 on Apple Silicon, the Xcode command-line tools (Apple clang 21) and CMake 3.28 or newer. The
C++ core uses only the C++ standard library and what macOS ships (sqlite3, libcurl, zlib, libxml2, CommonCrypto,
Security, ImageIO, AudioToolbox, PDFKit, ...); the four engines are the only third-party code, built from the pinned
commits in [engines/MANIFEST.md](engines/MANIFEST.md).

```bash
# the server, helper programs and command-line tools (C++26, hardened flags from cpp/cmake/Hardening.cmake)
cmake -S cpp -B cpp/build-release -DCMAKE_BUILD_TYPE=Release
cmake --build cpp/build-release -j 6

# astrala-engine: fetches and verifies the pinned engine sources, builds them into engines/build/bin/astrala-engine
engines/build.sh

# Astrala.app and dist/Astrala-<version>.dmg (all of the above, the menu bar app, signing, bundle check)
deploy/macos/build_app.sh
```

### Linux and Windows

Astrala also builds and runs on Linux (x86-64 and ARM64) and Windows 10/11 (x86-64). There it uses well-known
open-source libraries in place of the macOS frameworks (OpenSSL, ICU, SQLite, libcurl, libxml2, libarchive, Poppler,
Tesseract, libheif, FFmpeg), and the engines run as separate programs in `astrala-engine.d/`. Engines and helpers are
sandboxed with bubblewrap on Linux and with AppContainer / restricted tokens and job objects on Windows.

```bash
# Linux, in the build image (Ubuntu 26.04, clang 22, libc++): tests, then dist/Astrala-<ver>-linux-<arch>.tar.gz
docker build -t astrala-linux-build -f deploy/linux/Dockerfile.build deploy/linux
docker run --rm -v "$PWD":/src -w /src astrala-linux-build deploy/linux/package.sh /src/dist

# Windows: natively in MSYS2's CLANG64 shell, or cross-compiled on Linux in the image of deploy/windows/Dockerfile.cross
deploy/windows/package.sh            # dist/Astrala-<ver>-windows-x86_64.zip
```

Not available on Linux and Windows yet: the JavaScript code interpreter and custom tools, screen capture and clipboard
tools, and launch at login; on Windows also the headless browser tool and restarting the server in place. On Windows the
engines' sandbox does not block outgoing network connections (that needs administrator rights), and an engine can read
files that every account on the computer may read (not your own folders). Ready-made builds: [Download](#download).

`deploy/macos/build_app.sh` takes `ASTRALA_SIGN_IDENTITY` (Developer ID) and `ASTRALA_PACK_ARGS` (licence keys, update
feed); see its header. Inside the app the server is `Contents/MacOS/astrala-server`, the engine
`Contents/MacOS/astrala-engine` and the program files `Contents/Resources/app/` (`static/` and `resources/`).

## Start

Double-click `start.command`, or from a terminal:

```bash
./start.command
```

It builds the server the first time (Release, `cpp/build-release`), then starts it and opens <http://127.0.0.1:8080>.
Models load when a conversation needs them; `--model ID` preloads one at start. In the packaged app, the menu bar app
does this.

| Option | Meaning |
| --- | --- |
| `--model ID` | Model to load: a model id (`llamacpp::org/repo:QUANT`, `ollama::name`, ...) or a llama.cpp preset name |
| `--port 8080` | Port to listen on |
| `--host 0.0.0.0` | Allow other devices on your network to connect (see below) |
| `--token SECRET` | Require this access token |
| `--no-load` | Start without loading a model |
| `--config FILE` | `astrala.toml` (local or server mode, see docs/DEPLOYMENT.md) |
| `--create-admin EMAIL` | Server mode: create the first administrator (asks for the password) |
| `--root DIR` | The program files (`static/`, `resources/`); found next to the executable when omitted |

`./astrala-cli` is the command-line runner for a running Astrala (background runs, batches, schedules).

### Using it from another device

```bash
./start.command --host 0.0.0.0
```

This prints a `Network:` link that includes an access token. Open that link once on the other device and it stays
signed in. The token matters: this server can run commands on your Mac, so anyone who can reach it without a token
could too. Without `--host`, only this Mac can connect. Requests from other web pages (cross-origin) and requests with
an unexpected `Host` header are refused. For a team, use server mode (accounts, roles, HTTPS):
[docs/DEPLOYMENT.md](docs/DEPLOYMENT.md).

## The data folder

Everything Astrala keeps is in one folder: `ASTRALA_DATA`, by default `~/Library/Application Support/Astrala`.

```
astrala.db            SQLite: accounts, chats, metrics, agents' runs, audit log (+ -wal / -shm)
config.json           settings made in the UI
models.ini            per-model startup settings (llama.cpp preset convention)
models/hub/           downloaded models (Hugging Face hub layout); models/embeddings/ for knowledge bases
agents/ kb/ uploads/ media/ icons/ lora/   agents, knowledge-base files, attachments, generated media
engines/              engine versions installed in the app (the bundled astrala-engine is in the app itself)
logs/ runtime/        logs; key files and process records of the running engines
backups/              backups, including the automatic one taken before a data migration
workspace/            default working directory for tools (ASTRALA_WORKSPACE)
```

Models are downloaded into the data folder, not into `~/.cache/huggingface`; Models → Import can copy models from an
existing Hugging Face cache. Chats and metrics are kept for 28 days by default (Settings → Data and privacy: 7 / 28 /
90 days or forever); agents, knowledge bases, model settings and settings are not history and are not purged. An Orrery
2 data folder is migrated automatically at first start, after a backup into `backups/`.

## What it does

- **Chat**: streaming Markdown, reasoning you can open, tool cards with approvals, diffs with undo, image and document
  attachments, branches (edit / regenerate keep the old path), pins, folders, tags, archive, temporary chats, prompt
  library, live preview for HTML / SVG / Mermaid / LaTeX, share as one HTML file, a Compare page, voice input
  (whisper.cpp).
- **Agent Studio**: agents with their own instructions, model, tools, custom tools (JavaScript, run one call per
  sandboxed process with no network of their own), topics and flows, knowledge bases (hybrid dense + BM25 retrieval,
  reranking, OCR, crawler, watched folders), actions (connections with a secrets vault, OpenAPI import, triggers),
  a test pane, test suites, guardrails, templates; publishing with web keys, a hosted page and a widget.
- **Create**: images and image editing with stable-diffusion.cpp (Qwen-Image 2.1 / 2.1 Turbo, Z-Image, FLUX, SDXL,
  SD 1.5, ...), short video clips (Wan 2.1 / 2.2), music with lyrics (ACE-Step 1.5 GGUF). One process per job, nothing
  left in memory afterwards, one heavy generation at a time. Text-to-speech, voice cloning and 3-D generation are not
  available (no C++ engine yet).
- **Models**: one list for llama.cpp, Ollama, LM Studio and custom endpoints; Hugging Face search with fit estimates;
  downloads that resume; per-model startup settings; RAM budget and unloading on memory pressure; benchmark, blind
  arena, routing rules, LoRA manager. Only data-only weight formats are loaded (GGUF, safetensors); no remote code.
- **Analytics, Runs, Workbench, MCP**: performance and usage charts, background runs, batches, schedules and an
  approvals inbox, a file browser / Git panel / terminal for admins, MCP servers (stdio and HTTP) and Astrala as an MCP
  server at `/v1/mcp`, a sandboxed code interpreter, a headless browser tool.
- **API for other tools**: OpenAI Chat Completions and Responses (`/v1`), the Anthropic Messages API (`/v1/messages`),
  the Ollama API under `/ollama`, plus `/v1/embeddings`, `/v1/audio/transcriptions`, `/v1/images/generations`,
  `/v1/images/edits`, `/v1/rerank`, with personal keys and limits on the API page.
- **Server mode**: accounts, roles (`admin` > `builder` > `user`), invitations, TOTP, single sign-on (Entra ID, Google,
  GitHub, Okta, ...), quotas, HTTPS only, short sessions, an audit log.
- **Licensing and updates**: signed licences checked offline (enforced only in builds that embed the vendor's keys;
  the generator is `licensing/`), one signed update check for the app itself.

**Permission modes** (per chat): **Ask** (writes, commands, web fetches, MCP and custom tools wait for approval),
**Auto** (nothing needs approval; confirmed first, with a warning while on) and **Plan** (read-only tools only).
Approvals apply inside subagents too.

**Parallel subagents**: when a reply hands out several tasks, they run at the same time if the model has room. A local
model's context memory is sized to the free memory when it loads, and divided at the largest size that fits them all:
with room for 400,000 tokens that is 3 subagents at 100,000 or 5 at 64,000; the rest wait. Agents → Subagents shows what
fits, and in Advanced mode sets the number and the size.

## Layout

```
cpp/                 the C++ core: include/ and src/ (one library per folder), tests/, cmake/, docs/status/
engines/             build.sh and MANIFEST.md for astrala-engine (sources fetched into engines/src/, gitignored)
static/              the web UI: HTML, CSS, ES modules, vendored fonts and icons
resources/           templates/ (server-rendered pages), agent_templates/, update_feed.json, license_keys.json
macapp/              the Swift menu bar app of Astrala.app
licensing/           the vendor's licence generator (a separate program)
deploy/              build_app.sh, launchd and systemd units, reverse-proxy examples, example server config
docs/                architecture, deployment, security, licensing, publishing, updates, status
start.command        build if needed, then start the server from the checkout
astrala-cli          the command-line runner
```

## Tests

```bash
cmake -S cpp -B cpp/build-debug && cmake --build cpp/build-debug -j 6
ASTRALA_ENGINES_DIR=$PWD/.test-data/no-engines ctest --test-dir cpp/build-debug --output-on-failure

cmake -S cpp -B cpp/build-asan -DASTRALA_SANITIZE=ON      # AddressSanitizer + UndefinedBehaviorSanitizer
```

Every library has its unit tests (`test_<lib>`); `ctest -L http_suite` runs the security, integration and deployment
suites against the real `astrala-server`, and `ui_suite` drives the web UI in Google Chrome over the DevTools protocol
(skipped when Chrome is not installed). Tests never touch the real data folder: each server runs on a scratch folder
under `.test-data/`, with fake engines and no real model. Which Python test became which C++ test:
`cpp/tests/PORTED_UNIT_UI.md` and `cpp/tests/http_suite/PORTED.md`.

## Security

[docs/SECURITY.md](docs/SECURITY.md) has the threat model, what was reviewed and fixed, what is known to be open, the
route and authorization table, and the checklist for an internet-facing deployment. The compiler and linker flags are
in `cpp/cmake/Hardening.cmake`.

## Licence

Astrala is licensed under the **GNU Affero General Public License v3.0** ([LICENSE](LICENSE)). You may use, study,
change and share it. If you distribute it, or let people use a modified version over a network, you must make the
complete source code of your version available under the same licence. It comes with no warranty and no liability
(LICENSE, sections 15 and 16).

## Attributions

Astrala stands on the work of these open-source projects. Thank you to their authors and contributors.

**Engines** (built from pinned, verified sources into `astrala-engine`; details in [engines/MANIFEST.md](engines/MANIFEST.md)):

| Project | Used for | Licence |
|---|---|---|
| [llama.cpp](https://github.com/ggml-org/llama.cpp) | chat, vision, embeddings, reranking | MIT |
| [whisper.cpp](https://github.com/ggml-org/whisper.cpp) | speech to text | MIT |
| [stable-diffusion.cpp](https://github.com/leejet/stable-diffusion.cpp) | images and video | MIT |
| [acestep.cpp](https://github.com/ServeurpersoCom/acestep.cpp) | music | MIT |
| [ggml](https://github.com/ggml-org/ggml) | the tensor library under all four | MIT |

Code vendored inside the engines: cpp-httplib (MIT), nlohmann/json (MIT), Wuffs (Apache-2.0 or MIT), stb (MIT / public domain), miniaudio
(MIT-0 / public domain), subprocess.h (Unlicense), sha1 / sha256 / xxHash, miniz and zip (MIT / public domain),
darts-clone (BSD-2-Clause), oniguruma (BSD-2-Clause), utf8proc (MIT), libwebp and libwebm (BSD-3-Clause), yyjson
(MIT), minimp3 (CC0). Their licence texts ship with every build (`engine-licenses/` / `licenses/`).

**Web UI** (in `static/vendor/`, each with its licence file): [KaTeX](https://github.com/KaTeX/KaTeX) (MIT),
[Mermaid](https://github.com/mermaid-js/mermaid) (MIT), [three.js](https://github.com/mrdoob/three.js) (MIT), and the
fonts Material Symbols Rounded (Apache-2.0), Roboto Flex, Space Grotesk and JetBrains Mono (SIL Open Font License 1.1).

**Linux and Windows builds** link these system libraries: SQLite (public domain), zlib (zlib), OpenSSL (Apache-2.0),
ICU (Unicode License), libcurl (curl), libxml2 (MIT), libarchive (BSD-2-Clause), Poppler (GPL-2.0-or-later),
Tesseract (Apache-2.0) and Leptonica (BSD-2-Clause), libheif (LGPL-3.0) with libde265 (LGPL-3.0), FFmpeg (LGPL / GPL),
and bubblewrap on Linux (LGPL-2.0-or-later). The Windows zip bundles these and their dependencies as DLLs; it lists
each one with its version and licence in `licenses\THIRD-PARTY-NOTICES.txt` and ships their licence texts in
`licenses\third-party\`.

Astrala can also talk to [Ollama](https://github.com/ollama/ollama) and [LM Studio](https://lmstudio.ai) when you run
them yourself; they are not part of Astrala.
