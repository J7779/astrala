// Agent Studio: list, create, edit, duplicate, import/export and delete purpose-built agents.
// Each agent has instructions, model and generation settings, a permission mode, tools
// (built-in, MCP, custom Python tools with a test runner), topics, knowledge bases and starters.
// The Subagents tab configures the helpers any agent can delegate to.
// Agent entry (#/agents/<id>): settings on the left, a docked "Test your agent" panel (conversation + activity map,
// studio/testing.js mountTestPanel) on the right. #/agents/<id>/chat[/<chat id>] is a stored conversation with the agent
// (chat.js embedAgentChat, seam 2). Accounts that may not edit an agent (role "user", or someone else's shared agent)
// get "Talk" only: no editor, no draft test, no trace.

import { $, h, icon, S, api, on, emit, bytes, num, duration, ago, shortModel, refreshAgents, debounce, downloadUrl, uid, put, BOOT, loadCss } from '../core.js';
import { toast, toastError, dialog, confirmDialog, promptDialog, menu, tabs, segmented, select, field, switchEl, switchRow, progress, avatar, emptyState } from '../ui.js';
import * as appMod from '../app.js';

const go = (path) => appMod.go(path);
const serverMode = () => !!(BOOT.config && BOOT.config.mode === 'server');
const me = () => BOOT.me || {};
/** May this account change agents at all (builder or admin; everyone in local mode)? */
const isBuilder = () => !serverMode() || !!(me().is_builder || me().is_admin);
/** May this account edit this agent (list entry or full agent)? Mirrors access.can_edit_agent on the server. */
const canEdit = (a) => !!a && !a.read_only && (!serverMode() || !!me().is_admin || (!!me().is_builder && (a.mine === true || a.owner_id === me().id)));
const canCode = () => !serverMode() || !!me().is_admin;
const talk = (id) => go(`/agents/${id}/chat`);

let root; let view = 'list'; let listTab = 'agents';
let A = null; let saved = ''; let editorTab = 'overview'; let embedInfo = null; let kbState = {};
const MODES = [{ value: 'ask', label: 'Ask', icon: 'shield' }, { value: 'auto', label: 'Auto', icon: 'bolt' }, { value: 'plan', label: 'Plan', icon: 'route' }];
const dirty = () => A && JSON.stringify(A) !== saved;

// Extension tabs: static/js/pages/studio/<name>.js exporting
//   export const tab = { id, label, icon, count?(A), render(el, A, ctx) }   (ctx: { isDirty, save, reload })
const STUDIO_EXT = ['flows', 'actions', 'testing', 'knowledgex'];
let EXT_TABS = [];
const loadStudioExt = () => Promise.all(STUDIO_EXT.map((n) => import(`./studio/${n}.js`).then((m) => m.tab).catch(() => null)))
  .then((list) => { EXT_TABS = list.filter(Boolean); });
function extTab(t) {
  const el = h('div');
  Promise.resolve(t.render(el, A, { isDirty: dirty, save, reload: () => openEditor(A.id, t.id), openPanel: () => setPanel(true) })).catch((e) => toastError(e));
  return el;
}

export async function mount(el) { root = el; loadCss('/static/css/studiotest.css'); await loadStudioExt(); on('agents', () => { if (S.page === 'agents' && view === 'list') renderList(); }); }
export async function show(params) {
  if (params[0] && params[1] === 'chat') { await openChat(params[0], params[2] || null); return; }
  releaseChat();
  if (params[0]) { await openEditor(params[0], params[1]); } else { view = 'list'; A = null; await refreshAgents().catch(() => {}); renderList(); }
}
export function hide() { releaseChat(); if (shell && shell.el) shell.el.classList.remove('sheet-open'); }

// ------------------------------------------------------------------ stored conversation (seam 2)
let chatMod = null; let chatHosted = false; let chatOff = [];
function releaseChat() {
  for (const off of chatOff) off();
  chatOff = [];
  if (!chatHosted) return;
  chatHosted = false;
  try { if (chatMod && typeof chatMod.releaseAgentChat === 'function') chatMod.releaseAgentChat(); } catch (e) { console.error(e); }
}
async function openChat(id, chatId) {
  let a;
  try { a = await api(`/api/agents/${id}`); } catch (e) { toastError(e); go('/agents'); return; }
  if (!chatMod) { try { chatMod = await import('./chat.js'); } catch (e) { console.error(e); chatMod = null; } }
  if (!chatMod || typeof chatMod.embedAgentChat !== 'function') {
    // The chat page cannot be embedded in this build yet: editors get the docked test panel instead.
    if (canEdit(a)) { history.replaceState(null, '', `#/agents/${id}`); await openEditor(id, null, true); toast('Stored conversations open here once the chat can be embedded; the test panel is open instead.'); return; }
    if (typeof appMod.chatWith === 'function') { appMod.chatWith(id); return; }
    view = 'chat'; root.textContent = '';
    put(root, h('div.page-scroll', h('div.page-inner', emptyState('forum', 'Conversations are not available', 'This build cannot open a conversation with an agent here yet.'))));
    return;
  }
  releaseChat();
  view = 'chat'; A = null; root.textContent = '';
  const host = h('div.ae-chat-host');
  // Activity (seam 3): the same map, drawn from the run events this conversation already streams to this account
  // (no trace-only details: no system prompt, no per-base searches).
  const mapHost = h('div.stp-maphost');
  const side = h('aside.ae-chat-act', { hidden: true, 'aria-label': 'Activity' },
    h('div.ae-ph', icon('account_tree'), h('h2', 'Activity'), h('button.icon-btn', { title: 'Close activity', 'aria-label': 'Close activity', onclick: () => { side.hidden = true; actBtn.setAttribute('aria-pressed', 'false'); actBtn.focus(); } }, icon('close'))), mapHost);
  let map = null;
  const actBtn = h('button.btn.text.ae-toggle', { 'aria-pressed': 'false', title: 'What the agent did for each message, live', onclick: async () => {
    if (!map) {
      loadCss('/static/css/activity.css');
      const Activity = (await import('./studio/activity.js')).default;
      map = Activity.create(mapHost, { emptyText: 'Send a message: the steps of each reply appear here as they happen. Details only the test panel records (system prompt, searches per knowledge base) are not shown here.' });
      const mine = (d) => d && String(d.agentId || '') === String(id);
      chatOff.push(on('run-start', (d) => { if (mine(d)) map.begin(d.text || null); }),
        on('run-event', (d) => { if (mine(d) && d.ev) map.push(d.ev); }),
        on('run-end', (d) => { if (mine(d)) map.done(); }));
    }
    side.hidden = !side.hidden; actBtn.setAttribute('aria-pressed', String(!side.hidden));
  } }, icon('account_tree'), 'Activity');
  put(root, h('div.ae-chat',
    h('header.ae-chat-head', h('button.icon-btn', { title: 'All agents', 'aria-label': 'All agents', onclick: () => go('/agents') }, icon('arrow_back')),
      avatar(a), h('div.grow', h('div.title-m.ellipsis', a.name), h('div.body-s.muted', 'Conversation with this agent')),
      actBtn, canEdit(a) ? h('button.btn.tonal', { onclick: () => go(`/agents/${id}`) }, icon('edit'), 'Edit agent') : null),
    h('div.ae-chat-row', host, side)));
  try { await chatMod.embedAgentChat(host, { agentId: id, chatId }); chatHosted = true; } catch (e) { toastError(e); }
}

