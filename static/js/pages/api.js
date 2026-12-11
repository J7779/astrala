// API page: personal API keys (with limits and usage), usage per key / per day, the request log, and
// copy-paste setup for OpenAI, Anthropic (incl. Claude Code) and Ollama-style clients.

import { h, icon, api, put, num, compact, ago, dateTime, copyText, loadCss, BOOT, debounce, defaultModel } from '../core.js';
import { toast, toastError, confirmDialog, promptDialog, dialog, field, switchRow, segmented, tabs, select, emptyState } from '../ui.js';

const SURFACES = ['openai', 'anthropic', 'ollama', 'responses'];
let root; let body; let tab = 'keys'; let keysData = null; let timer = null;
const logState = { surface: '', status: '', key_id: '', model: '', offset: 0, limit: 50, all: false, auto: false };
const usageState = { days: 7, all: false };
const isAdmin = () => !BOOT.me || BOOT.me.role === 'admin';
const isServer = () => (BOOT.config && BOOT.config.mode) === 'server';

export async function mount(el) {
  root = el;
  loadCss('/static/css/api.css');
  body = h('div.api-body');
  const bar = tabs([{ id: 'keys', label: 'Keys', icon: 'key' }, { id: 'usage', label: 'Usage', icon: 'bar_chart' },
    { id: 'log', label: 'Request log', icon: 'article' }, { id: 'connect', label: 'Connect', icon: 'code' }], tab, (id) => { tab = id; render(); });
  put(root, h('div.page-scroll', h('div.page-inner.api-page',
    h('header.page-head', h('div.grow', h('h1.headline', 'API'),
      h('p.body-m.muted', 'Point other tools at Astrala: OpenAI-, Anthropic- and Ollama-compatible endpoints. ',
        isServer() ? 'Tools sign in with a personal API key.' : 'On this computer no key is needed; a key gives a tool its own limits and usage line.'))),
    bar, body)));
}
export async function show() { await render(); }
export function hide() { stopTimer(); }

function stopTimer() { if (timer) { clearInterval(timer); timer = null; } }

async function render() {
  stopTimer();
  body.textContent = '';
  try {
    if (tab === 'keys') await renderKeys();
    else if (tab === 'usage') await renderUsage();
    else if (tab === 'log') await renderLog();
    else renderConnect();
  } catch (e) { toastError(e); }
}

// ------------------------------------------------------------------ keys
function limitsText(k) {
  const out = [];
  if (k.rpm) out.push(`${num(k.rpm)} req/min`);
  if (k.tokens_day) out.push(`${compact(k.tokens_day)} tokens/day`);
  if (k.models && k.models.length) out.push('models: ' + k.models.join(', '));
  if (k.surfaces && k.surfaces.length) out.push('only ' + k.surfaces.join(', '));
  return out.length ? out.join(' · ') : 'No per-key limits';
}

