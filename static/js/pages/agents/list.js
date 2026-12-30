// The Agent Studio's list: agent cards, new agent, import and delete. The Subagents list (subagents.js) is its second
// tab in Advanced mode; Simple mode has a link to it instead.

import { h, icon, S, api, put, refreshAgents, downloadUrl, shortModel } from '../../core.js';
import { toast, toastError, dialog, confirmDialog, menu, tabs, field, avatar, emptyState } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { canCode, canEdit, chatWith, go, isBuilder, talk } from './access.js';
import { discard } from './draft.js';
import { renderSubagents } from './subagents.js';

let listTab = 'agents';

function agentCard(a) {
  const editable = canEdit(a);
  return h('div.card.outlined.agent-card', { dataset: { agent: a.id } },
    h('div.row', avatar(a), h('div.grow', h('div.title-m.ellipsis', a.name), h('div.body-s.muted.ellipsis', a.model ? shortModel(a.model) : 'Uses each chat’s own model')),
      !editable ? null : h('button.icon-btn', { title: 'More', onclick: (e) => menu(e.currentTarget, [
        { label: 'Edit', icon: 'edit', run: () => go(`/agents/${a.id}`) },
        { label: 'Duplicate', icon: 'file_copy', run: async () => { try { const c = await api(`/api/agents/${a.id}/duplicate`, 'POST', {}); toast(`Created ${c.name}`); await refreshAgents(); } catch (err) { toastError(err); } } },
        { label: 'Export…', icon: 'file_download', run: () => downloadUrl(`/api/agents/${a.id}/export`) },
        'divider', { label: 'Delete…', icon: 'delete', danger: true, run: () => removeAgent(a) }], { alignRight: true }) }, icon('more_vert'))),
    h('p.body-m.agent-desc', a.description || 'No description yet.'),
    h('div.chips', h('span.chip.small.static' + (a.permission_mode === 'auto' ? '.warn' : '.tonal'), icon(a.permission_mode === 'auto' ? 'bolt' : a.permission_mode === 'plan' ? 'route' : 'shield'), a.permission_mode || 'ask'),
      a.counts.tools ? h('span.chip.small.static.tonal', icon('code'), `${a.counts.tools} custom tool${a.counts.tools > 1 ? 's' : ''}`) : null,
      a.counts.topics ? h('span.chip.small.static.tonal', icon('topic'), `${a.counts.topics} topic${a.counts.topics > 1 ? 's' : ''}`) : null,
      a.counts.knowledge ? h('span.chip.small.static.tonal', icon('menu_book'), `${a.counts.knowledge} knowledge base${a.counts.knowledge > 1 ? 's' : ''}`) : null),
    h('div.row', !editable && a.owner_id && !a.mine ? h('span.body-s.muted.ae-ro', icon('share'), 'Shared with you') : null, h('span.grow'),
      editable ? h('button.btn.small.text', { onclick: () => go(`/agents/${a.id}`) }, icon('edit'), 'Edit') : null,
      h('button.btn.small.tonal', { onclick: () => talk(a.id) }, icon('forum'), 'Talk')));
}
export async function removeAgent(a) {
  if (!(await confirmDialog({ title: `Delete ${a.name}?`, danger: true, confirm: 'Delete agent', message: 'The agent, its custom tools, topics and knowledge bases are removed. Its past sessions and metrics stay until they age out or you clear them.' }))) return;
  try { await api(`/api/agents/${a.id}`, 'DELETE'); discard(a.id); toast('Agent deleted'); await refreshAgents(); if (location.hash !== '#/agents') go('/agents'); } catch (e) { toastError(e); }
}
function importAgent() {
  const input = h('input', { type: 'file', accept: '.json,application/json', hidden: true, onchange: async () => {
    const f = input.files[0];
    if (!f) return;
    try {
      const r = await api('/api/agents/import', 'POST', JSON.parse(await f.text()));
      await refreshAgents();
      dialog({ title: `Imported ${r.agent.name}`, iconName: 'verified_user', body: h('div.col', r.notes.length ? r.notes.map((n) => h('div.banner.warn', icon('gpp_maybe'), n)) : h('p', 'The agent was imported.')),
        actions: [{ label: 'Close' }, { label: 'Review agent', kind: 'filled', run: (x) => { x.close(); go(`/agents/${r.agent.id}`); } }] });
    } catch (e) { toastError(e.message.includes('JSON') ? new Error('That file is not valid JSON.') : e); }
  } });
  document.body.append(input); input.click(); setTimeout(() => input.remove(), 60000);
}
/** New agent: a name and, in plain words, what it should do. Everything else is filled in on its page. */
function createAgent() {
  const name = h('input', { type: 'text', maxlength: 60, placeholder: 'e.g. Release notes writer', autofocus: true });
  const what = h('textarea', { rows: 4, placeholder: 'e.g. Turn a list of changes into short, friendly release notes.' });
  let busy = false;
  const create = async (d) => {
    if (busy) return;
    if (!name.value.trim()) { toast('Give the agent a name.'); name.focus(); return; }
    busy = true;
    try {
      const a = await api('/api/agents', 'POST', { name: name.value.trim(), icon: 'smart_toy', instructions: what.value.trim() });
      d.close(); await refreshAgents(); go(`/agents/${a.id}`);
    } catch (e) { busy = false; toastError(e); }
  };
  const d = dialog({ title: 'New agent', iconName: 'smart_toy',
    body: h('div.col', field('Name', name), field('What should it do? (optional)', what, 'You can change this, and pick a model, tools and files, on the next page.')),
    actions: [{ label: 'Start from a template', icon: 'auto_awesome', run: async (x) => { x.close(); try { await (await import('../studio/testing.js')).openTemplateGallery(); } catch (e) { toastError(e); } } }, 'spacer',
      { label: 'Cancel', run: (x) => x.close() }, { label: 'Create', kind: 'filled', run: create }] });
  name.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); create(d); } });
}