// ------------------------------------------------------------------ list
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
async function removeAgent(a) {
  if (!(await confirmDialog({ title: `Delete ${a.name}?`, danger: true, confirm: 'Delete agent', message: 'The agent, its custom tools, topics and knowledge bases are removed. Its past sessions and metrics stay until they age out or you clear them.' }))) return;
  try { await api(`/api/agents/${a.id}`, 'DELETE'); toast('Agent deleted'); await refreshAgents(); if (view !== 'list') go('/agents'); } catch (e) { toastError(e); }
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
async function createAgent() {
  const name = await promptDialog({ title: 'New agent', label: 'Name', placeholder: 'e.g. Release notes writer', confirm: 'Create', iconName: 'smart_toy' });
  if (!name || !name.trim()) return;
  try { const a = await api('/api/agents', 'POST', { name: name.trim(), icon: 'smart_toy' }); await refreshAgents(); go(`/agents/${a.id}`); } catch (e) { toastError(e); }
}
function renderList() {
  root.textContent = '';
  const body = h('div.page-body');
  const builder = isBuilder();
  if (!builder) listTab = 'agents';
  const t = builder ? tabs([{ id: 'agents', label: 'Agents', icon: 'smart_toy', count: S.agents.length }, { id: 'subagents', label: 'Subagents', icon: 'account_tree', count: S.subagents.filter((s) => s.enabled).length }], listTab, (id) => { listTab = id; draw(); }) : null;
  const draw = () => {
    body.textContent = '';
    if (listTab === 'subagents') return void put(body, renderSubagents());
    if (!builder && !S.agents.length) return void put(body, emptyState('smart_toy', 'No agents yet', 'Agents that are shared with you appear here.'));
    put(body, h('div.agent-grid',
      !canCode() ? null : h('div.card.filled.agent-card', h('div.row', h('img', { src: '/static/brand/icon.svg', width: 40, height: 40, alt: '', style: { borderRadius: '12px' } }),
        h('div.grow', h('div.title-m', 'Astrala'), h('div.body-s.muted', 'Default agent'))),
        h('p.body-m.agent-desc', 'Ordinary chat. Uses the global system prompt, tools and settings.'),
        h('div.row', h('span.grow'), h('button.btn.small.text', { onclick: async () => (await import('../settings.js')).openSettings('generation') }, icon('settings'), 'Settings'),
          h('button.btn.small.tonal', { onclick: () => (typeof appMod.chatWith === 'function' ? appMod.chatWith('default') : go('/code')) }, icon('terminal'), 'Code'))),
      S.agents.map(agentCard),
      !builder ? null : h('button.card.outlined.action.agent-new', { onclick: createAgent }, icon('add_circle'), h('div.title-s', 'New agent'), h('div.body-s.muted', 'Give it instructions, tools, topics and knowledge'))));
  };
  put(root, h('div.page-scroll', h('div.page-inner',
    builder ? h('header.page-head', h('div.grow', h('h1.headline', 'Agent Studio'), h('p.body-m.muted', 'Purpose-built agents with their own instructions, tools, topics and knowledge. Open one to edit it with a test chat and an activity map beside it, or talk to it.')),
      h('button.btn.tonal', { onclick: importAgent }, icon('file_upload'), 'Import'), h('button.btn.filled', { onclick: createAgent }, icon('add'), 'New agent'))
      : h('header.page-head', h('div.grow', h('h1.headline', 'Agents'), h('p.body-m.muted', 'Agents shared with you. Talk to any of them.'))),
    t, body)));
  draw();
}

// ------------------------------------------------------------------ subagents
function renderSubagents() {
  const box = h('div.col.gap16');
  const saveAll = async () => { try { S.subagents = (await api('/api/subagents', 'PUT', { subagents: S.subagents })).subagents; emit('agents'); } catch (e) { toastError(e); } };
  const edit = (s, isNew) => {
    const d = { ...s, tools: s.tools ? [...s.tools] : null };
    const name = h('input', { type: 'text', value: d.name, placeholder: 'lowercase-name' });
    const desc = h('textarea', { rows: 2, placeholder: 'When should the main model use this subagent?' }); desc.value = d.description;
    const prompt = h('textarea', { rows: 6 }); prompt.value = d.system_prompt;
    const model = select([{ value: '', label: 'Same model as the main agent (recommended)' }, ...S.models.filter((m) => !m.embedding).map((m) => ({ value: m.id, label: `${m.provider_label} · ${m.label}` }))], d.model);
    const toolBox = h('div.check-grid');
    const all = S.tools.filter((t) => t.name !== 'delegate');
    const drawTools = () => { toolBox.textContent = ''; for (const t of all) put(toolBox, h('label.check', h('input.cb', { type: 'checkbox', checked: d.tools === null || d.tools.includes(t.name), onchange: (e) => { if (d.tools === null) d.tools = all.map((x) => x.name); d.tools = e.target.checked ? [...new Set([...d.tools, t.name])] : d.tools.filter((x) => x !== t.name); } }), h('span', t.label), t.read_only ? null : h('span.chip.small.static.warn', 'writes'))); };
    drawTools();
    dialog({ title: isNew ? 'New subagent' : `Subagent · ${s.name}`, iconName: 'account_tree', size: 'wide',
      body: h('div.col', h('div.grid2', field('Name', name, 'The main model refers to it by this name.'), field('Model', model, 'A different model means swapping models mid-task.')),
        field('Description', desc, 'Shown to the main model so it knows when to delegate.'), field('System prompt', prompt),
        h('div.section-title', 'Allowed tools'), toolBox, h('div.body-s.muted', 'Approvals still apply inside subagents, with the same permission mode as the chat.')),
      actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Save', kind: 'filled', run: async (x) => {
        Object.assign(d, { name: name.value.trim(), description: desc.value, system_prompt: prompt.value, model: model.value });
        if (!d.name) { toast('Give the subagent a name.'); return; }
        if (isNew) S.subagents.push(d); else Object.assign(s, d);
        await saveAll(); x.close(); renderList();
      } }] });
  };
  put(box, h('div.row.wrap', h('p.body-m.muted.grow', 'Subagents are helpers the main model can hand a task to through the delegate tool. Each works on its own with its own prompt and tools and reports back; its activity shows nested in the chat.'),
    switchRow('Let models delegate', '', S.settings.subagents_enabled !== false, async (v) => { const { patchSettings } = await import('../core.js'); patchSettings({ subagents_enabled: v }); }),
    h('button.btn.filled', { onclick: () => edit({ name: '', description: '', system_prompt: '', tools: ['read_file', 'list_directory', 'glob', 'grep'], model: '', enabled: true }, true) }, icon('add'), 'New subagent')));
  put(box, h('div.card.outlined.model-list', S.subagents.length ? S.subagents.map((s) => h('div.model-row',
    h('span.model-ico', icon('account_tree')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s.mono', s.name), s.model ? h('span.chip.small.static.tonal', shortModel(s.model)) : null,
      h('span.chip.small.static.tonal', s.tools === null ? 'all tools' : `${s.tools.length} tools`)), h('div.body-s.muted', s.description)),
    switchEl(s.enabled, async (v) => { s.enabled = v; await saveAll(); }, { label: `Enable ${s.name}` }),
    h('button.icon-btn', { title: 'Edit', onclick: () => edit(s, false) }, icon('edit')),
    h('button.icon-btn', { title: 'Delete', onclick: async () => { if (await confirmDialog({ title: `Delete subagent ${s.name}?`, danger: true, confirm: 'Delete' })) { S.subagents = S.subagents.filter((x) => x !== s); await saveAll(); renderList(); } } }, icon('delete'))))
    : emptyState('account_tree', 'No subagents', 'Add one, or restore the defaults.')));
  put(box, h('div.row', h('button.btn.text', { onclick: async () => { const r = await api('/api/subagents'); if (await confirmDialog({ title: 'Restore the default subagents?', message: 'Replaces the list with explorer, coder, researcher and reviewer.', confirm: 'Restore' })) { S.subagents = JSON.parse(JSON.stringify(r.defaults)); await saveAll(); renderList(); } } }, icon('restart_alt'), 'Restore defaults')));
  return box;
}

