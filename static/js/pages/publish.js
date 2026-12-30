// The Publish tab of the Agent Studio (lazy-loaded by pages/agents.js): publish / unpublish, versions and
// rollback, address, hosted page, web keys, snippets, icon and the published agent's numbers.
// Everything goes through /api/publish/<agent id>/… (builder role; the server checks the agent is editable).
// Status, address and Publish come first. Simple mode folds the rest under "More options", but always shows existing
// keys: what is public, who can reach it and a draft that differs are never hidden.

import { h, icon, api, on, put, num, ago, dateTime, copyText, loadCss } from '../core.js';
import { toast, toastError, dialog, confirmDialog, field, segmented, emptyState } from '../ui.js';
import { isAdvanced } from '../mode.js';

let A = null, opts = {}, box = null, st = null, snippetTab = 'curl';
let slugDraft = null;      // an address typed but not saved yet: a redraw, or a look at another tab, keeps it
let moreOpen = false, busy = 0, asked = 0;

/** Render the tab into `container`. opts: { isDirty(): bool, save(quiet): Promise<bool> } for the unsaved draft, and
 *  optionally stored(patch) (a field of the agent this tab has stored itself) and onState(state) (what is published now). */
export function render(container, agent, options = {}) {
  loadCss('/static/css/publish.css');
  if (!A || A.id !== agent.id) { slugDraft = null; moreOpen = false; }
  A = agent; opts = options; box = container; st = null;
  box.textContent = '';
  put(box, h('p.body-m.muted', 'Loading…'));
  load();
}

const base = () => `/api/publish/${encodeURIComponent(A.id)}`;

async function load() {
  const mine = ++asked;
  let r;
  try { r = await api(base()); } catch (e) { if (mine !== asked) return; box.textContent = ''; put(box, emptyState('error', 'Could not load publishing', e.message)); return; }
  if (mine !== asked) return;      // something newer has been asked or stored meanwhile
  st = r; draw();
}
const onScreen = () => !!(box && st && box.isConnected);
on('mode', () => { if (onScreen()) draw(); });
on('agents', () => { if (onScreen() && !busy) load(); });      // the agent was saved: the draft may differ now

async function act(fn, okText) {
  busy += 1;
  try { const r = await fn(); asked += 1; if (r && r.agent_id) st = r; if (okText) toast(okText); draw(); return r; } catch (e) { toastError(e); return null; } finally { busy -= 1; }
}

async function savedDraft() {
  if (opts.isDirty && opts.isDirty()) {
    if (!(await confirmDialog({ title: 'Save the draft first?', message: 'Publishing takes the saved agent. Your unsaved changes will be saved now.', confirm: 'Save and publish' }))) return false;
    if (!(await opts.save(true))) return false;
  }
  return true;
}

function draw() {
  if (!box.isConnected && box.parentNode == null) return;
  if (opts.onState) opts.onState(st);
  box.textContent = '';
  if (isAdvanced()) { put(box, h('div.pub', statusCard(), addressCard(), keysCard(), snippetsCard(), overviewCard(), versionsCard(), iconCard())); return; }
  const hasKeys = st.keys.some((k) => k.kind !== 'page');
  const rest = h('div.pub');
  const fill = () => { if (!rest.children.length) put(rest, hasKeys ? null : keysCard(), snippetsCard(), overviewCard(), versionsCard(), iconCard()); };
  if (moreOpen) fill();
  put(box, h('div.pub', statusCard(), addressCard(), hasKeys ? keysCard() : null,
    h('details.pub-more', { open: moreOpen, ontoggle: (e) => { moreOpen = e.currentTarget.open; if (moreOpen) fill(); } },
      h('summary', h('b', 'More options'), h('span.pub-muted', `${hasKeys ? '' : 'Keys for apps and websites, '}code to use it, conversations, versions, icon`)), rest)));
}

