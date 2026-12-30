// The "Find a model" window: a few recommended models, a Hugging Face search, and the chosen repo (hub-repo.js).
// Nothing is downloaded until the person presses Download, and that button says how much it will fetch.

import { h, icon, put, on, S, api, bytes, compact, ago, debounce } from '../../core.js';
import { dialog, segmented, select, emptyState } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { refresh } from './state.js';
import { RECOMMENDED } from './recommended.js';
import { TYPE_LABEL, TASK_LABEL, TASK_ICON, abilitySentence } from './describe.js';
import { pollJobs } from './downloads.js';
import { repoView } from './hub-repo.js';

const SORTS = [['downloads', 'Most downloads'], ['likes', 'Most likes'], ['trendingScore', 'Trending'], ['lastModified', 'Recently updated'], ['createdAt', 'Newest']];
const TYPES = [{ value: 'all', label: 'All' }, { value: 'mlx', label: 'MLX' }, { value: 'gguf', label: 'GGUF' }, { value: 'embedding', label: 'Embedding' },
  { value: 'stt', label: 'Speech in' }, { value: 'tts', label: 'Speech out' }, { value: 'image', label: 'Image' }];
const FIT = { ok: ['ok', 'fits'], tight: ['warn', 'tight fit'], 'too-large': ['err', 'too large'] };
const gb = (n) => (n < 1 ? `${Math.round(n * 1000)} MB` : `${(Math.round(n * 100) / 100).toFixed(1)} GB`);

/** The recommended models as buttons. `pick(entry)` opens one; what does not fit this computer says so. */
export function recommendedCards(pick) {
  const total = S.status.system_memory?.total_gb;
  return RECOMMENDED.map((r) => {
    const short = total && total < r.minMemoryGb;
    return h('button.hub-row.state.mp-pick', { type: 'button', dataset: { repo: r.repo }, onclick: () => pick(r) },
      h('div.grow', h('div.row.gap8.wrap', h('span.title-s', r.name),
        short ? h('span.chip.small.static.warn', { title: `This computer has ${Math.round(total)} GB of memory` }, `best with ${r.minMemoryGb} GB of memory`) : null),
        h('div.body-s', r.about, r.note ? ` ${r.note}` : ''),
        h('div.body-s.muted', [gb(r.sizeGb + r.helperGb), short || !r.minMemoryGb ? null : `for ${r.minMemoryGb} GB of memory or more`, abilitySentence(r.capabilities)].filter(Boolean).join(' · '))),
      icon('chevron_right'));
  });
}

function resultRow(m, open) {
  const full = isAdvanced();
  const size = m.size_min == null ? '' : m.size_min === m.size_max ? bytes(m.size_min) : `${bytes(m.size_min)} – ${bytes(m.size_max)}`;
  const task = m.task && m.task !== 'chat' ? h('span.chip.small.static.task-' + m.task, { title: TASK_LABEL[m.task] || m.task }, icon(TASK_ICON[m.task] || 'deployed_code'), TASK_LABEL[m.task] || m.task) : null;
  return h('button.hub-row.state', { type: 'button', dataset: { repo: m.id }, onclick: () => open(m.id) },
    h('div.grow', h('div.row.gap8', h('span.title-s.ellipsis', m.id), m.installed ? h('span.chip.small.static.ok', 'installed') : null),
      h('div.row.gap8.wrap.hub-meta',
        full || m.type === 'unsupported' ? h('span.chip.small.static.type-' + m.type, m.type === 'unsupported' ? 'unsupported' : TYPE_LABEL[m.type] || m.type.toUpperCase()) : null,
        task, m.vision ? h('span.chip.small.static.tonal', full ? 'vision' : 'sees pictures') : null,
        m.audio ? h('span.chip.small.static.tonal', full ? 'audio in' : 'hears audio') : null,
        m.gated ? h('span.chip.small.static.warn', full ? 'gated' : 'needs permission') : null,
        h('span', { title: 'Downloads' }, icon('download', 's16'), compact(m.downloads || 0)), full ? h('span', { title: 'Likes' }, icon('star', 's16'), compact(m.likes || 0)) : null,
        size ? h('span', { title: 'Size' }, icon('hard_drive', 's16'), size + (m.variants > 1 && full ? ` · ${m.variants} files` : '')) : null,
        full && m.context ? h('span', `${compact(m.context)} ctx`) : null,
        full && m.updated ? h('span', ago(new Date(m.updated).getTime() / 1000)) : null)),
    icon('chevron_right'));
}

/** Open the window. `initial`: the search text; opts.type: what to look for (see TYPES); opts.pick: a recommended entry
 *  to show straight away. Simple mode starts with chat models that run here (GGUF); Advanced starts with everything. */
