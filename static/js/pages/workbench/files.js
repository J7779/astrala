// Workbench → Files: a tree that follows .gitignore, search in files, and a viewer with line numbers and an outline.

import { h, icon, api, put, copyText } from '../../core.js';
import { toastError, dialog, emptyState } from '../../ui.js';
import { W, view, q, highlighted } from './shared.js';

export function renderFiles(body) {
  const tree = h('div.wb-tree', { role: 'tree', 'aria-label': 'Files', onkeydown: treeKeys });
  const search = h('input.input.dense#wb-search', { placeholder: 'Search in files (Enter)', 'aria-label': 'Search in files',
    onkeydown: (e) => { if (e.key === 'Enter') runSearch(search.value.trim(), side, tree); } });
  const side = h('div.wb-side', h('div.wb-side-head', search), tree);
  const viewer = h('div.wb-main#wb-viewer', emptyState('description', 'Choose a file', 'Pick a file on the left to view it.'));
  put(body, h('div.wb-split', side, viewer));
  loadDir('', tree, 0);
  if (W.open) openFile(W.open.path, W.open.line);
}

/** Arrow keys in the tree: up and down move, right opens a folder, left closes it or goes to its parent. */
function treeKeys(e) {
  const row = e.target.closest('.wb-node');
  if (!row || !['ArrowDown', 'ArrowUp', 'ArrowRight', 'ArrowLeft'].includes(e.key)) return;
  e.preventDefault();
  const open = row.getAttribute('aria-expanded');
  if ((e.key === 'ArrowRight' && open === 'false') || (e.key === 'ArrowLeft' && open === 'true')) { row.click(); return; }
  if (e.key === 'ArrowLeft') { row.closest('.wb-kids')?.previousElementSibling?.focus(); return; }
  const rows = [...e.currentTarget.querySelectorAll('.wb-node')].filter((n) => n.offsetParent);
  rows[rows.indexOf(row) + (e.key === 'ArrowUp' ? -1 : 1)]?.focus();
}

async function loadDir(path, box, depth) {
  let d;
  try { d = await api(q('/api/devtools/tree', { root: W.root, path })); } catch (e) { put(box, h('div.wb-err', e.message)); return; }
  for (const e of d.entries) {
    const row = h('button.wb-node' + (e.dir ? '.dir' : '') + (e.outside ? '.outside' : ''), { role: 'treeitem', style: { paddingLeft: `${8 + depth * 14}px` }, dataset: { path: e.path },
      'aria-expanded': e.dir ? 'false' : null, title: e.outside ? 'A link that points outside the working directory' : e.path },
    icon(e.dir ? 'chevron_right' : e.secret ? 'lock' : 'description', 's18'), h('span.wb-name', e.name));
    const kids = h('div.wb-kids', { hidden: true, role: 'group' });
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
  if (!viewer) { view.openTab('files'); return; }
  let f;
  try { f = await api(q('/api/devtools/file', { root: W.root, path, reveal: reveal ? 1 : '' })); } catch (e) { toastError(e); return; }
  viewer.textContent = '';
  const head = h('div.wb-file-head', h('span.wb-file-path', f.path), h('span.muted.body-s', `${f.lang} · ${f.size.toLocaleString()} bytes${f.crlf ? ' · CRLF' : ''}`),
    h('span.grow'),
    f.text != null ? h('button.btn.text.small.adv-only', { onclick: () => showOutline(f.path, viewer) }, icon('account_tree'), 'Outline') : null,
    h('button.icon-btn', { title: 'Copy path', 'aria-label': 'Copy path', onclick: () => copyText(f.path) }, icon('content_copy')));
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
