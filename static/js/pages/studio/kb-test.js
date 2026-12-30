// Knowledge+ → testing: a search with before / after reranking and metadata filters, and retrieval test sets
// (questions with the sources that should answer them: recall@k, MRR). Simple mode: ask a question, see what is found.

import { h, icon, api, put, ago } from '../../core.js';
import { toast, toastError, field } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { advPart, refreshParts } from './mode-view.js';
import { short, kbOf, q, pick } from './kb-common.js';
import { chunkDialog } from './kb-chunks.js';

function filtersForm() {
  const inp = (ph, type = 'text') => h('input.input.dense', { type, placeholder: ph, 'aria-label': ph });
  const f = { source: inp('Source contains'), type: inp('Type (pdf, html, markdown…)'), tag: inp('Tag'), date_from: inp('From', 'date'), date_to: inp('To', 'date') };
  const el = h('div.kbx-filters', Object.values(f));
  el.value = () => Object.fromEntries(Object.entries(f).map(([k, i]) => [k, i.value.trim()]).filter(([, v]) => v));
  return el;
}

function hitRow(st, r, n, moved) {
  if (!isAdvanced()) {
    return h('div.kbx-hit', h('span.title-s', r.title + (r.locator ? ` · ${r.locator}` : '')), r.text != null ? h('div.body-s.kbx-text', short(r.text, 360)) : null);
  }
  return h('div.kbx-hit',
    h('div.row.gap8', h('b', `${n}.`), h('span.title-s.ellipsis.grow', r.title + (r.locator ? ` · ${r.locator}` : '')),
      moved ? h('span.chip.small.static' + (moved > 0 ? '.ok' : '.warn'), { title: 'Position change from reranking' }, moved > 0 ? `▲${moved}` : `▼${-moved}`) : null,
      h('span.chip.small.static.mono', (r.score ?? 0).toFixed(3)),
      r.chunk_id ? h('button.icon-btn.small', { title: 'Open this chunk', 'aria-label': 'Open this chunk', onclick: () => chunkDialog(st, r.chunk_id) }, icon('open_in_new')) : null),
    r.text != null ? h('div.body-s.kbx-text', short(r.text, 360)) : null,
    r.page || r.type || (r.tags && r.tags.length) ? h('div.row.gap4.wrap', r.type ? h('span.chip.small.static', r.type) : null, r.page ? h('span.chip.small.static', `page ${r.page}`) : null,
      (r.tags || []).map((t) => h('span.chip.small.static.tonal', t)), r.parent_chunks > 1 ? h('span.chip.small.static', `${r.parent_chunks} chunks`) : null) : null);
}

/** Returns the card; card.redraw() shows the last result again after a mode change. */
export function testCard(st) {
  const title = h('h3.title-m.grow'); let last = null;
  const question = h('input.input', { type: 'text', placeholder: 'Ask what a user would ask…', 'aria-label': 'Test question' });
  const ctxBox = h('textarea.input', { rows: 2, placeholder: 'Earlier messages, one per line (used by query rewriting)', 'aria-label': 'Conversation context' });
  const filters = filtersForm();
  const out = h('div.col.gap8');
  const show = () => {
    title.textContent = isAdvanced() ? 'Test retrieval' : 'Try a question';
    if (!last) return;
    const r = last; const adv = isAdvanced();
    out.textContent = '';
    if (adv) {
      put(out, h('div.row.gap8.wrap', h('span.chip.small.static', `method: ${r.method}`), r.rerank ? h('span.chip.small.static.ok', `reranked: ${r.rerank}`) : null,
        r.queries ? h('span.chip.small.static', { title: r.queries.join('\n') }, `${r.queries.length} quer${r.queries.length > 1 ? 'ies' : 'y'}`) : null,
        r.filters ? h('span.chip.small.static.tonal', `filters: ${Object.keys(r.filters).join(', ')}`) : null));
    }
    if (r.note) put(out, h('div.banner.warn', icon('info'), h('div.grow', r.note)));
    if (adv && r.queries) put(out, h('div.body-s.muted', 'Queries: ', r.queries.map((x, i) => h('span.mono', (i ? ' · ' : '') + x))));
    if (!r.results.length) { put(out, h('div.body-m.muted', adv ? 'No matching chunks.' : 'Nothing found. Try other words, or add a source that answers this.')); return; }
    const before = adv ? r.baseline : null;
    const after = h('div.col.gap6', h('div.label-l', before ? 'After reranking' : adv ? 'Results' : 'The agent would answer from'), r.results.map((x, i) => {
      const was = before ? before.findIndex((b) => b.chunk_id === x.chunk_id) : -1;
      return hitRow(st, x, i + 1, was >= 0 && was !== i ? was - i : 0);
    }));
    put(out, before ? h('div.kbx-compare', h('div.col.gap6', h('div.label-l', 'Before (first stage)'), before.map((x, i) => hitRow(st, x, i + 1))), after) : after);
  };
  const run = async () => {
    if (!question.value.trim()) return;
    out.textContent = '';
    put(out, h('div.body-s.muted', 'Searching…'));
    try {
      const r = await api(`/api/kbx/${st.kbId}/query`, 'POST', { agent_id: st.A.id, q: question.value, context: ctxBox.value || undefined, filters: filters.value(), compare: true, overrides: pick(kbOf(st)) });
      last = r; show();
    } catch (e) { out.textContent = ''; toastError(e); }
  };
  question.addEventListener('keydown', (e) => { if (e.key === 'Enter') run(); });
  const card = h('section.card.outlined.col.gap12',
    h('div.row.gap8', icon('science'), title),
    h('div.row.gap8', question, h('button.btn.filled', { onclick: run }, icon('search'), 'Search')),
    // filters that are set keep filtering, so they stay visible in Simple mode
    advPart(h('details.kbx-more', h('summary', 'Filters and conversation'), h('div.col.gap8', filters, ctxBox)), () => Object.keys(filters.value()).length > 0 || !!ctxBox.value.trim()), out);
  card.redraw = () => { refreshParts(card); show(); };
  show();
  return card;
}

// ---- retrieval test sets
export function testSetCard(st) {
  const rows = h('div.col.gap6');
  const runs = h('div.col.gap6');
  const k = h('input', { type: 'number', value: 5, min: 1, max: 20, 'aria-label': 'k' });
  let items = [];
  const addRow = (it = { q: '', expect: [] }) => {
    const qi = h('input.input.dense', { type: 'text', value: it.q, placeholder: 'Question', 'aria-label': 'Question' });
    const ei = h('input.input.dense', { type: 'text', value: (it.expect || []).join(', '), placeholder: 'Expected sources (file name, title, URL part)', 'aria-label': 'Expected sources' });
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