async function renderKeys() {
  keysData = await api('/api/apikeys');
  const list = h('div.api-keys');
  put(body, h('div.row.gap8.api-toolbar', h('span.grow.body-s.muted', `${keysData.keys.length} key${keysData.keys.length === 1 ? '' : 's'}`),
    h('button.btn.filled', { onclick: () => keyDialog() }, icon('add'), 'Create key')), list);
  if (!keysData.keys.length) put(list, emptyState('key', 'No API keys yet', isServer() ? 'Create a key for each tool you connect; you can limit and revoke it at any time.' : 'Not needed on this computer, but useful to give a tool its own limits.'));
  for (const k of keysData.keys) {
    const expired = k.expires && k.expires * 1000 < Date.now();
    put(list, h('div.card.outlined.api-key', { dataset: { id: k.id } },
      h('div.grow',
        h('div.row.gap8', h('span.title-s', k.name), h('code.api-prefix', k.prefix + '…'), expired ? h('span.api-badge.err', 'expired') : null),
        h('div.body-s.muted', limitsText(k)),
        h('div.body-s.muted.row.gap8.wrap', h('span', `created ${dateTime(k.created)}`), h('span', k.last_used ? `used ${ago(k.last_used)}` : 'never used'),
          k.expires ? h('span', `${expired ? 'expired' : 'expires'} ${dateTime(k.expires)}`) : null,
          h('span', `${num(k.requests)} requests`), h('span', `${compact(k.tokens)} tokens`), h('span', `${compact(k.tokens_24h)} tokens in 24 h`))),
      h('button.btn.text', { onclick: () => keyDialog(k) }, icon('tune'), 'Limits'),
      h('button.btn.text.danger', { onclick: () => revoke(k) }, icon('delete'), 'Revoke')));
  }
  const al = keysData.aliases || {};
  put(body, h('section.card.outlined.api-aliases',
    h('div.row.gap8', h('div.grow', h('div.title-s', 'Model name aliases'),
      h('div.body-s.muted', 'Tools that hard-code model names (e.g. claude-sonnet-4-5) get: an exact Astrala model id first, then the first matching pattern here, then the default model.')),
    keysData.can_edit_aliases ? h('button.btn.tonal', { onclick: editAliases }, icon('edit'), 'Edit') : null),
    Object.keys(al).length ? h('div.api-alias-list', Object.entries(al).map(([p, m]) => h('div.body-s', h('code', p), ' → ', h('code', m))))
      : h('div.body-s.muted', 'No aliases: unknown names use the default model.')));
}

function keyDialog(k) {
  const name = h('input', { type: 'text', value: k ? k.name : '', placeholder: 'e.g. Claude Code on laptop', maxlength: 80 });
  const days = h('input', { type: 'number', min: 1, max: 3650, placeholder: 'never' });
  const rpm = h('input', { type: 'number', min: 1, placeholder: 'no limit', value: k && k.rpm ? k.rpm : '' });
  const tokens = h('input', { type: 'number', min: 1, placeholder: 'no limit', value: k && k.tokens_day ? k.tokens_day : '' });
  const models = h('input', { type: 'text', placeholder: 'any model (e.g. ollama::*, *qwen*)', value: k && k.models ? k.models.join(', ') : '' });
  const surf = new Set(k && k.surfaces ? k.surfaces : SURFACES);
  const boxes = SURFACES.map((s) => h('label.api-check', h('input', { type: 'checkbox', checked: surf.has(s), onchange: (e) => (e.target.checked ? surf.add(s) : surf.delete(s)) }), s));
  const intOrNull = (el) => (el.value.trim() ? parseInt(el.value, 10) : null);
  const submit = async (d) => {
    const payload = { name: name.value.trim(), rpm: intOrNull(rpm), tokens_day: intOrNull(tokens),
      models: models.value.split(',').map((x) => x.trim()).filter(Boolean), surfaces: surf.size === SURFACES.length ? [] : [...surf] };
    if (!surf.size) { toast('Choose at least one API.', { error: true }); return; }
    try {
      if (k) { await api(`/api/apikeys/${k.id}`, 'PATCH', payload); d.close(); toast('Limits saved'); render(); return; }
      if (days.value.trim()) payload.expires_days = parseInt(days.value, 10);
      const r = await api('/api/apikeys', 'POST', payload);
      d.close();
      showSecret(r);
      render();
    } catch (e) { toastError(e); }
  };
  dialog({ title: k ? `Limits for ${k.name}` : 'Create API key', iconName: 'key',
    body: h('div.col.gap12.api-form', field('Name', name), k ? null : field('Expires after (days)', days, 'Empty = never.'),
      h('div.api-grid2', field('Requests per minute', rpm), field('Tokens per day', tokens, 'Prompt + output, rolling 24 h.')),
      field('Allowed models', models, 'Comma-separated patterns with * wildcards. Empty = any model.'),
      h('div.field', h('span.lab', 'Allowed APIs'), h('div.row.gap12.wrap', boxes)),
      h('p.body-s.muted', 'Your account’s own limits apply on top of these.')),
    actions: [{ label: 'Cancel', run: (d) => d.close() }, { label: k ? 'Save' : 'Create', kind: 'filled', run: submit }] });
}