// ------------------------------------------------------------------ status
/** Who can reach the published agent, from its keys. */
function reach() {
  const usable = st.keys.filter((k) => k.enabled && !k.expired);
  const count = (kind) => usable.filter((k) => k.kind === kind).length;
  const keys = (n, what) => `${n} ${what} key${n === 1 ? '' : 's'}`;
  const ways = [st.has_page_key ? 'anyone with the link' : null, count('api') ? `programs with ${keys(count('api'), 'API')}` : null, count('widget') ? `websites with ${keys(count('widget'), 'widget')}` : null].filter(Boolean);
  if (!ways.length) return st.published && st.enabled ? 'Nobody can reach it yet: turn on the chat page below, or create a key.' : null;
  return st.published && st.enabled ? `Can be used by ${ways.join(', ')}.` : `While it is not live nothing answers. Once it is: ${ways.join(', ')}.`;
}

function statusCard() {
  const live = st.published;
  const unsaved = !!(opts.isDirty && opts.isDirty());
  const chip = h('span.pub-status' + (live && st.enabled ? '.live' : ''), icon(live && st.enabled ? 'public' : 'block', 's18'),
    live ? (st.enabled ? `Live · version ${st.live_version}` : `Disabled · version ${st.live_version}`) : 'Not published');
  const buttons = [];
  if (!live) buttons.push(h('button.btn.filled#pub-publish', { onclick: publish }, icon('rocket_launch'), 'Publish'));
  else {
    if (st.dirty || unsaved) buttons.push(h('button.btn.filled#pub-publish', { onclick: publish }, icon('upload'), 'Publish changes'));
    buttons.push(h('button.btn.tonal', { onclick: unpublish }, icon('block'), 'Unpublish'));
  }
  const reached = reach();
  return h('section.pub-card', h('div.pub-row', h('h3.grow', icon('rocket_launch'), 'Publishing'), chip),
    h('p.pub-muted', isAdvanced() ? 'Publishing freezes the saved agent as a version. Callers always get the published version; your later edits stay a draft until you publish them.'
      : 'Publish to let others use this agent. They get the version you published; later edits stay with you until you publish again.'),
    reached ? h('p.pub-reach#pub-reach', icon(live && st.enabled ? 'lock_open' : 'lock', 's18'), reached) : null,
    live && (st.dirty || unsaved) ? h('div.pub-hint#pub-dirty', icon('info', 's20'), h('span', unsaved ? 'You have unsaved changes. Publish the changes to save them and make them live.' : 'The draft differs from the published version. Publish the changes to make them live.')) : null,
    h('div.pub-row', buttons));
}

async function publish() {
  if (!(await savedDraft())) return;
  await act(() => api(`${base()}/publish`, 'POST', { note: '' }), 'Published');
}
async function unpublish() {
  if (!(await confirmDialog({ title: 'Unpublish this agent?', message: 'Its API, hosted page and widget stop answering at once. Keys and versions are kept.', confirm: 'Unpublish', danger: true }))) return;
  await act(() => api(`${base()}/unpublish`, 'POST'), 'Unpublished');
}

