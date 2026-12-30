// Agent Studio → Knowledge+: the sources of each knowledge base and how it is searched. The parts: kb-sources.js
// (files, website crawls, watched folders, tags), kb-test.js (a test search, retrieval test sets), kb-pipeline.js
// (reranking, query rewriting, multi-query, parent sections, ANN) and kb-chunks.js (the chunk viewer / editor).
// Simple mode: sources, a website, a question to try; search settings show only while they are not the defaults.
// Backend: astrala/features/knowledgex.py (/api/kbx/…). A citation opens here as #/agents/<agent>/knowledgex/<kb>/<chunk>.

import { h, icon, api, put, loadCss } from '../../core.js';
import { toastError, field, select, emptyState } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { onMode, advPart, refreshParts } from './mode-view.js';
import { kbOf, q } from './kb-common.js';
import { sourcesCard, crawlCard } from './kb-sources.js';
import { testCard, testSetCard } from './kb-test.js';
import { pipelineCard, pipelineSummary } from './kb-pipeline.js';
import { chunkDialog } from './kb-chunks.js';

export const tab = {
  id: 'knowledgex', label: 'Knowledge+', icon: 'manage_search',
  count: (A) => (A.knowledge && A.knowledge.length) || null,
  async render(el, A, ctx) {
    loadCss('/static/css/knowledgex.css');
    if (!A.knowledge || !A.knowledge.length) { put(el, noBases(A, ctx)); return; }
    const link = location.hash.split('/');   // #/agents/<id>/knowledgex/<kb>/<chunk>
    const st = { A, ctx, el, kbId: A.knowledge.some((k) => k.id === link[4]) ? link[4] : A.knowledge[0].id };
    st.refresh = () => refresh(st);
    await draw(st);
    if (link[4] === st.kbId && /^\d+$/.test(link[5] || '')) chunkDialog(st, +link[5]);
  },
};

function noBases(A, ctx) {
  const create = async () => {
    try {
      A.knowledge = A.knowledge || [];
      A.knowledge.push(await api('/api/kb/new', 'POST', { name: 'Knowledge 1' }));
      if (await ctx.save(true)) ctx.reload(); else A.knowledge.pop();
    } catch (e) { toastError(e); }
  };
  return emptyState('menu_book', 'No knowledge yet', 'Give the agent files or a website to answer from. Its answers then name their sources.',
    h('button.btn.filled', { onclick: create }, icon('add'), 'Add knowledge'));
}

const loadInfo = (st) => api(`/api/kbx/${st.kbId}/info?${q(st)}`);

async function draw(st) {
  const { el, A } = st; const kbId = st.kbId;
  let info;
  try { info = await loadInfo(st); } catch (e) {
    if (kbId !== st.kbId) return;
    el.textContent = '';
    const save = async () => { if (await st.ctx.save(true)) st.ctx.reload(); };
    put(el, st.ctx.isDirty() ? emptyState('save', 'Save the agent first', 'This knowledge base is new. Save the agent, then add files here.', h('button.btn.filled', { onclick: save }, icon('save'), 'Save'))
      : emptyState('lock', 'Knowledge+ unavailable', e.message || 'You cannot edit this knowledge base.'));
    return;
  }
  if (kbId !== st.kbId) return;   // another base was picked meanwhile
  st.info = info; st.showPipeline = false;
  const cards = { sources: sourcesCard(st), crawl: crawlCard(st), test: testCard(st), pipeline: advPart(pipelineCard(st)), testSet: advPart(testSetCard(st)) };
  cards.summary = pipelineSummary(st, cards.pipeline);
  st.cards = cards;
  const box = h('div.col.gap16.kbx');
  const picker = A.knowledge.length > 1 ? field('Knowledge base', select(A.knowledge.map((k) => ({ value: k.id, label: k.name })), st.kbId, (v) => { st.kbId = v; draw(st); })) : null;
  // moving the cards (not rebuilding them) keeps what was typed when the mode changes
  const arrange = () => {
    const order = isAdvanced() ? ['pipeline', 'test', 'sources', 'crawl', 'testSet', 'summary'] : ['sources', 'crawl', 'test', 'summary', 'pipeline', 'testSet'];
    box.append(...order.map((k) => cards[k]));
  };
  put(box, picker); arrange();
  el.textContent = '';
  put(el, box);
  onMode('knowledgex', box, () => {
    cards.summary.refresh(); refreshParts(box);
    cards.sources.redraw(); cards.crawl.redraw(); cards.test.redraw();
    arrange();
  });
  follow(st);
}

/** Ask for the state of the base again and redraw the sources; the other cards keep what was typed in them. */
async function refresh(st) {
  const kbId = st.kbId;
  const info = await loadInfo(st);
  if (kbId !== st.kbId || !st.el.isConnected) return;
  st.info = info;
  if (!(info.job && info.job.state === 'running')) {
    // Indexing notes on the server which model made the vectors. The agent being edited must know too, or its next save undoes it.
    const kb = kbOf(st); const model = (info.kb && info.kb.embedded_with) || null;
    if ((kb.embedded_with || null) !== model) {
      if (!st.ctx.isDirty()) { st.ctx.reload(); return; }
      kb.embedded_with = model;
    }
  }
  st.cards.sources.redraw();
  follow(st);
}
/** While sources are being read, look again every 1.5 seconds. */
function follow(st) {
  clearTimeout(st.timer);
  if (st.info.job && st.info.job.state === 'running') st.timer = setTimeout(() => { if (st.el.isConnected) refresh(st).catch(() => follow(st)); }, 1500);
}
