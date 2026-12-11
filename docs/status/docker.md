# Package `docker` — Docker / web deployment, run and proven (round 5)

> Removed on 2026-12-10 with the Python app: the Dockerfile, compose files and `tests/deploy/` no longer exist, and
> there is no container image of the C++ server (macOS only). Kept as history; current deployment: docs/DEPLOYMENT.md.

## What exists

| File | State |
|---|---|
| `Dockerfile` | Rewritten: two stages, `python:3.14-slim-bookworm` pinned by digest, binary wheels only, `requirements-server.txt` + `-c constraints.txt`, pip removed from the runtime venv, code byte-compiled and root-owned, user `astrala` (10001), `ENTRYPOINT sh -c 'umask 077 && exec "$@"'` + unchanged `CMD ["python", "server.py", …]`, healthcheck `/healthz`, no `tools/` in the image |
| `.dockerignore` | Now an allow-list (`server.py`, `astrala/`, `static/`, `requirements-server.txt`, `constraints.txt`) |
| `docker-compose.yml` | `read_only: true` + tmpfs `/tmp`, `cap_drop: [ALL]`, `no-new-privileges` for app and create-admin; image name `${ASTRALA_IMAGE}`; subnet overridable (`ASTRALA_SUBNET`, `ASTRALA_IP_RANGE`; Caddy stays at 172.28.0.10, the test overlay moves it); healthcheck `start_interval`; log rotation; Caddy pinned by digest, read-only, only `NET_BIND_SERVICE`; new `ollama` profile (`ollama/ollama:0.13.5`, tag checked to exist, not pulled); create-admin keeps appending the e-mail address |
| `deploy/astrala.service` | `UMask=0077` (was 0027, flagged by `systemd-analyze security`); install notes copy `constraints.txt` instead of `tools/` |
| `docs/DEPLOYMENT.md` | Section d rewritten from what was run (image table, steps, what was checked, client-address caveat on Docker Desktop, logs, stop timing, persistence, Ollama profile, SQLite/backup story with commands that were run, nginx/Caddy/systemd/launchd verification); Entra walkthrough marked "documentation only, not tested against a real tenant"; new "Internet-facing deployment: hardening checklist" |
| `tests/deploy/run_docker_checks.sh` | Build → checks → cleanup (exit 77 = no daemon). Project `astrala-test-deploy`, image `astrala-test-app:dev`, subnet 172.29.77.0/24, loopback-only random ports |
| `tests/deploy/compose.test.yml` | Overlay: fake backend container, Caddy/nginx on loopback high ports |
| `tests/deploy/e2e_checks.py` | Host-side checks, phases `first`, `nginx`, `restarted`, `graceful` |
| `tests/deploy/fake_backend.py` | `tests/fake_openai_server.py` bound to 0.0.0.0 inside its container |
| `tests/deploy/test_docker_deploy.py` | pytest wrapper, `pytest.mark.deploy`, skipped without a Docker daemon |

## How it was tested (Docker Desktop 29.10.1, linux/arm64, macOS host)

`tests/deploy/run_docker_checks.sh`, last full run: **ALL DOCKER CHECKS PASSED** — 27 shell checks + 55 e2e checks
(first 40, nginx 5, restarted 5, graceful 5). Also through the pytest wrapper
(`pytest tests/deploy -m deploy`): 2 passed (`test_static_files_parse`, `test_docker_end_to_end`, 3 min with a warm build cache).
Final script run after the last edit: passed, image 555 MB; nothing left behind (0 images, 0 volumes, 0 containers).
`tests/unit`: `test_deploy_artifacts.py::test_dockerfile_references_existing_files_and_runs_unprivileged` fails only because it
requires `COPY tools/` (see requests); `test_security_headers.py::test_templates_have_no_inline_script_or_handlers` fails in files I do not own.

- Static: `docker compose config` for default/tls/admin/ollama profiles and the test overlay; `caddy validate`; `nginx -t`;
  `plutil -lint` (plist); `systemd-analyze verify` in a Debian container (exposure 3.4 "OK").