// ------------------------------------------------------------------ address and hosted page
function addressCard() {
  const slug = h('input#pub-slug', { type: 'text', value: slugDraft ?? (st.slug || st.suggested_slug), maxlength: 48, oninput: (e) => { slugDraft = e.target.value; }, 'aria-label': 'Address', spellcheck: 'false' });
  const pageKey = st.keys.find((k) => k.kind === 'page');
  const pageUrl = `${st.urls.base}/a/${st.slug || st.suggested_slug}`;
  return h('section.pub-card', h('h3', icon('link'), 'Address and hosted page'),
    field('Address', h('div.pub-row', h('span.pub-muted', `${st.urls.base}/a/`), h('div.grow', slug),
      h('button.btn.tonal', { onclick: () => act(async () => { const r = await api(`${base()}/settings`, 'PUT', { slug: slug.value.trim() }); slugDraft = null; return r; }, 'Address saved') }, 'Save')),
    (slugDraft != null && slugDraft !== (st.slug || st.suggested_slug) ? 'Not saved yet. ' : '') + (isAdvanced() ? 'Lowercase letters, digits and hyphens. It is also the model name on the OpenAI-compatible API.' : 'Lowercase letters, digits and hyphens.')),
    h('div.pub-row',
      h('div.grow', h('div', 'Hosted chat page'), h('div.pub-muted', st.has_page_key
        ? 'Anyone with the link can chat with the published agent. Visitors get a 12-hour session; the page key’s limits apply.'
        : isAdvanced() ? 'Off. Turning it on creates a page key (it has no secret and only works on this server’s own page).' : 'Off. Turn it on for a link that anyone who has it can open to chat with this agent.')),
      st.has_page_key && st.published ? h('a.btn.tonal#pub-open-page', { href: pageUrl, target: '_blank', rel: 'noopener' }, icon('open_in_new'), 'Open') : null,
      st.has_page_key
        ? h('button.btn.text', { onclick: () => removePageKeys() }, 'Turn off')
        : h('button.btn.tonal#pub-page-on', { onclick: () => act(async () => { await api(`${base()}/keys`, 'POST', { name: 'Hosted page', kind: 'page' }); return api(base()); }, 'Hosted page is on') }, icon('language'), 'Turn on')),
    pageKey && !st.published ? h('p.pub-muted', 'The page answers “not found” until the agent is published.') : null);
}

async function removePageKeys() {
  if (!(await confirmDialog({ title: 'Turn off the hosted page?', message: 'The page stops working and current visitors lose their sessions.', confirm: 'Turn off', danger: true }))) return;
  await act(async () => {
    for (const k of st.keys.filter((x) => x.kind === 'page')) await api(`${base()}/keys/${k.id}`, 'DELETE');
    return api(base());
  }, 'Hosted page is off');
}

// ------------------------------------------------------------------ keys
function keysCard() {
  const keys = st.keys.filter((k) => k.kind !== 'page');
  const list = h('div.pub-list#pub-keys');
  if (!keys.length) put(list, h('p.pub-muted', 'No keys yet. An API key lets another program call this agent; a widget key lets listed websites embed the chat.'));
  for (const k of keys) {
    const limits = `${num(k.rate_per_min)}/min · ${k.quota_per_day ? num(k.quota_per_day) + '/day' : 'no daily cap'}${k.quota_tokens_day ? ' · ' + num(k.quota_tokens_day) + ' tokens/day' : ''}`;
    put(list, h('div.pub-item', { dataset: { key: k.id } },
      h('div.grow',
        h('div.pub-row', h('b', k.name), h('span.pub-tag', k.kind === 'widget' ? 'Widget' : 'API'),
          k.expired ? h('span.pub-tag.bad', 'Expired') : null, !k.enabled ? h('span.pub-tag.bad', 'Disabled') : null),
        h('div', h('code', k.kind === 'api' ? `${k.prefix}…` : `id ${k.id}`)),
        h('div.pub-muted', k.allowed_origins.length ? `Websites: ${k.allowed_origins.join(', ')}` : (k.kind === 'widget' ? 'No websites listed: the widget cannot be embedded anywhere yet' : 'Servers only (no website may call it)')),
        h('div.pub-muted', `${limits} · ${num(k.requests_today)} today · ${k.expires ? 'expires ' + dateTime(k.expires) : 'no expiry'} · ${k.last_used ? 'used ' + ago(k.last_used) : 'never used'}`)),
      h('button.btn.text', { onclick: () => editKey(k) }, 'Edit'),
      h('button.btn.text', { onclick: () => rotateKey(k) }, 'Rotate'),
      h('button.btn.text.danger', { onclick: () => revokeKey(k) }, 'Revoke')));
  }
  return h('section.pub-card', h('div.pub-row', h('h3.grow', icon('key'), 'Web keys'),
    h('button.btn.tonal#pub-new-key', { onclick: () => editKey(null) }, icon('add'), 'New key')), list,
  h('p.pub-muted', 'API secrets are shown once when created or rotated. Rotating gives a new secret under the same key id and ends sessions made with the old one.'));
}