function showSecret(r) {
  const code = h('code.api-secret', { 'data-secret': '' }, r.key);
  dialog({ title: 'Your new API key', iconName: 'key', dismissable: true,
    body: h('div.col.gap12', h('p.body-m', 'Copy it now: it is shown only this once. Astrala keeps only a fingerprint of it.'), code,
      h('p.body-s.muted', `Name: ${r.name} · ${limitsText(r)}`)),
    actions: [{ label: 'Copy', icon: 'content_copy', run: async () => toast((await copyText(r.key)) ? 'Copied' : 'Copy failed') },
      { label: 'Done', kind: 'filled', run: (d) => d.close() }] });
}

async function revoke(k) {
  if (!(await confirmDialog({ title: `Revoke ${k.name}?`, message: 'Tools using this key stop working immediately. This cannot be undone.', confirm: 'Revoke', danger: true }))) return;
  try { await api(`/api/apikeys/${k.id}`, 'DELETE'); toast('Key revoked'); render(); } catch (e) { toastError(e); }
}

async function editAliases() {
  const cur = Object.entries(keysData.aliases || {}).map(([p, m]) => `${p} = ${m}`).join('\n');
  const v = await promptDialog({ title: 'Model name aliases', label: 'One per line: pattern = model id', value: cur, multiline: true,
    placeholder: 'claude-* = ollama::qwen3:8b', help: 'Patterns use * wildcards and are tried in order.' });
  if (v == null) return;
  const aliases = {};
  for (const line of v.split('\n')) { const [p, ...rest] = line.split('='); if (p.trim() && rest.join('=').trim()) aliases[p.trim()] = rest.join('=').trim(); }
  try { await api('/api/apikeys/aliases', 'PUT', { aliases }); toast('Aliases saved'); render(); } catch (e) { toastError(e); }
}

// ------------------------------------------------------------------ usage
function bars(rows, label, value, fmt = compact) {
  const max = Math.max(1, ...rows.map(value));
  return h('div.api-bars', rows.map((r) => h('div.api-bar-row', h('span.api-bar-label.ellipsis', { title: label(r) }, label(r)),
    h('span.api-bar-track', h('span.api-bar', { style: { width: `${(100 * value(r)) / max}%` } })), h('span.api-bar-val', fmt(value(r))))));
}

async function renderUsage() {
  const p = new URLSearchParams({ days: String(usageState.days) });
  if (usageState.all) p.set('scope', 'all');
  const u = await api('/api/apilog/usage?' + p);
  const tok = (r) => (r.prompt_tokens || 0) + (r.output_tokens || 0);
  const keyLabel = (r) => (r.key_id ? `${r.key_name || 'revoked key'} (${r.key_prefix || r.key_id}…)` : 'no key (session or local)');
  put(body, h('div.row.gap12.wrap.api-toolbar', segmented([{ value: 7, label: '7 days' }, { value: 28, label: '28 days' }], usageState.days, (v) => { usageState.days = v; render(); }),
    isAdmin() && isServer() ? switchRow('All accounts', null, usageState.all, (v) => { usageState.all = v; render(); }) : null));
  if (!u.by_day.length) { put(body, emptyState('bar_chart', 'No API requests yet', 'Requests to /v1 and /ollama appear here.')); return; }
  put(body, h('section.card.outlined.api-section', h('div.title-s', 'Per day'), bars(u.by_day, (r) => new Date(r.day * 1000).toLocaleDateString(undefined, { month: 'short', day: 'numeric' }), tok),
    h('div.body-s.muted', `${num(u.by_day.reduce((a, r) => a + r.requests, 0))} requests, ${compact(u.by_day.reduce((a, r) => a + tok(r), 0))} tokens`)));
  put(body, h('section.card.outlined.api-section', h('div.title-s', 'Per key (tokens)'), bars(u.by_key, keyLabel, tok),
    h('table.api-table', h('thead', h('tr', h('th', 'Key'), h('th', 'Requests'), h('th', 'Errors'), h('th', 'Prompt'), h('th', 'Output'))),
      h('tbody', u.by_key.map((r) => h('tr', h('td', keyLabel(r)), h('td', num(r.requests)), h('td', num(r.errors)), h('td', compact(r.prompt_tokens)), h('td', compact(r.output_tokens))))))));
  if (u.by_user) put(body, h('section.card.outlined.api-section', h('div.title-s', 'Per account (tokens)'), bars(u.by_user, (r) => r.user_email || r.user_id || 'anonymous', tok)));
}

