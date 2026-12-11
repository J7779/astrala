// Workbench (#/workbench): the coding tools. Files (tree that follows .gitignore, viewer with highlighting, search,
// outline, open at line), Git (status, per-hunk stage / unstage / discard, commit with "write it for me", branches,
// log, stash), Review (every file an agent run changed, accept / reject per hunk or file, explain), Terminal (a
// command runner, not a TTY) and Project (detected test / lint / build commands with a pass/fail summary, TODOs).
// Backend: astrala/features/devtools.py (admin-only). Paths are always relative to the chosen working directory.

import { h, icon, api, stream, put, loadCss, emit, ago, defaultModel, copyText } from '../core.js';
import { toast, toastError, confirmDialog, promptDialog, dialog, select, segmented, tabs, emptyState } from '../ui.js';
import { md } from '../md.js';
import { go } from '../app.js';

const W = { roots: [], root: null, tab: 'files', features: {}, mode: 'ask', open: null, gitSel: null, review: { session: '', view: 'unified' } };
let el; let bar; let body; let tabBar; let polling = null;

const enc = encodeURIComponent;
const q = (path, params) => path + '?' + Object.entries(params).filter(([, v]) => v !== undefined && v !== null && v !== '').map(([k, v]) => `${k}=${enc(v)}`).join('&');
const rootPath = () => (W.roots.find((r) => r.id === W.root) || {}).path || '';

export async function mount(root) {
  el = root;
  loadCss('/static/css/workbench.css');
  bar = h('div.wb-bar');
  tabBar = h('div.wb-tabs');
  body = h('div.wb-body');
  put(el, h('div.wb-page', h('header.wb-head', h('h1.title-l', icon('terminal'), ' Workbench'), bar), tabBar, body));
}

export async function show(params = []) {
  if (params[0] && ['files', 'git', 'review', 'terminal', 'project'].includes(params[0])) W.tab = params[0];
  if (W.tab === 'review' && params[1]) W.review.session = decodeURIComponent(params[1]);   // #/workbench/review/<chat id>
  await loadRoots();
}

export function hide() { stopPolling(); }

