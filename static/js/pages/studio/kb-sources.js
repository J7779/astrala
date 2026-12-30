// Knowledge+ → sources: add files, see what was read, fix what was not; tags, watched folders and chunks (Advanced);
// and the website crawl. Simple mode says it in words and keeps the crawl limits in one sentence.

import { h, icon, api, put, ago, num } from '../../core.js';
import { toast, toastError, confirmDialog, field, switchRow, switchEl } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { advPart, refreshParts } from './mode-view.js';
import { keepFocus } from './keep-focus.js';
import { kbOf, ensureSaved } from './kb-common.js';
import { chunksDialog } from './kb-chunks.js';

const KIND_ICON = { url: 'public', crawl: 'travel_explore', folder: 'folder', text: 'sticky_note_2', upload: 'description', file: 'description' };
const STATUS = { indexed: 'Ready', pending: 'Not read yet', error: 'Could not be read' };
const ACCEPT = '.txt,.md,.pdf,.docx,.html,.htm,.csv,.json,.py,.js,.ts,.yaml,.yml,.rst,.tex,text/*';
const plural = (n, w) => `${n} ${w}${n === 1 ? '' : 's'}`;

function stateLine(s) {
  const x = s.state;
  if (!x) return null;
  if (s.kind === 'crawl') return `${x.pages} pages (${x.new} new, ${x.changed} changed, ${x.unchanged} unchanged)` + (x.skipped && Object.keys(x.skipped).length ? ` · skipped: ${Object.entries(x.skipped).map(([k, v]) => `${v} ${k}`).join(', ')}` : '') + (x.at ? ` · ${ago(x.at)}` : '');
  if (x.mode === 'watching') return `Watching · ${num(x.files)} files` + (x.pending ? ` · ${x.pending} change${x.pending > 1 ? 's' : ''} settling` : '') + (x.last_change ? ` · re-indexed ${ago(x.last_change)}` : '') + (x.error ? ` · ${x.error}` : '');
  return x.mode === 'off' ? 'Not watched' : null;
}

/** Read sources (all of them, or the given ids) into the index, then follow the job. */
async function index(st, ids = null) {
  await api(`/api/kb/${st.kbId}/index`, 'POST', { agent_id: st.A.id, ...(ids ? { sources: ids } : {}) });
  if (st.stale) st.ctx.reload(); else await st.refresh();
}

async function upload(st, files) {
  if (!files.length || !(await ensureSaved(st))) return;
  const ids = [];
  for (const f of files) {
    try {
      const r = await fetch(`/api/kb/${st.kbId}/upload?agent_id=${encodeURIComponent(st.A.id)}&name=${encodeURIComponent(f.name)}`, { method: 'POST', body: f });
      const j = await r.json().catch(() => ({}));
      if (!r.ok) throw new Error(j.detail || r.statusText);
      ids.push(j.id);
    } catch (e) { toastError(new Error(`${f.name}: ${e.message}`)); }
  }
  if (ids.length) await index(st, ids); else if (st.stale) st.ctx.reload();
}

/** What needs attention, with a button that fixes it. */
function problems(st) {
  const kb = kbOf(st); const { sources, job } = st.info; const running = job && job.state === 'running';
  const out = []; const fix = (text, label, ids) => out.push(h('div.banner.warn', { role: 'status' }, icon('warning'), h('span.grow', text),
    h('button.btn.small.tonal', { onclick: () => index(st, ids).catch(toastError) }, icon('sync'), label)));
  if (running) return out;
  if (job && job.error) out.push(h('div.banner.warn', { role: 'status' }, icon('error'), h('span.grow', job.error)));
  const failed = sources.filter((s) => s.status === 'error').map((s) => s.id);
  const waiting = sources.filter((s) => s.status === 'pending').map((s) => s.id);
  if (failed.length) fix(`${plural(failed.length, 'source')} could not be read.`, 'Try again', failed);
  if (waiting.length) fix(`${plural(waiting.length, 'source')} not read yet: the agent cannot use ${waiting.length === 1 ? 'it' : 'them'}.`, 'Read now', waiting);
  if (kb.retrieval !== 'bm25' && kb.embedded_with && kb.embedded_with !== kb.embedding_model) fix('The embedding model was changed, so everything has to be read again.', 'Read again', null);
  return out;
}

function sourceRow(st, s) {
  const adv = isAdvanced(); const url = `/api/kbx/${st.kbId}/sources/${s.id}`;
  const patch = async (change, done) => { try { await api(url, 'PATCH', { agent_id: st.A.id, ...change }); Object.assign(s, change.tags != null ? { tags: change.tags.split(',').map((t) => t.trim()).filter(Boolean) } : change); toast(done); } catch (e) { toastError(e); } };
  const tags = h('input.input.dense.kbx-tags', { type: 'text', value: (s.tags || []).join(', '), placeholder: 'tags', 'aria-label': `Tags of ${s.title}` });
  tags.addEventListener('change', () => patch({ tags: tags.value }, 'Tags saved'));
  const watchable = (s.kind === 'folder' || s.kind === 'file') && st.info.can_watch;
  const status = adv ? `${s.status || ''}${s.chunks ? ` · ${num(s.chunks)} chunks` : ''}${s.error ? ` · ${s.error}` : ''}` : `${STATUS[s.status] || s.status || ''}${s.error ? `: ${s.error}` : ''}`;
  const remove = async () => {
    if (!(await confirmDialog({ title: `Remove ${s.title}?`, message: 'The agent stops answering from it. The original file or page is not touched.', confirm: 'Remove', danger: true }))) return;
    try { await api(`/api/kb/${st.kbId}/sources/${s.id}`, 'DELETE'); await st.refresh(); } catch (e) { toastError(e); }
  };
  return h('div.kbx-src',
    icon(KIND_ICON[s.kind] || 'description', 's20'),
    h('div.col.grow.min0', h('span.ellipsis', { title: s.ref }, s.title),
      h('span.body-s' + (s.status === 'error' ? '.kbx-err' : '.muted.ellipsis'), status),
      stateLine(s) ? h('span.body-s.kbx-state', stateLine(s)) : null),
    adv || (s.tags || []).length ? tags : null,
    watchable && (adv || s.watch) ? h('label.row.gap4', { title: 'Re-index automatically when files change' }, h('span.body-s', 'Watch'),
      switchEl(s.watch, (v) => patch({ watch: v }, v ? 'Watching for changes' : 'Stopped watching'), { small: true, label: 'Watch for changes' })) : null,
    adv ? h('button.btn.text', { onclick: () => chunksDialog(st, s) }, icon('article'), 'Chunks') : null,
    h('button.icon-btn.small', { title: `Remove ${s.title}`, 'aria-label': `Remove ${s.title}`, onclick: remove }, icon('close')));
}