// ------------------------------------------------------------------ log
async function renderLog() {
  if (!keysData) { try { keysData = await api('/api/apikeys'); } catch { keysData = { keys: [] }; } }
  const table = h('div.api-log');
  const pager = h('div.row.gap8.api-pager');
  const load = async () => {
    const p = new URLSearchParams({ limit: String(logState.limit), offset: String(logState.offset) });
    for (const k of ['surface', 'status', 'key_id', 'model']) if (logState[k]) p.set(k, logState[k]);
    if (logState.all) p.set('scope', 'all');
    let r;
    try { r = await api('/api/apilog?' + p); } catch (e) { toastError(e); return; }
    table.textContent = '';
    if (!r.items.length) put(table, emptyState('article', 'No requests', 'Requests to /v1 and /ollama are logged here for 28 days (never bodies or keys).'));
    else put(table, h('table.api-table', h('thead', h('tr', h('th', 'When'), logState.all ? h('th', 'Account') : null, h('th', 'API'), h('th', 'Path'), h('th', 'Model'),
      h('th', 'Status'), h('th', 'Tokens'), h('th', 'Time'), h('th', 'Key'), h('th', 'Client'))),
    h('tbody', r.items.map((i) => h('tr.api-log-row', { dataset: { status: i.status } },
      h('td', { title: new Date(i.ts * 1000).toLocaleString() }, ago(i.ts)), logState.all ? h('td', i.user_email || i.user_id || '–') : null,
      h('td', i.surface + (i.stream ? ' · stream' : '')), h('td', h('code', `${i.method} ${i.path}`)), h('td.ellipsis', i.model || '–'),
      h('td', h('span.api-badge' + (i.status >= 400 ? '.err' : '.ok'), { title: i.error || '' }, String(i.status)), i.error ? h('div.body-s.muted.ellipsis', i.error) : null),
      h('td', i.prompt_tokens != null ? `${compact(i.prompt_tokens)} → ${compact(i.output_tokens)}` : '–'), h('td', i.duration_ms != null ? `${num(i.duration_ms)} ms` : '–'),
      h('td', i.key_id ? h('code', i.key_prefix ? i.key_prefix + '…' : i.key_id) : '–'), h('td.ellipsis', { title: i.user_agent || '' }, i.user_agent || '–'))))));
    pager.textContent = '';
    const end = Math.min(r.offset + r.items.length, r.total);
    put(pager, h('span.grow.body-s.muted', r.total ? `${r.offset + 1}–${end} of ${num(r.total)}` : ''),
      h('button.btn.text', { disabled: r.offset <= 0, onclick: () => { logState.offset = Math.max(0, r.offset - r.limit); load(); } }, icon('chevron_left'), 'Newer'),
      h('button.btn.text', { disabled: end >= r.total, onclick: () => { logState.offset = r.offset + r.limit; load(); } }, 'Older', icon('chevron_right')));
  };
  const set = (k) => (v) => { logState[k] = v; logState.offset = 0; load(); };
  const keyOpts = [{ value: '', label: 'All keys' }, ...keysData.keys.map((k) => ({ value: k.id, label: k.name }))];
  put(body, h('div.row.gap8.wrap.api-toolbar.filter-bar',
    select([{ value: '', label: 'All APIs' }, ...SURFACES.map((s) => ({ value: s, label: s }))], logState.surface, set('surface'), 'input.dense'),
    select([{ value: '', label: 'Any status' }, { value: 'ok', label: 'Succeeded' }, { value: 'error', label: 'Failed' }], logState.status, set('status'), 'input.dense'),
    select(keyOpts, logState.key_id, set('key_id'), 'input.dense'),
    h('input.dense', { type: 'search', placeholder: 'Model', 'aria-label': 'Filter by model', value: logState.model, oninput: debounce((e) => set('model')(e.target.value.trim()), 300) }),
    h('span.grow'),
    isAdmin() && isServer() ? switchRow('All accounts', null, logState.all, (v) => set('all')(v)) : null,
    switchRow('Auto-refresh', null, logState.auto, (v) => { logState.auto = v; stopTimer(); if (v) timer = setInterval(() => { if (!logState.offset) load(); }, 5000); })),
  table, pager);
  if (logState.auto) timer = setInterval(() => { if (!logState.offset) load(); }, 5000);
  await load();
}

