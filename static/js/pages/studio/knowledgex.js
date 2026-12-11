// Agent Studio → Knowledge+: the retrieval pipeline of each knowledge base (reranking, query rewriting, multi-query,
// parent sections, ANN), a test panel with before/after order and metadata filters, website crawls, watched folders,
// a chunk viewer / editor, and retrieval test sets (recall@k, MRR).
// Backend: astrala/features/knowledgex.py (/api/kbx/…). A citation opens here as #/agents/<agent>/knowledgex/<kb>/<chunk>.

import { h, icon, api, put, loadCss, ago, num } from '../../core.js';
import { toast, toastError, field, select, dialog, switchRow, switchEl, segmented, emptyState } from '../../ui.js';

const KIND_ICON = { url: 'public', crawl: 'travel_explore', folder: 'folder', text: 'sticky_note_2', upload: 'description', file: 'description' };
const short = (s, n = 160) => (s && s.length > n ? s.slice(0, n) + '…' : s || '');

export const tab = {
  id: 'knowledgex', label: 'Knowledge+', icon: 'manage_search',
  count: (A) => (A.knowledge && A.knowledge.length) || null,
  async render(el, A, ctx) {
    loadCss('/static/css/knowledgex.css');
    if (!A.knowledge || !A.knowledge.length) {
      put(el, emptyState('menu_book', 'No knowledge bases yet', 'Create one in the Knowledge tab, then tune retrieval here.'));
      return;
    }
    const link = location.hash.split('/');   // #/agents/<id>/knowledgex/<kb>/<chunk>
    const st = { A, ctx, el, kbId: A.knowledge.some((k) => k.id === link[4]) ? link[4] : A.knowledge[0].id };
    await draw(st);
    if (link[4] === st.kbId && /^\d+$/.test(link[5] || '')) chunkDialog(st, +link[5]);
  },
};

const kbOf = (st) => st.A.knowledge.find((k) => k.id === st.kbId);
const q = (st) => `agent_id=${encodeURIComponent(st.A.id)}`;

async function draw(st) {
  const { el, A } = st;
  let info;
  try { info = await api(`/api/kbx/${st.kbId}/info?${q(st)}`); } catch (e) {
    el.textContent = '';
    put(el, emptyState('lock', 'Knowledge+ unavailable', st.ctx.isDirty() ? 'Save the agent first.' : (e.message || 'You cannot edit this knowledge base.')));
    return;
  }
  st.info = info;
  el.textContent = '';
  put(el, h('div.col.gap16.kbx',
    A.knowledge.length > 1 ? field('Knowledge base', select(A.knowledge.map((k) => ({ value: k.id, label: k.name })), st.kbId, (v) => { st.kbId = v; draw(st); })) : null,
    pipelineCard(st), testCard(st), sourcesCard(st), crawlCard(st), testSetCard(st)));
}