// ------------------------------------------------------------------ editor
async function openEditor(id, tabName, openPanel) {
  let a;
  try { a = await api(`/api/agents/${id}`); } catch (e) { toastError(e); go('/agents'); return; }
  if (!canEdit(a)) { history.replaceState(null, '', `#/agents/${id}/chat`); await openChat(id, null); return; }   // users: Talk only
  A = a;
  if (!embedInfo) await api('/api/embeddings').then((r) => { embedInfo = r; }).catch(() => {});
  saved = JSON.stringify(A); view = 'edit'; kbState = {};
  if (tabName && tabName !== 'chat') editorTab = tabName;
  if (editorTab === 'testing' && !EXT_TABS.some((t) => t.id === 'testing')) editorTab = 'overview';
  renderEditor();
  if (openPanel) setPanel(true);
}

// ------------------------------------------------------------------ entry shell: settings | resizer | "Test your agent"
let shell = null;          // { id, el, main, panel, resizer, body, api }
const NARROW = matchMedia('(max-width: 900px)');
const PANEL_MIN = 320;
const panelWidth = () => Math.max(PANEL_MIN, +(localStorage.getItem('astrala.ae.width') || 440) || 440);
const panelPref = () => localStorage.getItem('astrala.ae.open') !== '0';
function panelShown() { return !!shell && (NARROW.matches ? shell.el.classList.contains('sheet-open') : !shell.panel.hidden); }
function setPanel(open) {
  if (!shell) return;
  if (NARROW.matches) { shell.el.classList.toggle('sheet-open', open); shell.panel.hidden = false; }
  else { localStorage.setItem('astrala.ae.open', open ? '1' : '0'); shell.panel.hidden = !open; shell.resizer.hidden = !open; }
  const b = $('#ae-toggle', root); if (b) b.setAttribute('aria-pressed', String(panelShown()));
  if (open && shell.api) setTimeout(() => shell.api.focusInput(), 0);
}
function applyWidth(w) {
  const max = Math.max(PANEL_MIN, Math.floor(shell.el.getBoundingClientRect().width - 400) || 1200);   // settings keep ≥ 400 px
  w = Math.min(Math.max(PANEL_MIN, Math.round(w)), max);
  shell.panel.style.setProperty('--ae-w', `${w}px`);
  shell.resizer.setAttribute('aria-valuenow', String(w)); shell.resizer.setAttribute('aria-valuemax', String(max));
  localStorage.setItem('astrala.ae.width', String(w));
}
function buildShell() {
  const main = h('div.ae-main');
  const body = h('div.ae-pb');
  const panel = h('aside.ae-panel#ae-panel', { 'aria-label': 'Test your agent' },
    h('div.ae-ph', icon('science'), h('h2', 'Test your agent'), h('button.icon-btn', { title: 'Close the test panel', 'aria-label': 'Close the test panel', onclick: () => setPanel(false) }, icon('close'))), body);
  const resizer = h('div.ae-resizer', { role: 'separator', tabindex: 0, 'aria-orientation': 'vertical', 'aria-label': 'Resize the test panel', 'aria-controls': 'ae-panel', 'aria-valuemin': String(PANEL_MIN) });
  const el = h('div.ae', main, resizer, panel);
  shell = { id: A.id, el, main, panel, resizer, body, api: null };
  resizer.addEventListener('pointerdown', (e) => {
    e.preventDefault(); resizer.setPointerCapture(e.pointerId); resizer.classList.add('drag');
    const move = (ev) => applyWidth(el.getBoundingClientRect().right - ev.clientX);
    const up = () => { resizer.classList.remove('drag'); resizer.removeEventListener('pointermove', move); resizer.removeEventListener('pointerup', up); resizer.removeEventListener('pointercancel', up); };
    resizer.addEventListener('pointermove', move); resizer.addEventListener('pointerup', up); resizer.addEventListener('pointercancel', up);
  });
  resizer.addEventListener('keydown', (e) => {
    const w = panel.getBoundingClientRect().width;
    const step = e.shiftKey ? 64 : 16;
    if (e.key === 'ArrowLeft') applyWidth(w + step); else if (e.key === 'ArrowRight') applyWidth(w - step);
    else if (e.key === 'Home') applyWidth(PANEL_MIN); else if (e.key === 'End') applyWidth(99999); else return;
    e.preventDefault();
  });
  el.addEventListener('keydown', (e) => { if (e.key === 'Escape' && NARROW.matches && el.classList.contains('sheet-open') && !e.defaultPrevented && panel.contains(e.target)) setPanel(false); });
  root.textContent = '';
  put(root, el);
  applyWidth(panelWidth());
  panel.hidden = NARROW.matches ? false : !panelPref(); resizer.hidden = panel.hidden;
  import('./studio/testing.js').then((m) => {
    if (shell && shell.el === el && typeof m.mountTestPanel === 'function') shell.api = m.mountTestPanel(body, { agent: () => A, isDirty: dirty, save });
  }).catch((e) => { put(body, h('div.banner.warn', icon('error'), `The test panel could not load: ${e.message}`)); });
}
NARROW.addEventListener('change', () => { if (!shell) return; shell.el.classList.remove('sheet-open'); shell.panel.hidden = NARROW.matches ? false : !panelPref(); shell.resizer.hidden = shell.panel.hidden; const b = $('#ae-toggle', root); if (b) b.setAttribute('aria-pressed', String(panelShown())); });
async function save(quiet) {
  try {
    A = await api(`/api/agents/${A.id}`, 'PUT', A);
    saved = JSON.stringify(A);
    await refreshAgents();
    if (!quiet) toast('Agent saved');
    updateSaveState();
    return true;
  } catch (e) { toastError(e); return false; }
}
function updateSaveState() {
  const b = $('#agent-save', root);
  if (b) { b.disabled = !dirty(); b.lastChild.textContent = dirty() ? 'Save' : 'Saved'; }
  if (shell && shell.api) shell.api.refreshDirty();
}
const mark = () => updateSaveState();
function bind(obj, key, el, parse) { el.addEventListener('input', () => { obj[key] = parse ? parse(el.value) : el.value; mark(); }); return el; }

function renderEditor() {
  if (!shell || shell.id !== A.id || !shell.el.isConnected) buildShell();
  shell.main.textContent = '';
  const body = h('div.page-body');
  const sections = [
    { id: 'overview', label: 'Overview', icon: 'badge' }, { id: 'instructions', label: 'Instructions', icon: 'edit_note' },
    { id: 'model', label: 'Model', icon: 'tune' }, { id: 'tools', label: 'Tools', icon: 'build', count: A.custom_tools.length || null },
    { id: 'topics', label: 'Topics', icon: 'topic', count: A.topics.length || null }, { id: 'knowledge', label: 'Knowledge', icon: 'menu_book', count: A.knowledge.length || null },
    { id: 'starters', label: 'Starters', icon: 'lightbulb', count: A.starters.length || null },
    ...EXT_TABS.map((t) => ({ id: t.id, label: t.label, icon: t.icon, count: t.count ? t.count(A) : null })),
    { id: 'publish', label: 'Publish', icon: 'public' }];
  const t = tabs(sections, editorTab, (id) => { editorTab = id; history.replaceState(null, '', `#/agents/${A.id}/${id}`); draw(); });
  const draw = () => { body.textContent = ''; put(body, ({ overview, instructions, model: modelTab, tools: toolsTab, topics: topicsTab, knowledge: knowledgeTab, starters: startersTab, publish: publishTab }[editorTab] || (() => extTab(EXT_TABS.find((t) => t.id === editorTab) || EXT_TABS[0])))()); };
  const title = h('h1.headline.ellipsis', A.name);
  put(shell.main, h('div.page-inner',
    h('header.page-head.editor-head', h('button.icon-btn', { title: 'All agents', 'aria-label': 'All agents', onclick: async () => { if (dirty() && !(await confirmDialog({ title: 'Discard unsaved changes?', confirm: 'Discard', danger: true }))) return; go('/agents'); } }, icon('arrow_back')),
      h('span#agent-avatar', avatar(A)), h('div.grow', title, h('p.body-s.muted', 'Studio agent')),
      h('button.btn.text', { title: 'A stored conversation with this agent (saves your changes first)', onclick: async () => { if (dirty() && !(await save(true))) return; talk(A.id); } }, icon('forum'), 'Open conversation'),
      h('button.btn.tonal.ae-toggle#ae-toggle', { 'aria-pressed': String(panelShown()), 'aria-controls': 'ae-panel', title: 'Show or hide the “Test your agent” panel', onclick: () => setPanel(!panelShown()) }, icon('science'), 'Test'),
      h('button.btn.filled#agent-save', { onclick: () => save() }, icon('save'), 'Saved')),
    t, body));
  root._title = title;
  draw(); updateSaveState();
}

