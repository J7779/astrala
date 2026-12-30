// Code page environment (package codetab): the chip row under the composer (folder, git branch and dirty state,
// permission mode, model), the folder picker (recent, favourites, a browsable directory list, new folder, a path
// field) and the "Changes" panel (files a task changed, accept/reject, link to the Workbench review).
// Backend: astrala/features/codeenv.py (admin-only in server mode) and /api/devtools/review.

import { h, icon, api, put, loadCss, shortModel } from './core.js';
import { dialog, toast, toastError, confirmDialog, promptDialog } from './ui.js';

const tilde = (p) => (p || '').replace(/^\/Users\/[^/]+|^\/home\/[^/]+/, '~');
const baseName = (p) => (p || '').replace(/\/+$/, '').split('/').pop() || p || '';
let envCache = null;

/** Recent and favourite folders of this account, and the last folder used ({recent, favourites, last}). */
export async function loadEnv(force = false) {
  if (!envCache || force) envCache = await api('/api/codeenv/recent').catch(() => ({ recent: [], favourites: [], last: '' }));
  return envCache;
}
/** Remember a folder as used (it becomes the last folder; new tasks start there). Returns the resolved path. */
export async function useFolder(path) {
  envCache = await api('/api/codeenv/recent', 'POST', { path, action: 'use' });
  return envCache.last || path;
}

// ------------------------------------------------------------------ environment bar
/**
 * The chip row under the message box.
 * opts: { modeEl, getCwd() -> path|'' , defaultCwd() -> path, pick() (open the picker), getModel() -> id, onModel(anchor),
 *         showFolder() -> bool (false: only the mode and model chips) }
 * setModelState({ dot, text, locked, title }) shows the model's state on its chip (null: the name only).
 */
export function envBar(opts) {
  loadCss('/static/css/code-env.css');
  const folder = h('button.chip.state.ce-folder#ce-folder', { type: 'button', onclick: () => opts.pick() });
  const git = h('span.chip.small.static.ce-git', { hidden: true });
  const model = h('button.chip.state.ce-model', { type: 'button', 'aria-haspopup': 'menu', onclick: (e) => opts.onModel(e.currentTarget) });
  const el = h('div.ce-bar', { role: 'toolbar', 'aria-label': 'Environment' }, folder, git, opts.modeEl || null, h('span.grow'), model);
  let infoFor = null; let seq = 0; let state = null;
  function drawModel() {
    const m = opts.getModel();
    model.textContent = '';
    put(model, state && state.dot ? h(`span.dot.${state.dot}`, { 'aria-hidden': 'true' }) : icon('deployed_code', 's16'), h('span.t', m ? shortModel(m) : 'Choose a model'),
      state && state.text ? h('span.ce-model-state', state.text) : null, icon(state && state.locked ? 'lock' : 'expand_more', 's16'));
    model.title = (state && state.title) || (m ? `Model: ${m}` : 'Choose a model');
  }
  function setModelState(next) {
    if (JSON.stringify(next) === JSON.stringify(state)) return;
    state = next; drawModel();
  }
  async function loadInfo(path) {
    const my = ++seq;
    let d = null;
    try { d = await api('/api/codeenv/info?path=' + encodeURIComponent(path)); } catch { d = null; }
    if (my !== seq) return;
    git.textContent = '';
    const g = d && d.git;
    git.hidden = !g;
    if (g) {
      put(git, icon('account_tree', 's16'), h('span.t', g.branch || 'detached'), g.dirty ? h('span.ce-dirty', { title: `${g.dirty} changed file${g.dirty === 1 ? '' : 's'}` }, `● ${g.dirty}`) : null);
      git.title = `Git repository ${g.root}\nBranch ${g.branch || '(detached)'}${g.dirty ? ` · ${g.dirty} changed file${g.dirty === 1 ? '' : 's'}` : ' · clean'}`;
    }
    if (d && d.project && d.project.length) folder.dataset.kind = d.project.join(', '); else delete folder.dataset.kind;
  }
  function refresh(force = false) {
    const cwd = opts.getCwd();
    const shown = cwd || opts.defaultCwd() || '';
    folder.textContent = '';
    put(folder, icon(cwd ? 'folder_open' : 'folder', 's18'), h('span.t', cwd ? baseName(cwd) : 'Choose a folder'), icon('expand_more', 's18'));
    folder.title = cwd ? `Working folder: ${cwd}\nClick to change it` : `No folder chosen: tools use the default (${tilde(shown) || 'from Settings'}). Click to choose one.`;
    folder.classList.toggle('on', !!cwd);
    folder.setAttribute('aria-label', cwd ? `Working folder ${cwd}. Change folder` : 'Choose a working folder');
    drawModel();
    const showFolder = !opts.showFolder || opts.showFolder();
    folder.hidden = !showFolder;
    if (!cwd || !showFolder) { git.hidden = true; infoFor = null; return; }
    if (force || infoFor !== cwd) { if (infoFor !== cwd) git.hidden = true; infoFor = cwd; loadInfo(cwd); }
  }
  return { el, refresh, setModelState, modelEl: model };
}

