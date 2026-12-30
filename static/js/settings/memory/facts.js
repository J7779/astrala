// Settings → Memory and skills → Memory: the facts saved for the account or one project.

import { h, icon, api, downloadUrl, debounce, ago, put } from '../../core.js';
import { toast, toastError, confirmDialog, dialog, field, menu, select, switchRow } from '../../ui.js';
import { attempt, iconBtn, keep, rest } from '../parts.js';
import { isAdvanced } from '../../mode.js';

const BUDGET = 600;   // tokens; the server's default
const FEW = 5;        // Simple mode offers the search box when there are more memories than this
let q = '';

export async function factsPane(ctx) {
  const load = () => api('/api/workspace/memory?' + ctx.qs(q ? { q } : {}));
  let data = await load();
  const pr = data.prefs;
  const setPref = async (patch) => { try { Object.assign(pr, await api('/api/workspace/prefs', 'PUT', patch)); } catch (e) { toastError(e); ctx.redraw(); } };

  const list = h('div.ws-list#ws-mem-list');
  const count = h('span.body-s.muted.grow', { role: 'status' });
  const drawList = () => {
    count.textContent = `${data.memories.length} of ${data.limit}`;
    list.replaceChildren();
    if (!data.memories.length) put(list, h('div.body-s.muted.ws-empty', q ? 'No memories match.' : `Nothing saved in ${ctx.scopeName} yet. Add the first fact above.`));
    for (const m of data.memories) put(list, memRow(m, reload));
  };
  let turn = 0;
  async function reload() {
    const mine = ++turn;
    try { const next = await load(); if (mine === turn) { data = next; drawList(); } } catch (e) { toastError(e); }
  }
  drawList();

  const search = h('input#ws-mem-search', { type: 'search', value: q, placeholder: 'Search memories', 'aria-label': 'Search memories',
    oninput: debounce((e) => { q = e.target.value.trim(); reload(); }, 250) });
  const input = keep('mem.new', h('textarea.input#ws-mem-new', { rows: 2, maxlength: data.max_chars, placeholder: 'Add a fact to remember, e.g. “I prefer metric units.”', 'aria-label': 'New memory' }));
  const add = async () => {
    const text = input.value.trim();
    if (text && await attempt(() => api('/api/workspace/memory', 'POST', { text, project_id: ctx.scope || undefined }))) { input.value = ''; reload(); }
  };
  const clear = async () => {
    if (!(await confirmDialog({ title: `Clear ${ctx.scopeName}?`, danger: true, confirm: 'Clear', message: 'Every memory in this scope is deleted. This cannot be undone.' }))) return;
    try { const r = await api('/api/workspace/memory/clear', 'POST', { project_id: ctx.scope || undefined }); toast(`${r.deleted} deleted`); ctx.redraw(); } catch (e) { toastError(e); }
  };
  const manage = iconBtn('more_vert', 'Export or clear memories', () => menu(manage, [
    { label: 'Export as Markdown', icon: 'download', run: () => downloadUrl('/api/workspace/memory/export?format=md') },
    { label: 'Export as JSON', icon: 'download', run: () => downloadUrl('/api/workspace/memory/export?format=json') },
    'divider', { label: `Clear ${ctx.scopeName}`, icon: 'delete', danger: true, run: clear }], { alignRight: true }));
  manage.setAttribute('aria-haspopup', 'menu');

  const sizes = [...new Set([200, 400, 600, 1000, 2000, pr.digest_tokens])].sort((a, b) => a - b);
  const budget = select(sizes.map((n) => ({ value: n, label: `${n} tokens` })), pr.digest_tokens, (v) => setPref({ digest_tokens: Number(v) }), 'input.dense');
  return [
    h('div.card.ws-card',
      switchRow('Use memory', 'Chats read your saved facts, and the model can save, search and delete them.',
        pr.memory_enabled, (v) => setPref({ memory_enabled: v })),
      switchRow('Save without asking (auto-memory)', 'Off: in Ask mode the model asks before it saves a memory. Deleting always asks.',
        pr.auto_memory, (v) => setPref({ auto_memory: v })),
      rest('mem', [h('label.ws-inline', h('span.body-m.grow', 'Memory budget in the system prompt'), budget), pr.digest_tokens !== BUDGET]),
      h('p.body-s.muted.ws-note', icon('info', 's16'), 'Memory is managed by you: it is not removed by the 28-day retention. Keys, passwords and tokens are refused.')),
    h('div.ws-add', input, h('button.btn.filled', { onclick: add }, icon('add'), 'Add')),
    h('div.ws-toolbar', isAdvanced() || q || data.memories.length > FEW ? h('div.search.dense.grow', icon('search'), search) : null, count, manage),
    list];
}

function memRow(m, reload) {
  const model = m.source === 'model';
  const edit = () => {
    const ta = h('textarea', { rows: 3, maxlength: 1000, 'aria-label': 'Memory' }); ta.value = m.text;
    dialog({ title: 'Edit memory', iconName: 'edit', body: field('', ta), actions: [{ label: 'Cancel', run: (x) => x.close() },
      { label: 'Save', kind: 'filled', run: async (x) => { if (await attempt(() => api(`/api/workspace/memory/${m.id}`, 'PUT', { text: ta.value }))) { x.close(); reload(); } } }] });
  };
  return h('div.ws-row', h('div.body-m.grow.ws-text', m.text),
    h('span.body-s.muted', { title: model ? 'Saved by the model' : 'Added by you' }, icon(model ? 'smart_toy' : 'badge', 's16'), ago(m.updated)),
    iconBtn('edit', 'Edit memory', edit, { title: 'Edit' }),
    iconBtn('delete', 'Delete memory', async () => { if (await attempt(() => api(`/api/workspace/memory/${m.id}`, 'DELETE'))) reload(); }, { title: 'Delete' }));
}
