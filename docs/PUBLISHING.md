# Publishing agents

A Studio agent can be published so that other programs, a hosted web page or a chat widget on another
website can talk to it, without anyone signing in to Astrala. Code: `cpp/src/feat_publish/` (state, keys,
public API, pages, icon uploads), `static/js/pages/publish.js` (the Publish tab),
`static/js/pub-chat.js` + `resources/templates/agent_page.html` / `embed.html` (hosted page and widget frame),
`static/widget.js` (the embeddable launcher).

## How it works

- **Draft and versions.** You edit an agent as a draft. *Publish* freezes the saved draft as a new numbered
  version and makes it live. Callers always get the live version, never the draft. The Publish tab shows
  "the draft differs from the published version" until you publish again. Up to 50 versions are kept; any
  of them can be made live again (rollback) without touching the draft.
- **Unpublish** stops everything at once (API, hosted page, widget answer 404); keys and versions are kept.
- **Address (slug).** 3–48 characters, lowercase letters, digits and single hyphens; some words are
  reserved (`api`, `embed`, `static`, `v1`, …). It is the hosted page's URL (`/a/<slug>`) and the model name on
  the OpenAI-compatible API. The first publish picks a free one from the agent's name.
- **Owner.** Conversations through a published agent are stored as sessions of the agent's owner, marked
  with the key and the end user. They do not appear among the owner's own chats; the Publish tab lists
  them and shows numbers (conversations, messages, visitors, helpful / not helpful, errors) for 28 days.
- **Roles.** In server mode the Publish tab and `/api/publish/*` need the *builder* role and an agent the
  caller may edit (anything else is 404).

## Keys

| Kind | Secret | Used by | Where it works |
|---|---|---|---|
| `api` | `wk_<id>_<secret>`, shown **once** (create / rotate) | your server, scripts, the OpenAI SDK | anywhere without an `Origin` header; from a browser only on its *allowed origins* |
| `widget` | none (the id is public) | `static/widget.js` → the `/embed/<slug>?key=<id>` frame | only inside a frame on its allowed origins (`frame-ancestors`) |
| `page` | none | the hosted page `/a/<slug>` | only on this server's own page (`frame-ancestors 'none'`) |

- Secrets are stored as SHA-256 hashes; the builder sees a prefix (`wk_<id>_<4 chars>…`), never the secret.
- **Rotate** gives a new secret under the same key id (embed codes and statistics keep working). The old
  secret and every browser session issued under the key stop working at once. **Revoke** deletes the key.
- **Allowed origins**: exact `scheme://host[:port]` values, up to 20; `*` only if you write it. Requests with
  no `Origin` (servers, curl) are not affected. CORS preflights are answered for an origin that some enabled
  key lists; the real request is then checked against its own key.
- **Limits per key**: requests per minute (default 60), requests per UTC day (default 5000; 0 = no cap),
  prompt + output tokens per UTC day (default 0 = no cap), optional expiry. Over the limit: `429` with
  `Retry-After`; `code: "quota_exceeded"` for daily quotas. Browser visitors additionally share at most 20
  requests per minute per address. 20 failed key attempts from one address within 5 minutes block it for a while.
- **Hosted page and widget sessions.** The page carries a signed bootstrap token (12 h) for its page or
  widget key. The page's script exchanges it, same-origin only (`POST /api/pub/session`), for a session token
  (`ws_…`, 12 h) bound to one random anonymous end user. All the key's limits and quotas apply to those
  sessions; no account session is ever consulted. Turning the hosted page on in the Publish tab creates the
  page key; turning it off deletes it.

## Public API

All requests carry `Authorization: Bearer <key>` (or `X-Astrala-Key`). Body limit 256 KB, message limit
16,000 characters, 200 turns per conversation.

### `POST /api/pub/chat`

```json
{"message": "Hello", "conversation_id": "c_… (optional)", "user": "customer-42 (optional)", "metadata": {}, "stream": true}
```

- `stream: true` (default): server-sent events `start {conversation_id}`, `text {text}`, `sources {sources}`
  (if the agent shows sources), `activity {name}`, `error {message}`, `done {conversation_id, message_id, usage}`.
