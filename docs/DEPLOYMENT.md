# Deploying Astrala

This guide takes Astrala from "on my Mac" to "for a team" and says plainly where the limits are.
Astrala is one native program, `astrala-server` (C++), plus `astrala-engine`, the bundled model engines
(llama.cpp, whisper.cpp, stable-diffusion.cpp, acestep.cpp in one program, run as sandboxed child processes).
Every setting named here is read by the C++ configuration loader (`cpp/src/app/config.cpp`); the annotated
reference is `astrala.example.toml`. Ready-made files live in `deploy/`.

| File | What it is |
|---|---|
| `deploy/astrala.server.example.toml` | Realistic server-mode config: reverse proxy, Entra ID + Google + local accounts, limits |
| `deploy/Caddyfile` | Caddy in front: automatic HTTPS, streaming-friendly |
| `deploy/nginx.conf` | nginx in front: TLS, redirect, streaming paths, sticky upstream |
| `deploy/com.astrala.server.plist` | launchd user agent (macOS) |
| `deploy/astrala.service` | systemd unit for a future Linux build, hardened |
| `deploy/macos/build_app.sh` | Builds `Astrala.app` and the `.dmg` (C++ server, helpers, `astrala-engine`, menu bar app) |
| `deploy/make-dev-cert.sh` | Self-signed certificate for testing built-in TLS |