export function renderList(root) {
  root.textContent = '';
  const body = h('div.page-body');
  const builder = isBuilder();
  const simple = !isAdvanced();
  if (!builder) listTab = 'agents';
  const redraw = () => renderList(root);
  const subsOn = S.subagents.filter((s) => s.enabled).length;
  const t = builder && (!simple || listTab === 'subagents') ? tabs([{ id: 'agents', label: 'Agents', icon: 'smart_toy', count: S.agents.length }, { id: 'subagents', label: 'Subagents', icon: 'account_tree', count: subsOn }], listTab, (id) => { listTab = id; if (simple) redraw(); else draw(); }) : null;
  const draw = () => {
    body.textContent = '';
    if (listTab === 'subagents') return void put(body, renderSubagents(redraw));
    if (!builder && !S.agents.length) return void put(body, emptyState('smart_toy', 'No agents yet', 'Agents that are shared with you appear here.'));
    put(body, h('div.agent-grid',
      !canCode() ? null : h('div.card.filled.agent-card', h('div.row', h('img', { src: '/static/brand/icon.svg', width: 40, height: 40, alt: '', style: { borderRadius: '12px' } }),
        h('div.grow', h('div.title-m', 'Astrala'), h('div.body-s.muted', 'Default agent'))),
        h('p.body-m.agent-desc', simple ? 'Ordinary chat, with your general settings.' : 'Ordinary chat. Uses the global system prompt, tools and settings.'),
        h('div.row', h('span.grow'), h('button.btn.small.text', { onclick: async () => (await import('../../settings.js')).openSettings('generation') }, icon('settings'), 'Settings'),
          h('button.btn.small.tonal', { onclick: () => chatWith('default', () => go('/code')) }, icon('terminal'), 'Code'))),
      S.agents.map(agentCard),
      !builder ? null : h('button.card.outlined.action.agent-new', { onclick: createAgent }, icon('add_circle'), h('div.title-s', 'New agent'), h('div.body-s.muted', simple ? 'Say what it should do, then talk to it' : 'Give it instructions, tools, topics and knowledge'))));
    if (builder && simple) put(body, h('div', h('button.btn.small.text', { title: 'Helpers a model can hand part of a task to', onclick: () => { listTab = 'subagents'; redraw(); } }, icon('account_tree'),
      `Subagents (${S.settings.subagents_enabled === false ? 'off' : `${subsOn} on`})`)));
  };
  put(root, h('div.page-scroll', h('div.page-inner',
    builder ? h('header.page-head', h('div.grow', h('h1.headline', simple ? 'Agents' : 'Agent Studio'), h('p.body-m.muted', simple ? 'Assistants you set up for one job: say what each should do, give it files and tools, and talk to it.'
      : 'Purpose-built agents with their own instructions, tools, topics and knowledge. Open one to edit it with a test chat and an activity map beside it, or talk to it.')),
    h('button.btn.tonal', { onclick: importAgent }, icon('file_upload'), 'Import'), h('button.btn.filled', { onclick: createAgent }, icon('add'), 'New agent'))
      : h('header.page-head', h('div.grow', h('h1.headline', 'Agents'), h('p.body-m.muted', 'Agents shared with you. Talk to any of them.'))),
    t, body)));
  draw();
}