export function openSearch(initial = '', opts = {}) {
  let type = opts.type || (isAdvanced() ? 'all' : 'gguf'); let sort = 'downloads'; let seq = 0;
  let shown = null; let suggested = null; let picked = null; let found = null; let filters = !!opts.type; let popular = isAdvanced();
  const fits = new Map();
  const input = h('input', { type: 'search', placeholder: 'Search models, e.g. qwen, gemma, llama 8b…', 'aria-label': 'Search models', value: typeof initial === 'string' ? initial : '', autofocus: true });
  const results = h('div.hub-results');
  const detail = h('div.hub-detail');
  const message = (node) => { results.textContent = ''; put(results, recommended(), node); mark(); };

  const mark = () => results.querySelectorAll('.hub-row').forEach((c) => { c.classList.toggle('on', c.dataset.repo === shown); c.setAttribute('aria-pressed', String(c.dataset.repo === shown)); });
  const draw = () => { const id = shown; repoView(detail, id, { suggested, picked, onPick: (file) => { picked = file; }, current: () => shown === id && detail.isConnected }); };
  const show = (id, version = null) => { shown = id; suggested = version; picked = null; mark(); draw(); };
  const pick = (r) => show(r.repo, r.file);
  const recommended = () => (input.value.trim() || !['all', 'gguf'].includes(type) ? null
    : h('div.mp-rec', h('div.section-title', icon('star', 's16'), 'Recommended'), recommendedCards(pick), popular ? h('div.section-title', 'Popular on Hugging Face') : null));

  const drawFits = () => {
    for (const row of results.querySelectorAll('.hub-row')) {
      const it = fits.get(row.dataset.repo); const meta = row.querySelector('.hub-meta');
      if (!it || !FIT[it.verdict] || !meta || meta.querySelector('.mp-fit')) continue;
      put(meta, h('span.chip.small.static.mp-fit.' + FIT[it.verdict][0], { title: `about ${bytes(it.total)} with ${compact(it.context)} tokens of context` }, FIT[it.verdict][1]));
    }
  };
  const drawResults = () => {
    if (!found) return;
    if (!found.length) { message(emptyState('search', 'Nothing found', 'Try a shorter query or another type filter.')); return; }
    message(found.map((m) => resultRow(m, (id) => show(id))));
    drawFits();
  };
  const run = async () => {
    const my = ++seq;
    found = null;
    // Simple mode starts with the recommended models alone; a search, a filter or this button brings the rest
    if (!popular && recommended()) {
      message(h('button.btn.text', { type: 'button', onclick: () => { popular = true; run(); } }, icon('expand_more'), 'Show popular models'));
      return;
    }
    message(h('div.empty', h('span.spinner'), h('div.body-m', 'Searching Hugging Face…')));
    try {
      const r = await api(`/api/hub/search?q=${encodeURIComponent(input.value.trim())}&type=${type}&sort=${sort}&limit=30`);
      if (my !== seq) return;
      found = r.results;
      drawResults();
      // will it fit: weights plus an estimate for the conversation, against this computer's memory
      const items = found.filter((m) => m.size_min).map((m) => ({ id: m.id, size: m.size_min, params: m.params, context: m.context }));
      if (!items.length) return;
      api('/api/modelsx/fit/sizes', 'POST', { items }).then((f) => { for (const it of f.items) fits.set(it.id, it); if (my === seq) drawFits(); }).catch(() => {});
    } catch (e) { if (my === seq) message(emptyState('cloud_off', 'Search failed', e.message)); }
  };

  const typeSeg = segmented(TYPES, type, (v) => { type = v; run(); });
  typeSeg.setAttribute('aria-label', 'Kind of model');
  const sortSel = select(SORTS.map(([value, label]) => ({ value, label })), sort, (v) => { sort = v; popular = true; run(); }, 'input.dense');
  sortSel.setAttribute('aria-label', 'Sort by');
  const filterBox = h('div.mp-filters', { id: 'hub-filters' }, typeSeg, h('div.hub-sort', sortSel));
  const filterBtn = h('button.btn.text', { type: 'button', 'aria-controls': 'hub-filters', onclick: () => { filters = !filters; drawBar(); } }, icon('filter_list'), 'Filters');
  // a filter that is not at its usual value stays in view, so no result list is narrowed unseen
  const drawBar = () => {
    const open = isAdvanced() || filters || !['all', 'gguf'].includes(type) || sort !== 'downloads';
    filterBox.hidden = !open; filterBtn.hidden = isAdvanced(); filterBtn.setAttribute('aria-expanded', String(open));
  };
  drawBar();
  const off = on('mode', () => { drawBar(); if (isAdvanced() && !popular) { popular = true; run(); } else drawResults(); if (shown) draw(); });

  const d = dialog({ title: 'Find a model', iconName: 'travel_explore', size: 'xwide', className: 'hub-window',
    body: h('div.hub', h('div.hub-bar', h('div.search.grow', icon('search'), input), filterBtn, filterBox),
      h('div.hub-cols', h('div.hub-left', results), h('div.hub-right', h('div.hub-jobs'), detail))),
    onClose: () => { off(); refresh(false); } });
  put(detail, emptyState('deployed_code', 'Pick a model', 'You see what it can do, whether it fits this computer and how big the download is before anything is fetched.'));
  input.addEventListener('input', debounce(run, 350));
  input.addEventListener('keydown', (e) => { if (e.key === 'Enter') run(); });
  run(); pollJobs();
  if (opts.pick) pick(opts.pick);
  return d;
}
