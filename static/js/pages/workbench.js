// Workbench (#/workbench): the coding tools, one module per tab in ./workbench/: files (tree, viewer, search, outline),
// git (status, hunks, commit, branches, log, stash), review (what an agent run changed), terminal (a command runner)
// and project (detected test / lint / build commands, TODOs). This file has the page around them: folder, tabs, mode.
// Backend: cpp/src/feat_devtools (admin-only). Paths are always relative to the chosen working directory.

import { h, icon, api, put, loadCss, on } from '../core.js';
import { toastError, confirmDialog, promptDialog, menu, select, tabs, emptyState } from '../ui.js';
import { isAdvanced } from '../mode.js';
import { W, view, rootPath } from './workbench/shared.js';
import { renderFiles } from './workbench/files.js';
import { renderGit } from './workbench/git.js';
import { renderReview } from './workbench/review.js';
import { renderTerminal, stopPolling } from './workbench/terminal.js';
import { renderProject } from './workbench/project.js';

let bar; let tabBar; let body;

// `more`: in Simple mode the tab waits in the "More tools" menu until it is opened (from there or through a link).
const TABS = [
  { id: 'files', label: 'Files', icon: 'folder', render: renderFiles }, { id: 'git', label: 'Git', simple: 'Changes', icon: 'route', render: renderGit },
  { id: 'review', label: 'Review', icon: 'edit_note', render: renderReview },
  { id: 'terminal', label: 'Terminal', icon: 'terminal', render: renderTerminal, more: true },
  { id: 'project', label: 'Project', icon: 'checklist', render: renderProject, more: true },
];
const opened = new Set();

export async function mount(root) {
  loadCss('/static/css/workbench.css');
  bar = h('div.wb-bar');
  tabBar = h('div.wb-tabs');
  body = h('div.wb-body');
  view.redraw = renderTab;
  view.openTab = (id) => { W.tab = id; renderTabs(); renderTab(); };
  put(root, h('div.wb-page', h('header.wb-head', h('h1.title-l', icon('terminal'), ' Workbench'), bar), tabBar, body));
  // Only the tab strip depends on the mode; inside the tabs `.adv-only` does it, so nothing typed or running is lost.
  on('mode', (advanced) => {
    if (tabBar.firstChild) renderTabs();
    const history = body.querySelector('.wb-history');
    if (history) history.open = advanced;
  });
}

export async function show(params = []) {
  if (params[0] && TABS.some((t) => t.id === params[0])) W.tab = params[0];
  if (W.tab === 'review' && params[1]) W.review.session = decodeURIComponent(params[1]);   // #/workbench/review/<chat id>
  await loadRoots();
}

export function hide() { stopPolling(); }

async function loadRoots() {
  let d;
  try { d = await api('/api/devtools/roots'); } catch (e) { stopPolling(); freshBody(); put(body, emptyState('block', 'Coding tools are not available', e.message)); return; }
  W.roots = d.roots; W.features = d.features; W.mode = d.mode;
  if (!W.roots.find((r) => r.id === W.root)) W.root = W.roots.length ? W.roots[0].id : null;
  renderBar();
  renderTabs();
  renderTab();
}

function renderBar() {
  bar.textContent = '';
  const sel = select(W.roots.map((r) => ({ value: r.id, label: r.path })), W.root, (v) => { W.root = Number(v); W.open = null; W.gitSel = null; renderTab(); }, 'input.dense.wb-root');
  sel.id = 'wb-root';
  sel.setAttribute('aria-label', 'Working directory');
  put(bar, W.roots.length ? sel : h('span.muted', 'No working directory yet'),
    h('button.icon-btn#wb-add-root', { title: 'Open another folder', onclick: addRoot }, icon('folder_open')),
    W.root ? h('button.icon-btn', { title: 'Remove this folder from the list (nothing is deleted)', onclick: removeRoot }, icon('close')) : null,
    h('span.chip.wb-mode', { title: 'Permission mode for commands (Settings → Permissions)' }, icon(W.mode === 'auto' ? 'bolt' : W.mode === 'plan' ? 'visibility' : 'shield', 's16'), `Mode: ${W.mode}`));
}

async function addRoot() {
  const path = await promptDialog({ title: 'Open a folder', label: 'Absolute path on the server', placeholder: '/Users/me/code/project', confirm: 'Open', iconName: 'folder_open' });
  if (!path) return;
  try { const r = await api('/api/devtools/roots', 'POST', { path }); W.root = r.id; await loadRoots(); } catch (e) { toastError(e); }
}

async function removeRoot() {
  if (!(await confirmDialog({ title: 'Remove this folder from the list?', message: rootPath() + '\nNothing on disk is changed.', confirm: 'Remove' }))) return;
  try { await api(`/api/devtools/roots/${W.root}`, 'DELETE'); W.root = null; await loadRoots(); } catch (e) { toastError(e); }
}

function renderTabs() {
  const have = TABS.filter((t) => W.features[t.id] !== false);
  if (!have.find((t) => t.id === W.tab)) W.tab = have.length ? have[0].id : 'files';
  opened.add(W.tab);
  const simple = !isAdvanced();
  const waiting = have.filter((t) => simple && t.more && !opened.has(t.id));
  const strip = tabs(have.filter((t) => !waiting.includes(t)).map((t) => ({ id: t.id, icon: t.icon, label: (simple && t.simple) || t.label })), W.tab, (id) => { W.tab = id; renderTab(); });
  tabBar.textContent = '';
  put(tabBar, strip, waiting.length ? h('button.icon-btn#wb-more', { title: 'More tools', 'aria-label': 'More tools', 'aria-haspopup': 'menu',
    onclick: (e) => menu(e.currentTarget, waiting.map((t) => ({ label: t.label, icon: t.icon, run: () => view.openTab(t.id) })), { alignRight: true }) }, icon('more_horiz')) : null);
}

// Every drawing gets its own element, so an answer that arrives after switching tabs lands nowhere.
function freshBody() { const next = h('div.wb-body'); body.replaceWith(next); body = next; }

function renderTab() {
  stopPolling();
  freshBody();
  if (W.tab !== 'review' && !W.root) { put(body, emptyState('folder_open', 'Open a folder', 'Choose the working directory the coding tools work in.', h('button.btn.filled', { onclick: addRoot }, icon('folder_open'), 'Open a folder'))); return; }
  TABS.find((t) => t.id === W.tab).render(body);
}
