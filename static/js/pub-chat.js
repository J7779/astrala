// The chat of a published agent: the hosted page /a/<slug> and the widget frame /embed/<slug>.
// No account is involved. The page carries a short-lived bootstrap token for the agent's page (or widget)
// key; it is exchanged here, same-origin, for a session token bound to one anonymous end user, and that
// token is what every request sends. Replies stream from POST /api/pub/chat.

import { md } from './md.js';

const cfg = JSON.parse(document.body.dataset.config || '{}');
const $ = (id) => document.getElementById(id);
const log = $('pc-log'), form = $('pc-form'), input = $('pc-input'), send = $('pc-send');
const store = (() => { try { const s = window.sessionStorage; s.setItem('pc-test', '1'); s.removeItem('pc-test'); return s; } catch { return null; } })();
const SKEY = `astrala-pub:${cfg.key}`;
let state = load();
let busy = false;

// ------------------------------------------------------------------ helpers
function el(tag, cls, text) {
  const n = document.createElement(tag);
  if (cls) n.className = cls;
  if (text != null) n.textContent = text;
  return n;
}
// Thumbs as inline SVG (Material icons, Apache 2.0): the vendored icon font is a subset without them.
const THUMBS = {
  up: 'M1 21h4V9H1v12zm22-11c0-1.1-.9-2-2-2h-6.31l.95-4.57.03-.32c0-.41-.17-.79-.44-1.06L14.17 1 7.59 7.59C7.22 7.95 7 8.45 7 9v10c0 1.1.9 2 2 2h9c.83 0 1.54-.5 1.84-1.22l3.02-7.05c.09-.23.14-.47.14-.73v-2z',
  down: 'M15 3H6c-.83 0-1.54.5-1.84 1.22l-3.02 7.05c-.09.23-.14.47-.14.73v2c0 1.1.9 2 2 2h6.31l-.95 4.57-.03.32c0 .41.17.79.44 1.06L9.83 23l6.59-6.59c.36-.36.58-.86.58-1.41V5c0-1.1-.9-2-2-2zm4 0v12h4V3h-4z',
};
function thumb(which) {
  const NS = 'http://www.w3.org/2000/svg';
  const svg = document.createElementNS(NS, 'svg');
  svg.setAttribute('viewBox', '0 0 24 24'); svg.setAttribute('aria-hidden', 'true');
  const path = document.createElementNS(NS, 'path');
  path.setAttribute('d', THUMBS[which]);
  svg.append(path);
  return svg;
}
function load() { try { return JSON.parse(store?.getItem(SKEY) || '{}') || {}; } catch { return {}; } }
function save() { try { store?.setItem(SKEY, JSON.stringify(state)); } catch { /* storage full or blocked */ } }

const dark = window.matchMedia('(prefers-color-scheme: dark)');
const theme = () => document.documentElement.setAttribute('data-theme', dark.matches ? 'dark' : 'light');
theme();
dark.addEventListener('change', theme);

class PubError extends Error { constructor(message, status, code) { super(message); this.status = status; this.code = code; } }

async function session(force) {
  if (!force && state.token && state.expires && state.expires * 1000 - Date.now() > 60_000) return state.token;
  const r = await fetch('/api/pub/session', {
    method: 'POST', headers: { Authorization: `Bearer ${cfg.boot}`, 'Content-Type': 'application/json' },
    body: JSON.stringify({ end_user: state.end_user || undefined }),
  });
  const data = await r.json().catch(() => ({}));
  if (!r.ok) throw new PubError(r.status === 401 ? 'This page has expired. Reload it to continue.' : (data.error || 'Could not start a session.'), r.status, data.code);
  state = { ...state, token: data.token, expires: data.expires, end_user: data.end_user };
  save();
  return state.token;
}

async function call(path, opts = {}, retried = false) {
  const token = await session(false);
  const r = await fetch(path, { ...opts, headers: { ...(opts.headers || {}), Authorization: `Bearer ${token}`, 'Content-Type': 'application/json' } });
  if (r.status === 401 && !retried) { state.token = null; return call(path, opts, true); }
  if (!r.ok) {
    const data = await r.json().catch(() => ({}));
    throw new PubError(data.error || `Request failed (${r.status}).`, r.status, data.code);
  }
  return r;
}

// ------------------------------------------------------------------ rendering
function scroll() { log.scrollTop = log.scrollHeight; }
/** At the end of the conversation? A reply being written follows only then, so reading further up is not interrupted. */
const atEnd = () => log.scrollHeight - log.scrollTop - log.clientHeight < 80;
function welcome(show) { const w = $('pc-welcome'); if (w) w.hidden = !show; }

function bubble(role, text) {
  const row = el('div', `pc-msg pc-${role}`);
  row.setAttribute('role', 'group');
  row.setAttribute('aria-label', role === 'assistant' ? (document.querySelector('.pc-title h1')?.textContent || 'Reply') : 'You');
  const body = el('div', 'pc-bubble');
  if (role === 'assistant') body.innerHTML = md(text || '');   // md() escapes everything before it adds tags
  else body.textContent = text;
  row.append(body);
  log.append(row);
  scroll();
  return { row, body };
}

