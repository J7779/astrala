// Models page: the models on this computer, downloads with progress, and the "Find a model" window. This file is the
// page itself; its parts live in ./models/: library, memory, downloads, hub-search (+ hub-repo, recommended), providers,
// embeddings and preset-editor. They share state.js, which announces fresh data with the 'models-page' event.
// Simple mode shows the library; providers, embedding models and memory details are behind "More options".

import { h, icon, S, on, put, loadCss } from '../core.js';
import { tabs, menu } from '../ui.js';
import { openSettings } from '../app.js';
import { isAdvanced } from '../mode.js';
import { M, refresh } from './models/state.js';
import { startMemory, stopMemory, pollMemory, renderMemory } from './models/memory.js';
import { pollJobs, stopJobs, renderDownloads } from './models/downloads.js';
import { renderLibrary } from './models/library.js';
import { renderProviders } from './models/providers.js';
import { renderEmbeddings } from './models/embeddings.js';
import { openSearch } from './models/hub-search.js';
import { openPreset } from './models/preset-editor.js';

const { els } = M;
const onPage = () => S.page === 'models';

export async function mount(root) {
  loadCss('/static/css/modelsx.css');
  const query = h('input', { type: 'search', placeholder: 'Find a model, e.g. qwen, gemma, coding…', 'aria-label': 'Find a model' });
  const find = h('form.mp-find', { role: 'search', onsubmit: (e) => { e.preventDefault(); openSearch(query.value.trim()); } },
    h('div.search.grow', icon('search'), query), h('button.btn.filled', { type: 'submit' }, icon('travel_explore'), 'Find a model'));
  els.intro = h('p.body-m.muted');
  els.actions = h('div.row');
  els.memory = h('div.model-memory');
  els.downloads = h('div.downloads');
  els.tabs = tabs([{ id: 'library', label: 'Library', icon: 'inventory_2' }, { id: 'providers', label: 'Providers', icon: 'hub' }, { id: 'embeddings', label: 'Embedding models', icon: 'database' }], M.tab, showTab);
  els.body = h('div.page-body');
  put(root, h('div.page-scroll', h('div.page-inner',
    h('header.page-head.mp-head', h('div.grow', h('h1.headline', 'Models'), els.intro), els.actions),
    find, els.memory, els.downloads, els.tabs, els.body)));
  drawHead();
  on('status', () => { if (onPage()) renderMemory(); });
  on('models', () => { if (onPage()) render(); });
  on('settings', () => { if (onPage()) { renderMemory(true); render(); } });
  on('models-page', () => { renderMemory(); render(); });
  on('mode', () => { drawHead(); renderMemory(true); render(); });
  on('open-hub-search', (q) => openSearch(q));
  document.addEventListener('visibilitychange', () => { if (!document.hidden && onPage()) pollMemory(); });
}
export async function show() { startMemory(); await refresh(false); pollJobs(); }
export function hide() { stopJobs(); stopMemory(); }

function drawHead() {
  const full = isAdvanced();
  els.intro.textContent = full ? 'One list across llama.cpp, Ollama, LM Studio and any OpenAI-compatible endpoint. Every conversation has its own model: Astrala loads what a chat needs and frees the memory afterwards.'
    : 'The models on this computer. A chat loads its model by itself and frees the memory afterwards.';
  els.actions.textContent = '';
  put(els.actions, full ? h('button.btn.tonal', { onclick: () => refresh(true) }, icon('refresh'), 'Rescan')
    : h('button.icon-btn', { title: 'More options', 'aria-label': 'More options', 'aria-haspopup': 'menu', onclick: (e) => menu(e.currentTarget, [
      { label: 'Look for models again', icon: 'refresh', run: () => refresh(true) },
      { label: 'Providers', sub: 'Ollama, LM Studio and other servers', icon: 'hub', run: () => showTab('providers') },
      { label: 'Embedding models', sub: 'For searching knowledge bases', icon: 'database', run: () => showTab('embeddings') },
      { label: 'Memory settings', icon: 'memory', run: () => openSettings('generation') },
    ], { alignRight: true }) }, icon('more_vert')));
}
function showTab(id) { M.tab = id; els.tabs.set(id); render(); }

function render() {
  if (!els.body) return;
  els.tabs.hidden = !isAdvanced() && M.tab === 'library';   // the way back to the library while another tab is open
  els.body.textContent = '';
  put(els.body, M.tab === 'library' ? renderLibrary(render, () => showTab('providers')) : M.tab === 'providers' ? renderProviders() : renderEmbeddings());
  renderDownloads();
}
export { openPreset, openSearch };