// ---- retrieval pipeline settings (stored on the knowledge base in the agent)
function pipelineCard(st) {
  const kb = kbOf(st);
  const set = (k, v) => { kb[k] = v; dirty.hidden = false; };
  const dirty = h('span.chip.small.static.warn', { hidden: true }, 'unsaved');
  const model = h('input', { type: 'text', value: kb.rerank_model || '', placeholder: 'provider::reranker-model', 'aria-label': 'Rerank model', oninput: (e) => set('rerank_model', e.target.value.trim()) });
  const rwModel = h('input', { type: 'text', value: kb.rewrite_model || '', placeholder: 'default chat model', 'aria-label': 'Rewrite model', oninput: (e) => set('rewrite_model', e.target.value.trim()) });
  const parent = h('input', { type: 'number', min: 0, max: 4000, step: 50, value: kb.parent_tokens || 0, 'aria-label': 'Parent section budget', oninput: (e) => set('parent_tokens', +e.target.value || 0) });
  const vecs = st.info.embedded || 0;
  return h('section.card.outlined.col.gap12',
    h('div.row.gap8', icon('tune'), h('h3.title-m.grow', 'Retrieval pipeline'), dirty,
      h('button.btn.filled', { onclick: async () => { try { await st.ctx.save(true); dirty.hidden = true; toast('Retrieval settings saved'); } catch (e) { toastError(e); } } }, icon('save'), 'Save')),
    h('div.kbx-grid',
      field('Reranking', segmented([{ value: 'off', label: 'Off' }, { value: 'fallback', label: 'Built-in', title: 'First-stage rank blended with term coverage, phrases and proximity. No model.' },
        { value: 'model', label: 'Model', title: 'A cross-encoder from a provider with a /v1/rerank endpoint (llama.cpp --reranking, TEI, vLLM…)' }], kb.rerank || 'off', (v) => set('rerank', v)),
      'A second pass over the top candidates. Model reranking falls back to the built-in one if the endpoint fails.'),
      field('Rerank model', model, 'Only for "Model": a provider id and model name, e.g. llama::bge-reranker-v2-m3.'),
      h('div', switchRow('Rewrite follow-up questions', 'One cheap model call turns "and the second one?" into a standalone query using the conversation. Off by default.', !!kb.rewrite, (v) => set('rewrite', v))),
      field('Extra query phrasings', select([0, 1, 2, 3].map((n) => ({ value: n, label: n ? `${n} alternate${n > 1 ? 's' : ''}` : 'None' })), kb.multi_query || 0, (v) => set('multi_query', +v)),
        'Multi-query expansion: the same model call proposes other phrasings; results are fused.'),
      field('Rewrite model', rwModel, 'Leave empty to use the default chat model.'),
      field('Parent section (tokens)', parent, 'Small-to-big: match small chunks, return the surrounding section up to this many tokens. 0 = off.'),
      field('Vector index', select([{ value: 'auto', label: `Automatic (approximate from ${num(st.info.ann_min)} vectors)` }, { value: 'exact', label: 'Always exact' }, { value: 'ivf', label: 'Approximate (IVF)' }], kb.ann || 'auto', (v) => set('ann', v)),
        `${num(vecs)} vectors in this base.`)));
}

// ---- test panel: before / after, filters, context
function filtersForm() {
  const inp = (ph, type = 'text') => h('input', { type, placeholder: ph, 'aria-label': ph });
  const f = { source: inp('Source contains'), type: inp('Type (pdf, html, markdown…)'), tag: inp('Tag'), date_from: inp('From', 'date'), date_to: inp('To', 'date') };
  const el = h('div.kbx-filters', Object.values(f));
  el.value = () => Object.fromEntries(Object.entries(f).map(([k, i]) => [k, i.value.trim()]).filter(([, v]) => v));
  return el;
}

function hitRow(st, r, n, moved) {
  return h('div.kbx-hit',
    h('div.row.gap8', h('b', `${n}.`), h('span.title-s.ellipsis.grow', r.title + (r.locator ? ` · ${r.locator}` : '')),
      moved ? h('span.chip.small.static' + (moved > 0 ? '.ok' : '.warn'), { title: 'Position change from reranking' }, moved > 0 ? `▲${moved}` : `▼${-moved}`) : null,
      h('span.chip.small.static.mono', (r.score ?? 0).toFixed(3)),
      r.chunk_id ? h('button.icon-btn.small', { title: 'Open this chunk', 'aria-label': 'Open this chunk', onclick: () => chunkDialog(st, r.chunk_id) }, icon('open_in_new')) : null),
    r.text != null ? h('div.body-s.kbx-text', short(r.text, 360)) : null,
    r.page || r.type || (r.tags && r.tags.length) ? h('div.row.gap4.wrap', r.type ? h('span.chip.small.static', r.type) : null, r.page ? h('span.chip.small.static', `page ${r.page}`) : null,
      (r.tags || []).map((t) => h('span.chip.small.static.tonal', t)), r.parent_chunks > 1 ? h('span.chip.small.static', `${r.parent_chunks} chunks`) : null) : null);
}