function sourcesOf(list) {
  if (!cfg.show_sources || !list || !list.length) return null;
  const box = el('details', 'pc-sources');
  box.append(el('summary', null, `Sources (${list.length})`));
  const ol = el('ol');
  for (const s of list.slice(0, 20)) {
    const li = el('li');
    if (s.url && /^https?:\/\//.test(s.url)) {
      const a = el('a', null, s.title || s.url);
      a.href = s.url; a.target = '_blank'; a.rel = 'noopener noreferrer';
      li.append(a);
    } else li.append(el('span', null, s.title || 'Source'));
    if (s.locator) li.append(el('span', 'pc-muted', ` · ${s.locator}`));
    ol.append(li);
  }
  box.append(ol);
  return box;
}

function feedback(row, messageId, rating) {
  if (!messageId || !state.cid) return;
  const bar = el('div', 'pc-actions');
  const make = (value, label) => {
    const b = el('button', 'pc-icon-btn pc-rate');
    b.type = 'button'; b.title = label; b.setAttribute('aria-label', label); b.setAttribute('aria-pressed', String(rating === value));
    b.dataset.rating = value;
    b.append(thumb(value));
    b.addEventListener('click', async () => {
      try {
        await call('/api/pub/feedback', { method: 'POST', body: JSON.stringify({ conversation_id: state.cid, message_id: messageId, rating: value }) });
        for (const x of bar.querySelectorAll('.pc-rate')) x.setAttribute('aria-pressed', String(x.dataset.rating === value));
      } catch (e) { notice(e.message); }
    });
    return b;
  };
  bar.append(make('up', 'Good answer'), make('down', 'Bad answer'));
  row.append(bar);
}

function notice(text) {
  const n = el('div', 'pc-notice', text);
  n.setAttribute('role', 'alert');
  log.append(n);
  scroll();
}

function starters() {
  const box = $('pc-starters');
  if (!box) return;
  box.textContent = '';
  for (const s of cfg.starters || []) {
    const b = el('button', 'pc-chip', s);
    b.type = 'button';
    b.addEventListener('click', () => ask(s));
    box.append(b);
  }
}

function reset() {
  for (const n of [...log.children]) if (n.id !== 'pc-welcome') n.remove();
  state.cid = null;
  save();
  welcome(true);
  input.focus();
}

async function restore() {
  if (!state.cid || !state.token) return;
  try {
    const r = await call(`/api/pub/conversations/${encodeURIComponent(state.cid)}`);
    const data = await r.json();
    if (!data.messages.length) return;
    welcome(false);
    for (const m of data.messages) {
      const { row } = bubble(m.role, m.content);
      if (m.role === 'assistant') {
        const src = sourcesOf(m.sources);
        if (src) row.append(src);
        feedback(row, m.id, m.rating);
      }
    }
  } catch { state.cid = null; save(); }
}

// ------------------------------------------------------------------ sending
async function ask(text) {
  text = String(text || '').trim();
  if (!text || busy) return;
  busy = true; send.disabled = true;
  welcome(false);
  bubble('user', text);
  input.value = ''; grow();
  const { row, body } = bubble('assistant', '');
  log.setAttribute('aria-busy', 'true');   // screen readers read the reply once, when it is complete
  row.classList.add('pc-pending');
  body.append(el('span', 'pc-dots', '…'));
  let reply = '', messageId = null, sources = [], failed = null;
  try {
    const r = await call('/api/pub/chat', { method: 'POST', body: JSON.stringify({ message: text, conversation_id: state.cid || undefined, stream: true }) });
    const reader = r.body.getReader(), decoder = new TextDecoder();
    let buffer = '';
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      buffer += decoder.decode(value, { stream: true });
      const lines = buffer.split('\n');
      buffer = lines.pop();
      for (const line of lines) {
        if (!line.startsWith('data: ')) continue;
        let ev;
        try { ev = JSON.parse(line.slice(6)); } catch { continue; }
        if (ev.type === 'start') { state.cid = ev.conversation_id; save(); }
        else if (ev.type === 'text') { const follow = atEnd(); reply += ev.text; body.innerHTML = md(reply, { streaming: true }); if (follow) scroll(); }
        else if (ev.type === 'sources') sources = sources.concat(ev.sources || []);
        else if (ev.type === 'error') failed = ev.message;
        else if (ev.type === 'done') messageId = ev.message_id;
      }
    }
  } catch (e) {
    failed = e.message;
    if (e.code === 'conversation_full' || (e.status === 404 && e.code !== 'not_published')) { state.cid = null; save(); }
  }
  const follow = atEnd();
  row.classList.remove('pc-pending');
  if (reply.trim()) {
    body.innerHTML = md(reply);
    const src = sourcesOf(sources);
    if (src) row.append(src);
    feedback(row, messageId, null);
  } else row.remove();
  log.removeAttribute('aria-busy');
  if (failed) notice(failed); else if (follow) scroll();
  busy = false; send.disabled = false;
  input.focus();
}

function grow() { input.style.height = 'auto'; input.style.height = `${Math.min(input.scrollHeight, 160)}px`; }

form.addEventListener('submit', (e) => { e.preventDefault(); ask(input.value); });
input.addEventListener('input', grow);
input.addEventListener('keydown', (e) => {
  if (e.key === 'Enter' && !e.shiftKey && !e.isComposing) { e.preventDefault(); ask(input.value); }
});
$('pc-new')?.addEventListener('click', reset);
$('pc-close')?.addEventListener('click', () => { window.parent.postMessage({ type: 'astrala:close' }, '*'); });
document.addEventListener('keydown', (e) => { if (e.key === 'Escape' && cfg.embed) window.parent.postMessage({ type: 'astrala:close' }, '*'); });

starters();
restore().finally(() => { document.body.dataset.ready = '1'; });
