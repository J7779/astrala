// The "Embedding models" tab: models that let knowledge bases find text by meaning.

import { h, icon, api, bytes } from '../../core.js';
import { toastError, confirmDialog, emptyState } from '../../ui.js';
import { M, refresh } from './state.js';
import { startDownload } from './downloads.js';
import { openSearch } from './hub-search.js';

async function remove(name) {
  if (!(await confirmDialog({ title: 'Delete this embedding model?', danger: true, confirm: 'Delete', message: `${name}\n\nKnowledge bases that use it will fall back to keyword search until you pick another model and re-index.` }))) return;
  try { await api('/api/models/delete', 'POST', { type: 'embedding', name, confirm: name }); refresh(true); } catch (e) { toastError(e); }
}
function embeddingRow(m) {
  return h('div.model-row',
    h('span.model-ico', icon('database')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s', m.label), h('span.chip.small.static.tonal', m.provider), m.default ? h('span.chip.small.static.ok', 'default') : null,
      m.usable === false ? h('span.chip.small.static.err', 'unsupported architecture') : null),
      h('div.body-s.muted', [m.size ? bytes(m.size) : null, m.dim ? `${m.dim} dimensions` : null].filter(Boolean).join(' · '))),
    m.id.startsWith('builtin::') && !m.default ? h('button.icon-btn', { title: 'Delete', 'aria-label': `Delete ${m.label}`, onclick: () => remove(m.id.split('::')[1]) }, icon('delete')) : null);
}
export function renderEmbeddings() {
  const { embeds } = M;
  const list = embeds?.models || [];
  return h('div.col.gap16',
    h('p.body-m.muted', 'Embedding models turn text into vectors for knowledge bases. The built-in encoder runs BERT-family sentence-embedding models on the CPU with no extra server; Ollama, LM Studio and custom endpoints can serve embeddings too.'),
    h('div.card.outlined.model-list', list.length ? list.map(embeddingRow) : emptyState('database', 'No embedding model installed', 'Knowledge bases will use keyword search (BM25) until one is added.')),
    h('div.row.wrap', embeds ? h('button.btn.tonal', { onclick: () => startDownload({ repo: embeds.default_repo }) }, icon('download'), `Get the default (${embeds.default_repo.split('/')[1]}, 91 MB)`) : null,
      h('button.btn.text', { onclick: () => openSearch('sentence-transformers', { type: 'embedding' }) }, icon('travel_explore'), 'Find another on Hugging Face')));
}