function testCard(st) {
  const question = h('input', { type: 'text', placeholder: 'Ask what a user would ask…', 'aria-label': 'Test question' });
  const ctxBox = h('textarea', { rows: 2, placeholder: 'Earlier messages, one per line (used by query rewriting)', 'aria-label': 'Conversation context' });
  const filters = filtersForm();
  const out = h('div.col.gap8');
  const run = async () => {
    if (!question.value.trim()) return;
    out.textContent = '';
    put(out, h('div.body-s.muted', 'Searching…'));
    try {
      const r = await api(`/api/kbx/${st.kbId}/query`, 'POST', { agent_id: st.A.id, q: question.value, context: ctxBox.value || undefined, filters: filters.value(), compare: true, overrides: pick(kbOf(st)) });
      out.textContent = '';
      put(out, h('div.row.gap8.wrap', h('span.chip.small.static', `method: ${r.method}`), r.rerank ? h('span.chip.small.static.ok', `reranked: ${r.rerank}`) : null,
        r.queries ? h('span.chip.small.static', { title: r.queries.join('\n') }, `${r.queries.length} quer${r.queries.length > 1 ? 'ies' : 'y'}`) : null,
        r.filters ? h('span.chip.small.static.tonal', `filters: ${Object.keys(r.filters).join(', ')}`) : null),
      r.note ? h('div.banner.warn', icon('info'), h('div.grow', r.note)) : null,
      r.queries ? h('div.body-s.muted', 'Queries: ', r.queries.map((x, i) => h('span.mono', (i ? ' · ' : '') + x))) : null);
      if (!r.results.length) { put(out, h('div.body-m.muted', 'No matching chunks.')); return; }
      const after = h('div.col.gap6', h('div.label-l', r.baseline ? 'After reranking' : 'Results'), r.results.map((x, i) => {
        const was = r.baseline ? r.baseline.findIndex((b) => b.chunk_id === x.chunk_id) : -1;
        return hitRow(st, x, i + 1, r.baseline && was >= 0 && was !== i ? was - i : 0);
      }));
      put(out, r.baseline ? h('div.kbx-compare', h('div.col.gap6', h('div.label-l', 'Before (first stage)'), r.baseline.map((x, i) => hitRow(st, x, i + 1))), after) : after);
    } catch (e) { out.textContent = ''; toastError(e); }
  };
  question.addEventListener('keydown', (e) => { if (e.key === 'Enter') run(); });
  return h('section.card.outlined.col.gap12',
    h('div.row.gap8', icon('science'), h('h3.title-m.grow', 'Test retrieval')),
    h('div.row.gap8', question, h('button.btn.filled', { onclick: run }, icon('search'), 'Search')),
    h('details.kbx-more', h('summary', 'Filters and conversation'), h('div.col.gap8', filters, ctxBox)), out);
}

const pick = (kb) => ({ rerank: kb.rerank, rerank_model: kb.rerank_model, rewrite: kb.rewrite, multi_query: kb.multi_query, rewrite_model: kb.rewrite_model, parent_tokens: kb.parent_tokens, ann: kb.ann });

// ---- sources: tags, watching, crawl state, chunks
function stateLine(s) {
  const x = s.state;
  if (!x) return null;
  if (s.kind === 'crawl') return `${x.pages} pages (${x.new} new, ${x.changed} changed, ${x.unchanged} unchanged)` + (x.skipped && Object.keys(x.skipped).length ? ` · skipped: ${Object.entries(x.skipped).map(([k, v]) => `${v} ${k}`).join(', ')}` : '') + (x.at ? ` · ${ago(x.at)}` : '');
  if (x.mode === 'watching') return `Watching · ${num(x.files)} files` + (x.pending ? ` · ${x.pending} change${x.pending > 1 ? 's' : ''} settling` : '') + (x.last_change ? ` · re-indexed ${ago(x.last_change)}` : '') + (x.error ? ` · ${x.error}` : '');
  return x.mode === 'off' ? 'Not watched' : null;
}

