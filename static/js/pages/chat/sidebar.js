// The conversation list: search, filters, folders, tags and each conversation's menu.

import { h, icon, put, shortModel, ago } from '../../core.js';
import { menu, promptDialog } from '../../ui.js';
import { baseName } from '../../code-env.js';
import { isAdvanced } from '../../mode.js';
import { agentOf, C, currentAgent, effectiveModel, els, isCode } from './state.js';
import { deleteChat, loadChats, openChat, setMeta } from './chats.js';

export const sideOpenKey = 'astrala.side';
async function editTags(c) {
  const v = await promptDialog({ title: 'Tags', iconName: 'sticky_note_2', label: 'Tags, separated by commas', value: (c.tags || []).join(', '), confirm: 'Save' });
  if (v === null) return;
  const tags = [...new Set(v.split(',').map((t) => t.trim()).filter(Boolean))].slice(0, 20);
  setMeta(c.id, { tags });
}
function moveToFolder(anchor, c) {
  const folders = (C.facets && C.facets.folders) || [];
  menu(anchor, [{ header: 'Move to folder' },
    ...folders.map((f) => ({ label: f.name, icon: 'folder', on: c.folder === f.name, run: () => setMeta(c.id, { folder: f.name }, `Moved to ${f.name}`) })),
    { label: 'New folder…', icon: 'add', run: async () => {
      const name = await promptDialog({ title: 'New folder', iconName: 'folder', label: 'Folder name', confirm: 'Move' });
      if (name && name.trim()) setMeta(c.id, { folder: name.trim().slice(0, 80) }, `Moved to ${name.trim()}`);
    } },
    c.folder ? { label: 'Remove from folder', icon: 'close', run: () => setMeta(c.id, { folder: '' }) } : null].filter(Boolean), { width: 280 });
}
/** Simple mode leaves out tags (unless it has some) and retention (unless a period is set, since that deletes). */
function chatMenu(anchor, c) {
  const advanced = isAdvanced();
  menu(anchor, [
    { label: c.pinned ? 'Unpin' : 'Pin', icon: 'push_pin', run: () => setMeta(c.id, { pinned: !c.pinned }) },
    { label: 'Move to folder…', sub: c.folder || 'Not in a folder', icon: 'folder', run: () => setTimeout(() => moveToFolder(anchor, c), 0) },
    advanced || (c.tags || []).length ? { label: 'Edit tags…', sub: (c.tags || []).join(', ') || 'No tags', icon: 'sticky_note_2', run: () => editTags(c) } : null,
    { label: c.archived ? 'Unarchive' : 'Archive', icon: 'inventory_2', run: () => setMeta(c.id, { archived: !c.archived }, c.archived ? 'Back in the conversation list' : 'Archived') },
    advanced || c.keep || C.retention ? { label: c.keep ? 'Keep past retention: on' : 'Keep past retention: off', sub: 'Kept conversations are not deleted by the retention period', icon: 'lock', on: !!c.keep,
      run: () => setMeta(c.id, { keep: !c.keep }, c.keep ? 'This conversation follows the retention period again' : 'Kept past the retention period') } : null,
    { label: 'Rename…', icon: 'edit', run: async () => {
      const t = await promptDialog({ title: 'Rename conversation', iconName: 'edit', label: 'Title', value: c.title || '', confirm: 'Rename' });
      if (t !== null && t.trim()) setMeta(c.id, { title: t.trim().slice(0, 200) });
    } },
    'divider',
    { label: 'Delete…', icon: 'delete', danger: true, run: () => deleteChat(c.id) },
  ].filter(Boolean), { width: 300 });
}
export function renderFilters() {
  const box = els.filters; const f = C.filter; const fc = C.facets || {};
  box.textContent = '';
  const chip = (label, iconName, on, run, title) => h('button.chip.small' + (on ? '.on' : ''), { onclick: run, title: title || label, 'aria-pressed': String(!!on) }, icon(iconName, 's16'), h('span.t', label));
  const folders = fc.folders || []; const tags = fc.tags || [];
  put(box,
    folders.length || f.folder ? chip(f.folder || 'Folder', 'folder', !!f.folder, (e) => menu(e.currentTarget, [{ header: 'Folder' },
      { label: 'All folders', on: !f.folder, run: () => { f.folder = ''; loadChats(); } },
      ...folders.map((x) => ({ label: x.name, sub: `${x.count}`, icon: 'folder', on: f.folder === x.name, run: () => { f.folder = x.name; loadChats(); } }))], { width: 240 })) : null,
    (isAdvanced() && tags.length) || f.tag ? chip(f.tag || 'Tag', 'sticky_note_2', !!f.tag, (e) => menu(e.currentTarget, [{ header: 'Tag' },
      { label: 'All tags', on: !f.tag, run: () => { f.tag = ''; loadChats(); } },
      ...tags.map((x) => ({ label: x.name, sub: `${x.count}`, icon: 'sticky_note_2', on: f.tag === x.name, run: () => { f.tag = x.name; loadChats(); } }))], { width: 240 })) : null,
    fc.archived || f.archived ? chip(f.archived ? 'Archived' : `Archived${fc.archived ? ` (${fc.archived})` : ''}`, 'inventory_2', f.archived, () => { f.archived = !f.archived; loadChats(); }, 'Show archived conversations') : null);
  box.hidden = !box.children.length;
}
export function renderList() {
  const box = els.list;
  box.textContent = '';
  const filtered = C.query || C.filter.folder || C.filter.tag || C.filter.archived;
  if (C.chat && C.chat._temporary) put(box, h('div.side-item.on.cx-temp-item', icon('visibility_off', 's20'), h('div.tx', h('div.h', 'Temporary chat'), h('div.s', 'Not saved'))));
  const a0 = currentAgent();
  els.sideTitle.textContent = isCode() ? 'Tasks' : `Conversations with ${a0 ? a0.name : 'this agent'}`;
  if (!C.chats.length) { put(box, h('div.empty', { style: { padding: '32px 12px' } }, icon(isCode() ? 'code' : 'forum'), h('div.body-m', filtered ? (isCode() ? 'No tasks match.' : 'No conversations match.') : isCode() ? 'No tasks yet.' : 'No conversations yet.'))); return; }
  let lastGroup = '';
  const now = Date.now() / 1000;
  // codetab: tasks are grouped by folder (most recently used folder first); an agent's conversations by time
  let rows = C.chats;
  if (isCode()) {
    const order = []; const by = new Map();
    for (const c of C.chats) { const k = c.pinned ? '\u0000pinned' : c.cwd || ''; if (!by.has(k)) { by.set(k, []); order.push(k); } by.get(k).push(c); }
    order.sort((x, y) => (x === '\u0000pinned' ? -1 : y === '\u0000pinned' ? 1 : 0));
    rows = order.flatMap((k) => by.get(k));
  }
  for (const c of rows) {
    const age = now - c.updated;
    if (isCode()) {
      const key = c.pinned ? '\u0000pinned' : c.cwd || '';
      if (key !== lastGroup) {
        put(box, h('div.side-group.code-folder', { title: c.pinned ? '' : c.cwd || 'Tasks without a chosen folder use the default from Settings' },
          icon(c.pinned ? 'push_pin' : c.cwd ? 'folder' : 'folder_open', 's16'), c.pinned ? 'Pinned' : c.cwd ? baseName(c.cwd) : 'Default folder'));
        lastGroup = key;
      }
    } else {
      const group = c.pinned ? 'Pinned' : age < 86400 ? 'Today' : age < 7 * 86400 ? 'This week' : 'Earlier';
      if (group !== lastGroup && (!C.query || c.pinned)) { put(box, h('div.side-group', group)); lastGroup = group; }
    }
    const a = agentOf(c.agent_id);
    const open = C.chat && C.chat.id === c.id;
    const model = open ? effectiveModel() : c.model;
    put(box, h('div.side-item.state' + (open ? '.on' : ''), { role: 'button', tabindex: 0, onclick: () => openChat(c.id),
      onkeydown: (e) => { if (e.key === 'Enter') openChat(c.id); } },
      h('div.tx', h('div.h', c.pinned ? icon('push_pin', 's16 cx-pin') : null, c.title || (isCode() ? 'New task' : 'New conversation')), c.snippet ? h('div.s', c.snippet) : null,
        h('div.s.side-meta', model ? h('span.side-model.adv-only', { title: model }, shortModel(model)) : null, h('span.ellipsis', `${ago(c.updated)}${c.folder ? ' · ' + c.folder : ''}`)),
        (c.tags || []).length ? h('div.s.cx-tags', c.tags.slice(0, 4).map((t) => h('span.cx-tag', t))) : null),
      h('button.icon-btn.small.del.cx-chat-menu', { title: 'Conversation options', 'aria-label': `Options for ${c.title || 'conversation'}`,
        onclick: (e) => { e.stopPropagation(); chatMenu(e.currentTarget, c); }, onkeydown: (e) => e.stopPropagation() }, icon('more_vert'))));
  }
  if (C.chats.length < C.total) put(box, h('button.btn.text.small.cx-more', { onclick: () => loadChats(true) }, icon('expand_more'), `Show more (${C.total - C.chats.length})`));
}
export function toggleSide() {
  if (innerWidth <= 900) els.root.classList.toggle('side-open-mobile');
  else { const open = !els.root.classList.contains('side-open'); els.root.classList.toggle('side-open', open); localStorage.setItem(sideOpenKey, open ? '1' : '0'); }
}
