// API → Usage and Request log: tokens per day, key and account, and every request to /v1 and /ollama.

import { h, icon, api, put, num, compact, ago, debounce } from '../../core.js';
import { toastError, switchRow, segmented, select, emptyState } from '../../ui.js';
import { SURFACES, isAdmin, isServer, page } from './shared.js';

const logState = { surface: '', status: '', key_id: '', model: '', offset: 0, limit: 50, all: false, auto: false };
const usageState = { days: 7, all: false };

let timer = null;
export function stopTimer() { if (timer) { clearInterval(timer); timer = null; } }

// ------------------------------------------------------------------ usage
function bars(rows, label, value, fmt = compact) {
  const max = Math.max(1, ...rows.map(value));
  return h('div.api-bars', rows.map((r) => h('div.api-bar-row', h('span.api-bar-label.ellipsis', { title: label(r) }, label(r)),
    h('span.api-bar-track', h('span.api-bar', { style: { width: `${(100 * value(r)) / max}%` } })), h('span.api-bar-val', fmt(value(r))))));
}

export async function renderUsage(pane) {
  const p = new URLSearchParams({ days: String(usageState.days) });
  if (usageState.all) p.set('scope', 'all');
  const u = await api('/api/apilog/usage?' + p);
  const tok = (r) => (r.prompt_tokens || 0) + (r.output_tokens || 0);
  const keyLabel = (r) => (r.key_id ? `${r.key_name || 'revoked key'} (${r.key_prefix || r.key_id}…)` : 'no key (session or local)');
  put(pane, h('div.row.gap12.wrap.api-toolbar', segmented([{ value: 7, label: '7 days' }, { value: 28, label: '28 days' }], usageState.days, (v) => { usageState.days = v; page.redraw(); }),
    isAdmin() && isServer() ? switchRow('All accounts', null, usageState.all, (v) => { usageState.all = v; page.redraw(); }) : null));
  if (!u.by_day.length) { put(pane, emptyState('bar_chart', 'No API requests yet', 'Requests to /v1 and /ollama appear here.')); return; }
  put(pane, h('section.card.outlined.api-section', h('div.title-s', 'Per day'), bars(u.by_day, (r) => new Date(r.day * 1000).toLocaleDateString(undefined, { month: 'short', day: 'numeric' }), tok),
    h('div.body-s.muted', `${num(u.by_day.reduce((a, r) => a + r.requests, 0))} requests, ${compact(u.by_day.reduce((a, r) => a + tok(r), 0))} tokens`)));
  put(pane, h('section.card.outlined.api-section', h('div.title-s', 'Per key (tokens)'), bars(u.by_key, keyLabel, tok),
    h('table.api-table', h('thead', h('tr', h('th', 'Key'), h('th', 'Requests'), h('th', 'Errors'), h('th', 'Prompt'), h('th', 'Output'))),
      h('tbody', u.by_key.map((r) => h('tr', h('td', keyLabel(r)), h('td', num(r.requests)), h('td', num(r.errors)), h('td', compact(r.prompt_tokens)), h('td', compact(r.output_tokens))))))));
  if (u.by_user) put(pane, h('section.card.outlined.api-section', h('div.title-s', 'Per account (tokens)'), bars(u.by_user, (r) => r.user_email || r.user_id || 'anonymous', tok)));
}

// ------------------------------------------------------------------ log
export async function renderLog(pane) {
  if (!page.keys) { try { page.keys = await api('/api/apikeys'); } catch { page.keys = { keys: [] }; } }
  if (!pane.isConnected) return;   // another view was opened meanwhile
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
  const named = (label, control) => { control.setAttribute('aria-label', label); return control; };
  const keyOpts = [{ value: '', label: 'All keys' }, ...page.keys.keys.map((k) => ({ value: k.id, label: k.name }))];
  put(pane, h('div.row.gap8.wrap.api-toolbar.filter-bar',
    named('Filter by API', select([{ value: '', label: 'All APIs' }, ...SURFACES.map((s) => ({ value: s, label: s }))], logState.surface, set('surface'), 'input.dense')),
    named('Filter by status', select([{ value: '', label: 'Any status' }, { value: 'ok', label: 'Succeeded' }, { value: 'error', label: 'Failed' }], logState.status, set('status'), 'input.dense')),
    named('Filter by key', select(keyOpts, logState.key_id, set('key_id'), 'input.dense')),
    h('input.dense', { type: 'search', placeholder: 'Model', 'aria-label': 'Filter by model', value: logState.model, oninput: debounce((e) => set('model')(e.target.value.trim()), 300) }),
    h('span.grow'),
    isAdmin() && isServer() ? switchRow('All accounts', null, logState.all, (v) => set('all')(v)) : null,
    switchRow('Auto-refresh', null, logState.auto, (v) => { logState.auto = v; stopTimer(); if (v) timer = setInterval(() => { if (!logState.offset) load(); }, 5000); })),
  table, pager);
  if (logState.auto) timer = setInterval(() => { if (!logState.offset) load(); }, 5000);
  await load();
}