function sourcesCard(st) {
  const box = h('div.col.gap6');
  for (const s of st.info.sources) {
    const tags = h('input.kbx-tags', { type: 'text', value: (s.tags || []).join(', '), placeholder: 'tags', 'aria-label': `Tags of ${s.title}` });
    tags.addEventListener('change', async () => { try { await api(`/api/kbx/${st.kbId}/sources/${s.id}`, 'PATCH', { agent_id: st.A.id, tags: tags.value }); toast('Tags saved'); } catch (e) { toastError(e); } });
    const watchable = (s.kind === 'folder' || s.kind === 'file') && st.info.can_watch;
    put(box, h('div.kbx-src',
      icon(KIND_ICON[s.kind] || 'description', 's20'),
      h('div.col.grow.min0', h('span.ellipsis', { title: s.ref }, s.title),
        h('span.body-s.muted.ellipsis', `${s.status || ''}${s.chunks ? ` · ${num(s.chunks)} chunks` : ''}${s.error ? ` · ${s.error}` : ''}`),
        stateLine(s) ? h('span.body-s.kbx-state', stateLine(s)) : null),
      tags,
      watchable ? h('label.row.gap4', { title: 'Re-index automatically when files change' }, h('span.body-s', 'Watch'),
        switchEl(s.watch, async (v) => { try { await api(`/api/kbx/${st.kbId}/sources/${s.id}`, 'PATCH', { agent_id: st.A.id, watch: v }); toast(v ? 'Watching for changes' : 'Stopped watching'); } catch (e) { toastError(e); } }, { small: true, label: 'Watch for changes' })) : null,
      h('button.btn.text', { onclick: () => chunksDialog(st, s) }, icon('article'), 'Chunks')));
  }
  const job = st.info.job;
  return h('section.card.outlined.col.gap12',
    h('div.row.gap8', icon('library_books'), h('h3.title-m.grow', 'Sources'),
      job && job.state === 'running' ? h('span.body-s.muted', job.current || 'Indexing…') : null,
      job && job.state === 'running' ? h('button.btn.text', { onclick: async () => { await api(`/api/kbx/${st.kbId}/cancel`, 'POST', { agent_id: st.A.id }).catch(toastError); setTimeout(() => draw(st), 400); } }, icon('stop'), 'Cancel') : null,
      h('button.icon-btn', { title: 'Refresh', 'aria-label': 'Refresh sources', onclick: () => draw(st) }, icon('refresh'))),
    st.info.sources.length ? box : h('div.body-m.muted', 'Add sources in the Knowledge tab or crawl a website below.'),
    st.info.can_watch ? null : h('div.body-s.muted', 'Watching folders on the server is for administrators.'));
}

// ---- website crawl
function crawlCard(st) {
  const url = h('input', { type: 'url', placeholder: 'https://docs.example.com/', 'aria-label': 'Start URL' });
  const n = (v, min, max, step, label) => h('input', { type: 'number', value: v, min, max, step, 'aria-label': label });
  const depth = n(2, 0, 5, 1, 'Depth'); const pages = n(50, 1, 500, 1, 'Page limit'); const delay = n(1, 0, 30, 0.5, 'Delay between requests'); const prefix = h('input', { type: 'text', placeholder: '/docs', 'aria-label': 'Path prefix' });
  let same = true;
  const start = async () => {
    try {
      await api(`/api/kbx/${st.kbId}/crawl`, 'POST', { agent_id: st.A.id, url: url.value.trim(), depth: +depth.value, max_pages: +pages.value, delay: +delay.value, path_prefix: prefix.value, same_site: same });
      toast('Crawl started'); url.value = '';
      const poll = async () => { await draw(st); if (st.info.job && st.info.job.state === 'running') setTimeout(poll, 1500); };
      setTimeout(poll, 800);
    } catch (e) { toastError(e); }
  };
  return h('section.card.outlined.col.gap12',
    h('div.row.gap8', icon('travel_explore'), h('h3.title-m.grow', 'Crawl a website')),
    h('div.body-s.muted', 'Follows links from the start page, respects robots.txt and waits between requests. Re-indexing re-crawls and skips pages that have not changed.'),
    h('div.row.gap8', url, h('button.btn.filled', { onclick: start }, icon('play_arrow'), 'Crawl')),
    h('div.kbx-grid.small', field('Depth', depth), field('Page limit', pages), field('Delay (s)', delay), field('Path prefix', prefix),
      h('div', switchRow('Same site only', null, true, (v) => { same = v; }))));
}

