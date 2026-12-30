// Knowledge+ → retrieval pipeline: reranking, query rewriting, multi-query, parent sections, the vector index (stored
// on the knowledge base in the agent). Advanced; Simple mode shows a one-line summary while something is not default.

import { h, icon, num } from '../../core.js';
import { toast, field, select, switchRow, segmented } from '../../ui.js';
import { advPart } from './mode-view.js';
import { kbOf, customSettings } from './kb-common.js';

export function pipelineCard(st) {
  const kb = kbOf(st);
  const dirty = h('span.chip.small.static.warn', { hidden: true }, 'unsaved');
  const set = (k, v) => { kb[k] = v; dirty.hidden = false; };
  const model = h('input', { type: 'text', value: kb.rerank_model || '', placeholder: 'provider::reranker-model', 'aria-label': 'Rerank model', oninput: (e) => set('rerank_model', e.target.value.trim()) });
  const rwModel = h('input', { type: 'text', value: kb.rewrite_model || '', placeholder: 'default chat model', 'aria-label': 'Rewrite model', oninput: (e) => set('rewrite_model', e.target.value.trim()) });
  const parent = h('input', { type: 'number', min: 0, max: 4000, step: 50, value: kb.parent_tokens || 0, 'aria-label': 'Parent section budget', oninput: (e) => set('parent_tokens', +e.target.value || 0) });
  const save = async () => { if (await st.ctx.save(true)) { dirty.hidden = true; toast('Retrieval settings saved'); st.ctx.reload(); } };   // save() reports its own errors
  return h('section.card.outlined.col.gap12',
    h('div.row.gap8', icon('tune'), h('h3.title-m.grow', 'Retrieval pipeline'), dirty, h('button.btn.filled', { onclick: save }, icon('save'), 'Save')),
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
        `${num(st.info.embedded || 0)} vectors in this base.`)));
}

/** Simple mode: "Custom search settings: …" with a button that opens the card. `card` stays hidden otherwise. */
export function pipelineSummary(st, card) {
  const text = h('span.grow');
  const button = h('button.btn.small.text', { type: 'button', 'aria-expanded': 'false', onclick: () => { st.showPipeline = !st.showPipeline; draw(); } });
  const row = h('div.row.gap8.wrap.simple-only.kbx-custom', icon('tune'), text, button);
  const draw = () => {
    const custom = customSettings(kbOf(st));
    row.hidden = !custom.length && !st.showPipeline;
    text.textContent = `Custom search settings: ${custom.join(', ') || 'none'}.`;
    button.textContent = st.showPipeline ? 'Hide' : 'Change';
    button.setAttribute('aria-expanded', String(!!st.showPipeline));
    advPart(card, () => !!st.showPipeline);
  };
  draw();
  row.refresh = draw;
  return row;
}