// The Publish tab lives in its own module, loaded the first time it is opened.
function publishTab() {
  const el = h('div');
  import('./publish.js').then((m) => m.render(el, A, { isDirty: dirty, save })).catch((e) => toastError(e));
  return el;
}

function overview() {
  const name = bind(A, 'name', h('input', { type: 'text', value: A.name, maxlength: 60 }));
  name.addEventListener('input', () => { root._title.textContent = A.name || 'Untitled'; });
  const desc = bind(A, 'description', h('textarea', { rows: 2, maxlength: 500, placeholder: 'One or two sentences on what this agent is for.' })); desc.value = A.description;
  const cwd = bind(A, 'cwd', h('input.mono', { type: 'text', value: A.cwd, placeholder: `Default: ${S.settings.cwd || ''}`, spellcheck: 'false' }));
  const refreshAvatar = () => { const s = $('#agent-avatar', root); s.textContent = ''; put(s, avatar(A)); icons.querySelectorAll('button').forEach((b) => b.classList.toggle('on', b.dataset.v === A.icon)); colors.querySelectorAll('button').forEach((b) => b.classList.toggle('on', b.dataset.v === A.color)); mark(); };
  const icons = h('div.icon-grid', (S.agentMeta.icons || []).map((i) => h('button.icon-btn' + (i === A.icon ? '.on' : ''), { dataset: { v: i }, title: i.replace(/_/g, ' '), onclick: () => { A.icon = i; refreshAvatar(); } }, icon(i))));
  const colors = h('div.color-row', (S.agentMeta.colors || []).map((c) => h('button.swatch' + (c === A.color ? '.on' : ''), { dataset: { v: c }, style: { background: c }, title: c, onclick: () => { A.color = c; refreshAvatar(); } })));
  const mode = segmented(MODES, A.permission_mode, async (v) => {
    if (v === 'auto' && !(await confirmDialog({ title: 'Make Auto this agent’s default?', iconName: 'bolt', danger: true, confirm: 'Use Auto',
      message: 'Chats with this agent will start in Auto mode: its tools, including file writes, terminal commands and custom tools, run without asking. You can still switch mode in any chat.' }))) return false;
    A.permission_mode = v; mark();
  }, 'mode-seg');
  return h('div.editor-cols',
    h('div.col.gap16', h('div.card.outlined.col', field('Name', name), field('Description', desc, 'Shown on the agent card and at the top of a new chat.'),
      h('div.field', h('span.lab', 'Icon'), icons), h('div.field', h('span.lab', 'Colour'), colors))),
    h('div.col.gap16',
      h('div.card.outlined.col', h('div.title-s', 'Permission mode'), mode,
        h('div.body-s.muted', 'Ask: approve file writes, commands, web fetches, MCP and custom tools. Auto: nothing needs approval. Plan: read-only tools only.'),
        field('Working directory', cwd, 'Where relative paths and commands start. Empty uses the global setting.')),
      h('div.card.outlined.col', h('div.title-s', 'Manage'),
        h('div.row.wrap', h('button.btn.small.tonal', { onclick: async () => { if (dirty()) await save(true); downloadUrl(`/api/agents/${A.id}/export`); } }, icon('file_download'), 'Export'),
          h('button.btn.small.tonal', { onclick: async () => { const c = await api(`/api/agents/${A.id}/duplicate`, 'POST', {}); await refreshAgents(); toast(`Created ${c.name}`); go(`/agents/${c.id}`); } }, icon('file_copy'), 'Duplicate'),
          h('button.btn.small.tonal', { onclick: () => go('/analytics') }, icon('monitoring'), 'Analytics'),
          h('button.btn.small.text.danger', { onclick: () => removeAgent(A) }, icon('delete'), 'Delete')),
        h('div.body-s.muted', `Created ${ago(A.created)} · updated ${ago(A.updated)}`))));
}
function instructions() {
  const ta = bind(A, 'instructions', h('textarea.instructions', { rows: 20, placeholder: 'You are …\n\nDescribe the role, what the agent should and should not do, the tone, and how to use its tools and knowledge.' }));
  ta.value = A.instructions;
  return h('div.col.gap8', h('p.body-m.muted', 'The agent’s system prompt. A chat can still override it for itself from the inspector.'), ta,
    h('div.body-s.muted', 'Rules files (AGENTS.md / CLAUDE.md) in the working directory, the environment summary and any matched topic or knowledge excerpts are added after these instructions.'));
}
function modelTab() {
  const s = A.settings;
  const numField = (key, label, attrs, help) => {
    const el = h('input', { type: 'number', value: s[key] ?? '', placeholder: `Default (${S.settings[key]})`, ...attrs });
    el.addEventListener('input', () => { if (el.value === '') delete s[key]; else s[key] = +el.value; mark(); });
    return field(label, el, help);
  };
  const model = select([{ value: '', label: 'Not fixed: each chat chooses its model' }, ...S.models.filter((m) => !m.embedding).map((m) => ({ value: m.id, label: `${m.provider_label} · ${m.label}` }))], A.model, (v) => { A.model = v; mark(); });
  const reasoning = select([{ value: '', label: `Default (${S.settings.reasoning})` }, { value: 'off', label: 'Off' }, { value: 'low', label: 'Low' }, { value: 'high', label: 'High' }, { value: 'xhigh', label: 'Max' }], s.reasoning || '', (v) => { if (v) s.reasoning = v; else delete s.reasoning; mark(); });
  return h('div.col.gap16', h('div.card.outlined.col', field('Model', model, 'A fixed model is always used in chats with this agent, and the model picker is locked there. It loads automatically, on whichever backend it lives.')),
    h('div.card.outlined.col', h('div.title-s', 'Generation settings'), h('div.body-s.muted', 'Leave a field empty to inherit from the model’s preset or the global settings.'),
      h('div.grid3', numField('temperature', 'Temperature', { step: 0.05, min: 0, max: 2 }), numField('top_p', 'Top P', { step: 0.01, min: 0, max: 1 }), numField('top_k', 'Top K', { step: 1, min: 0 }),
        numField('max_tokens', 'Max output tokens', { step: 256, min: 16 }), numField('max_steps', 'Max tool steps per reply', { step: 1, min: 1 }), field('Reasoning effort', reasoning))));
}