/** The card; card.redraw() shows st.info again (after a refresh or a mode change). */
export function sourcesCard(st) {
  const card = h('section.card.outlined.col.gap12');
  const picker = h('input', { type: 'file', multiple: true, hidden: true, accept: ACCEPT, onchange: async () => { const files = [...picker.files]; picker.value = ''; await upload(st, files).catch(toastError); } });
  card.redraw = () => keepFocus(card, () => {
    const { sources, job } = st.info; const running = job && job.state === 'running';
    card.textContent = '';
    put(card,
      h('div.row.gap8.wrap', icon('library_books'), h('h3.title-m.grow', 'Sources'),
        running ? h('span.body-s.muted.kbx-job', { role: 'status' }, h('span.spinner.small'), `Reading${job.total ? ` ${Math.min((job.done || 0) + 1, job.total)} of ${job.total}` : ''}${job.current ? `: ${job.current}` : '…'}`) : null,
        running ? h('button.btn.text', { onclick: async () => { await api(`/api/kbx/${st.kbId}/cancel`, 'POST', { agent_id: st.A.id }).catch(toastError); setTimeout(() => st.refresh().catch(toastError), 400); } }, icon('stop'), 'Cancel') : null,
        h('button.icon-btn', { title: 'Refresh', 'aria-label': 'Refresh sources', onclick: () => st.refresh().catch(toastError) }, icon('refresh')),
        picker, h('button.btn.tonal', { onclick: () => picker.click() }, icon('file_upload'), 'Add files')),
      problems(st),
      sources.length ? h('div.col.gap6', sources.map((s) => sourceRow(st, s))) : h('div.body-m.muted', 'Nothing here yet. Add files, or a website below. Folders, pasted text and single pages are in the Knowledge tab.'),
      st.info.can_watch || !isAdvanced() ? null : h('div.body-s.muted', 'Watching folders on the server is for administrators.'));
  });
  card.redraw();
  return card;
}

// ---- website crawl
export function crawlCard(st) {
  const defaults = { depth: 2, pages: 50, delay: 1 };
  const url = h('input.input', { type: 'url', placeholder: 'https://docs.example.com/', 'aria-label': 'Start URL' });
  const n = (v, min, max, step, label) => h('input', { type: 'number', value: v, min, max, step, 'aria-label': label });
  const depth = n(defaults.depth, 0, 5, 1, 'Depth'); const pages = n(defaults.pages, 1, 500, 1, 'Page limit'); const delay = n(defaults.delay, 0, 30, 0.5, 'Delay between requests');
  const prefix = h('input', { type: 'text', placeholder: '/docs', 'aria-label': 'Path prefix' });
  let same = true;
  const changed = () => +depth.value !== defaults.depth || +pages.value !== defaults.pages || +delay.value !== defaults.delay || !!prefix.value.trim() || !same;
  const start = async () => {
    try {
      await api(`/api/kbx/${st.kbId}/crawl`, 'POST', { agent_id: st.A.id, url: url.value.trim(), depth: +depth.value, max_pages: +pages.value, delay: +delay.value, path_prefix: prefix.value, same_site: same });
      toast('Crawl started'); url.value = '';
      setTimeout(() => st.refresh().catch(toastError), 800);   // refresh() follows the job from there
    } catch (e) { toastError(e); }
  };
  url.addEventListener('keydown', (e) => { if (e.key === 'Enter') start(); });
  const title = h('h3.title-m.grow'); const intro = h('div.body-s.muted'); const button = h('button.btn.filled', { onclick: start });
  const limits = advPart(h('div.kbx-grid.small', field('Depth', depth), field('Page limit', pages), field('Delay (s)', delay), field('Path prefix', prefix),
    h('div', switchRow('Same site only', null, true, (v) => { same = v; }))), changed);
  const card = h('section.card.outlined.col.gap12', h('div.row.gap8', icon('travel_explore'), title), intro, h('div.row.gap8', url, button), limits);
  card.redraw = () => {
    const adv = isAdvanced();
    title.textContent = adv ? 'Crawl a website' : 'Add a website';
    intro.textContent = adv ? 'Follows links from the start page, respects robots.txt and waits between requests. Re-indexing re-crawls and skips pages that have not changed.'
      : `Reads this page and the pages it links to on the same site${changed() ? '' : `, up to ${defaults.pages} pages`}. Pages that ask not to be read are left out.`;
    button.textContent = ''; put(button, adv ? [icon('play_arrow'), 'Crawl'] : [icon('add'), 'Add']);
    refreshParts(card);
  };
  card.redraw();
  return card;
}