// ------------------------------------------------------------------ folder picker
/** Let the user choose a folder. Resolves to the chosen (server-resolved, remembered) path, or null. */
export function pickFolder({ current = '', title = 'Choose a working folder' } = {}) {
  loadCss('/static/css/code-env.css');
  return new Promise((resolve) => {
    let done = false; let at = current || ''; let hidden = false; let data = null; let filter = '';
    const pathIn = h('input.input.dense.mono.ce-path', { type: 'text', placeholder: '/path/to/project or ~/project', 'aria-label': 'Folder path', value: current || '' });
    const crumbs = h('nav.ce-crumbs', { 'aria-label': 'Folder path' });
    const list = h('div.ce-list', { role: 'listbox', 'aria-label': 'Folders' });
    const filt = h('input.input.dense.ce-filter', { type: 'search', placeholder: 'Filter folders', 'aria-label': 'Filter folders' });
    const err = h('div.body-s.ce-err', { role: 'alert', hidden: true });
    const quick = h('div.ce-quick');
    const hiddenBtn = h('button.chip.small.state.ce-hidden', { type: 'button', 'aria-pressed': 'false', title: 'Show hidden folders', onclick: () => { hidden = !hidden; hiddenBtn.classList.toggle('on', hidden); hiddenBtn.setAttribute('aria-pressed', String(hidden)); go(at); } }, icon('visibility', 's16'), h('span.t', 'Hidden'));
    const star = h('button.icon-btn.small.ce-star', { type: 'button', title: 'Favourite this folder', onclick: () => toggleFav() }, icon('star'));
    const choose = async (path) => {
      try { const p = await useFolder(path); done = true; d.close(); resolve(p); } catch (e) { showErr(e.message); }
    };
    const showErr = (m) => { err.textContent = m || ''; err.hidden = !m; };
    const favs = () => (envCache && envCache.favourites) || [];
    async function toggleFav() {
      if (!data || !data.usable) return;
      const on = favs().some((f) => f.path === data.path);
      try { envCache = await api('/api/codeenv/recent', 'POST', { path: data.path, action: on ? 'unfavourite' : 'favourite' }); } catch (e) { toastError(e); return; }
      drawQuick(); drawStar();
    }
    function drawStar() {
      const on = !!data && favs().some((f) => f.path === data.path);
      star.classList.toggle('on', on); star.setAttribute('aria-pressed', String(on));
      star.title = on ? 'Remove from favourites' : 'Favourite this folder';
      star.disabled = !data || !data.usable;
    }
    function drawQuick() {
      quick.textContent = '';
      const env = envCache || { recent: [], favourites: [] };
      const row = (label, items, iconName) => (items.length ? h('div.ce-qrow', h('span.label-s.muted', label),
        h('div.ce-qchips', items.slice(0, 8).map((f) => h('button.chip.small.ce-qchip' + (f.exists ? '' : '.gone'), { type: 'button', title: f.exists ? f.path : `${f.path} (missing)`, disabled: !f.exists,
          onclick: () => go(f.path), ondblclick: () => f.exists && choose(f.path) }, icon(f.git ? 'account_tree' : iconName, 's16'), h('span.t', f.name))))) : null);
      put(quick, row('Favourites', env.favourites || [], 'star'), row('Recent', env.recent || [], 'history'));
      quick.hidden = !quick.children.length;
    }
    function drawList() {
      list.textContent = '';
      if (!data) return;
      const q = filter.toLowerCase();
      const items = data.entries.filter((e) => !q || e.name.toLowerCase().includes(q));
      if (data.parent) put(list, h('button.ce-item.ce-up', { type: 'button', role: 'option', onclick: () => go(data.parent) }, icon('arrow_upward', 's18'), h('span.grow', '..')));
      for (const e of items) {
        put(list, h('button.ce-item', { type: 'button', role: 'option', title: e.path, 'data-name': e.name, onclick: () => go(e.path), ondblclick: () => choose(e.path) },
          icon(e.git ? 'account_tree' : e.link ? 'link' : 'folder', 's18'), h('span.grow.ellipsis', e.name),
          e.git ? h('span.chip.small.static.cap', 'git') : null));
      }
      if (!items.length) put(list, h('div.body-s.muted.ce-none', q ? 'No folder matches.' : 'No folders here.'));
      if (data.truncated) put(list, h('div.body-s.muted.ce-none', 'Only the first 500 folders are shown: filter or type a path.'));
    }
    let seq = 0;
    async function go(path) {
      showErr('');
      const my = ++seq; let r;
      try { r = await api('/api/codeenv/browse?' + new URLSearchParams({ path: path || '', hidden: hidden ? '1' : '0' })); } catch (e) { if (my === seq) showErr(e.message); return; }
      if (my !== seq) return;          // a later navigation won
      data = r;
      at = data.path; filter = ''; filt.value = '';
      if (!typed) pathIn.value = data.path;      // never overwrite a path the user is typing
      crumbs.textContent = '';
      data.crumbs.forEach((c, i) => { if (i) put(crumbs, h('span.muted', '/')); put(crumbs, h('button.btn.text.small.ce-crumb', { type: 'button', onclick: () => go(c.path) }, c.name)); });
      useBtn.disabled = !data.usable;
      useBtn.lastChild.textContent = data.usable ? `Use ${baseName(data.path)}` : 'Choose a folder';
      drawList(); drawStar();
    }
    filt.addEventListener('input', () => { filter = filt.value.trim(); drawList(); });
    filt.addEventListener('keydown', (e) => { if (e.key === 'Enter') { const first = list.querySelector('.ce-item:not(.ce-up)'); if (first) first.click(); } });
    let typed = false;
    pathIn.addEventListener('input', () => { typed = true; });
    pathIn.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); typed = false; go(pathIn.value.trim()); } });
    const newFolder = h('button.btn.text.small', { type: 'button', onclick: async () => {
      if (!data) return;
      const name = await promptDialog({ title: 'New folder', iconName: 'add', label: `Name of the new folder in ${baseName(data.path) || '/'}`, confirm: 'Create' });
      if (!name || !name.trim()) return;
      try { const r = await api('/api/codeenv/mkdir', 'POST', { parent: data.path, name: name.trim() }); await go(r.path); toast(`Created ${r.path}`); } catch (e) { showErr(e.message); }
    } }, icon('add'), 'New folder');
    const useBtn = h('button.btn.filled#ce-use', { type: 'button', onclick: () => data && choose(data.path) }, icon('check'), h('span', 'Use this folder'));
    const body = h('div.ce-picker',
      quick,
      h('div.row.gap8.ce-pathrow', pathIn, h('button.btn.tonal.small', { type: 'button', onclick: () => { typed = false; go(pathIn.value.trim()); } }, 'Go')),
      h('div.row.gap8.ce-nav', crumbs, h('span.grow'), star),
      h('div.row.gap8', filt, hiddenBtn, newFolder),
      list, err);
    const d = dialog({ title, iconName: 'folder_open', body, className: 'ce-dialog',
      actions: [{ label: 'Cancel', run: (x) => x.close() }, useBtn],
      onClose: () => { if (!done) resolve(null); } });
    // start in the task's folder, else the last folder used (if it still exists), else the home folder
    if (current) go(current);
    loadEnv(true).then((env) => {
      drawQuick(); drawStar();
      const last = [...(env.recent || [])].find((f) => f.path === env.last);
      if (!seq) go(last && last.exists ? env.last : '');           // unless a navigation already started
    });
  });
}