// ---- tools
function toolsTab() {
  const box = h('div.col.gap16');
  const all = S.tools;
  // Management tools (astrala_*) let an agent change Astrala itself: never part of "all", only ticked by name.
  const isMgmt = (t) => /^astrala_/.test(t.name);
  const mgmt = all.filter(isMgmt); const plain = all.filter((t) => !isMgmt(t));
  const builtin = plain.filter((t) => t.source === 'built-in'); const mcp = plain.filter((t) => t.source !== 'built-in');
  const listBox = h('div.col.gap8');
  const drawList = () => {
    listBox.textContent = '';
    if (A.tools === null) { put(listBox, h('div.body-s.muted', `All ${plain.length} tools that are enabled in Settings are available to this agent, including MCP tools added later.`),
      mgmt.length ? h('div.body-s.muted', 'Management tools (create and configure agents, knowledge, tests and more) are not included. Choose "Only selected" to give this agent some of them.') : null); return; }
    const group = (title, items) => items.length ? [title ? h('div.label-m.muted', title) : null, h('div.check-grid', items.map((t) => h('label.check', { title: t.description },
      h('input.cb', { type: 'checkbox', checked: A.tools.includes(t.name), onchange: (e) => { A.tools = e.target.checked ? [...A.tools, t.name] : A.tools.filter((x) => x !== t.name); mark(); } }),
      h('span', t.label), t.needs_approval ? h('span.chip.small.static.tonal', 'asks') : null, t.read_only ? null : h('span.chip.small.static.warn', 'writes'))))] : null;
    put(listBox, group('Built-in', builtin), group('MCP servers', mcp),
      mgmt.length ? [h('div.label-m.muted', 'Astrala management'), h('div.body-s.muted', 'These let the agent change Astrala itself, within what your account may do. Every change asks for approval and is recorded in Settings → Management tools.')] : null,
      group('', mgmt));
  };
  drawList();
  put(box, h('div.card.outlined.col',
    switchRow('Tools', 'Let this agent call tools at all.', A.tools_enabled, (v) => { A.tools_enabled = v; mark(); }),
    h('div.row.wrap', h('div.title-s.grow', 'Built-in and MCP tools'), segmented([{ value: 'all', label: 'All enabled tools' }, { value: 'some', label: 'Only selected' }], A.tools === null ? 'all' : 'some',
      (v) => { A.tools = v === 'all' ? null : plain.filter((t) => t.enabled).map((t) => t.name); mark(); drawList(); })),
    listBox));
  // subagents
  const subs = S.subagents.filter((s) => s.enabled);
  put(box, h('div.card.outlined.col', h('div.row.wrap', h('div.grow', h('div.title-s', 'Subagents'), h('div.body-s.muted', 'Helpers this agent may delegate to.')),
    segmented([{ value: 'all', label: 'All enabled' }, { value: 'some', label: 'Only selected' }, { value: 'none', label: 'None' }], A.subagents === null ? 'all' : A.subagents.length ? 'some' : 'none',
      (v) => { A.subagents = v === 'all' ? null : v === 'none' ? [] : subs.map((s) => s.id); mark(); go(`/agents/${A.id}/tools`); renderEditor(); })),
    A.subagents && A.subagents.length ? h('div.check-grid', subs.map((s) => h('label.check', { title: s.description }, h('input.cb', { type: 'checkbox', checked: A.subagents.includes(s.id), onchange: (e) => { A.subagents = e.target.checked ? [...A.subagents, s.id] : A.subagents.filter((x) => x !== s.id); mark(); } }), h('span.mono', s.name)))) : null));
  // custom tools
  const custom = h('div.card.outlined.col', h('div.row.wrap', h('div.grow', h('div.title-s', 'Custom tools'), h('div.body-s.muted', 'Python functions you write here. Each call runs in its own process with a timeout.')),
    h('button.btn.small.filled', { onclick: () => editTool(null) }, icon('add'), 'New tool')));
  if (!A.custom_tools.length) put(custom, h('div.body-s.muted', 'No custom tools yet.'));
  A.custom_tools.forEach((t, i) => put(custom, h('div.model-row',
    h('span.model-ico', icon('code')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s.mono', t.name), !t.trusted ? h('span.chip.small.static.warn', icon('gpp_maybe'), 'imported: review before use') : null, t.needs_approval ? h('span.chip.small.static.tonal', 'asks') : h('span.chip.small.static.warn', 'runs without asking')),
      h('div.body-s.muted.ellipsis', t.description || 'No description')),
    switchEl(t.enabled && t.trusted, (v) => { if (!t.trusted) { toast('Open the tool, read its code, then trust it.'); go(`/agents/${A.id}/tools`); renderEditor(); return; } t.enabled = v; mark(); }, { label: `Enable ${t.name}`, disabled: !t.trusted }),
    h('button.icon-btn', { title: 'Edit and test', onclick: () => editTool(i) }, icon('edit')),
    h('button.icon-btn', { title: 'Delete', onclick: async () => { if (await confirmDialog({ title: `Delete tool ${t.name}?`, danger: true, confirm: 'Delete' })) { A.custom_tools.splice(i, 1); mark(); renderEditor(); } } }, icon('delete')))));
  put(box, custom);
  return box;
}
function codeArea(value, rows = 14) {
  const ta = h('textarea.input.mono.code-area', { rows, spellcheck: 'false', autocapitalize: 'off', autocomplete: 'off' });
  ta.value = value;
  ta.addEventListener('keydown', (e) => {
    if (e.key === 'Tab') { e.preventDefault(); const s = ta.selectionStart; ta.setRangeText('    ', s, ta.selectionEnd, 'end'); ta.dispatchEvent(new Event('input')); }
    if (e.key === 'Enter') { const line = ta.value.slice(0, ta.selectionStart).split('\n').pop(); const ind = /^\s*/.exec(line)[0] + (/:\s*$/.test(line) ? '    ' : ''); if (ind) { e.preventDefault(); ta.setRangeText('\n' + ind, ta.selectionStart, ta.selectionEnd, 'end'); ta.dispatchEvent(new Event('input')); } }
  });
  return ta;
}
function editTool(index) {
  const tpl = S.agentMeta.toolTemplate || { code: 'def run():\n    return "ok"\n', parameters: { type: 'object', properties: {} } };
  const isNew = index === null;
  const t = isNew ? { name: '', description: '', code: tpl.code, parameters: tpl.parameters, timeout: 30, needs_approval: true, enabled: true, trusted: true } : JSON.parse(JSON.stringify(A.custom_tools[index]));
  const name = h('input.mono', { type: 'text', value: t.name, placeholder: 'snake_case_name', spellcheck: 'false' });
  const desc = h('textarea', { rows: 2, placeholder: 'What the tool does and when the model should call it.' }); desc.value = t.description;
  const code = codeArea(t.code, 16);
  const schema = codeArea(JSON.stringify(t.parameters, null, 2), 10);
  const timeout = h('input', { type: 'number', min: 1, max: 600, value: t.timeout });
  const args = codeArea('{\n  \n}', 4);
  try { const props = Object.keys(t.parameters.properties || {}); if (props.length) args.value = JSON.stringify(Object.fromEntries(props.map((k) => [k, t.parameters.properties[k].type === 'integer' || t.parameters.properties[k].type === 'number' ? 1 : t.parameters.properties[k].type === 'boolean' ? true : 'example'])), null, 2); } catch {}
  const out = h('div.test-out');
  let approval = t.needs_approval; let trusted = t.trusted;
  const collect = () => {
    let params;
    try { params = JSON.parse(schema.value || '{}'); } catch (e) { throw new Error(`The parameter schema is not valid JSON: ${e.message}`); }
    return { ...t, name: name.value.trim(), description: desc.value, code: code.value, parameters: params, timeout: +timeout.value || 30, needs_approval: approval, trusted };
  };
  const test = async (btn) => {
    let tool;
    try { tool = collect(); } catch (e) { toastError(e); return; }
    btn.disabled = true; out.textContent = ''; put(out, h('div.row', h('span.spinner.small'), 'Running in a separate process…'));
    try {
      const r = await api('/api/tools/test', 'POST', { name: tool.name || 'test_tool', code: tool.code, parameters: tool.parameters, timeout: tool.timeout, args: args.value });
      out.textContent = '';
      put(out, h('div.row.gap8', h('span.chip.small.static.' + (r.ok ? 'ok' : 'err'), icon(r.ok ? 'check_circle' : 'error'), r.ok ? 'Returned' : r.timed_out ? 'Timed out' : 'Failed'), h('span.body-s.muted', duration(r.duration || 0))),
        h('pre' + (r.ok ? '' : '.err'), r.ok ? (typeof r.result === 'string' ? r.result : JSON.stringify(r.result, null, 2)) : `${r.error}${r.traceback ? '\n\n' + r.traceback : ''}`),
        r.stdout && r.stdout.trim() ? [h('div.lbl', 'Printed output'), h('pre', r.stdout)] : null);
    } catch (e) { out.textContent = ''; put(out, h('pre.err', e.message)); }
    btn.disabled = false;
  };
  const runBtn = h('button.btn.small.tonal', { onclick: () => test(runBtn) }, icon('play_arrow'), 'Run test');
  dialog({ title: isNew ? 'New custom tool' : `Custom tool · ${t.name}`, iconName: 'code', size: 'xwide',
    body: h('div.tool-editor',
      h('div.col',
        !trusted ? h('div.banner.warn', icon('gpp_maybe'), h('div.grow', h('b', 'This tool came from an imported agent.'), h('div.body-s', 'It will not run until you have read the code and trust it.')),
          h('button.btn.small.filled', { onclick: (e) => { trusted = true; t.enabled = true; e.currentTarget.closest('.banner').remove(); toast('Marked as trusted. Save to apply.'); } }, 'I have reviewed it')) : null,
        h('div.grid2', field('Name', name, 'The model calls the tool by this name.'), field('Timeout (seconds)', timeout)),
        field('Description', desc),
        field('Python code', code, 'Define run(...) with keyword arguments matching the schema. Return a string or anything JSON can represent. print() output is captured.')),
      h('div.col',
        field('Parameters (JSON schema)', schema),
        switchRow('Ask before each call', 'Recommended. In Ask mode you approve every call; turn off only for harmless tools.', approval, (v) => { approval = v; }),
        h('div.card.filled.col.gap8', h('div.row', h('div.title-s.grow', 'Test'), runBtn), field('Arguments (JSON)', args), out))),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: isNew ? 'Add tool' : 'Apply', kind: 'filled', run: (x) => {
      let tool;
      try { tool = collect(); } catch (e) { toastError(e); return; }
      if (!/^[A-Za-z_][A-Za-z0-9_]{0,47}$/.test(tool.name)) { toast('Name the tool with letters, digits and underscores, starting with a letter.', { error: true }); return; }
      if (A.custom_tools.some((o, i) => o.name === tool.name && i !== index)) { toast('Another tool already has that name.', { error: true }); return; }
      if (isNew) A.custom_tools.push(tool); else A.custom_tools[index] = tool;
      x.close(); mark(); renderEditor(); toast('Remember to save the agent.');
    } }] });
}

