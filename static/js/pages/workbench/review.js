// Workbench → Review: every file an agent run changed, accepted or rejected per hunk, per file or all at once.

import { h, icon, api, put, ago } from '../../core.js';
import { toastError, confirmDialog, select, segmented, emptyState } from '../../ui.js';
import { W, view, q, diffLines, askModel } from './shared.js';

export async function renderReview(body) {
  let s;
  try { s = await api('/api/devtools/review/sessions'); } catch (e) { put(body, h('div.wb-err', e.message)); return; }
  if (!s.sessions.length) { put(body, emptyState('edit_note', 'Nothing to review', 'When an agent writes or edits files in a chat, its changes show up here.')); return; }
  if (!s.sessions.find((x) => x.id === W.review.session)) W.review.session = s.sessions[0].id;
  const pick = select(s.sessions.map((x) => ({ value: x.id, label: `${x.title || x.id} · ${x.files} file${x.files === 1 ? '' : 's'} · ${ago(x.ts)}` })), W.review.session, (v) => { W.review.session = v; view.redraw(); }, 'input.dense.wb-session');
  pick.setAttribute('aria-label', 'Conversation');
  const list = h('div.wb-review#wb-review');
  const layout = segmented([{ value: 'unified', label: 'Unified' }, { value: 'split', label: 'Side by side' }], W.review.view, (v) => { W.review.view = v; layout.classList.toggle('adv-only', v === 'unified'); loadReview(list); });
  layout.setAttribute('aria-label', 'Diff layout');
  layout.classList.toggle('adv-only', W.review.view === 'unified');   // a layout someone chose stays switchable in Simple mode
  put(body, h('div.wb-row.wb-review-bar', pick, layout, h('span.grow'),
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
        h('button.btn.text.small.adv-only', { onclick: () => explain(f, i) }, icon('auto_awesome'), 'Explain'),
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
