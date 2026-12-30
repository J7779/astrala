// Knowledge tab: the agent's knowledge bases, each with its sources, retrieval settings and a test query.
// sourcePanel() (sources, indexing progress, add buttons) is shared with the Simple form (quickSources).

import { h, icon, api, num, put } from '../../core.js';
import { toast, toastError, confirmDialog, promptDialog, segmented, select, field, progress, emptyState } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { agent, isDirty, mark, save, sync } from './draft.js';

const kbState = {};         // knowledge base id -> { info, timer, wasRunning, more, q }: kept while the page is open
let embedInfo = null;
/** The embedding models to offer (asked for once). */
export async function loadEmbeddings() { if (!embedInfo) await api('/api/embeddings').then((r) => { embedInfo = r; }).catch(() => {}); }

const DEFAULTS = { retrieval: 'hybrid', chunk_size: 1200, chunk_overlap: 200, top_k: 5 };
const defaults = () => ({ ...DEFAULTS, ...(embedInfo?.kb_defaults || {}) });
/** Are this base's retrieval settings what a new one would get? */
const isDefault = (kb) => Object.entries(defaults()).every(([k, v]) => kb[k] === v);
const METHOD_NAMES = { hybrid: 'Hybrid', dense: 'Dense vectors', bm25: 'BM25' };
const plural = (n, one) => `${num(n)} ${one}${n === 1 ? '' : 's'}`;

export const tab = {
  id: 'knowledge', label: 'Knowledge', icon: 'menu_book', count: (A) => A.knowledge.length || null, shown: (A) => A.knowledge.length > 0, followsMode: true,
  render: knowledgeTab,
};

async function addBase(A, name) {
  const kb = await api('/api/kb/new', 'POST', { name });
  A.knowledge.push(kb);
  if (!(await save(true))) { A.knowledge.splice(A.knowledge.indexOf(kb), 1); mark(); return null; }
  return kb;
}

function knowledgeTab(A, ctx) {
  const box = h('div.col.gap16');
  const modeSel = select([{ value: 'auto', label: 'Retrieve for every message (most reliable)' }, { value: 'tool', label: 'Let the model search with a tool' }, { value: 'both', label: 'Both' }], A.kb_mode, (v) => { A.kb_mode = v; mark(); });
  put(box, h('div.row.wrap', h('p.body-m.muted.grow', isAdvanced() ? 'Give the agent documents to answer from. Text is split into chunks and searched with dense vectors, BM25 keywords, or both; answers cite their sources.' : 'Give the agent documents to answer from; answers cite their sources.'),
    h('button.btn.filled', { onclick: async () => { try { if (await addBase(A, `Knowledge ${A.knowledge.length + 1}`)) ctx.redraw(); } catch (e) { toastError(e); } } }, icon('add'), 'New knowledge base')));
  if (A.knowledge.length) put(box, h('div.card.outlined', field('How the agent uses its knowledge', modeSel)));
  else put(box, emptyState('menu_book', 'No knowledge bases', 'Add files, folders, pasted text or web pages for this agent to answer from.'));
  A.knowledge.forEach((kb) => put(box, kbCard(A, kb, ctx)));
  return box;
}

/** What the Simple form shows: the sources of every knowledge base, or a way to add the first file. */
export function quickSources(A, ctx) {
  const box = h('div.col.gap16');
  const panels = A.knowledge.map((kb) => [kb.name, sourcePanel(A, kb)]);
  if (!panels.length) {
    // the first knowledge base is made when something is added to it
    panels.push(['', sourcePanel(A, null, async () => { const kb = await addBase(A, 'Knowledge'); ctx.refreshTabs(); return kb; })]);
  }
  put(box, h('div.body-s.muted', 'Files, folders, web pages or text to answer from. Answers say where they found it.'));
  for (const [name, p] of panels) put(box, h('div.col.gap8', panels.length > 1 ? h('div.row.gap8.wrap', h('span.title-s', name), p.stats) : p.stats, p.job, p.list, p.buttons));
  return box;
}

const SOURCE_ICONS = { url: 'public', folder: 'folder', text: 'sticky_note_2', upload: 'description', file: 'description' };

/** The sources of `kb` as separate parts: { stats, job, list, buttons, reindex, ensureSaved }. Without a kb, `make()` creates it on
 *  first use and returns it (or null when that failed). */
