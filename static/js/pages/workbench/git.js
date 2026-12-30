// Workbench → Git: status, stage / unstage / discard per file or hunk, commit (with "write it for me"), branches,
// history and stashes. Everything that loses work asks first, in Simple mode too.

import { h, icon, api, stream, put, ago, defaultModel } from '../../core.js';
import { toast, toastError, confirmDialog, promptDialog, select, emptyState } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { W, view, q, diffLines } from './shared.js';

export async function renderGit(body) {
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
      h('button.icon-btn', { title: 'New branch', 'aria-label': 'New branch', onclick: async () => { const name = await promptDialog({ title: 'New branch', label: 'Name', confirm: 'Create' }); if (name) gitPost('/api/devtools/git/branch', { name, action: 'create' }); } }, icon('add')),
      h('button.icon-btn.adv-only', { title: 'Stash changes', 'aria-label': 'Stash changes', onclick: async () => { const message = await promptDialog({ title: 'Stash changes', label: 'Message (optional)', confirm: 'Stash' }); if (message !== null && message !== undefined) gitPost('/api/devtools/git/stash', { action: 'push', message, untracked: true }); } }, icon('inventory_2')));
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
        isStaged ? h('button.icon-btn.small', { title: 'Unstage', 'aria-label': `Unstage ${f.path}`, onclick: () => gitPost('/api/devtools/git/file', { paths: [f.path], action: 'unstage' }) }, icon('remove'))
          : h('span.wb-acts', h('button.icon-btn.small', { title: 'Discard changes', 'aria-label': `Discard changes to ${f.path}`, onclick: () => discardFile(f) }, icon('undo')),
            h('button.icon-btn.small', { title: 'Stage', 'aria-label': `Stage ${f.path}`, onclick: () => gitPost('/api/devtools/git/file', { paths: [f.path], action: 'stage' }) }, icon('add')))));
    }
    return g;
  };
  put(side, group('Staged', staged, true), group('Changes', changes, false));
  // log and stash, loaded lazily
  const more = h('details.wb-group.wb-history', { open: isAdvanced() }, h('summary.wb-group-head', icon('chevron_right', 's18'), h('span.label-l', 'History')));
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
        h('button.icon-btn.small', { title: 'Drop', 'aria-label': `Drop stash ${s.index}`, onclick: async () => { if (await confirmDialog({ title: 'Drop this stash?', message: s.message, confirm: 'Drop', danger: true })) gitPost('/api/devtools/git/stash', { action: 'drop', index: s.index }); } }, icon('delete'))));
    }
    put(side, sg);
  }).catch(() => {});
  if (W.gitSel) {
    const f = st.files.find((x) => x.path === W.gitSel.path);
    if (f && (W.gitSel.staged ? f.staged : f.unstaged)) showGitDiff(f, W.gitSel.staged);
  }
}

async function gitPost(path, payload) {
  try { const r = await api(path, 'POST', { root: W.root, ...payload }); view.redraw(); return r; } catch (e) { toastError(e); return null; }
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
    const acts = staged ? [h('button.btn.text.small.adv-only.wb-unstage-hunk', { onclick: () => hunk(fd, i, 'unstage') }, icon('remove'), 'Unstage hunk')]
      : [h('button.btn.text.small.adv-only.wb-discard-hunk', { onclick: () => hunk(fd, i, 'discard') }, icon('undo'), 'Discard hunk'),
        h('button.btn.text.small.adv-only.wb-stage-hunk', { onclick: () => hunk(fd, i, 'stage') }, icon('add'), 'Stage hunk')];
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