function editKey(k) {
  const isNew = !k;
  let kind = k ? k.kind : 'api';
  const name = h('input#pub-key-name', { type: 'text', value: k ? k.name : '', maxlength: 80, placeholder: 'e.g. Website, Mobile app' });
  const origins = h('textarea#pub-key-origins', { rows: 3, placeholder: 'https://www.example.com\nhttps://shop.example.com' }, k ? k.allowed_origins.join('\n') : '');
  const rate = h('input', { type: 'number', min: 1, max: 6000, value: k ? k.rate_per_min : st.limits.rate_per_min });
  const quota = h('input', { type: 'number', min: 0, value: k ? k.quota_per_day : st.limits.quota_per_day });
  const tokens = h('input', { type: 'number', min: 0, value: k ? k.quota_tokens_day : st.limits.quota_tokens_day });
  const days = h('input', { type: 'number', min: 0, max: 3650, step: 1, value: '', placeholder: k && k.expires ? `now: ${dateTime(k.expires)}` : 'never' });
  const body = h('div.pub-form',
    isNew ? field('Kind', segmented([{ value: 'api', label: 'API key', icon: 'terminal' }, { value: 'widget', label: 'Widget key', icon: 'chat' }], kind, (v) => { kind = v; })) : null,
    field('Name', name),
    field('Allowed websites', origins, 'One origin per line (scheme, host and port, no path). Browsers on other sites are refused; server-to-server calls send no origin. Write * to allow every site.'),
    h('div.pub-row', h('div.grow', field('Requests per minute', rate)), h('div.grow', field('Requests per day (0 = no cap)', quota))),
    h('div.pub-row', h('div.grow', field('Tokens per day (0 = no cap)', tokens)), h('div.grow', field('Expires in days (empty = never)', days))));
  const d = dialog({
    title: isNew ? 'New web key' : `Edit ${k.name}`, iconName: 'key', body,
    actions: [{ label: 'Cancel' }, { label: isNew ? 'Create' : 'Save', kind: 'filled', run: async (x) => {
      const payload = { name: name.value.trim(), allowed_origins: origins.value.split(/[\s,]+/).map((s) => s.trim()).filter(Boolean),
        rate_per_min: parseInt(rate.value, 10), quota_per_day: parseInt(quota.value || '0', 10), quota_tokens_day: parseInt(tokens.value || '0', 10) };
      if (days.value !== '') payload.expires_in_days = Number(days.value);
      else if (isNew) payload.expires = null;
      try {
        if (isNew) {
          const r = await api(`${base()}/keys`, 'POST', { ...payload, kind });
          x.close();
          if (r.secret) showSecret(r.secret, 'Your new API key');
          else toast('Widget key created');
        } else {
          await api(`${base()}/keys/${k.id}`, 'PUT', payload);
          x.close(); toast('Key saved');
        }
        load();
      } catch (e) { toastError(e); }
    } }],
  });
  return d;
}

function showSecret(secret, title) {
  const copy = h('button.btn.filled#pub-copy-secret', { onclick: async () => { if (await copyText(secret)) { toast('Copied'); copy.lastChild.textContent = 'Copied'; } } }, icon('content_copy'), 'Copy');
  dialog({ title, iconName: 'key', dismissable: true,
    body: h('div.pub-form', h('p.body-m', 'Copy it now: it is not stored and will not be shown again. Send it as “Authorization: Bearer …”. Keep it on a server, never in a web page.'),
      h('div.pub-secret#pub-secret', secret)),
    actions: [copy, 'spacer', { label: 'Done', kind: 'tonal' }] });
}