async function loadRoots() {
  let d;
  try { d = await api('/api/devtools/roots'); } catch (e) { put(body, emptyState('block', 'Coding tools are not available', e.message)); return; }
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

const TABS = [
  { id: 'files', label: 'Files', icon: 'folder' }, { id: 'git', label: 'Git', icon: 'route' },
  { id: 'review', label: 'Review', icon: 'edit_note' }, { id: 'terminal', label: 'Terminal', icon: 'terminal' },
  { id: 'project', label: 'Project', icon: 'checklist' },
];

function renderTabs() {
  const on = TABS.filter((t) => W.features[t.id] !== false);
  if (!on.find((t) => t.id === W.tab)) W.tab = on.length ? on[0].id : 'files';
  tabBar.textContent = '';
  put(tabBar, tabs(on, W.tab, (id) => { W.tab = id; renderTab(); }));
}

function renderTab() {
  stopPolling();
  body.textContent = '';
  if (W.tab !== 'review' && !W.root) { put(body, emptyState('folder_open', 'Open a folder', 'Choose the working directory the coding tools work in.', h('button.btn.filled', { onclick: addRoot }, icon('folder_open'), 'Open a folder'))); return; }
  ({ files: renderFiles, git: renderGit, review: renderReview, terminal: renderTerminal, project: renderProject })[W.tab]();
}

function stopPolling() { if (polling) { clearTimeout(polling); polling = null; } }

// ------------------------------------------------------------------ helpers
const LANG = { python: 'py', js: 'js', ts: 'ts', sh: 'sh', yaml: 'yaml', toml: 'toml', ruby: 'rb', make: 'make', dockerfile: 'dockerfile', sql: 'sql', ini: 'ini', perl: 'perl', r: 'r' };

function highlighted(text, lang) {
  // The app's own highlighter (md.js) through a fenced block; plain text when that is not safe or too large.
  const code = h('code.wb-src');
  if (text.length > 300000 || text.includes('```')) { code.textContent = text; return code; }
  const tpl = document.createElement('template');
  tpl.innerHTML = md('```' + (LANG[lang] || lang || 'text') + '\n' + text + '\n```');
  const c = tpl.content.querySelector('code');
  if (c) code.innerHTML = c.innerHTML; else code.textContent = text;
  return code;
}

function diffLines(lines) {
  const box = h('div.wb-diff');
  for (const l of lines) {
    const t = l[0];
    const cls = t === '+' ? 'df-a' : t === '-' ? 'df-d' : t === '\\' ? 'wb-nonl' : 'df-n';
    put(box, h('span.' + cls, l.replace(/\r$/, '') || ' '));
  }
  return box;
}

async function sendToChat(text) {
  go('/chat');
  for (let i = 0; i < 40; i++) {
    const ta = document.getElementById('composer-input');
    if (ta) {
      emit('new-chat');
      await new Promise((r) => setTimeout(r, 50));
      ta.value = text;
      ta.dispatchEvent(new Event('input', { bubbles: true }));
      ta.focus();
      toast('Added to a new chat: review it and press Enter to send.');
      return;
    }
    await new Promise((r) => setTimeout(r, 100));
  }
  copyText(text);
  toast('Copied to the clipboard: paste it into a chat.');
}

function askModel(title, payload) {
  const out = h('div.md.wb-ask', h('span.muted', 'Thinking…'));
  let text = '';
  const ctl = new AbortController();
  const d = dialog({ title, iconName: 'auto_awesome', body: out, size: 'wide', onClose: () => ctl.abort(), actions: [{ label: 'Close', run: (x) => x.close() }] });
  stream('/api/devtools/ask', { ...payload, model: defaultModel() }, (ev) => {
    if (ev.type === 'text') { text += ev.text; out.innerHTML = md(text); }
    else if (ev.type === 'error') { out.textContent = ev.message; }
  }, ctl.signal).catch((e) => { if (e.name !== 'AbortError') out.textContent = e.message; });
  return d;
}

// ------------------------------------------------------------------ files
function renderFiles() {
  const tree = h('div.wb-tree', { role: 'tree', 'aria-label': 'Files' });
  const search = h('input.input.dense#wb-search', { placeholder: 'Search in files (Enter)', 'aria-label': 'Search in files',
    onkeydown: (e) => { if (e.key === 'Enter') runSearch(search.value.trim(), side, tree); } });
  const side = h('div.wb-side', h('div.wb-side-head', search), tree);
  const viewer = h('div.wb-main#wb-viewer', emptyState('description', 'Choose a file', 'Pick a file on the left to view it.'));
  put(body, h('div.wb-split', side, viewer));
  loadDir('', tree, 0);
  if (W.open) openFile(W.open.path, W.open.line);
}

async function loadDir(path, box, depth) {
  let d;
  try { d = await api(q('/api/devtools/tree', { root: W.root, path })); } catch (e) { put(box, h('div.wb-err', e.message)); return; }
  for (const e of d.entries) {
    const row = h('button.wb-node' + (e.dir ? '.dir' : '') + (e.outside ? '.outside' : ''), { role: 'treeitem', style: { paddingLeft: `${8 + depth * 14}px` }, dataset: { path: e.path },
      title: e.outside ? 'A link that points outside the working directory' : e.path },
    icon(e.dir ? 'chevron_right' : e.secret ? 'lock' : 'description', 's18'), h('span.wb-name', e.name));
    const kids = h('div.wb-kids', { hidden: true });
    if (e.dir) {
      row.onclick = () => { const open = kids.hidden; kids.hidden = !open; row.classList.toggle('open', open); row.setAttribute('aria-expanded', open); if (open && !kids.dataset.loaded) { kids.dataset.loaded = '1'; loadDir(e.path, kids, depth + 1); } };
    } else if (!e.outside) {
      row.onclick = () => openFile(e.path);
    }
    put(box, row, e.dir ? kids : null);
  }
  if (d.hidden) put(box, h('div.wb-hint', { style: { paddingLeft: `${8 + depth * 14}px` } }, `${d.hidden} ignored by .gitignore`));
}

async function runSearch(text, side, tree) {
  if (!text) return;
  let d;
  try { d = await api(q('/api/devtools/search', { root: W.root, q: text })); } catch (e) { toastError(e); return; }
  tree.hidden = true;
  side.querySelector('.wb-results')?.remove();
  const res = h('div.wb-results', h('div.wb-res-head', h('span.label-l', `${d.hits.length} match${d.hits.length === 1 ? '' : 'es'}`),
    h('button.btn.text.small', { onclick: () => { res.remove(); tree.hidden = false; } }, icon('arrow_back'), 'Files')));
  for (const hit of d.hits) {
    put(res, h('button.wb-hit', { onclick: () => openFile(hit.path, hit.line) }, h('span.wb-hit-path', `${hit.path}:${hit.line}`), h('span.wb-hit-text', hit.text)));
  }
  put(side, res);
}

async function openFile(path, line, reveal = false) {
  W.open = { path, line };
  const viewer = document.getElementById('wb-viewer');
  if (!viewer) { W.tab = 'files'; renderTabs(); renderTab(); return; }
  let f;
  try { f = await api(q('/api/devtools/file', { root: W.root, path, reveal: reveal ? 1 : '' })); } catch (e) { toastError(e); return; }
  viewer.textContent = '';
  const head = h('div.wb-file-head', h('span.wb-file-path', f.path), h('span.muted.body-s', `${f.lang} · ${f.size.toLocaleString()} bytes${f.crlf ? ' · CRLF' : ''}`),
    h('span.grow'),
    f.text != null ? h('button.btn.text.small', { onclick: () => showOutline(f.path, viewer) }, icon('account_tree'), 'Outline') : null,
    h('button.icon-btn', { title: 'Copy path', onclick: () => copyText(f.path) }, icon('content_copy')));
  put(viewer, head);
  if (f.hidden) {
    put(viewer, h('div.wb-secret', icon('lock'), h('div', h('div.title-s', 'This file usually holds secrets'), h('p.body-m.muted', 'Its contents are hidden so they do not end up on screen or in a screenshot by accident. Showing them is recorded in the audit log.'),
      h('button.btn.tonal#wb-reveal', { onclick: () => openFile(path, line, true) }, icon('visibility'), 'Show contents'))));
    return;
  }
  if (f.binary || f.too_large) { put(viewer, emptyState('block', f.binary ? 'Binary file' : 'File too large', f.binary ? 'This file is not text.' : 'Raise the limit in Settings → Coding tools to view it.')); return; }
  const n = f.text.split('\n').length;
  const gutter = h('div.wb-gutter', { 'aria-hidden': 'true' });
  gutter.textContent = Array.from({ length: n }, (_, i) => i + 1).join('\n');
  const band = h('div.wb-band', { hidden: true });
  const code = h('div.wb-code', gutter, h('pre.wb-pre', band, highlighted(f.text, f.lang)));
  put(viewer, code);
  if (line) gotoLine(code, band, line);
}

function gotoLine(code, band, line) {
  const lh = parseFloat(getComputedStyle(code.querySelector('.wb-pre')).lineHeight) || 20;
  band.hidden = false;
  band.style.top = `${(line - 1) * lh + 8}px`;
  band.style.height = `${lh}px`;
  code.scrollTop = Math.max(0, (line - 1) * lh - code.clientHeight / 3);
}

async function showOutline(path, viewer) {
  let d;
  try { d = await api(q('/api/devtools/outline', { root: W.root, path })); } catch (e) { toastError(e); return; }
  const list = h('div.wb-outline');
  if (!d.symbols.length) put(list, h('div.muted.body-m', { style: { padding: '12px' } }, 'No functions or classes found.'));
  const dlg = dialog({ title: `Outline · ${path}`, iconName: 'account_tree', body: list, actions: [{ label: 'Close', run: (x) => x.close() }] });
  for (const s of d.symbols) {
    put(list, h('button.wb-sym', { style: { paddingLeft: `${8 + Math.min(s.depth, 8) * 8}px` }, onclick: () => {
      dlg.close();
      const code = viewer.querySelector('.wb-code');
      if (code) gotoLine(code, code.querySelector('.wb-band'), s.line);
    } }, h('span.wb-kind', s.kind), h('span', s.name), h('span.muted', `:${s.line}`)));
  }
}

// ------------------------------------------------------------------ git
async function renderGit() {
  let st;
  try { st = await api(q('/api/devtools/git/status', { root: W.root })); } catch (e) { put(body, h('div.wb-err', e.message)); return; }
  if (!st.repo) { put(body, emptyState('route', 'No Git repository here', st.message)); return; }
  const side = h('div.wb-side.wb-git-side');
  const main = h('div.wb-main#wb-gitmain', emptyState('splitscreen', 'Choose a file', 'Pick a changed file to see its diff.'));
  put(body, h('div.wb-split', side, main));
  // branch row
  const branchBox = h('div.wb-row');
  put(side, branchBox);
  api(q('/api/devtools/git/branches', { root: W.root })).then((b) => {
    const s = select(b.branches.map((x) => ({ value: x.name, label: x.name })), st.branch, (v) => gitPost('/api/devtools/git/branch', { name: v, action: 'switch' }), 'input.dense.wb-branch');
    s.setAttribute('aria-label', 'Branch');
    put(branchBox, icon('route', 's18'), b.branches.length ? s : h('span', st.branch),
      h('button.icon-btn', { title: 'New branch', onclick: async () => { const name = await promptDialog({ title: 'New branch', label: 'Name', confirm: 'Create' }); if (name) gitPost('/api/devtools/git/branch', { name, action: 'create' }); } }, icon('add')),
      h('button.icon-btn', { title: 'Stash changes', onclick: async () => { const message = await promptDialog({ title: 'Stash changes', label: 'Message (optional)', confirm: 'Stash' }); if (message !== null && message !== undefined) gitPost('/api/devtools/git/stash', { action: 'push', message, untracked: true }); } }, icon('inventory_2')));
  }).catch(toastError);
  // commit box
  const msg = h('textarea.input.wb-msg#wb-commit-msg', { rows: 3, placeholder: 'Commit message', 'aria-label': 'Commit message' });
  const staged = st.files.filter((f) => f.staged);
  const changes = st.files.filter((f) => f.unstaged);
  put(side, h('div.wb-commit', msg, h('div.wb-row',
    h('button.btn.text.small', { disabled: !staged.length, onclick: () => writeMessage(msg) }, icon('auto_awesome'), 'Write it for me'), h('span.grow'),
    h('button.btn.filled.small#wb-commit', { disabled: !staged.length, onclick: async () => { if (await gitPost('/api/devtools/git/commit', { message: msg.value })) toast('Committed.'); } }, icon('check'), `Commit ${staged.length || ''}`))));
  const group = (title, files, isStaged) => {
    const g = h('div.wb-group', h('div.wb-group-head', h('span.label-l', `${title} (${files.length})`), h('span.grow'),
      files.length ? h('button.btn.text.small', { onclick: () => gitPost('/api/devtools/git/file', { paths: files.map((f) => f.path), action: isStaged ? 'unstage' : 'stage' }) }, isStaged ? 'Unstage all' : 'Stage all') : null));
    for (const f of files) {
      const code = isStaged ? f.x : (f.untracked ? 'U' : f.y);
      put(g, h('div.wb-file', { dataset: { path: f.path } },
        h('button.wb-file-open', { onclick: () => showGitDiff(f, isStaged) }, h('span.wb-st.st-' + code, code), h('span.wb-name', f.orig ? `${f.orig} → ${f.path}` : f.path)),
        isStaged ? h('button.icon-btn.small', { title: 'Unstage', onclick: () => gitPost('/api/devtools/git/file', { paths: [f.path], action: 'unstage' }) }, icon('remove'))
          : h('span.wb-acts', h('button.icon-btn.small', { title: 'Discard changes', onclick: () => discardFile(f) }, icon('undo')),
            h('button.icon-btn.small', { title: 'Stage', onclick: () => gitPost('/api/devtools/git/file', { paths: [f.path], action: 'stage' }) }, icon('add')))));
    }
    return g;
  };
  put(side, group('Staged', staged, true), group('Changes', changes, false));
  // log and stash, loaded lazily
  const more = h('div.wb-group', h('div.wb-group-head', h('span.label-l', 'History')));
  put(side, more);
  api(q('/api/devtools/git/log', { root: W.root, n: 30 })).then((d) => {
    for (const c of d.commits) put(more, h('button.wb-commit-row', { onclick: () => showCommit(c.commit) }, h('span.wb-sha', c.commit.slice(0, 7)), h('span.wb-name', c.subject), h('span.muted.body-s', ago(c.ts))));
    if (!d.commits.length) put(more, h('div.wb-hint', 'No commits yet.'));
  }).catch(() => {});
  api(q('/api/devtools/git/stash', { root: W.root })).then((d) => {
    if (!d.stashes.length) return;
    const sg = h('div.wb-group', h('div.wb-group-head', h('span.label-l', 'Stashes')));
    for (const s of d.stashes) {
      put(sg, h('div.wb-file', h('span.wb-name', `stash@{${s.index}} ${s.message}`),
        h('button.btn.text.small', { onclick: () => gitPost('/api/devtools/git/stash', { action: 'pop', index: s.index }) }, 'Pop'),
        h('button.icon-btn.small', { title: 'Drop', onclick: async () => { if (await confirmDialog({ title: 'Drop this stash?', message: s.message, confirm: 'Drop', danger: true })) gitPost('/api/devtools/git/stash', { action: 'drop', index: s.index }); } }, icon('delete'))));
    }
    put(side, sg);
  }).catch(() => {});
  if (W.gitSel) {
    const f = st.files.find((x) => x.path === W.gitSel.path);
    if (f && (W.gitSel.staged ? f.staged : f.unstaged)) showGitDiff(f, W.gitSel.staged);
  }
}

async function gitPost(path, payload) {
  try { const r = await api(path, 'POST', { root: W.root, ...payload }); renderTab(); return r; } catch (e) { toastError(e); return null; }
}

async function discardFile(f) {
  if (!(await confirmDialog({ title: 'Discard changes?', message: `${f.path}\n${f.untracked ? 'This new file will be deleted.' : 'Your changes to this file will be lost.'} This cannot be undone.`, confirm: 'Discard', danger: true }))) return;
  gitPost('/api/devtools/git/file', { paths: [f.path], action: 'discard' });
}

async function writeMessage(ta) {
  ta.value = '';
  ta.placeholder = 'Writing…';
  try {
    await stream('/api/devtools/ask', { kind: 'commit', root: W.root, model: defaultModel() }, (ev) => {
      if (ev.type === 'text') ta.value += ev.text;
      else if (ev.type === 'error') toast(ev.message, { error: true });
    });
    ta.value = ta.value.trim().replace(/^```\w*\n?|```$/g, '').trim();
  } catch (e) { toastError(e); } finally { ta.placeholder = 'Commit message'; }
}

async function showGitDiff(f, staged) {
  W.gitSel = { path: f.path, staged };
  const main = document.getElementById('wb-gitmain');
  let d;
  try { d = await api(q('/api/devtools/git/diff', { root: W.root, path: f.path, staged: staged ? 1 : '' })); } catch (e) { toastError(e); return; }
  main.textContent = '';
  put(main, h('div.wb-file-head', h('span.wb-file-path', f.path), h('span.muted.body-s', staged ? 'staged' : f.untracked ? 'new file (untracked)' : 'not staged')));
  if (f.untracked) { put(main, h('p.body-m.muted.wb-pad', 'A new file: stage it to see it as a diff.')); return; }
  const fd = d.files[0];
  if (!fd) { put(main, h('p.body-m.muted.wb-pad', 'No changes.')); return; }
  if (fd.binary) { put(main, h('p.body-m.muted.wb-pad', 'Binary file: stage, unstage or discard it as a whole.')); return; }
  fd.hunks.forEach((hk, i) => {
    const acts = staged ? [h('button.btn.text.small.wb-unstage-hunk', { onclick: () => hunk(fd, i, 'unstage') }, icon('remove'), 'Unstage hunk')]
      : [h('button.btn.text.small.wb-discard-hunk', { onclick: () => hunk(fd, i, 'discard') }, icon('undo'), 'Discard hunk'),
        h('button.btn.text.small.wb-stage-hunk', { onclick: () => hunk(fd, i, 'stage') }, icon('add'), 'Stage hunk')];
    if (fd.rename) acts.length = 0;
    put(main, h('div.wb-hunk', h('div.wb-hunk-head', h('code', hk.header), h('span.grow'), ...acts), diffLines(hk.lines)));
  });
}

async function hunk(fd, i, action) {
  if (action === 'discard' && !(await confirmDialog({ title: 'Discard this hunk?', message: 'The change is removed from the file. This cannot be undone.', confirm: 'Discard', danger: true }))) return;
  gitPost('/api/devtools/git/hunk', { path: fd.path, hunk: i, action, hash: fd.hash });
}

async function showCommit(rev) {
  let d;
  try { d = await api(q('/api/devtools/git/show', { root: W.root, rev })); } catch (e) { toastError(e); return; }
  const main = document.getElementById('wb-gitmain');
  main.textContent = '';
  put(main, h('div.wb-file-head', h('span.wb-sha', d.commit.slice(0, 10)), h('span.muted.body-s', `${d.author} · ${ago(d.ts)}`)), h('pre.wb-commit-msg', d.message));
  for (const f of d.files) {
    put(main, h('div.wb-hunk', h('div.wb-hunk-head', h('span.wb-file-path', f.path), h('span.muted.body-s', `+${f.added} −${f.removed}`)),
      f.binary ? h('div.wb-hint', 'Binary file') : diffLines(f.hunks.flatMap((x) => [x.header, ...x.lines]))));
  }
}

// ------------------------------------------------------------------ review
async function renderReview() {
  let s;
  try { s = await api('/api/devtools/review/sessions'); } catch (e) { put(body, h('div.wb-err', e.message)); return; }
  if (!s.sessions.length) { put(body, emptyState('edit_note', 'Nothing to review', 'When an agent writes or edits files in a chat, its changes show up here.')); return; }
  if (!s.sessions.find((x) => x.id === W.review.session)) W.review.session = s.sessions[0].id;
  const pick = select(s.sessions.map((x) => ({ value: x.id, label: `${x.title || x.id} · ${x.files} file${x.files === 1 ? '' : 's'} · ${ago(x.ts)}` })), W.review.session, (v) => { W.review.session = v; renderTab(); }, 'input.dense.wb-session');
  pick.setAttribute('aria-label', 'Conversation');
  const list = h('div.wb-review#wb-review');
  put(body, h('div.wb-row.wb-review-bar', pick,
    segmented([{ value: 'unified', label: 'Unified' }, { value: 'split', label: 'Side by side' }], W.review.view, (v) => { W.review.view = v; loadReview(list); }),
    h('span.grow'),
    h('button.btn.text.small#wb-reject-all', { onclick: () => reviewAll('reject_all') }, icon('undo'), 'Reject all'),
    h('button.btn.tonal.small#wb-accept-all', { onclick: () => reviewAll('accept_all') }, icon('done_all'), 'Accept all')), list);
  loadReview(list);
}

async function loadReview(list) {
  let d;
  try { d = await api(q('/api/devtools/review', { session: W.review.session })); } catch (e) { toastError(e); return; }
  list.textContent = '';
  if (!d.files.length) { put(list, emptyState('task_alt', 'All reviewed', 'Every change in this run was accepted or rejected.')); return; }
  for (const f of d.files) {
    const card = h('div.wb-rfile', { dataset: { path: f.path } }, h('div.wb-file-head', icon(f.created ? 'add_circle' : 'edit', 's18'), h('span.wb-file-path', f.path),
      h('span.muted.body-s', f.reviewable ? `+${f.added} −${f.removed}` : ''), h('span.grow'),
      f.reviewable ? [
        h('button.btn.text.small', { onclick: () => explain(f, null) }, icon('auto_awesome'), 'Explain'),
        h('button.btn.text.small', { onclick: () => reviewAct(f, 'reject_file') }, icon('undo'), 'Reject file'),
        h('button.btn.text.small', { onclick: () => reviewAct(f, 'accept_file') }, icon('check'), 'Accept file')] : null));
    if (!f.reviewable) put(card, h('div.wb-hint', f.note));
    else if (f.binary) put(card, h('div.wb-hint', 'Binary file: accept or reject it as a whole.'));
    else {
      f.hunks.forEach((hk, i) => put(card, h('div.wb-hunk', h('div.wb-hunk-head', h('code', hk.header), h('span.grow'),
        h('button.btn.text.small', { onclick: () => explain(f, i) }, icon('auto_awesome'), 'Explain'),
        h('button.btn.text.small.wb-reject-hunk', { onclick: () => reviewAct(f, 'reject', i) }, icon('close'), 'Reject'),
        h('button.btn.text.small.wb-accept-hunk', { onclick: () => reviewAct(f, 'accept', i) }, icon('check'), 'Accept')),
      W.review.view === 'split' ? splitRows(hk.rows) : diffLines(hk.rows.map((r) => r.t + r.s)))));
    }
    put(list, card);
  }
}

function splitRows(rows) {
  const t = h('div.wb-sbs');
  const cell = (r, side) => h('div.wb-sbs-c' + (r ? (r.t === '-' ? '.df-d' : r.t === '+' ? '.df-a' : '') : '.empty'), r ? h('span.wb-ln', String(side === 'a' ? r.a : r.b)) : null, r ? r.s || ' ' : ' ');
  let i = 0;
  while (i < rows.length) {
    if (rows[i].t === ' ') { put(t, cell(rows[i], 'a'), cell(rows[i], 'b')); i++; continue; }
    const del = []; const add = [];
    while (i < rows.length && rows[i].t === '-') del.push(rows[i++]);
    while (i < rows.length && rows[i].t === '+') add.push(rows[i++]);
    for (let k = 0; k < Math.max(del.length, add.length); k++) put(t, cell(del[k], 'a'), cell(add[k], 'b'));
  }
  return t;
}

async function reviewAct(f, action, hunkIdx) {
  if (action === 'reject_file' && !(await confirmDialog({ title: 'Reject every change to this file?', message: f.created ? `${f.path}\nThe file the agent created will be deleted.` : `${f.path}\nThe file goes back to how it was before the run.`, confirm: 'Reject', danger: true }))) return;
  try { await api('/api/devtools/review', 'POST', { session: W.review.session, path: f.path, action, hunk: hunkIdx, hash: f.hash }); } catch (e) { toastError(e); }
  loadReview(document.getElementById('wb-review'));
}

async function reviewAll(action) {
  if (!(await confirmDialog({ title: action === 'accept_all' ? 'Accept every change?' : 'Reject every change?', message: action === 'accept_all' ? 'The files stay as they are and leave the review.' : 'Every file this run changed goes back to how it was before; files it created are deleted.', confirm: action === 'accept_all' ? 'Accept all' : 'Reject all', danger: action === 'reject_all' }))) return;
  try { await api('/api/devtools/review', 'POST', { session: W.review.session, action }); } catch (e) { toastError(e); }
  loadReview(document.getElementById('wb-review'));
}

function explain(f, i) {
  const hs = i == null ? f.hunks : [f.hunks[i]];
  const diff = `--- a/${f.path}\n+++ b/${f.path}\n` + hs.map((x) => [x.header, ...x.rows.map((r) => r.t + r.s)].join('\n')).join('\n');
  askModel(`Explain · ${f.name}`, { kind: 'explain', diff });
}

// ------------------------------------------------------------------ terminal
const history = [];

function outputBox() { return h('pre.wb-out#wb-out', { 'aria-live': 'polite' }); }

function renderTerminal() {
  const out = outputBox();
  let hi = history.length;
  const input = h('input.input.wb-cmd#wb-cmd', { placeholder: 'Command, e.g. git log --oneline -5 (no shell: pipes and ; are plain text)', 'aria-label': 'Command', autocomplete: 'off', spellcheck: false,
    onkeydown: (e) => {
      if (e.key === 'Enter') run();
      else if (e.key === 'ArrowUp' && hi > 0) { input.value = history[--hi]; e.preventDefault(); }
      else if (e.key === 'ArrowDown') { hi = Math.min(history.length, hi + 1); input.value = history[hi] || ''; e.preventDefault(); }
    } });
  const stop = h('button.btn.text#wb-stop', { hidden: true }, icon('stop'), 'Stop');
  const status = h('span.muted.body-s.wb-status');
  const send = h('button.btn.text.small#wb-send', { onclick: () => sendToChat(`I ran \`${out.dataset.cmd || ''}\` in ${rootPath()}:\n\n\`\`\`\n${out.textContent.slice(-12000)}\n\`\`\`\n\n`) }, icon('forum'), 'Send output to chat');
  const runIt = h('button.btn.filled#wb-run', { onclick: () => run() }, icon('play_arrow'), 'Run');
  const past = h('div.wb-past');
  put(body, h('div.wb-term', h('div.wb-row.wb-cwd', icon('folder', 's18'), h('code', rootPath())), h('div.wb-row', input, runIt, stop),
    h('div.wb-row', status, h('span.grow'), send), out, past));
  input.focus();
  api('/api/devtools/term').then((d) => {
    if (!d.jobs.length) return;
    put(past, h('div.label-l', 'Recent'));
    for (const j of d.jobs.slice(0, 15)) put(past, h('button.wb-commit-row', { onclick: () => follow(j.id, out, status, stop) }, h('code.wb-name', j.command), h('span.muted.body-s', j.done ? `exit ${j.code}` : 'running')));
  }).catch(() => {});

  async function run() {
    const command = input.value.trim();
    if (!command) return;
    if (history[history.length - 1] !== command) history.push(command);
    hi = history.length;
    const job = await startCommand('/api/devtools/term', { command });
    if (job) { input.value = ''; follow(job, out, status, stop); }
  }
}

async function startCommand(path, payload) {
  try {
    let r = await api(path, 'POST', { root: W.root, ...payload });
    if (r.needs_confirm) {
      const ok = await confirmDialog({ title: 'Run this command?', message: `${r.command}\n\nin ${r.cwd}`, confirm: 'Run', iconName: 'terminal' });
      if (!ok) return null;
      r = await api(path, 'POST', { root: W.root, ...payload, confirmed: true });
    }
    return r.job;
  } catch (e) { toastError(e); return null; }
}

function follow(id, out, status, stop, onDone) {
  stopPolling();
  out.textContent = '';
  let offset = 0;
  stop.hidden = false;
  stop.onclick = () => api(`/api/devtools/term/${id}/stop`, 'POST').catch(toastError);
  const tick = async () => {
    let v;
    try { v = await api(q(`/api/devtools/term/${id}`, { offset })); } catch (e) { status.textContent = e.message; stop.hidden = true; return; }
    out.dataset.cmd = v.command;
    if (v.out) { out.append(v.out); out.scrollTop = out.scrollHeight; }
    offset = v.offset;
    status.textContent = v.done ? (v.timed_out ? 'Timed out' : v.stopped ? 'Stopped' : `Exit code ${v.code}`) : `Running: ${v.command}`;
    if (v.done) { stop.hidden = true; polling = null; if (onDone) onDone(v); return; }
    polling = setTimeout(tick, 300);
  };
  tick();
}

// ------------------------------------------------------------------ project
async function renderProject() {
  const out = outputBox();
  const status = h('span.muted.body-s.wb-status');
  const stop = h('button.btn.text', { hidden: true }, icon('stop'), 'Stop');
  const summary = h('div.wb-summary');
  const cmds = h('div.wb-cmds');
  const todos = h('div.wb-todos', h('button.btn.text.small#wb-todos', { onclick: () => loadTodos(todos) }, icon('checklist'), 'Find TODO / FIXME'));
  put(body, h('div.wb-term', h('div.label-l', 'Detected commands'), cmds, h('div.wb-row', status, h('span.grow'), stop), summary, out, h('div.label-l', 'TODOs'), todos));
  let d;
  try { d = await api(q('/api/devtools/project', { root: W.root })); } catch (e) { put(cmds, h('div.wb-err', e.message)); return; }
  if (!d.commands.length) put(cmds, h('div.wb-hint', 'No package.json scripts, pyproject, Makefile, Cargo.toml or go.mod found.'));
  for (const c of d.commands) {
    put(cmds, h('div.wb-cmdrow', h('span.wb-kind', c.kind), h('code.wb-name', c.command), h('span.muted.body-s', c.source),
      h('button.btn.tonal.small', { dataset: { kind: c.kind }, onclick: async () => {
        summary.textContent = '';
        const job = await startCommand('/api/devtools/project/run', { kind: c.kind });
        if (job) follow(job, out, status, stop, (v) => showSummary(v, summary, out));
      } }, icon(c.kind === 'test' ? 'science' : 'play_arrow'), c.kind === 'test' ? 'Run tests' : 'Run')));
  }
}

function showSummary(v, box, out) {
  const s = v.summary || {};
  box.textContent = '';
  const bad = (s.failed || 0) + (s.errors || 0);
  put(box, h('span.chip' + (s.ok ? '.wb-ok' : '.wb-bad'), icon(s.ok ? 'check_circle' : 'error', 's16'), s.ok ? 'Passed' : 'Failed'),
    s.runner ? h('span.body-m', `${s.passed || 0} passed · ${s.failed || 0} failed${s.errors ? ` · ${s.errors} errors` : ''}${s.skipped ? ` · ${s.skipped} skipped` : ''}`) : null,
    !s.ok || bad ? h('button.btn.tonal.small#wb-fix', { onclick: () => sendToChat(`These checks fail in ${rootPath()} (\`${v.command}\`). Find the cause and fix it, then run them again.\n\n\`\`\`\n${out.textContent.slice(-12000)}\n\`\`\``) }, icon('build'), 'Fix failures') : null);
}

async function loadTodos(box) {
  let d;
  try { d = await api(q('/api/devtools/todos', { root: W.root })); } catch (e) { toastError(e); return; }
  box.textContent = '';
  if (!d.todos.length) put(box, h('div.wb-hint', 'No TODO, FIXME, XXX or HACK comments.'));
  for (const t of d.todos) put(box, h('button.wb-hit', { onclick: () => { W.tab = 'files'; W.open = { path: t.path, line: t.line }; renderTabs(); renderTab(); } },
    h('span.wb-hit-path', h('span.wb-kind', t.tag), ` ${t.path}:${t.line}`), h('span.wb-hit-text', t.text)));
}
