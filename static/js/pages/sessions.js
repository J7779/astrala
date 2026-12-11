// Sessions page: every stored conversation (normal chat and studio agents) with search,
// per-session metrics, export and delete.

import { h, icon, S, api, on, num, compact, ago, dateTime, shortModel, debounce, downloadUrl, emit, put } from '../core.js';
import { toast, toastError, confirmDialog, menu, select, avatar, emptyState } from '../ui.js';
import { go } from '../app.js';

let root; let els = {}; let rows = []; let total = 0; let q = ''; let agent = ''; let limit = 100;

export async function mount(el) {
  root = el;
  els.search = h('input', { type: 'search', placeholder: 'Search titles and message text', 'aria-label': 'Search sessions', oninput: debounce((e) => { q = e.target.value.trim(); limit = 100; load(); }, 250) });
  els.agent = h('div.filter-sel');
  els.list = h('div.session-list');
  els.count = h('span.body-s.muted');
  put(root, h('div.page-scroll', h('div.page-inner',
    h('header.page-head', h('div.grow', h('h1.headline', 'Sessions'), h('p.body-m.muted', 'Every conversation is stored with its transcript and per-reply metrics, and removed after 28 days.')),
      h('button.btn.tonal', { onclick: (e) => menu(e.currentTarget, [{ header: agent ? 'Export this agent’s sessions' : 'Export all sessions' },
        { label: 'JSON', icon: 'code', run: () => downloadUrl(`/api/export/sessions?format=json${agent ? `&agent=${agent}` : ''}`) },
        { label: 'Markdown', icon: 'article', run: () => downloadUrl(`/api/export/sessions?format=md${agent ? `&agent=${agent}` : ''}`) }], { alignRight: true }) }, icon('download'), 'Export')),
    h('div.filter-bar', h('div.search.grow', icon('search'), els.search), els.agent, els.count),
    els.list)));
}
export async function show() { await load(); }
on('data-cleared', () => { if (S.page === 'sessions') load(); });

async function load() {
  try {
    const p = new URLSearchParams({ limit: String(limit) });
    if (q) p.set('q', q);
    if (agent) p.set('agent_id', agent);
    const r = await api('/api/sessions?' + p);
    rows = r.sessions; total = r.total;
  } catch (e) { toastError(e); return; }
  render();
}
function render() {
  const agents = [{ value: '', label: 'All agents' }, { value: 'default', label: 'Astrala (default)' }, ...S.agents.map((a) => ({ value: a.id, label: a.name }))];
  els.agent.textContent = ''; put(els.agent, select(agents, agent, (v) => { agent = v; limit = 100; load(); }, 'input.dense'));
  els.count.textContent = q ? `${rows.length} match${rows.length === 1 ? '' : 'es'}` : `${total} session${total === 1 ? '' : 's'}`;
  const box = els.list;
  box.textContent = '';
  if (!rows.length) { put(box, emptyState('history', q ? 'No sessions match' : 'No sessions yet', q ? 'Try different words.' : 'Conversations appear here as soon as you send a message.')); return; }
  for (const s of rows) {
    const a = S.agents.find((x) => x.id === s.agent_id);
    put(box, h('div.card.outlined.session-row.state', { role: 'button', tabindex: 0, onclick: () => open(s), onkeydown: (e) => { if (e.key === 'Enter') open(s); } },
      a ? avatar(a) : h('img', { src: '/static/brand/icon.svg', width: 40, height: 40, alt: '', style: { borderRadius: '12px' } }),
      h('div.grow', h('div.title-s.ellipsis', s.title), s.snippet ? h('div.body-s.snippet', s.snippet) : null,
        h('div.row.gap8.wrap.session-meta', h('span', s.agent_name || (a ? a.name : 'Astrala')), s.model ? h('span', shortModel(s.model)) : null, h('span', `${s.message_count} messages`),
          h('span', `${s.replies} replies`), h('span', `${compact(s.output_tokens)} tokens out`), s.tool_calls ? h('span', `${s.tool_calls} tool calls`) : null)),
      h('div.session-when', h('div.body-s', ago(s.updated)), h('div.body-s.muted', dateTime(s.created))),
      h('button.icon-btn', { title: 'More', onclick: (e) => { e.stopPropagation(); menu(e.currentTarget, [
        { label: 'Open in chat', icon: 'chat_bubble', run: () => open(s) },
        { label: 'Export as Markdown', icon: 'article', run: () => downloadUrl(`/api/sessions/${s.id}/export?format=md`) },
        { label: 'Export as JSON', icon: 'code', run: () => downloadUrl(`/api/sessions/${s.id}/export?format=json`) },
        'divider', { label: 'Delete…', icon: 'delete', danger: true, run: () => remove(s) }], { alignRight: true }); } }, icon('more_vert'))));
  }
  if (rows.length >= limit && !q) put(box, h('div.row', { style: { justifyContent: 'center', padding: '8px' } }, h('button.btn.tonal', { onclick: () => { limit += 100; load(); } }, 'Show more')));
}
function open(s) { go(`/chat/${s.id}`); }
async function remove(s) {
  if (!(await confirmDialog({ title: 'Delete this session?', message: s.title, danger: true, confirm: 'Delete' }))) return;
  try { await api(`/api/chats/${s.id}`, 'DELETE'); toast('Session deleted'); load(); } catch (e) { toastError(e); }
}