async function rotateKey(k) {
  if (!(await confirmDialog({ title: `Rotate ${k.name}?`, message: 'The current secret and every session made with it stop working now.', confirm: 'Rotate', danger: true }))) return;
  try {
    const r = await api(`${base()}/keys/${k.id}/rotate`, 'POST');
    if (r.secret) showSecret(r.secret, 'The new secret'); else toast('Key rotated');
    load();
  } catch (e) { toastError(e); }
}
async function revokeKey(k) {
  if (!(await confirmDialog({ title: `Revoke ${k.name}?`, message: 'Everything using this key stops working at once. This cannot be undone.', confirm: 'Revoke', danger: true }))) return;
  try { await api(`${base()}/keys/${k.id}`, 'DELETE'); toast('Key revoked'); load(); } catch (e) { toastError(e); }
}

// ------------------------------------------------------------------ snippets
function snippetsCard() {
  const s = st.snippets;
  const page = `${st.urls.base}/a/${st.slug || st.suggested_slug}`;
  const all = { curl: s.curl, js: s.js, openai: s.python_openai, python: s.python, widget: s.widget, iframe: s.iframe, page };
  const code = h('pre.pub-code#pub-snippet');
  const show = () => { code.textContent = all[snippetTab]; };
  const seg = segmented([{ value: 'curl', label: 'curl' }, { value: 'js', label: 'fetch' }, { value: 'openai', label: 'OpenAI SDK' },
    { value: 'python', label: 'Python' }, { value: 'widget', label: 'Widget' }, { value: 'iframe', label: 'iframe' }, { value: 'page', label: 'Page link' }],
  snippetTab, (v) => { snippetTab = v; show(); });
  seg.style.flexWrap = 'wrap';
  show();
  const hasWidget = st.keys.some((k) => k.kind === 'widget' && k.enabled);
  return h('section.pub-card', h('div.pub-row', h('h3.grow', icon('code'), 'Use it'),
    h('button.btn.tonal', { onclick: async () => { if (await copyText(code.textContent)) toast('Copied'); } }, icon('content_copy'), 'Copy')),
  h('div', { style: { overflowX: 'auto' } }, seg), code,
  h('p.pub-muted', hasWidget ? 'Replace YOUR_WEB_KEY with an API key. The widget snippet already names your widget key; it works only on the websites that key lists.'
    : 'Replace YOUR_WEB_KEY with an API key. For the widget, create a widget key first and list the websites that may show it.'));
}

// ------------------------------------------------------------------ overview and sessions
function overviewCard() {
  const stats = h('div.pub-stats#pub-stats', h('p.pub-muted', 'Loading…'));
  const list = h('div.pub-list#pub-sessions');
  const card = h('section.pub-card', h('h3', icon('monitoring'), 'Last 28 days'), stats, h('div.title-s', 'Recent conversations'), list);
  (async () => {
    try {
      const [ov, ss] = await Promise.all([api(`${base()}/overview`), api(`/api/sessions?agent_id=${encodeURIComponent(A.id)}&source=channels&limit=20`)]);
      stats.textContent = '';
      const stat = (label, value) => h('div.pub-stat', h('b', num(value)), h('span.pub-muted', label));
      put(stats, stat('Conversations', ov.sessions), stat('Messages', ov.messages), stat('Visitors', ov.end_users.unique),
        stat('Helpful', ov.satisfaction.up), stat('Not helpful', ov.satisfaction.down), stat('Errors', ov.errors.count));
      if (!ss.sessions.length) put(list, h('p.pub-muted', 'No conversations through the published agent yet.'));
      for (const s of ss.sessions) {
        put(list, h('button.pub-item', { style: { border: 0, textAlign: 'left', cursor: 'pointer', font: 'inherit', color: 'inherit' }, onclick: () => openSession(s.id) },
          h('div.grow', h('div.ellipsis', s.title || 'Conversation'), h('div.pub-muted', `${s.end_user || 'anonymous'} · ${ago(s.updated)}`)), icon('chevron_right')));
      }
    } catch (e) { stats.textContent = ''; put(stats, h('p.pub-muted', e.message)); }
  })();
  return card;
}