function sourcePanel(A, kb, make) {
  const srcBox = h('div.col.gap4'); const statBox = h('div.row.gap8.wrap.body-s'); const jobBox = h('div', { role: 'status' });
  const state = () => (kbState[kb.id] = kbState[kb.id] || { info: null, timer: 0 });
  const ensureSaved = async () => (isDirty() ? save(true) : true);
  let making = null;
  const ready = async () => {
    if (!kb) {
      making = making || make().catch((e) => { toastError(e); return null; });
      kb = await making; making = null;
      if (!kb) return false;
    }
    return ensureSaved();
  };
  const load = async () => {
    const st = state();
    try { st.info = await api(`/api/kb/${kb.id}`); } catch { return; }
    const info = st.info;
    statBox.textContent = '';
    put(statBox, h('span.chip.small.static.tonal', plural(info.source_count, 'source')), isAdvanced() ? h('span.chip.small.static.tonal', plural(info.chunks, 'chunk')) : null,
      isAdvanced() && kb.retrieval !== 'bm25' ? h('span.chip.small.static' + (info.embedded === info.chunks && info.chunks ? '.ok' : info.chunks ? '.warn' : ''), `${num(info.embedded)} with vectors`) : null,
      kb.embedded_with && kb.embedded_with !== kb.embedding_model && kb.retrieval !== 'bm25' ? h('span.chip.small.static.warn', icon('warning'), 'embedding model changed: re-index') : null);
    srcBox.textContent = '';
    for (const s of info.sources) put(srcBox, h('div.kb-src', icon(SOURCE_ICONS[s.kind] || 'description', 's20'),
      h('div.grow', h('div.ellipsis', s.title), s.kind !== 'text' && s.kind !== 'upload' ? h('div.body-s.muted.ellipsis.mono', s.ref) : null, s.error ? h('div.body-s', { style: { color: 'var(--error)' } }, s.error) : null),
      h('span.chip.small.static.' + (s.status === 'indexed' ? 'ok' : s.status === 'error' ? 'err' : 'tonal'), s.status !== 'indexed' ? s.status : isAdvanced() ? plural(s.chunks, 'chunk') : 'ready'),
      h('button.icon-btn.small', { title: 'Remove source', 'aria-label': `Remove ${s.title}`, onclick: async () => { try { await api(`/api/kb/${kb.id}/sources/${s.id}`, 'DELETE'); } catch (e) { toastError(e); } load(); } }, icon('close'))));
    if (!info.sources.length) put(srcBox, h('div.body-s.muted', 'No sources yet.'));
    jobBox.textContent = '';
    const job = info.job;
    if (job && job.state === 'running') {
      put(jobBox, h('div.col.gap4', progress(job.total ? job.done / job.total : null), h('div.body-s.muted', `Indexing ${job.done + 1} of ${job.total}: ${job.current}`)));
      st.wasRunning = true;
      clearTimeout(st.timer); st.timer = setTimeout(load, 500);
    } else if (job && job.error) put(jobBox, h('div.banner.warn', icon('warning'), job.error));
    else if (job && job.state === 'done' && st.wasRunning) {
      st.wasRunning = false;
      // the server has noted which model the index was made with: take that in, leaving unsaved edits alone
      if (agent()?.id === A.id) { try { await sync(); } catch (e) { toastError(e); } }
      toast('Index updated');
    }
  };
  const reindex = async () => {
    if (!(await ready())) return;
    try { await api(`/api/kb/${kb.id}/index`, 'POST', { agent_id: A.id }); state().wasRunning = true; load(); } catch (e) { toastError(e); }
  };
  const addSource = async (kind, ref, title) => {
    if (!(await ready())) return;
    try { await api(`/api/kb/${kb.id}/sources`, 'POST', { agent_id: A.id, kind, ref, title }); await load(); reindex(); } catch (e) { toastError(e); }
  };
  const fileInput = h('input', { type: 'file', multiple: true, hidden: true, 'aria-label': 'Files to add', accept: '.txt,.md,.pdf,.docx,.html,.htm,.csv,.json,.py,.js,.ts,.yaml,.yml,.rst,.tex,text/*', onchange: async () => {
    const files = [...fileInput.files];
    fileInput.value = '';
    if (!files.length || !(await ready())) return;
    for (const f of files) {
      try { const r = await fetch(`/api/kb/${kb.id}/upload?agent_id=${A.id}&name=${encodeURIComponent(f.name)}`, { method: 'POST', body: f }); if (!r.ok) throw new Error((await r.json()).detail || r.statusText); } catch (e) { toastError(new Error(`${f.name}: ${e.message}`)); }
    }
    await load(); reindex();
  } });
  const buttons = h('div.row.wrap.gap8', fileInput, h('button.btn.small.tonal', { onclick: () => fileInput.click() }, icon('file_upload'), 'Files'),
    h('button.btn.small.tonal', { onclick: async () => { const p = await promptDialog({ title: 'Add a folder or file on this Mac', label: 'Path', placeholder: '~/Documents/handbook', help: 'Folders are read recursively (text, Markdown, code, PDF, DOCX).', confirm: 'Add', iconName: 'folder' }); if (p && p.trim()) addSource(p.trim().match(/\.[a-z0-9]{1,5}$/i) ? 'file' : 'folder', p.trim()); } }, icon('folder'), 'Folder or path'),
    h('button.btn.small.tonal', { onclick: async () => { const t = await promptDialog({ title: 'Paste text', multiline: true, placeholder: 'Paste the text to index…', confirm: 'Add', iconName: 'sticky_note_2' }); if (t && t.trim()) addSource('text', t, t.trim().split('\n')[0].replace(/^#+\s*/, '').slice(0, 50)); } }, icon('sticky_note_2'), 'Text'),
    h('button.btn.small.tonal', { onclick: async () => { const u = await promptDialog({ title: 'Add a web page', label: 'URL', placeholder: 'https://…', confirm: 'Add', iconName: 'public' }); if (u && u.trim()) addSource('url', u.trim()); } }, icon('public'), 'Web page'));
  if (kb) load();
  return { stats: statBox, job: jobBox, list: srcBox, buttons, reindex, ensureSaved };
}

/** Search method, embedding model, chunking and the test query of one knowledge base. */
function retrievalPanel(A, kb, src) {
  const st = kbState[kb.id];
  const embedOptions = (embedInfo?.models || []).map((m) => ({ value: m.id, label: `${m.provider} · ${m.label}${m.usable === false ? ' (unsupported)' : ''}` }));
  if (!embedOptions.some((o) => o.value === kb.embedding_model)) embedOptions.unshift({ value: kb.embedding_model, label: `${kb.embedding_model} (not installed)` });
  const num_ = (key, label, attrs, help) => { const el = h('input', { type: 'number', value: kb[key], ...attrs }); el.addEventListener('input', () => { kb[key] = +el.value; mark(); }); return field(label, el, help); };
  const about = h('div.body-s.muted');
  const describe = () => { about.textContent = { hybrid: 'Hybrid combines meaning (vectors) and exact terms (BM25) with reciprocal rank fusion. It is the default because it holds up on both paraphrased questions and exact names or codes, and falls back to BM25 if the embedding model is missing.',
    dense: 'Dense: cosine similarity between embeddings. Good for paraphrases; weaker on exact identifiers.', bm25: 'BM25: classic keyword ranking. No embedding model needed; best for exact terms.' }[kb.retrieval]; };
  describe();
  const settings = h('div.col.gap8', h('div.title-s', 'Retrieval'),
    segmented([{ value: 'hybrid', label: 'Hybrid', title: 'Vectors and keywords, fused. The default.' }, { value: 'dense', label: 'Dense vectors', title: 'Meaning-based similarity' }, { value: 'bm25', label: 'BM25', title: 'Keyword ranking. Needs no model.' }], kb.retrieval, (v) => { kb.retrieval = v; describe(); mark(); }),
    about,
    field('Embedding model', select(embedOptions, kb.embedding_model, (v) => { kb.embedding_model = v; mark(); }), 'Changing it requires a re-index.'),
    h('div.grid3', num_('chunk_size', 'Chunk size', { min: 200, max: 8000, step: 100 }, 'characters'), num_('chunk_overlap', 'Overlap', { min: 0, max: 2000, step: 20 }, 'characters'), num_('top_k', 'Results used', { min: 1, max: 20 }, 'per question')));
  // test query
  const q = h('input.input.dense', { type: 'text', value: st.q || '', 'aria-label': 'Test query', placeholder: 'Ask something the documents should answer…', oninput: () => { st.q = q.value; } });
  const method = select([{ value: '', label: 'Configured method' }, { value: 'hybrid', label: 'Hybrid' }, { value: 'dense', label: 'Dense vectors' }, { value: 'bm25', label: 'BM25 keywords' }], '', null, 'input.dense');
  method.setAttribute('aria-label', 'Search method for this test');
  const results = h('div.col.gap8');
  const runQuery = async () => {
    if (!q.value.trim() || !(await src.ensureSaved())) return;
    results.textContent = ''; put(results, h('span.spinner.small'));
    try {
      const r = await api(`/api/kb/${kb.id}/query`, 'POST', { agent_id: A.id, q: q.value, method: method.value || undefined });
      results.textContent = '';
      if (r.note) put(results, h('div.banner.warn', icon('info'), r.note));
      put(results, h('div.body-s.muted', `${plural(r.results.length, 'result')} · method: ${r.method}`));
      r.results.forEach((x, n) => put(results, h('div.card.filled.kb-hit', h('div.row.gap8', h('b', `[${n + 1}]`), h('span.title-s.ellipsis.grow', `${x.title}${x.locator ? ' · ' + x.locator : ''}`),
        h('span.chip.small.static.tonal', { title: 'Fused relevance' }, `${(x.score * 100).toFixed(0)}%`), x.dense != null ? h('span.chip.small.static', { title: 'Cosine similarity' }, `vec ${x.dense.toFixed(2)}`) : null, x.bm25 != null ? h('span.chip.small.static', { title: 'BM25 score' }, `bm25 ${x.bm25.toFixed(1)}`) : null),
        h('div.body-s.kb-text', x.text.length > 420 ? x.text.slice(0, 420) + '…' : x.text))));
    } catch (e) { results.textContent = ''; put(results, h('div.banner.err', icon('error'), e.message)); }
  };
  q.addEventListener('keydown', (e) => { if (e.key === 'Enter') runQuery(); });
  const test = h('div.col.gap8', h('div.title-s', 'Test a query'), h('div.row.gap8.wrap', h('div.grow.ag-query', q), h('div', { style: { width: '170px' } }, method), h('button.btn.small.filled', { onclick: runQuery }, icon('search'), 'Search')), results);
  return { settings, test };
}

function kbCard(A, kb, ctx) {
  const src = sourcePanel(A, kb);
  const st = kbState[kb.id];
  const { settings, test } = retrievalPanel(A, kb, src);
  const nameEl = h('input.kb-name', { type: 'text', value: kb.name, 'aria-label': 'Knowledge base name', oninput: (e) => { kb.name = e.target.value; mark(); } });
  const remove = async () => {
    if (!(await confirmDialog({ title: `Delete ${kb.name}?`, danger: true, confirm: 'Delete', message: 'Its sources and index are removed.' }))) return;
    const at = A.knowledge.findIndex((k) => k.id === kb.id);
    if (at >= 0) A.knowledge.splice(at, 1);
    await save(true); ctx.redraw();
  };
  const sources = h('div.col.gap8', h('div.title-s', 'Sources'), src.list, src.buttons);
  // Simple mode folds the search settings into one line that says what they are, open when they were changed.
  const more = isAdvanced() ? null : h('details.ag-more', { open: st.more ?? !isDefault(kb), ontoggle: (e) => { st.more = e.currentTarget.open; } },
    h('summary', h('span.title-s', 'Search settings'), h('span.body-s.muted', `${METHOD_NAMES[kb.retrieval] || kb.retrieval} · ${plural(kb.top_k, 'result')} per question`)), h('div.col.gap16', settings, test));
  return h('div.card.outlined.col.kb-card',
    h('div.row.wrap', h('span.model-ico', icon('menu_book')), nameEl, src.stats, h('span.grow'),
      h('button.btn.small.tonal', { onclick: src.reindex }, icon('sync'), 'Re-index'),
      h('button.icon-btn', { title: 'Delete knowledge base', 'aria-label': `Delete ${kb.name}`, onclick: remove }, icon('delete'))),
    src.job,
    ...(more ? [sources, more] : [h('div.kb-cols', sources, settings), test]));
}
