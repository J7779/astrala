// The agent editor: header, tab bar and the tab in front, inside the entry shell (shell.js). Every tab is an object:
//   { id, label, icon, count?(A), shown?(A), followsMode?, render(A, ctx) -> node }
//   ctx: { setTitle(name), refreshTabs(), redraw() }
// Extension tabs come from static/js/pages/studio/<name>.js exporting
//   export const tab = { id, label, icon, count?(A), render(el, A, ctx) }   (ctx: { isDirty, save, reload, openPanel })
// Simple mode shows the Overview form, Publish and every tab that has something in it; the rest is under "More options".

import { $, h, icon, api, put } from '../../core.js';
import { toastError, confirmDialog, menu, tabs, avatar } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import * as draft from './draft.js';
import { go, talk } from './access.js';
import { mountShell, panelShown, refreshDirty, setPanel } from './shell.js';
import { tab as overview } from './overview.js';
import { tab as instructions } from './instructions.js';
import { tab as model } from './model.js';
import { tab as tools } from './tools.js';
import { tab as topics } from './topics.js';
import { tab as knowledge, loadEmbeddings } from './knowledge.js';
import { tab as starters } from './starters.js';

const STUDIO_EXT = ['flows', 'actions', 'testing', 'knowledgex'];
let EXT_TABS = [];
export const loadStudioExt = () => Promise.all(STUDIO_EXT.map((n) => import(`../studio/${n}.js`).then((m) => m.tab).catch(() => null)))
  .then((list) => { EXT_TABS = list.filter(Boolean); });

// The Publish tab lives in its own module, loaded the first time it is opened. Its label says when the agent is public.
const publish = {
  id: 'publish', label: 'Publish', icon: 'public', shown: () => true,
  count: () => (!status.live ? null : status.changed ? 'Live · edited' : 'Live'),
  render(A) {
    const el = h('div');
    import('../publish.js').then((m) => m.render(el, A, { isDirty: () => draft.isDirty(), save: draft.save, stored: (patch) => draft.stored(A.id, patch), onState: showPublished })).catch((e) => toastError(e));
    return el;
  },
};
const TABS = () => [overview, instructions, model, tools, topics, knowledge, starters, ...EXT_TABS, publish];
const HINTS = { instructions: 'The full text, with more room', model: 'Its own temperature, limits and reasoning', tools: 'Pick single tools, subagents, write your own', topics: 'Phrases that trigger set answers or steps',
  knowledge: 'Documents and how they are searched', starters: 'Example prompts on an empty chat', flows: 'Step-by-step conversations', actions: 'Web APIs, other agents, schedules',
  testing: 'Test suites, guardrails, environments', knowledgex: 'Fine-tune retrieval, crawl websites' };

let root; let current = 'overview';
let main = null; let bar = null; let body = null; let title = null;
let status = { id: null };      // what the server says about the open agent beyond its own fields; see loadStatus
let opened = new Set();         // tabs opened from "More options" or a link: they stay in the bar for this agent

// ------------------------------------------------------------------ opening
/** Open an agent (fresh from the server) on a tab. Unsaved changes from earlier are put back. */
export async function openEditor(el, a, tabName, openPanel) {
  root = el;
  const restored = draft.open(a);
  await loadEmbeddings();
  if (draft.agent()?.id !== a.id) return;       // another agent was opened in the meantime
  if (status.id !== a.id) { status = { id: a.id }; opened = new Set(); }
  if (tabName) current = tabName; else if (!isAdvanced()) current = 'overview';
  if (!TABS().some((t) => t.id === current)) current = 'overview';
  draft.onChange(updateSaveState);
  renderEditor(restored);
  if (openPanel) setPanel(true);
  loadStatus(a.id);
}
const reload = async (id, tabName) => {
  let a;
  try { a = await api(`/api/agents/${id}`); } catch (e) { toastError(e); return; }
  if (draft.agent()?.id === id) await openEditor(root, a, tabName);
};

/** Is it public, and do Actions and Test hold anything? They keep their data outside the agent, so Simple mode has to ask
 *  before leaving them out of the tab bar. When the answer does not come, the tab is shown. */