- `stream: false`: `{"conversation_id", "message_id", "reply", "sources", "usage"}`.
- The conversation is stored on the server. Send `conversation_id` back to continue it. A conversation belongs
  to the key **and** the `user` that started it; anyone else gets 404.

```sh
curl -N https://astrala.example.com/api/pub/chat \
  -H 'Authorization: Bearer wk_…' -H 'Content-Type: application/json' \
  -d '{"message": "Hello", "stream": false, "user": "customer-42"}'
```

```js
const res = await fetch('https://astrala.example.com/api/pub/chat', {
  method: 'POST',
  headers: { Authorization: 'Bearer wk_…', 'Content-Type': 'application/json' },
  body: JSON.stringify({ message: 'Hello', stream: false }),
});
const { reply, conversation_id } = await res.json();
```

### Other routes

- `GET /api/pub/conversations/<id>?user=…`: the transcript as the end user may see it (no tool calls, no paths).
- `POST /api/pub/feedback` `{"conversation_id", "message_id", "rating": "up"|"down", "comment"?, "user"?}`.
- `GET /api/pub/agent`: name, description, greeting, starters, icon, accent.

### OpenAI-compatible

`POST /v1/chat/completions` and `GET /v1/models` accept a web key; the agent is the only model (its slug).

```python
# any OpenAI client works; this is the official Python one
from openai import OpenAI
client = OpenAI(base_url="https://astrala.example.com/v1", api_key="wk_…")
r = client.chat.completions.create(model="my-agent", messages=[{"role": "user", "content": "Hello"}])
print(r.choices[0].message.content)
```

Only `user` and `assistant` messages count: a `system` message cannot change the agent's instructions.
Without `X-Conversation-Id` the request's own history is used and nothing carries over; with
`X-Conversation-Id: <id>` (or `new`) the server keeps the state and only the last user message is read.

## Hosted page and widget

- **Hosted page**: turn it on in the Publish tab, then share `https://<server>/a/<slug>`. It shows the agent's
  name, icon, greeting and starters, streams replies and has helpful / not helpful buttons. It works on phones.
- **Widget**: create a *widget key* and list the websites that may show it, then paste:

```html
<script src="https://astrala.example.com/static/widget.js" data-agent="my-agent" data-key="0123456789ab" async></script>
```

Optional attributes: `data-label`, `data-color="#2f6fd6"`, `data-position="left"`, `data-open="true"`.
The script adds a launcher button and opens an iframe with `/embed/<slug>?key=<id>`; the frame is only
displayed on the key's allowed origins. It sets styles through the DOM, so a strict CSP on your site only
needs to allow the script and the frame (`script-src` and `frame-src https://astrala.example.com`).

## Security notes

- A key grants its own agent's public surface and nothing else: it is not an account credential and is
  refused by every other route.
- A published agent gets only the safe tools (`web_search`, `web_fetch` with SSRF guard, `todo_write`,
  `knowledge_search`) that its snapshot lists. Host tools (files, shell), MCP tools and custom tools run only
  if an **administrator** enabled them for that agent (`PUT /api/publish/<id>/host-tools`); a builder cannot.
  Nobody is there to approve a tool call, so anything not enabled is refused.
- End users never see error details, tool calls, server paths or the agent's instructions; the builder sees
  them in the session.
- The widget key id and the hosted page's bootstrap token are public by design. Allowed origins stop other
  sites from *framing* the chat; they cannot stop a determined script from calling the agent the way a visitor
  would. The per-key and per-visitor limits and the daily quotas are what bound that use — set them.
- Icons: PNG / JPEG / WebP are decoded and re-encoded (metadata and trailing data are dropped); SVG goes
  through an allow-list sanitiser (no script, handlers, links, `foreignObject`, external or `data:` references)
  and is served with `Content-Security-Policy: default-src 'none'; sandbox`.
- Hosted page and frame are server-rendered with a per-response CSP nonce; no inline script; the page's
  configuration is in an escaped `data-` attribute.