// ---- chunk viewer / editor
async function chunksDialog(st, s) {
  const list = h('div.col.gap8.kbx-chunks');
  const search = h('input', { type: 'search', placeholder: 'Find in chunks', 'aria-label': 'Find in chunks' });
  let offset = 0;
  const pager = h('div.row.gap8');
  const load = async () => {
    const r = await api(`/api/kbx/${st.kbId}/sources/${s.id}/chunks?${q(st)}&offset=${offset}&limit=25&q=${encodeURIComponent(search.value)}`);
    list.textContent = '';
    if (!r.chunks.length) put(list, h('div.body-m.muted', 'No chunks.'));
    for (const c of r.chunks) put(list, chunkEditor(st, c, load));
    pager.textContent = '';
    put(pager, h('span.body-s.muted.grow', `${offset + 1}–${Math.min(offset + 25, r.total)} of ${num(r.total)}`),
      h('button.btn.text', { disabled: offset === 0, onclick: () => { offset = Math.max(0, offset - 25); load(); } }, 'Previous'),
      h('button.btn.text', { disabled: offset + 25 >= r.total, onclick: () => { offset += 25; load(); } }, 'Next'));
  };
  search.addEventListener('change', () => { offset = 0; load(); });
  dialog({ title: `Chunks · ${s.title}`, iconName: 'article', size: 'large', body: h('div.col.gap12', search, list, pager), actions: [{ label: 'Close' }] });
  load().catch(toastError);
}

function chunkEditor(st, c, reload) {
  const ta = h('textarea.kbx-chunk-text', { rows: Math.min(10, Math.max(3, Math.ceil(c.text.length / 90))), 'aria-label': `Text of chunk ${c.id}` }, c.text);
  ta.value = c.text;
  const meta = [c.doc && c.doc !== c.title ? c.doc : null, c.locator, c.page ? `page ${c.page}` : null, c.start != null ? `chars ${c.start}–${c.end}` : null].filter(Boolean).join(' · ');
  const save = async (patch) => { try { const r = await api(`/api/kbx/${st.kbId}/chunks/${c.id}`, 'PATCH', { agent_id: st.A.id, ...patch }); toast(patch.text != null ? (r.reembedded ? 'Saved and re-embedded' : 'Saved') : (patch.disabled ? 'Chunk disabled' : 'Chunk enabled')); reload(); } catch (e) { toastError(e); } };
  return h('div.kbx-chunk' + (c.disabled ? '.off' : ''), { id: `kbx-chunk-${c.id}` },
    h('div.row.gap8.wrap', h('span.chip.small.static.mono', `#${c.ord + 1}`), h('span.body-s.muted.grow.ellipsis', meta || c.title),
      c.edited ? h('span.chip.small.static.tonal', 'edited') : null, c.disabled ? h('span.chip.small.static.warn', 'disabled') : null,
      c.has_vec ? null : h('span.chip.small.static', { title: 'No vector: keyword search only' }, 'no vector'),
      c.url ? h('a.btn.text', { href: c.url, target: '_blank', rel: 'noopener noreferrer' }, icon('open_in_new'), 'Page') : null),
    ta,
    h('div.row.gap8', h('button.btn.tonal', { onclick: () => save({ text: ta.value }) }, icon('save'), 'Save & re-embed'),
      h('button.btn.text', { onclick: () => save({ disabled: !c.disabled }) }, icon(c.disabled ? 'visibility' : 'visibility_off'), c.disabled ? 'Enable' : 'Disable')));
}

async function chunkDialog(st, chunkId) {
  try {
    const r = await api(`/api/kbx/${st.kbId}/chunks/${chunkId}?${q(st)}`);
    const c = r.chunk;
    const where = [r.source.title, c.doc && c.doc !== r.source.title ? c.doc : null, c.locator, c.page ? `page ${c.page}` : null, c.start != null ? `characters ${c.start}–${c.end}` : null].filter(Boolean).join(' · ');
    dialog({ title: 'Source excerpt', iconName: 'article', size: 'large', body: h('div.col.gap8',
      h('div.body-s.muted', where), c.url ? h('a', { href: c.url, target: '_blank', rel: 'noopener noreferrer' }, c.url) : null,
      r.before ? h('div.kbx-ctx', short(r.before.text, 600)) : null,
      h('mark.kbx-cited', c.text),
      r.after ? h('div.kbx-ctx', short(r.after.text, 600)) : null,
      h('button.btn.text', { onclick: () => chunksDialog(st, r.source) }, icon('article'), 'All chunks of this source')),
    actions: [{ label: 'Close' }] });
  } catch (e) { toastError(e); }
}