// ---- topics
function topicsTab() {
  const box = h('div.col.gap16');
  const probe = h('input.input.dense', { type: 'text', placeholder: 'Type a message to see which topic it triggers…' });
  const probeOut = h('span.body-s.muted');
  probe.addEventListener('input', debounce(async () => {
    if (!probe.value.trim()) { probeOut.textContent = ''; return; }
    try { const r = await api('/api/topics/match', 'POST', { topics: A.topics, text: probe.value }); probeOut.textContent = r.topic ? `Triggers “${r.topic}” (matched ${r.trigger})` : 'No topic: the model answers normally.'; } catch {}
  }, 200));
  put(box, h('div.row.wrap', h('p.body-m.muted.grow', 'A topic takes over when a message matches one of its trigger phrases. It can add focused instructions for that reply, or run scripted steps: say something, ask a question, call a tool, or have the model write.'),
    h('button.btn.filled', { onclick: () => editTopic(null) }, icon('add'), 'New topic')));
  put(box, h('div.card.outlined.col.gap8', h('div.title-s', 'Try a message'), probe, probeOut));
  if (!A.topics.length) put(box, emptyState('topic', 'No topics yet', 'Without topics every message goes straight to the model.'));
  else put(box, h('div.card.outlined.model-list', A.topics.map((t, i) => h('div.model-row',
    h('span.model-ico', icon(t.kind === 'script' ? 'route' : 'edit_note')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s', t.name), h('span.chip.small.static.tonal', t.kind === 'script' ? `${t.steps.length} scripted steps` : 'instructions')),
      h('div.body-s.muted.ellipsis', t.triggers.length ? t.triggers.map((x) => `“${x}”`).join(', ') : t.regex ? `/${t.regex}/` : 'No triggers yet')),
    switchEl(t.enabled, (v) => { t.enabled = v; mark(); }, { label: `Enable ${t.name}` }),
    h('button.icon-btn', { title: 'Edit', onclick: () => editTopic(i) }, icon('edit')),
    h('button.icon-btn', { title: 'Delete', onclick: async () => { if (await confirmDialog({ title: `Delete topic ${t.name}?`, danger: true, confirm: 'Delete' })) { A.topics.splice(i, 1); mark(); renderEditor(); } } }, icon('delete'))))));
  return box;
}
function editTopic(index) {
  const isNew = index === null;
  const t = isNew ? { id: uid().slice(0, 10), name: '', enabled: true, triggers: [], regex: '', kind: 'instructions', instructions: '', steps: [] } : JSON.parse(JSON.stringify(A.topics[index]));
  const name = h('input', { type: 'text', value: t.name, placeholder: 'e.g. Opening hours' });
  const triggers = h('textarea', { rows: 4, placeholder: 'One phrase per line, e.g.\nopening hours\nwhen are you open' }); triggers.value = t.triggers.join('\n');
  const regex = h('input.mono', { type: 'text', value: t.regex, placeholder: 'Optional regular expression, e.g. ORD-\\d+', spellcheck: 'false' });
  const instr = h('textarea', { rows: 8, placeholder: 'What the model should do when this topic is triggered.' }); instr.value = t.instructions;
  const stepsBox = h('div.col.gap8');
  const toolNames = [...S.tools.map((x) => x.name), ...A.custom_tools.map((x) => x.name)].filter((n) => n !== 'delegate');
  const drawSteps = () => {
    stepsBox.textContent = '';
    t.steps.forEach((s, i) => {
      const text = h('textarea', { rows: s.type === 'model' ? 3 : 2, placeholder: { say: 'Text to send. Use {{input}} or {{variable}}.', ask: 'Question to ask the user.', model: 'Prompt for the model. Use {{input}}, {{variable}}, {{last}}.', tool: '' }[s.type], oninput: (e) => { s.text = e.target.value; } }); text.value = s.text || '';
      const varName = h('input.mono.dense', { type: 'text', value: s.var || '', placeholder: s.type === 'ask' ? 'variable for the answer' : 'save result as (optional)', oninput: (e) => { s.var = e.target.value; } });
      const args = h('textarea.mono', { rows: 2, placeholder: '{"path": "{{input}}"}', oninput: (e) => { s._args = e.target.value; } }); args.value = s._args ?? JSON.stringify(s.args || {}, null, 0);
      put(stepsBox, h('div.card.filled.step',
        h('div.row.gap8', h('span.step-n', String(i + 1)),
          select([{ value: 'say', label: 'Say' }, { value: 'ask', label: 'Ask the user' }, { value: 'tool', label: 'Call a tool' }, { value: 'model', label: 'Have the model write' }], s.type, (v) => { s.type = v; drawSteps(); }, 'input.dense'),
          s.type === 'tool' ? select(['', ...toolNames].map((n) => ({ value: n, label: n || 'Choose a tool…' })), s.tool || '', (v) => { s.tool = v; }, 'input.dense') : null,
          h('span.grow'),
          h('button.icon-btn.small', { title: 'Move up', disabled: i === 0, onclick: () => { [t.steps[i - 1], t.steps[i]] = [t.steps[i], t.steps[i - 1]]; drawSteps(); } }, icon('arrow_upward')),
          h('button.icon-btn.small', { title: 'Move down', disabled: i === t.steps.length - 1, onclick: () => { [t.steps[i + 1], t.steps[i]] = [t.steps[i], t.steps[i + 1]]; drawSteps(); } }, icon('arrow_downward')),
          h('button.icon-btn.small', { title: 'Remove step', onclick: () => { t.steps.splice(i, 1); drawSteps(); } }, icon('close'))),
        s.type === 'tool' ? field('Arguments (JSON, values may use {{variables}})', args) : text,
        s.type !== 'say' ? h('div.field.dense', varName) : null));
    });
    put(stepsBox, h('button.btn.small.tonal', { onclick: () => { t.steps.push({ type: 'say', text: '', var: '' }); drawSteps(); } }, icon('add'), 'Add step'));
  };
  const kindBox = h('div');
  const drawKind = () => { kindBox.textContent = ''; put(kindBox, t.kind === 'script' ? h('div.col.gap8', h('div.body-s.muted', 'Steps run in order. “Ask” waits for the user’s next message. Tool steps follow the chat’s permission mode.'), stepsBox) : field('Instructions for this topic', instr, 'Added to the system prompt for the matching reply.')); if (t.kind === 'script') drawSteps(); };
  drawKind();
  dialog({ title: isNew ? 'New topic' : `Topic · ${t.name}`, iconName: 'topic', size: 'wide',
    body: h('div.col', h('div.grid2', field('Name', name), field('Pattern', regex, 'Also triggers when the message matches this expression.')),
      field('Trigger phrases', triggers, 'A phrase matches when it appears in the message, or when all of its meaningful words do.'),
      h('div.row', h('div.title-s.grow', 'When triggered'), segmented([{ value: 'instructions', label: 'Give instructions', icon: 'edit_note' }, { value: 'script', label: 'Run scripted steps', icon: 'route' }], t.kind, (v) => { t.kind = v; drawKind(); })),
      kindBox),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: isNew ? 'Add topic' : 'Apply', kind: 'filled', run: (x) => {
      t.name = name.value.trim() || 'Topic'; t.triggers = triggers.value.split('\n').map((s) => s.trim()).filter(Boolean); t.regex = regex.value.trim(); t.instructions = instr.value;
      for (const s of t.steps) { if (s.type === 'tool') { try { s.args = JSON.parse(s._args ?? JSON.stringify(s.args || {})); } catch { toast('A tool step has arguments that are not valid JSON.', { error: true }); return; } } delete s._args; }
      if (t.regex) { try { new RegExp(t.regex); } catch { toast('The pattern is not a valid regular expression.', { error: true }); return; } }
      if (isNew) A.topics.push(t); else A.topics[index] = t;
      x.close(); mark(); renderEditor();
    } }] });
}