// ------------------------------------------------------------------ connect
function snippet(title, sub, text) {
  return h('section.card.outlined.api-section', h('div.row.gap8', h('div.grow', h('div.title-s', title), sub ? h('div.body-s.muted', sub) : null),
    h('button.btn.text', { onclick: async () => toast((await copyText(text)) ? 'Copied' : 'Copy failed') }, icon('content_copy'), 'Copy')),
  h('pre.api-code', text));
}

function renderConnect() {
  const o = location.origin;
  const key = isServer() ? 'ak_your_key' : 'not-needed';
  const model = defaultModel() || 'your-model-id';
  put(body,
    h('p.body-m.muted', isServer() ? 'Replace ak_your_key with a key from the Keys tab.' : 'Local mode: no key is needed from this computer (clients that insist on one can send any text, or a key from the Keys tab to get its limits and usage line).'),
    snippet('OpenAI SDK (Python)', 'Chat Completions and the Responses API.', `from openai import OpenAI\nclient = OpenAI(base_url="${o}/v1", api_key="${key}")\nr = client.chat.completions.create(model="${model}", messages=[{"role": "user", "content": "Hello"}])\nprint(r.choices[0].message.content)`),
    snippet('Anthropic SDK (Python)', 'Messages API at /v1/messages, incl. streaming, tools and thinking. count_tokens is an estimate (about 4 characters per token).', `import anthropic\nclient = anthropic.Anthropic(base_url="${o}", api_key="${key}")\nm = client.messages.create(model="claude-sonnet-4-5", max_tokens=1024, messages=[{"role": "user", "content": "Hello"}])\nprint(m.content[0].text)`),
    snippet('Claude Code', 'Model names Claude Code asks for map to your aliases, or the default model.', `export ANTHROPIC_BASE_URL="${o}"\nexport ANTHROPIC_AUTH_TOKEN="${key}"\nclaude`),
    snippet('Ollama-style clients', 'Use the /ollama prefix as the host (Open WebUI, ollama-python, editors with Ollama support).', `from ollama import Client\nclient = Client(host="${o}/ollama"${isServer() ? `, headers={"Authorization": "Bearer ${key}"}` : ''})\nprint(client.chat(model="${model}", messages=[{"role": "user", "content": "Hello"}]).message.content)\n\n# curl\ncurl ${o}/ollama/api/tags${isServer() ? ` -H "Authorization: Bearer ${key}"` : ''}`),
    snippet('curl (OpenAI format)', null, `curl ${o}/v1/chat/completions -H "Content-Type: application/json"${isServer() ? ` -H "Authorization: Bearer ${key}"` : ''} \\\n  -d '{"model": "${model}", "messages": [{"role": "user", "content": "Hello"}]}'`));
}