// ---- retrieval test sets
function testSetCard(st) {
  const rows = h('div.col.gap6');
  const runs = h('div.col.gap6');
  const k = h('input', { type: 'number', value: 5, min: 1, max: 20, 'aria-label': 'k' });
  let items = [];
  const addRow = (it = { q: '', expect: [] }) => {
    const qi = h('input', { type: 'text', value: it.q, placeholder: 'Question', 'aria-label': 'Question' });
    const ei = h('input', { type: 'text', value: (it.expect || []).join(', '), placeholder: 'Expected sources (file name, title, URL part)', 'aria-label': 'Expected sources' });
    const row = h('div.kbx-tsrow', qi, ei, h('button.icon-btn.small', { title: 'Remove', 'aria-label': 'Remove question', onclick: () => row.remove() }, icon('close')));
    row.get = () => ({ q: qi.value.trim(), expect: ei.value });
    put(rows, row);
  };
  const collect = () => [...rows.children].map((r) => r.get()).filter((x) => x.q);
  const drawRuns = (list) => {
    runs.textContent = '';
    if (!list.length) return;
    put(runs, h('table.kbx-runs', h('thead', h('tr', ['When', 'Recall@k', 'MRR', 'Method', 'Rerank', 'Multi-query', 'Parent'].map((t) => h('th', t)))),
      h('tbody', list.map((r) => h('tr', h('td', ago(r.at)), h('td', `${(r.recall * 100).toFixed(0)}% @${r.k}`), h('td', r.mrr.toFixed(3)),
        h('td', r.settings.method), h('td', r.settings.rerank), h('td', String(r.settings.multi_query)), h('td', String(r.settings.parent_tokens)))))));
  };
  const detail = h('div.col.gap4');
  const run = async (overrides) => {
    try {
      await api(`/api/kbx/${st.kbId}/testset`, 'PUT', { agent_id: st.A.id, items: collect() });
      const r = await api(`/api/kbx/${st.kbId}/testset/run`, 'POST', { agent_id: st.A.id, k: +k.value, overrides });
      drawRuns(r.runs);
      detail.textContent = '';
      put(detail, r.questions.map((x) => h('div.body-s', h('span.chip.small.static' + (x.rank ? '.ok' : '.warn'), x.rank ? `#${x.rank}` : 'miss'), ' ', x.q, x.rank ? null : h('span.muted', ` → got ${x.top.join(', ') || 'nothing'}`))));
    } catch (e) { toastError(e); }
  };
  api(`/api/kbx/${st.kbId}/testset?${q(st)}`).then((r) => { items = r.items; items.forEach(addRow); if (!items.length) addRow(); drawRuns(r.runs); }).catch(toastError);
  return h('section.card.outlined.col.gap12',
    h('div.row.gap8', icon('checklist'), h('h3.title-m.grow', 'Retrieval test set')),
    h('div.body-s.muted', 'Questions with the sources that should answer them. Run them to get recall@k and MRR for the current settings, change a setting, run again and compare.'),
    rows,
    h('div.row.gap8.wrap', h('button.btn.text', { onclick: () => addRow() }, icon('add'), 'Question'),
      h('button.btn.text', { onclick: async () => { try { await api(`/api/kbx/${st.kbId}/testset`, 'PUT', { agent_id: st.A.id, items: collect() }); toast('Test set saved'); } catch (e) { toastError(e); } } }, icon('save'), 'Save'),
      h('span.grow'), field('k', k),
      h('button.btn.filled', { onclick: () => run(pick(kbOf(st))) }, icon('play_arrow'), 'Run with these settings'),
      h('button.btn.tonal', { onclick: () => run({ ...pick(kbOf(st)), rerank: 'off', multi_query: 0, rewrite: false, parent_tokens: 0 }) }, 'Run baseline')),
    detail, runs);
}