async function loadStatus(id) {
  const st = status;
  const ask = (path, has) => api(path).then(has).catch(() => true);
  const env = (e) => e.version != null || Object.keys(e.vars || {}).length > 0;
  const jobs = [api(`/api/publish/${encodeURIComponent(id)}`).then(readPublished).then((p) => Object.assign(st, p)).catch(() => {})];
  if (!isAdvanced()) {
    jobs.push(ask(`/api/actions/agents/${id}`, (d) => d.actions.length + d.handoffs.length + d.triggers.length > 0).then((v) => { st.actions = v; }),
      Promise.all([ask(`/api/studiotest/agents/${id}/suites`, (d) => d.suites.length > 0), ask(`/api/studiotest/agents/${id}/guardrails`, (d) => !draft.same(d.config, d.defaults)),
        ask(`/api/studiotest/agents/${id}/environments`, (d) => d.environments.some(env))]).then((v) => { st.testing = v.some(Boolean); }));
  }
  await Promise.all(jobs);
  if (status === st) drawTabs();
}
const readPublished = (p) => ({ live: !!(p.published && p.enabled), changed: !!p.dirty });
function showPublished(p) {
  if (p.agent_id !== status.id) return;
  const was = JSON.stringify([status.live, status.changed]);
  Object.assign(status, readPublished(p));
  if (JSON.stringify([status.live, status.changed]) !== was) drawTabs();
}

// Retrieval pipeline fields of a knowledge base (Knowledge+) at anything but their default.
const pipelineSet = (A) => A.knowledge.some((kb) => (kb.rerank || 'off') !== 'off' || kb.rewrite || kb.multi_query || kb.rewrite_model || kb.rerank_model || kb.parent_tokens || (kb.ann || 'auto') !== 'auto');
/** Does Simple mode show this tab for this agent? */
function shows(t, A) {
  if (isAdvanced() || t.id === current || opened.has(t.id)) return true;
  if (t.shown) return t.shown(A);
  if (t.id === 'knowledgex') return pipelineSet(A);
  if (t.id === 'actions' || t.id === 'testing') return !!status[t.id];
  return !!(t.count && t.count(A));
}

// ------------------------------------------------------------------ drawing
function openTab(id) {
  current = id; if (!isAdvanced()) opened.add(id);
  history.replaceState(null, '', `#/agents/${draft.agent().id}/${id}`);
  drawTabs(); drawBody();
}
function drawTabs() {
  const A = draft.agent();
  if (!A || !bar || !bar.isConnected) return;
  const focused = document.activeElement && bar.contains(document.activeElement) ? document.activeElement.dataset.id || 'more' : null;
  const at = bar.firstElementChild ? bar.firstElementChild.scrollLeft : 0;
  const all = TABS(); const list = all.filter((t) => shows(t, A)); const rest = all.filter((t) => !list.includes(t));
  const strip = tabs(list.map((t) => ({ id: t.id, label: t.label, icon: t.icon, count: t.count ? t.count(A) : null })), current, openTab);
  const more = rest.length ? h('button.btn.small.text.ag-tabs-more', { type: 'button', 'aria-haspopup': 'menu', onclick: (e) => menu(e.currentTarget,
    rest.map((t) => ({ label: t.label, sub: HINTS[t.id], icon: t.icon, run: () => openTab(t.id) })), { alignRight: true }) }, icon('more_horiz'), 'More options') : null;
  bar.textContent = '';
  put(bar, strip, more);
  strip.scrollLeft = at;
  const on = strip.querySelector('.tab.on');
  if (on) {      // keep the tab in front in view
    const t = on.getBoundingClientRect(); const box = strip.getBoundingClientRect();
    if (t.left < box.left || t.right > box.right) strip.scrollLeft += t.left - box.left - 24;
  }
  if (focused) (focused === 'more' ? more : strip.querySelector(`[data-id="${focused}"]`) || on)?.focus();
}

const ctx = { setTitle: (name) => { title.textContent = name || 'Untitled'; }, refreshTabs: () => drawTabs(), redraw: () => renderEditor() };
function extTab(t, A) {
  const el = h('div');
  Promise.resolve(t.render(el, A, { isDirty: () => draft.isDirty(), save: draft.save, reload: () => { draft.kept().delete(t.id); return reload(A.id, t.id); }, openPanel: () => setPanel(true) })).catch((e) => toastError(e));
  return el;
}
/** The flow editor holds its own unsaved flows, so its element stays in place, hidden, while another tab is in front.
 *  It is built again once the stored flows differ from the ones it started with. */
