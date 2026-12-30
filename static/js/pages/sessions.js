// Sessions page: every stored conversation (normal chat and studio agents) with search, export and delete. Simple mode is
// the search box and a plain list; Advanced mode adds the agent filter, per-session metrics and bulk export.

import { h, icon, S, api, on, compact, ago, dateTime, shortModel, debounce, downloadUrl, put, loadCss } from '../core.js';
import { toast, toastError, confirmDialog, menu, select, avatar, emptyState } from '../ui.js';
import { isAdvanced } from '../mode.js';
import { go } from '../app.js';

const PAGE = 100;
let els = {}; let rows = []; let total = 0; let q = ''; let agent = ''; let limit = PAGE; let days = null; let seq = 0;

export async function mount(el) {
  loadCss('/static/css/insights.css');
  const search = debounce(() => { limit = PAGE; load(); }, 250);
  els.head = h('header.page-head');
  els.search = h('input', { type: 'search', placeholder: 'Search titles and message text', 'aria-label': 'Search sessions', oninput: (e) => { q = e.target.value.trim(); search(); } });
  els.agent = h('div.filter-sel');
  els.list = h('div.session-list', { role: 'list' });
  els.count = h('span.body-s.muted', { role: 'status' });
  put(el, h('div.page-scroll', h('div.page-inner', els.head, h('div.filter-bar', h('div.search.grow', icon('search'), els.search), els.agent, els.count), els.list)));
  drawHead();
  on('mode', () => { drawHead(); if (S.page === 'sessions') render(); });
}
export async function show() { await load(); }
on('data-cleared', () => { if (S.page === 'sessions') load(); });

async function load() {
  const mine = ++seq;
  try {
    const p = new URLSearchParams({ limit: String(limit) });
    if (q) p.set('q', q);
    if (agent) p.set('agent_id', agent);
    const r = await api('/api/sessions?' + p);
    if (mine !== seq) return;   // a newer search is on its way
    rows = r.sessions; total = r.total;
    if (r.retention_days !== days) { days = r.retention_days; drawHead(); }
  } catch (e) { if (mine === seq) toastError(e); return; }
  render();
}

function drawHead() {
  const kept = days === 0 ? 'Nothing is deleted automatically.' : `Conversations are removed after ${days ?? 28} days.`;
  els.head.textContent = '';
  put(els.head, h('div.grow', h('h1.headline', 'Sessions'),
    h('p.body-m.muted', isAdvanced() ? `Every conversation is stored with its transcript and per-reply metrics. ${kept}` : `Find and reopen your conversations. ${kept}`)),
  isAdvanced() ? h('button.btn.tonal', { 'aria-haspopup': 'menu', onclick: (e) => exportMenu(e.currentTarget) }, icon('download'), 'Export') : null);
}
function exportMenu(anchor) {
  const only = agent ? `&agent=${encodeURIComponent(agent)}` : '';
  menu(anchor, [{ header: agent ? 'Export this agent’s sessions' : 'Export all sessions' },
    { label: 'JSON', icon: 'code', run: () => downloadUrl(`/api/export/sessions?format=json${only}`) },
    { label: 'Markdown', icon: 'article', run: () => downloadUrl(`/api/export/sessions?format=md${only}`) }], { alignRight: true });
}

function render() {
  const adv = isAdvanced();
  els.agent.hidden = !adv && !agent;   // a filter that is set keeps showing
  const agents = [{ value: '', label: 'All agents' }, { value: 'default', label: 'Astrala (default)' }, ...S.agents.map((a) => ({ value: a.id, label: a.name }))];
  const key = JSON.stringify([agents, agent]);
  if (els.agent.dataset.key !== key) {
    const focused = els.agent.contains(document.activeElement);
    const pick = select(agents, agent, (v) => { agent = v; limit = PAGE; load(); }, 'input.dense');
    pick.setAttribute('aria-label', 'Agent');
    els.agent.dataset.key = key; els.agent.textContent = ''; put(els.agent, pick);
    if (focused) pick.focus();
  }
  els.count.textContent = q ? `${rows.length} match${rows.length === 1 ? '' : 'es'}` : `${total} session${total === 1 ? '' : 's'}`;
  const box = els.list;
  box.textContent = '';
  if (!rows.length) { put(box, emptyState('history', q ? 'No sessions match' : 'No sessions yet', q ? 'Try different words.' : 'Conversations appear here as soon as you send a message.')); return; }
  put(box, rows.map((s) => sessionRow(s, adv)));
  if (rows.length >= limit && !q) put(box, h('div.row.session-more', h('button.btn.tonal', { onclick: () => { limit += PAGE; load(); } }, 'Show more')));
}
function sessionRow(s, adv) {
  const a = S.agents.find((x) => x.id === s.agent_id);
  return h('div.card.outlined.session-row.state', { role: 'listitem', onclick: (e) => { if (!e.target.closest('a, button')) open(s); } },
    a ? avatar(a) : h('img', { src: '/static/brand/icon.svg', width: 40, height: 40, alt: '', style: { borderRadius: '12px' } }),
    h('div.grow', h('a.session-open.title-s.ellipsis', { href: `#/chat/${s.id}` }, s.title || 'New chat'), s.snippet ? h('div.body-s.snippet', s.snippet) : null,
      h('div.row.gap8.wrap.session-meta', h('span', s.agent_name || (a ? a.name : 'Astrala')), s.model ? h('span', shortModel(s.model)) : null, h('span', `${s.message_count} message${s.message_count === 1 ? '' : 's'}`),
        adv ? [h('span', `${s.replies} replies`), h('span', `${compact(s.output_tokens)} tokens out`), s.tool_calls ? h('span', `${s.tool_calls} tool calls`) : null] : null)),
    h('div.session-when', h('div.body-s', ago(s.updated)), adv ? h('div.body-s.muted', dateTime(s.created)) : null),
    h('button.icon-btn', { title: 'More', 'aria-label': `More for ${s.title || 'New chat'}`, 'aria-haspopup': 'menu', onclick: (e) => menu(e.currentTarget, [
      { label: 'Open in chat', icon: 'chat_bubble', run: () => open(s) },
      { label: 'Export as Markdown', icon: 'article', run: () => downloadUrl(`/api/sessions/${s.id}/export?format=md`) },
      ...(adv ? [{ label: 'Export as JSON', icon: 'code', run: () => downloadUrl(`/api/sessions/${s.id}/export?format=json`) }] : []),
      'divider', { label: 'Delete…', icon: 'delete', danger: true, run: () => remove(s) }], { alignRight: true }) }, icon('more_vert')));
}
function open(s) { go(`/chat/${s.id}`); }
async function remove(s) {
  if (!(await confirmDialog({ title: 'Delete this session?', message: s.title, danger: true, confirm: 'Delete' }))) return;
  try { await api(`/api/chats/${s.id}`, 'DELETE'); toast('Session deleted'); load(); } catch (e) { toastError(e); }
}