- Image: builds; 555 MB (Docker Desktop's figure; venv 228 MB); user astrala; no mlx/mlx_lm; no tests/data/.git/*.toml;
  code not writable.
- Refusals in the container: network bind without TLS/proxy → exit 2 "Refusing to start: Listening on the network without TLS";
  `mode = "local"` → ConfigError (loopback only).
- create-admin (documented one-off service) → sign-in; compose up `--wait` healthy; read-only rootfs; `/data` 0700, db 0600;
  no self-check warnings at start; Admin → Security: no critical, `data_permissions` ok, `transport` ok, no `root`.
- Inference: Admin → Providers (Ollama URL `http://fake:11434`) and `[[backends]]` pool with `api_key_env` (strict fake needs the key).
- Chat SSE streams incrementally directly, through Caddy and through nginx; `/v1` streaming through nginx; personal key on `/v1`.
- Agent create → publish → web key → `/api/pub/chat` (and streaming through Caddy); no key → 401; foreign origin → refused.
- Caddy (internal CA): cert verified, HSTS, `__Host-` Secure HttpOnly cookie, cross-site Origin 403, forged XFF ignored
  (via Caddy and direct; checked in `auth_sessions.ip`), recorded address ≠ Caddy's, HTTP → 308 https.
- `down && up`: chat, agent, web key, provider setting survive. SIGTERM with a stream in flight: exit 0 after 20.6 s; idle stop 0–1 s;
  "Finished server process" in logs; no password or backend key in logs.
- By hand (project `astrala-test-doc`): the literal documented sequence with `deploy/astrala.server.example.toml`, real ports 80/443,
  `--profile tls up -d --wait`, `curl -k https://localhost/healthz` → 200 HTTP/2, http → 308; the documented backup commands
  (SQLite backup API + volume tarball).

## Not done / not verified

- amd64 build; real ACME certificate; real GPU inference server; Ollama image not pulled, no model pulled.
- Websockets through the proxies: the app's chat uses SSE, not websockets (only `astrala/lanserve.py` mentions websockets); not tested.
- Interactive `create-admin` password prompt (the env-variable variant was used).
- Entra walkthrough (documentation only). systemd unit verified offline in a container, not on a booted systemd host.
- In the graceful-stop test the client received no text before the cut at 20 s (the fake was asked for a long answer);
  the stop itself is clean, but why no text arrived in those 20 s was not investigated.

## Known issues / findings for the lead

1. `astrala/store.py write_json` writes `config.json` (provider API keys) with the process umask: 0644 under the default 022,
   so the self-check flips `data_permissions` to *warning* after the first settings change. Worked around in the container
   (`umask 077`) and in the systemd unit (`UMask=0077`); the launchd plist and plain `python server.py` are still affected.
2. With `log_format = "text"` (default) the `auth: sign-in refused … from <ip>` INFO lines are not printed (root logger at WARNING);
   they appear only with `log_format = "json"`.
3. `mode = "local"` with a non-loopback host ends in a Python traceback (ConfigError) rather than a one-line message.

## Decisions

- No PostgreSQL service (the backend does not exist); SQLite in the volume, backup story documented.
- Test images/volumes/networks are prefixed `astrala-test-`; the script removes them (`KEEP_IMAGE=1` keeps the image).
- Base images pinned by digest (python, caddy, nginx); ollama by tag.

## Routes / dependencies

No routes added. No new Python dependencies. Docker images used: python:3.14-slim-bookworm, caddy:2-alpine, nginx:1-alpine
(by digest); debian packages `systemd` installed only inside a throwaway container for `systemd-analyze`.

## Requests for the lead

1. `tests/unit/test_deploy_artifacts.py` line 140: drop `"tools/"` from the required COPY list (tools/ holds dev scripts
   `make_shell_template.py`, `route_table.py`; nothing imports them at runtime, so the image no longer ships them).
2. `pytest.ini` markers: add `deploy: Docker deployment checks (tests/deploy); skipped without a Docker daemon`.
3. `tests/run_all.sh`: optionally add `tests/deploy` behind a flag (`.venv/bin/python -m pytest tests/deploy -m deploy -q`),
   about 3 min warm / 10 min cold (base-image pulls + pip wheels).
4. `astrala/store.py write_json`: create the temp file with mode 0600 (`os.open(tmp, O_WRONLY|O_CREAT|O_TRUNC, 0o600)`)
   so `config.json` (provider API keys) stays private regardless of umask.
5. Logging: emit the `auth` logger at INFO in text mode too (sign-in refusals with the client address), or document it.
6. `config.py`: print the ConfigError message without a traceback at start-up.
7. Docker build cache from these runs (~1.3 GB, `docker buildx du`) was left in place; `docker builder prune` removes it
   (not run, since it would also clear any cache that is not mine).