function flowsTab(t, A) {
  const k = draft.kept();
  const was = k.get(t.id);
  if (was && draft.same(was.flows, A.flows)) return was.el;
  const entry = { el: extTab(t, A), flows: JSON.parse(JSON.stringify(A.flows || [])) };
  k.set(t.id, entry);
  return entry.el;
}
function drawBody() {
  const A = draft.agent();
  const t = TABS().find((x) => x.id === current) || overview;
  const el = !EXT_TABS.includes(t) ? t.render(A, ctx) : t.id === 'flows' ? flowsTab(t, A) : extTab(t, A);
  const keep = new Set([...draft.kept().values()].map((k) => k.el));
  for (const child of [...body.children]) if (!keep.has(child)) child.remove(); else child.hidden = child !== el;
  el.hidden = false;
  if (el.parentNode !== body) put(body, el);
}

function updateSaveState(saved) {
  const A = draft.agent();
  const b = root && $('#agent-save', root);
  const dirty = draft.isDirty();
  if (b) { b.disabled = !dirty; b.lastChild.textContent = dirty ? 'Save' : 'Saved'; }
  const note = root && $('.ag-restored', root);
  if (note && !dirty) note.remove();
  if (A) refreshDirty();
  if (saved && A) {
    drawTabs();
    if (status.live) api(`/api/publish/${encodeURIComponent(A.id)}`).then(showPublished).catch(() => {});   // the published version may differ now
  }
}

async function leave() {
  const A = draft.agent();
  if (draft.isDirty()) {
    if (!(await confirmDialog({ title: 'Discard unsaved changes?', confirm: 'Discard', danger: true }))) return;
    draft.discard(A.id);
  }
  go('/agents');
}
async function discardRestored() {
  if (!(await confirmDialog({ title: 'Discard unsaved changes?', message: 'The agent goes back to how it was last saved.', confirm: 'Discard', danger: true }))) return;
  const { id } = draft.agent();
  draft.discard(id);
  go(`/agents/${id}/${current}`);
}

function renderEditor(restored) {
  const A = draft.agent();
  if (!A) return;
  main = mountShell(root, A.id, { agent: () => draft.agent(), isDirty: () => draft.isDirty(), save: draft.save });
  main.textContent = '';
  body = h('div.page-body'); bar = h('div.ag-tabs');
  title = h('h1.headline.ellipsis', A.name);
  put(main, h('div.page-inner',
    h('header.page-head.editor-head', h('button.icon-btn', { title: 'All agents', 'aria-label': 'All agents', onclick: leave }, icon('arrow_back')),
      h('span#agent-avatar', avatar(A)), h('div.grow', title, h('p.body-s.muted', 'Studio agent')),
      h('button.btn.text', { title: 'A stored conversation with this agent (saves your changes first)', onclick: async () => { if (draft.isDirty() && !(await draft.save(true))) return; talk(A.id); } }, icon('forum'), 'Open conversation'),
      h('button.btn.tonal.ae-toggle#ae-toggle', { 'aria-pressed': String(panelShown()), 'aria-controls': 'ae-panel', title: 'Show or hide the “Test your agent” panel', onclick: () => setPanel(!panelShown()) }, icon('science'), 'Test'),
      h('button.btn.filled#agent-save', { onclick: () => draft.save() }, icon('save'), 'Saved')),
    restored ? h('div.banner.ag-restored', { role: 'status' }, icon('edit_note'), h('span.grow', 'Your unsaved changes are still here. Save to keep them.'), h('button.btn.small.text', { onclick: discardRestored }, 'Discard')) : null,
    bar, body));
  drawTabs(); drawBody(); updateSaveState();
}

/** Simple / Advanced was switched: redraw from the draft. Tabs that look the same in both, and the ones that hold
 *  their own input (extensions, Publish), are left alone. */
export function onMode() {
  const A = draft.agent();
  if (!A || !main || !main.isConnected) return;
  if (!isAdvanced()) opened.add(current);
  drawTabs();
  if (TABS().find((t) => t.id === current)?.followsMode) drawBody();
  if (!isAdvanced() && status.testing === undefined) loadStatus(A.id);
}
export function closeEditor() { draft.close(); }