// ---- knowledge
function knowledgeTab() {
  const box = h('div.col.gap16');
  const modeSel = select([{ value: 'auto', label: 'Retrieve for every message (most reliable)' }, { value: 'tool', label: 'Let the model search with a tool' }, { value: 'both', label: 'Both' }], A.kb_mode, (v) => { A.kb_mode = v; mark(); });
  put(box, h('div.row.wrap', h('p.body-m.muted.grow', 'Give the agent documents to answer from. Text is split into chunks and searched with dense vectors, BM25 keywords, or both; answers cite their sources.'),
    h('button.btn.filled', { onclick: async () => { const kb = await api('/api/kb/new', 'POST', { name: `Knowledge ${A.knowledge.length + 1}` }); A.knowledge.push(kb); await save(true); renderEditor(); } }, icon('add'), 'New knowledge base')));
  if (A.knowledge.length) put(box, h('div.card.outlined', field('How the agent uses its knowledge', modeSel)));
  else put(box, emptyState('menu_book', 'No knowledge bases', 'Add files, folders, pasted text or web pages for this agent to answer from.'));
  A.knowledge.forEach((kb, i) => put(box, kbCard(kb, i)));
  return box;
}
function kbCard(kb, index) {
  const st = (kbState[kb.id] = kbState[kb.id] || { info: null, timer: 0 });
  const srcBox = h('div.col.gap4'); const statBox = h('div.row.gap8.wrap.body-s'); const jobBox = h('div');
  const ensureSaved = async () => (dirty() ? save(true) : true);
  const load = async () => {
    try { st.info = await api(`/api/kb/${kb.id}`); } catch { return; }
    const info = st.info;
    statBox.textContent = '';
    put(statBox, h('span.chip.small.static.tonal', `${info.source_count} source${info.source_count === 1 ? '' : 's'}`), h('span.chip.small.static.tonal', `${num(info.chunks)} chunk${info.chunks === 1 ? '' : 's'}`),
      kb.retrieval !== 'bm25' ? h('span.chip.small.static' + (info.embedded === info.chunks && info.chunks ? '.ok' : info.chunks ? '.warn' : ''), `${num(info.embedded)} with vectors`) : null,
      kb.embedded_with && kb.embedded_with !== kb.embedding_model && kb.retrieval !== 'bm25' ? h('span.chip.small.static.warn', icon('warning'), 'embedding model changed: re-index') : null);
    srcBox.textContent = '';
    for (const s of info.sources) put(srcBox, h('div.kb-src', icon({ url: 'public', folder: 'folder', text: 'sticky_note_2', upload: 'description', file: 'description' }[s.kind] || 'description', 's20'),
      h('div.grow', h('div.ellipsis', s.title), s.kind !== 'text' && s.kind !== 'upload' ? h('div.body-s.muted.ellipsis.mono', s.ref) : null, s.error ? h('div.body-s', { style: { color: 'var(--error)' } }, s.error) : null),
      h('span.chip.small.static.' + (s.status === 'indexed' ? 'ok' : s.status === 'error' ? 'err' : 'tonal'), s.status === 'indexed' ? `${s.chunks} chunk${s.chunks === 1 ? '' : 's'}` : s.status),
      h('button.icon-btn.small', { title: 'Remove source', onclick: async () => { await api(`/api/kb/${kb.id}/sources/${s.id}`, 'DELETE'); load(); } }, icon('close'))));
    if (!info.sources.length) put(srcBox, h('div.body-s.muted', 'No sources yet.'));
    jobBox.textContent = '';
    const job = info.job;
    if (job && job.state === 'running') {
      put(jobBox, h('div.col.gap4', progress(job.total ? job.done / job.total : null), h('div.body-s.muted', `Indexing ${job.done + 1} of ${job.total}: ${job.current}`)));
      clearTimeout(st.timer); st.timer = setTimeout(load, 500);
    } else if (job && job.error) put(jobBox, h('div.banner.warn', icon('warning'), job.error));
    else if (job && job.state === 'done' && st.wasRunning) { st.wasRunning = false; A = await api(`/api/agents/${A.id}`); saved = JSON.stringify(A); toast('Index updated'); }
    if (job && job.state === 'running') st.wasRunning = true;
  };
  const addSource = async (kind, ref, title) => {
    if (!(await ensureSaved())) return;
    try { await api(`/api/kb/${kb.id}/sources`, 'POST', { agent_id: A.id, kind, ref, title }); await load(); reindex(); } catch (e) { toastError(e); }
  };
  const reindex = async () => {
    if (!(await ensureSaved())) return;
    try { await api(`/api/kb/${kb.id}/index`, 'POST', { agent_id: A.id }); st.wasRunning = true; load(); } catch (e) { toastError(e); }
  };
  const fileInput = h('input', { type: 'file', multiple: true, hidden: true, accept: '.txt,.md,.pdf,.docx,.html,.htm,.csv,.json,.py,.js,.ts,.yaml,.yml,.rst,.tex,text/*', onchange: async () => {
    if (!(await ensureSaved())) return;
    for (const f of fileInput.files) {
      try { const r = await fetch(`/api/kb/${kb.id}/upload?agent_id=${A.id}&name=${encodeURIComponent(f.name)}`, { method: 'POST', body: f }); if (!r.ok) throw new Error((await r.json()).detail || r.statusText); } catch (e) { toastError(new Error(`${f.name}: ${e.message}`)); }
    }
    fileInput.value = ''; await load(); reindex();
  } });
  const embedOptions = (embedInfo?.models || []).map((m) => ({ value: m.id, label: `${m.provider} · ${m.label}${m.usable === false ? ' (unsupported)' : ''}` }));
  if (!embedOptions.some((o) => o.value === kb.embedding_model)) embedOptions.unshift({ value: kb.embedding_model, label: `${kb.embedding_model} (not installed)` });
  const num_ = (key, label, attrs, help) => { const el = h('input', { type: 'number', value: kb[key], ...attrs }); el.addEventListener('input', () => { kb[key] = +el.value; mark(); }); return field(label, el, help); };
  const nameEl = h('input.kb-name', { type: 'text', value: kb.name, 'aria-label': 'Knowledge base name', oninput: (e) => { kb.name = e.target.value; mark(); } });
  // test query
  const q = h('input.input.dense', { type: 'text', placeholder: 'Ask something the documents should answer…' });
  const method = select([{ value: '', label: 'Configured method' }, { value: 'hybrid', label: 'Hybrid' }, { value: 'dense', label: 'Dense vectors' }, { value: 'bm25', label: 'BM25 keywords' }], '', null, 'input.dense');
  const results = h('div.col.gap8');
  const runQuery = async () => {
    if (!q.value.trim() || !(await ensureSaved())) return;
    results.textContent = ''; put(results, h('span.spinner.small'));
    try {
      const r = await api(`/api/kb/${kb.id}/query`, 'POST', { agent_id: A.id, q: q.value, method: method.value || undefined });
      results.textContent = '';
      if (r.note) put(results, h('div.banner.warn', icon('info'), r.note));
      put(results, h('div.body-s.muted', `${r.results.length} result${r.results.length === 1 ? '' : 's'} · method: ${r.method}`));
      r.results.forEach((x, n) => put(results, h('div.card.filled.kb-hit', h('div.row.gap8', h('b', `[${n + 1}]`), h('span.title-s.ellipsis.grow', `${x.title}${x.locator ? ' · ' + x.locator : ''}`),
        h('span.chip.small.static.tonal', { title: 'Fused relevance' }, `${(x.score * 100).toFixed(0)}%`), x.dense != null ? h('span.chip.small.static', { title: 'Cosine similarity' }, `vec ${x.dense.toFixed(2)}`) : null, x.bm25 != null ? h('span.chip.small.static', { title: 'BM25 score' }, `bm25 ${x.bm25.toFixed(1)}`) : null),
        h('div.body-s.kb-text', x.text.length > 420 ? x.text.slice(0, 420) + '…' : x.text))));
    } catch (e) { results.textContent = ''; put(results, h('div.banner.err', icon('error'), e.message)); }
  };
  q.addEventListener('keydown', (e) => { if (e.key === 'Enter') runQuery(); });
  load();
  return h('div.card.outlined.col.kb-card',
    h('div.row', h('span.model-ico', icon('menu_book')), nameEl, statBox, h('span.grow'),
      h('button.btn.small.tonal', { onclick: reindex }, icon('sync'), 'Re-index'),
      h('button.icon-btn', { title: 'Delete knowledge base', onclick: async () => { if (await confirmDialog({ title: `Delete ${kb.name}?`, danger: true, confirm: 'Delete', message: 'Its sources and index are removed.' })) { A.knowledge.splice(index, 1); await save(true); renderEditor(); } } }, icon('delete'))),
    jobBox,
    h('div.kb-cols',
      h('div.col.gap8', h('div.title-s', 'Sources'), srcBox,
        h('div.row.wrap.gap8', fileInput, h('button.btn.small.tonal', { onclick: () => fileInput.click() }, icon('file_upload'), 'Files'),
          h('button.btn.small.tonal', { onclick: async () => { const p = await promptDialog({ title: 'Add a folder or file on this Mac', label: 'Path', placeholder: '~/Documents/handbook', help: 'Folders are read recursively (text, Markdown, code, PDF, DOCX).', confirm: 'Add', iconName: 'folder' }); if (p && p.trim()) addSource(p.trim().match(/\.[a-z0-9]{1,5}$/i) ? 'file' : 'folder', p.trim()).catch(() => {}); } }, icon('folder'), 'Folder or path'),
          h('button.btn.small.tonal', { onclick: async () => { const t = await promptDialog({ title: 'Paste text', multiline: true, placeholder: 'Paste the text to index…', confirm: 'Add', iconName: 'sticky_note_2' }); if (t && t.trim()) addSource('text', t, t.trim().split('\n')[0].replace(/^#+\s*/, '').slice(0, 50)); } }, icon('sticky_note_2'), 'Text'),
          h('button.btn.small.tonal', { onclick: async () => { const u = await promptDialog({ title: 'Add a web page', label: 'URL', placeholder: 'https://…', confirm: 'Add', iconName: 'public' }); if (u && u.trim()) addSource('url', u.trim()); } }, icon('public'), 'URL'))),
      h('div.col.gap8', h('div.title-s', 'Retrieval'),
        segmented([{ value: 'hybrid', label: 'Hybrid', title: 'Vectors and keywords, fused. The default.' }, { value: 'dense', label: 'Dense vectors', title: 'Meaning-based similarity' }, { value: 'bm25', label: 'BM25', title: 'Keyword ranking. Needs no model.' }], kb.retrieval, (v) => { kb.retrieval = v; mark(); }),
        h('div.body-s.muted', { hybrid: 'Hybrid combines meaning (vectors) and exact terms (BM25) with reciprocal rank fusion. It is the default because it holds up on both paraphrased questions and exact names or codes, and falls back to BM25 if the embedding model is missing.',
          dense: 'Dense: cosine similarity between embeddings. Good for paraphrases; weaker on exact identifiers.', bm25: 'BM25: classic keyword ranking. No embedding model needed; best for exact terms.' }[kb.retrieval]),
        field('Embedding model', select(embedOptions, kb.embedding_model, (v) => { kb.embedding_model = v; mark(); }), 'Changing it requires a re-index.'),
        h('div.grid3', num_('chunk_size', 'Chunk size', { min: 200, max: 8000, step: 100 }, 'characters'), num_('chunk_overlap', 'Overlap', { min: 0, max: 2000, step: 20 }, 'characters'), num_('top_k', 'Results used', { min: 1, max: 20 }, 'per question')))),
    h('div.col.gap8', h('div.title-s', 'Test a query'), h('div.row.gap8', h('div.grow', q), h('div', { style: { width: '170px' } }, method), h('button.btn.small.filled', { onclick: runQuery }, icon('search'), 'Search')), results));
}

function startersTab() {
  const box = h('div.col.gap8');
  const draw = () => {
    box.textContent = '';
    put(box, h('p.body-m.muted', 'Starter prompts appear on the agent’s empty chat screen. Up to eight.'));
    A.starters.forEach((s, i) => put(box, h('div.row.gap8', h('input.input.grow', { type: 'text', value: s, oninput: (e) => { A.starters[i] = e.target.value; mark(); } }),
      h('button.icon-btn', { title: 'Remove', onclick: () => { A.starters.splice(i, 1); mark(); draw(); } }, icon('close')))));
    if (A.starters.length < 8) put(box, h('div', h('button.btn.tonal', { onclick: () => { A.starters.push(''); draw(); box.querySelectorAll('input')[A.starters.length - 1].focus(); } }, icon('add'), 'Add starter')));
  };
  draw();
  return box;
}