// ------------------------------------------------------------------ changes (review of this task's edits)
/** Files this task changed, with their hunks and accept / reject (the Workbench review API). */
export async function renderChanges(host, chatId) {
  loadCss('/static/css/code-env.css');
  host.textContent = '';
  const link = h('a.btn.text.small.ce-wb-link', { href: `#/workbench/review/${encodeURIComponent(chatId || '')}` }, icon('terminal', 's18'), 'Open in Workbench');
  if (!chatId) { put(host, h('div.body-s.muted', 'Changes appear here when this task edits files.'), link); return; }
  let d;
  try { d = await api('/api/devtools/review?' + new URLSearchParams({ session: chatId })); } catch (e) {
    put(host, h('div.body-s.muted', e.status === 404 ? 'No changes yet: files this task writes or edits appear here.' : e.message), link); return;
  }
  const files = d.files || [];
  const act = async (body, ask) => {
    if (ask && !(await confirmDialog(ask))) return;
    try { await api('/api/devtools/review', 'POST', { session: chatId, ...body }); } catch (e) { toastError(e); }
    renderChanges(host, chatId);
  };
  put(host, h('div.row.gap8.ce-ch-head', h('span.body-s.grow', files.length ? `${files.length} file${files.length === 1 ? '' : 's'} to review` : 'Nothing to review'),
    files.length ? [h('button.btn.text.small', { type: 'button', onclick: () => act({ action: 'reject_all' }, { title: 'Reject every change?', message: 'Every file this task changed goes back to how it was before; files it created are deleted.', confirm: 'Reject all', danger: true }) }, icon('undo'), 'Reject all'),
      h('button.btn.tonal.small', { type: 'button', onclick: () => act({ action: 'accept_all' }, { title: 'Accept every change?', message: 'The files stay as they are and leave the review.', confirm: 'Accept all' }) }, icon('check'), 'Accept all')] : null), link);
  for (const f of files) {
    const det = h('details.ce-file', h('summary', icon(f.created ? 'add_circle' : 'edit', 's16'), h('span.grow.ellipsis.mono', { title: f.path }, f.path),
      f.reviewable ? h('span.body-s.muted', `+${f.added} −${f.removed}`) : null));
    if (!f.reviewable) put(det, h('div.body-s.muted', f.note || ''));
    else {
      put(det, h('div.row.gap8.ce-file-acts', h('button.btn.text.small', { type: 'button', onclick: () => act({ path: f.path, action: 'reject_file', hash: f.hash }) }, icon('undo'), 'Reject file'),
        h('button.btn.text.small', { type: 'button', onclick: () => act({ path: f.path, action: 'accept_file', hash: f.hash }) }, icon('check'), 'Accept file')));
      if (f.binary) put(det, h('div.body-s.muted', 'Binary file: accept or reject it as a whole.'));
      else (f.hunks || []).forEach((hk, i) => put(det, h('div.ce-hunk', h('div.row.gap8', h('code.grow.ellipsis', hk.header),
        h('button.icon-btn.small', { type: 'button', title: 'Reject this change', 'aria-label': 'Reject this change', onclick: () => act({ path: f.path, action: 'reject', hunk: i, hash: f.hash }) }, icon('close', 's16')),
        h('button.icon-btn.small', { type: 'button', title: 'Accept this change', 'aria-label': 'Accept this change', onclick: () => act({ path: f.path, action: 'accept', hunk: i, hash: f.hash }) }, icon('check', 's16'))),
      h('pre.ce-diff', (hk.rows || []).slice(0, 400).map((r) => h('span' + (r.t === '+' ? '.add' : r.t === '-' ? '.del' : ''), (r.t || ' ') + (r.s || '') + '\n'))))));
    }
    put(host, det);
  }
}

export { tilde, baseName };