Contents: [a. Local or server mode](#a-local-or-server-mode) ·
[b. First server-mode start on a Mac](#b-first-server-mode-start-on-a-mac-on-the-lan) ·
[c. Behind a reverse proxy](#c-behind-a-reverse-proxy) ·
[d. Linux, containers](#d-linux-containers-and-external-inference) ·
[e. Sign-in providers](#e-sign-in-providers) ·
[f. Roles and tools](#f-roles-and-tools) ·
[g. Quotas, rate limits, queue](#g-quotas-rate-limits-and-the-queue) ·
[h. Scaling, honestly](#h-scaling-honestly) ·
[i. Operations](#i-operations-health-logs-shutdown-backups-upgrades) ·
[j. Security checklist](#j-security-checklist)

---

## a. Local or server mode

The configuration file is found in this order: `--config PATH`, then `$ASTRALA_CONFIG`, then
`astrala.toml` in the program folder (`--root`, the checkout in development), then built-in defaults. Environment variables override the
file: `ASTRALA_MODE`, `ASTRALA_HOST`, `ASTRALA_PORT`, `ASTRALA_PUBLIC_URL`, `ASTRALA_DATABASE_URL`,
`ASTRALA_TLS_CERT`, `ASTRALA_TLS_KEY`. Where data lives is not in the file: `ASTRALA_DATA` (data
folder, default `~/Library/Application Support/Astrala`; downloaded models are kept inside it, in
`models/`) and `ASTRALA_MODELS` (embedding models, default `<data folder>/models`).

| | `mode = "local"` (default) | `mode = "server"` |
|---|---|---|
| Who | You, on this computer | A team, over the LAN or the internet |
| Listens on | Loopback only (a non-loopback `server.host` is refused) | Whatever you choose |
| Sign-in | None: one implicit owner account with every right | Required: local accounts and/or single sign-on |
| Roles | — | `admin` > `builder` > `user` |
| Host tools (shell, files, code) | Yes (it is your machine) | Admins only, by default |
| HTTPS | Not needed | Built-in TLS or a TLS reverse proxy |

Choose **local** if you are the only person using this computer's models. Choose **server** as
soon as anyone else connects, even one colleague on the same Wi-Fi: local mode has no accounts,
and anyone who reaches it can run tools on your machine.

Unknown keys in the file are reported at start-up (`config: Unknown setting … ignored.`);
invalid values stop the server with a clear message.

## b. First server-mode start on a Mac on the LAN

Goal: colleagues open `https://astrala.lan:8443` (or the Mac's IP) and sign in. Built-in TLS, no
proxy.

1. **A certificate.** For a real deployment use a certificate from a CA your colleagues' browsers
   trust (your company CA, or a proxy with Let's Encrypt as in section c). To try things out, make a
   self-signed one **outside the repository**:

   ```sh
   deploy/make-dev-cert.sh ~/astrala-tls astrala.lan 192.168.1.20
   ```

   It writes `~/astrala-tls/cert.pem` and `key.pem` (mode 600), valid 30 days for `localhost`,
   `127.0.0.1`, `::1` and the names you list.

2. **A config** (e.g. `~/.config/astrala/astrala.toml`):

   ```toml
   mode = "server"

   [server]
   host = "0.0.0.0"
   port = 8443
   public_url = "https://astrala.lan:8443"
   tls_cert = "/Users/you/astrala-tls/cert.pem"
   tls_key = "/Users/you/astrala-tls/key.pem"

   [auth]
   registration = "invite"
   ```

   `public_url` is the address people type. Requests whose `Host` is not that host, the bind host
   or loopback are refused (DNS-rebinding protection). Both `tls_cert` and `tls_key` must be set,
   and the files must exist, or the server will not start.

3. **The first administrator.** The password comes from `ASTRALA_ADMIN_PASSWORD`, or is asked for
   on the terminal (never echoed or logged):

   ```sh
   /Applications/Astrala.app/Contents/MacOS/astrala-server --config ~/.config/astrala/astrala.toml --create-admin you@example.com
   ```

   The first administrator takes over the implicit local-mode owner, so chats and agents you made
   in local mode stay yours. Running it again for another address creates (or promotes and resets)
   that admin. Alternatively list addresses in `auth.admin_emails`: they become admins when they
   sign in through a provider that verifies email addresses.

4. **Start:**

   ```sh
   /Applications/Astrala.app/Contents/MacOS/astrala-server --config ~/.config/astrala/astrala.toml
   ```

   The banner shows `server mode · https://0.0.0.0:8443 (public: https://astrala.lan:8443)`. Models
   load on demand per conversation in server mode (`--model` still preloads one).

5. **What the browser shows.** With the self-signed certificate: a warning ("Your connection is
   not private" / "This Connection Is Not Private"). That is expected for a test certificate:
   continue past it on your own machine only, or install `cert.pem` as trusted. Then the sign-in
   page with your app name and, if configured, "Continue with Microsoft / Google / …" buttons.
   Cookies are `Secure` and `__Host-` prefixed over HTTPS, and every response carries
   `Strict-Transport-Security`. After signing in as admin, invite people from Admin → Users.
   Built-in HTTPS accepts TLS 1.2 and 1.3 only (forward-secret AEAD suites). Set
   `http_redirect_port` (for example `80`, or `8080`) to open a plain-HTTP port that answers every
   request with a redirect to the HTTPS address and serves nothing else.

6. **Keep it running:** `deploy/com.astrala.server.plist` is a launchd user agent (install commands
   in its header). It runs as you, not root; the engines need your GPU (Metal) session anyway.

Without `public_url` the server still starts (with a warning) but cannot build invitation links or
single-sign-on redirects and accepts only IP-address Host headers.

## c. Behind a reverse proxy

For anything internet-facing, let Caddy or nginx terminate HTTPS and keep Astrala on loopback:

```toml
mode = "server"
[server]
host = "127.0.0.1"
port = 8080
public_url = "https://ai.example.com"
trusted_proxies = ["127.0.0.1", "::1"]
```

**Caddy** (`deploy/Caddyfile`) gets and renews certificates by itself:

```sh
ASTRALA_DOMAIN=ai.example.com ASTRALA_UPSTREAM=127.0.0.1:8080 caddy run --config deploy/Caddyfile
```

**nginx** (`deploy/nginx.conf`, goes into the `http {}` context) needs certificates from e.g.
certbot. It redirects HTTP to HTTPS, sets `client_max_body_size` (keep it equal to
`server.max_body_mb`), and turns off buffering with a one-hour read timeout for the streaming
paths: `/api/chat` and `/api/compact` (Server-Sent Events), `/api/pub/` (published agents) and
`/v1/` (OpenAI-compatible API). Without that, answers arrive in one lump at the end, or are cut off
after nginx's default 60 s.

Both files leave security headers (CSP, HSTS, frame options) to Astrala, which sets them itself.

**HTTPS only.** Server mode refuses to start on a network address without TLS (`tls_cert`/`tls_key`)
or a trusted TLS proxy (`trusted_proxies`). Behind a proxy, a browser request that the proxy reports as
plain HTTP (`X-Forwarded-Proto: http`) is never served: page loads are redirected (308) to the HTTPS
address and everything else is refused with 403, before any cookie is read or set.
`allow_insecure_http = true` turns both rules off and is meant for an isolated test network only.

**Sessions are short.** A person is signed out after 30 minutes without activity
(`auth.session_idle_minutes`) and 12 hours after signing in whatever the activity
(`auth.session_absolute_hours`). The page's own background requests do not count as activity, so a tab
left open on an unattended machine is signed out; the page shows a notice two minutes before. An agent
answering in the open tab does count (`auth.session_active_while_running = false` makes it strict).
Work that runs on the server (background runs, schedules, triggers, generation jobs) continues after
sign-out and is there on the next sign-in. Raise the two numbers if your users find them too short;
lower them for shared or kiosk machines.

**Why forwarded headers are trusted only from listed proxies.** Behind a proxy, Astrala sees every
connection coming from the proxy. The real client address (for login rate limiting, lockouts and
audit logs) and the original scheme/host (for `Secure` cookies and the CSRF origin check) arrive in
`X-Forwarded-For`, `X-Forwarded-Proto` and `X-Forwarded-Host`. Anyone can put anything in those
headers, so Astrala believes them only when the directly connected peer is in
`server.trusted_proxies` (IP addresses or CIDR ranges). From `X-Forwarded-For` it takes the
right-most address that is not itself a trusted proxy, so a client cannot hide behind a forged
left-hand entry. If you list a proxy that is not really in front of Astrala, or a range that
includes ordinary clients, those clients can spoof their address and bypass the per-address lockout.
List exactly the proxy's address. Only this logic reads forwarded headers.

## d. Linux, containers and external inference

Astrala is a native macOS program (C++, Apple Silicon, macOS system libraries; see the build in the
README). There is no Linux build and no container image at present: the former Docker files belonged
to the Python version and were removed with it.

What does work across machines today:

- **External inference.** The Mac running Astrala can use OpenAI-compatible servers elsewhere (vLLM,
  llama.cpp `llama-server`, Ollama, LM Studio, TGI, …), configured either in the config as
  `[[backends]]` (one model name, several replica URLs, load-balanced with failover; the API key is
  named by `api_key_env`; the model appears as `pool::<model>`), or at run time in **Admin → Models →
  Providers**.
- **A Linux front end.** Caddy or nginx on another host can terminate HTTPS in front of the Mac
  (section c; set `trusted_proxies` to that host's address).

`deploy/astrala.service` is a hardened systemd unit for a future Linux build of `astrala-server`
(dedicated `astrala` user, programs in `/opt/astrala` read-only, data in `/var/lib/astrala`, secrets in
`/etc/astrala/secrets.env`, `ProtectSystem=strict` with only the data and workspace folders writable).
Its header says plainly that it cannot be used until such a build exists.
`deploy/com.astrala.server.plist` (launchd) passes `plutil -lint`.

## e. Sign-in providers

Server mode supports email + password accounts (`auth.local_accounts`, with optional TOTP second
factor) and any number of single-sign-on providers, one `[[auth.oidc]]` block each. Every provider
needs `server.public_url`, and you register this **redirect URI** with the provider:

```
{public_url}/auth/oidc/{id}/callback        e.g. https://ai.example.com/auth/oidc/entra/callback
```

Secrets never go in the config file: name an environment variable (`client_secret_env`) or a file
(`client_secret_file`). A provider with neither is a public client (PKCE only). Accounts are linked
by (provider, subject) first, then by **verified** email address. `auto_provision = true` creates
the account on first sign-in with `default_role`; `false` requires an admin to create or invite the
address first. `allowed_domains` (per provider) and `auth.allowed_email_domains` (global) restrict
who may sign in. With `role_map`, the provider is authoritative for roles: the role is re-evaluated
at every sign-in (highest match wins, otherwise `default_role`).

### Microsoft Entra ID (preset `entra`), step by step

*Documentation only: this walkthrough has not been tested against a real Entra tenant (the sign-in
code is tested against a mock OpenID provider). Portal menu names change; the values to copy do not.*

1. **Register the app.** In the [Microsoft Entra admin center](https://entra.microsoft.com):
   *Identity → Applications → App registrations → New registration* (in the Azure portal:
   *Microsoft Entra ID → App registrations → New registration*).
   - **Name:** `Astrala`.
   - **Supported account types:**
     - *Accounts in this organizational directory only (single tenant)* — the usual choice.
     - *Accounts in any organizational directory (multitenant)* — several organisations.
     - *… and personal Microsoft accounts* — also outlook.com etc.
   - **Redirect URI:** platform **Web** (not "Single-page application"), value
     `https://<host>/auth/oidc/entra/callback`, e.g. `https://ai.example.com/auth/oidc/entra/callback`.
     The `entra` part is the `id` of your `[[auth.oidc]]` block.
   - *Register*.

2. **Copy the IDs** from the app's *Overview*: **Application (client) ID** → `client_id`;
   **Directory (tenant) ID** → `tenant` (single tenant).

3. **Create a client secret:** *Certificates & secrets → Client secrets → New client secret*,
   pick an expiry (put a reminder in your calendar), *Add*, and copy the **Value** immediately (it is
   shown once; the "Secret ID" is not the secret). Supply it as either
   - an environment variable: `ASTRALA_ENTRA_SECRET=…` (launchd `EnvironmentVariables`, systemd `EnvironmentFile`)
     and `client_secret_env = "ASTRALA_ENTRA_SECRET"`, or
   - a file readable only by the server account (`chmod 600`) and
     `client_secret_file = "/etc/astrala/entra-secret"`.

4. **Scopes / permissions:** Astrala requests `openid profile email` (the preset's default; you do
   not need to set `scopes`). Under *API permissions* the default *Microsoft Graph → User.Read* is
   enough; make sure `openid`, `profile` and `email` are allowed (add them as delegated Microsoft
   Graph permissions if your tenant requires explicit grants).

5. **Optional: roles from groups.** *Token configuration → Add groups claim* → *Security groups*
   (or *Groups assigned to the application*, recommended in large directories — users in more than
   ~200 groups otherwise get no groups claim). The ID token then carries group **object IDs** in
   `groups`. Alternatively define *App roles* (e.g. value `Astrala.Builder`) and assign users or
   groups to them under *Enterprise applications → Astrala → Users and groups*; app roles arrive in
   `roles`, which Astrala reads in addition to `group_claim`.

   ```toml
   group_claim = "groups"
   role_map = { "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee" = "admin", "Astrala.Builder" = "builder" }
   ```

6. **Admin consent:** *API permissions → Grant admin consent for <organisation>*, so users are not
   asked individually (or blocked, if user consent is disabled in your tenant). To limit sign-in to
   assigned people: *Enterprise applications → Astrala → Properties → Assignment required? → Yes*.

7. **Config:**

   ```toml
   [[auth.oidc]]
   id = "entra"
   preset = "entra"
   name = "Microsoft"
   client_id = "00000000-0000-0000-0000-000000000000"
   client_secret_env = "ASTRALA_ENTRA_SECRET"
   tenant = "11111111-2222-3333-4444-555555555555"   # single tenant: tenant id or primary domain
   trust_email = true                                 # work accounts: the directory owns the address
   ```

   **Multi-tenant:** `tenant = "organizations"` (work/school accounts) or `"common"` (also personal
   accounts) **and** `allowed_tenants = ["<tenant id>", …]` listing the tenant IDs you accept. The
   server refuses to start with a multi-tenant `tenant` and no `allowed_tenants`; `["*"]` accepts
   every Microsoft tenant explicitly (then only owner-verified email domains, claim `xms_edov`, are
   believed for linking by email).

### Shorter recipes

Callback for each: `{public_url}/auth/oidc/<id>/callback`. Use the `id` you choose; when `id` is a
preset name the `preset` line can be omitted.

- **Google** (`google`): Google Cloud console → *APIs & Services → OAuth consent screen* (Internal
  for Workspace), then *Credentials → Create credentials → OAuth client ID → Web application*,
  authorised redirect URI = callback. `client_id` = `….apps.googleusercontent.com`,
  `client_secret_env`. `allowed_domains = ["example.com"]` is also checked against Google's hosted
  domain (`hd`) claim.
- **GitHub** (`github`, OAuth2): *Settings → Developer settings → OAuth Apps → New OAuth App* (or a
  GitHub App), *Authorization callback URL* = callback. Scopes `read:user user:email`; Astrala uses
  the **verified primary** email. No groups.
- **GitLab** (`gitlab`): *User/Group settings → Applications*, redirect URI = callback, scopes
  `openid profile email`. Self-hosted: `issuer = "https://gitlab.example.com"`. Groups arrive in
  `groups_direct`.
- **Okta** (`okta`): *Applications → Create App Integration → OIDC → Web Application*, sign-in
  redirect URI = callback. `issuer = "https://<org>.okta.com/oauth2/default"` (required). Add a
  groups claim in the authorisation server for `group_claim`/`role_map`.
- **Auth0** (`auth0`): *Applications → Create Application → Regular Web Application*, *Allowed
  Callback URLs* = callback. `issuer = "https://<tenant>.<region>.auth0.com/"` (required).
- **Keycloak** (`keycloak`): realm → *Clients → Create client*, OpenID Connect, *Client
  authentication* on, *Valid redirect URIs* = callback. `issuer =
  "https://sso.example.com/realms/<realm>"` (required); realm roles via
  `group_claim = "realm_access.roles"`.
- **AWS Cognito** (`cognito`): user pool → *App integration → App client* (confidential, with
  secret), allowed callback URL = callback, scopes `openid email profile`.
  `issuer = "https://cognito-idp.<region>.amazonaws.com/<pool id>"` (required); groups in
  `cognito:groups` (read automatically).
- **Apple** (`apple`): Apple Developer → *Identifiers → Services IDs*, enable *Sign in with Apple*,
  domain + return URL = callback; create a *Key* with Sign in with Apple. `client_id` = the Services
  ID. Apple's **client secret is a JWT** you sign yourself (ES256 with the `.p8` key, valid at most
  6 months): generate it, store it in a file and use `client_secret_file` (required for this
  preset); renew it before it expires. Apple posts the result back (`form_post`), so `public_url`
  must be `https://`.
- **Discord** (`discord`, OAuth2): Developer Portal → *Applications → OAuth2*, add the callback as
  redirect. Scopes `identify email`; only verified Discord emails are accepted.
- **Slack** (`slack`): api.slack.com → *Your Apps → OAuth & Permissions*, redirect URL = callback,
  *Sign in with Slack* (OpenID Connect) scopes `openid email profile`.
- **Any OIDC issuer** (`generic`): set `issuer` to a URL that serves
  `/.well-known/openid-configuration`, or give `auth_url`, `token_url` and `jwks_uri` /
  `userinfo_url` by hand. `trust_email = true` for corporate IdPs that hold only work mail but send
  no `email_verified` claim.

  ```toml
  [[auth.oidc]]
  id = "sso"
  preset = "generic"
  name = "Company SSO"
  issuer = "https://idp.example.com"
  client_id = "…"
  client_secret_env = "ASTRALA_SSO_SECRET"
  ```

To turn a provider off without deleting it: `enabled = false`. To allow single sign-on only:
`auth.local_accounts = false` (the server refuses that combination when no provider is enabled).

## f. Roles and tools

| Role | Can |
|---|---|
| `user` | Chat with the models and agents they may see; own chats, settings, personal API keys, exports; tools from `[tools] user` |
| `builder` | Everything a user can, plus create, edit and publish agents and knowledge bases; tools from `[tools] builder`; custom code tools only if `builders_can_author_code = true` |
| `admin` | Everything: users and invitations, models and providers, downloads, global settings, MCP servers, all tools (`[tools] admin = ["*"]`) |

Routes not explicitly classified are admin-only (fail closed). `allow_auto_mode` lists the roles
that may run tools without per-call approval; `allow_mcp` the roles that may attach MCP servers.

**Why host tools are admin-only.** `read_file`, `write_file`, `edit_file`, `list_directory`,
`glob`, `grep` and `run_command` act on the **server machine** with the server's operating-system
rights: they can read the database and secrets, change code, or start processes. Giving them to a
role is equivalent to giving that role a shell on the server. The defaults give users and builders
only `web_search`, `web_fetch` (with a server-side-request-forgery guard for non-admins),
`knowledge` and `todo_write`. If you widen this, run the server as a dedicated low-privilege
account (systemd unit, container) and keep `allow_auto_mode` to admins.

## g. Quotas, rate limits and the queue

`[scheduler]`:

- `requests_per_minute` (default 30) and `tokens_per_day` (default 0 = unlimited) per user;
  admins can override both for individual users in Admin. Counters are kept in the database, so they
  hold across restarts and across several instances.
- `per_user_concurrent` (default 1): simultaneous generations per person; more wait in the queue. In server mode it
  also limits how many subagents of one chat run at the same time: raise it for parallel subagents.
- `max_concurrent_per_model` (default 1): simultaneous generations per managed local model (a
  llama.cpp preset's `parallel` setting overrides it).
- `queue_max` (default 64): waiting requests before new ones are refused with "The server is busy".
  Users see their queue position while waiting.
- `memory_budget_gb` (default 0 = automatic): how much memory managed local models may use
  together; with 0 one managed model is in memory at a time.

Login protection lives in `[auth]`: `login_max_attempts` within `login_window_minutes`, then
`lockout_minutes`.

## h. Scaling, honestly

- **One Mac, one local model** serves **a handful of concurrent users**. Generation is the
  bottleneck: a model is loaded one at a time unless `memory_budget_gb` allows more, and llama.cpp
  `parallel` slots split one context and the GPU between requests: four slots mean four answers,
  each slower, each with a quarter of the context. Everyone else queues.
- **Real scale** means separating the tiers: GPU inference servers (vLLM, llama.cpp server, TGI, …)
  behind OpenAI-compatible endpoints (`[[backends]]` with several replica URLs, or providers), and
  **several Astrala instances** behind a proxy with
  - **sticky sessions** hashed on the session cookie (`deploy/nginx.conf` shows how; the cookie is
    `__Host-astrala_session` over HTTPS), because running tool approvals and in-flight streams live
    in the instance that serves them;
  - **one shared data volume** (same `ASTRALA_DATA`) and the same config on every instance:
    accounts, sessions, chats, rate-limit counters and other shared state are in the database;
  - **managed local models used from one instance only** (they are processes of that instance).
- SQLite (WAL) is fine for a team on one host. It is not a database for many app servers on
  network storage.
- **"Thousands to millions" of users** needs that external inference capacity **and PostgreSQL**.
  `database.url = "postgresql://…"` is accepted by the config as a documented seam, but the
  **PostgreSQL backend is not implemented yet**: the server keeps using SQLite in the data folder
  whatever you put there. Plan for SQLite today.

## i. Operations: health, logs, shutdown, backups, upgrades

- **Health:** `GET /healthz` = liveness (process answers; no sign-in, no database). `GET /readyz` =
  readiness (database answers and start-up finished; 503 otherwise). Use `/healthz` for restarts
  and `/readyz` for load-balancer membership.
- **Logs:** to stdout/stderr. `server.log_format = "json"` emits one JSON object per line (access
  and error logs included) for a log collector. launchd writes to the paths in the plist,
  systemd to the journal (`journalctl -u astrala`). Control characters in logged values (for example
  in a request path) are escaped, so one record is always one line. Secrets,
  passwords and tokens are not logged.
- **Graceful shutdown:** on SIGTERM the server stops accepting connections and gives in-flight
  requests up to **20 s**; give your supervisor a little more (`TimeoutStopSec=30`,
  `ExitTimeOut` 30). Long streams still running after that are cut.
- **Backups:** everything is in the data folder (`ASTRALA_DATA`): `astrala.db` (SQLite with
  `-wal`/`-shm` files), `config.json`, uploads, agents, knowledge-base files, icons, LoRA adapters,
  `models.ini`. Take a consistent database copy while running with SQLite's online backup, e.g.

  ```sh
  sqlite3 "$ASTRALA_DATA/astrala.db" ".backup '/backups/astrala-$(date +%F).db'"
  ```

  and copy the rest of the folder (rsync, snapshots). Or stop the server and copy the folder. Keep
  the config file and your secret files with the backup (separately protected).
  When a data folder from Orrery 2.x is first opened, Astrala writes an automatic **pre-migration
  backup** to `data/backups/orrery-2-<timestamp>.tgz` before changing anything; keep it until you
  are sure the migration went well.
- **Upgrades:** back up, replace `Astrala.app` (or rebuild from the checkout with
  `deploy/macos/build_app.sh`), restart. The engines come with the app.
  Database schema changes are applied automatically at start-up (additive only, recorded in
  SQLite's `user_version`). Check `/readyz` and the start-up
  log for `config:` warnings (renamed or unknown settings). With several instances, upgrade them
  all together.

## j. Security checklist

- [ ] `mode = "server"` for anything beyond your own computer; never expose local mode.
- [ ] TLS everywhere: built-in (`tls_cert`/`tls_key`) or a proxy; `public_url` is `https://`;
      cookies then get `Secure` and the `__Host-` prefix, and HSTS is sent.
- [ ] Astrala listens on loopback (or a private network) behind the proxy;
      `trusted_proxies` lists **exactly** the proxy's address.
- [ ] Few administrators: one or two named people (`--create-admin`, `admin_emails`); review
      Admin → Users regularly; disable accounts of people who leave (or rely on SSO + `role_map`).
- [ ] `registration = "invite"` or `"closed"`; `"open"` only with `allowed_email_domains`.
- [ ] TOTP on for local accounts (`auth.totp = true`), `password_min_length` ≥ 12.
- [ ] Secrets only via `client_secret_env` / `client_secret_file`, files `chmod 600`, never in the
      config, the plist or the repository. **Rotate** client secrets before they expire (Entra:
      expiry chosen at creation; Apple: JWT at most 6 months), and endpoint/API keys when people
      leave; restart after rotating.
- [ ] Published agents: restrict each one to the website origins that embed it (its allowed
      origins), give it only the tools it needs, and revoke web keys you no longer use.
- [ ] Least privilege for tools: host tools stay admin-only; `allow_auto_mode` and `allow_mcp`
      stay `["admin"]`; `builders_can_author_code = false` unless you trust every builder with code
      execution on the server.
- [ ] Run as a dedicated unprivileged account (launchd user agent or a dedicated macOS user), never as root.
- [ ] Backups of the data folder are taken, encrypted and test-restored.
- [ ] Start-up log has no `config:` warnings you do not understand.

### Internet-facing deployment: hardening checklist

In addition to the list above, before the server is reachable from the internet:

- [ ] **Only the proxy is public.** Ports 80/443 on the proxy; the app port is published on
      `127.0.0.1` only or not at all; the inference servers and Ollama have no
      public port. Check from outside: `nmap -Pn -p- <public address>` shows 80 and 443 only.
- [ ] **Real certificate**, renewed automatically (Caddy does it; certbot timer for nginx). Test with
      `curl -sI https://<host>/healthz`: `HTTP/2 200` and `strict-transport-security`.
- [ ] **`trusted_proxies` = exactly the proxy** (never a `/8` or `0.0.0.0/0` —
      the self-check refuses those). Never set `allow_insecure_http` on an internet-facing server.
- [ ] **`public_url`** is the https address people type; the Host-header check then refuses other names.
- [ ] **Program files read-only:** run `astrala-server` from the installed `Astrala.app` (signed, read-only
      bundle); only the data folder and the workspace are writable by the server account.
- [ ] **Secrets** only in `client_secret_file` files (mode 600, not in git) or a secrets manager.
- [ ] **Sign-in:** SSO with `role_map` or invitations only; `registration` not `"open"`; TOTP for every
      local admin account; `password_min_length` ≥ 12; keep the lockout defaults.
- [ ] **Body and rate limits:** proxy body limit = `server.max_body_mb`; `requests_per_minute` and
      `tokens_per_day` set per user; `queue_max` sized for your inference capacity.
- [ ] **Published agents:** every web key lists its allowed origins (no `"*"`); tools off unless needed.
- [ ] **Outbound traffic:** the app needs only your inference endpoints, the sign-in providers and
      (if used) web search. Restrict egress at the firewall where you can.
- [ ] **Patching:** install Astrala updates (Settings → Updates checks the signed update feed) and keep
      macOS and Caddy/nginx current. The engines are pinned in `engines/MANIFEST.md` and updated with the app.
- [ ] **Backups** of the data folder (section i), encrypted, off the host, restore tested.
- [ ] **Monitoring:** alert on `/readyz` failing and on repeated `sign-in refused` log lines;
      ship the JSON logs somewhere you keep for an agreed time.
- [ ] **Admin → Security** shows no critical finding and no warning you have not decided to accept.


## Startup security check (phase 3)

At start the server tightens the data folder (0700, `config.json` and the database 0600), prints its security
findings and **refuses to start** in server mode when it would listen on a network address without TLS
(`server.tls_cert`/`tls_key`) and without a reverse proxy in `server.trusted_proxies`, when `trusted_proxies` trusts
(almost) every address, or when `auth.cookie_secure = false` on a network address. For an isolated test network only:
`allow_insecure_http = true` in `[server]` accepts plain http. The same list is in Admin → Security. Request bodies
are limited to `server.max_body_mb` (1 MB for requests without any credential). Personal API keys work on `/v1` and
`/ollama` only. See `docs/SECURITY.md` for the operator checklist.