async function openSession(sid) {
  try {
    const d = await api(`${base()}/sessions/${encodeURIComponent(sid)}`);
    const rated = Object.fromEntries(d.feedback.map((f) => [f.message_id, f]));
    const msgs = (d.session.messages || []).filter((m) => (m.role === 'user' || m.role === 'assistant') && typeof m.content === 'string' && m.content.trim());
    dialog({ title: 'Conversation', iconName: 'forum', size: 'wide',
      body: h('div.pub-list', { style: { maxHeight: '60vh' } }, msgs.map((m) => h('div.pub-item', h('div.grow',
        h('div.pub-muted', m.role === 'user' ? 'Visitor' : 'Agent', rated[m.id] ? ` · rated ${rated[m.id].rating}${rated[m.id].comment ? ': ' + rated[m.id].comment : ''}` : ''),
        h('div', { style: { whiteSpace: 'pre-wrap' } }, m.content))))),
      actions: [{ label: 'Close', kind: 'tonal' }] });
  } catch (e) { toastError(e); }
}

// ------------------------------------------------------------------ versions
function versionsCard() {
  const list = h('div.pub-list#pub-versions');
  if (!st.versions.length) put(list, h('p.pub-muted', 'No versions yet.'));
  for (const v of st.versions) {
    put(list, h('div.pub-item', h('div.grow', h('b', `Version ${v.version}`), v.note ? h('span.pub-muted', ` · ${v.note}`) : null,
      h('div.pub-muted', dateTime(v.created))),
    v.live ? h('span.pub-status.live', 'Live') : h('button.btn.text', { onclick: () => rollback(v.version) }, icon('history'), 'Make live')));
  }
  return h('section.pub-card', h('h3', icon('history'), 'Versions'), list);
}
async function rollback(version) {
  if (!(await confirmDialog({ title: `Make version ${version} live?`, message: 'Callers get that version from now on. Your draft is not changed.', confirm: 'Make live' }))) return;
  await act(() => api(`${base()}/rollback`, 'POST', { version }), `Version ${version} is live`);
}

// ------------------------------------------------------------------ icon
function iconCard() {
  const file = h('input', { type: 'file', accept: 'image/png,image/jpeg,image/webp,image/svg+xml', hidden: true, onchange: () => upload(file.files[0]) });
  const img = st.icon_image ? h('img.pub-icon', { src: st.icon_image, alt: 'Agent icon' }) : h('div.pub-icon');
  return h('section.pub-card', h('h3', icon('image'), 'Icon'),
    h('div.pub-row', img, h('div.grow.pub-muted', 'PNG, JPEG, WebP (cropped to a square and re-encoded) or SVG (scripts, links and external references are removed). Up to 2 MB.'),
      file, h('button.btn.tonal', { onclick: () => file.click() }, icon('upload'), 'Upload'),
      st.icon_image ? h('button.btn.text', { onclick: () => act(async () => { await api(`${base()}/icon`, 'DELETE'); iconStored(null); return api(base()); }, 'Icon removed') }, 'Remove') : null));
}
function iconStored(image) { if (opts.stored) opts.stored({ icon_image: image }); else A.icon_image = image; }
async function upload(f) {
  if (!f) return;
  try {
    const r = await fetch(`${base()}/icon`, { method: 'POST', headers: { 'Content-Type': f.type || 'application/octet-stream' }, body: f });
    const j = await r.json().catch(() => ({}));
    if (!r.ok) throw new Error(j.detail || j.error || `Upload failed (${r.status})`);
    iconStored(j.icon_image);
    toast('Icon saved');
    load();
  } catch (e) { toastError(e); }
}
