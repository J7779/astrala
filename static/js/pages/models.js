// Models page: the unified model list, per-model startup settings, the Hugging Face search
// window, downloads with progress, providers, and embedding models.

import { $, h, icon, S, api, on, loadCss, bytes, compact, duration, ago, shortModel, refreshModels, debounce, put, ctxShort, defaultModel, patchSettings } from '../core.js';
import { toast, toastError, dialog, confirmDialog, menu, tabs, segmented, select, field, switchEl, progress, emptyState, capChips } from '../ui.js';
import { loadModel, unloadModel, pollStatus, openSettings, go } from '../app.js';

let root; let els = {}; let tab = 'library'; let jobs = []; let jobTimer = 0; let local = null; let embeds = null; let migration = null; let imgStatus = null;
let mem = null; let memAt = 0; let memTimer = 0; let memTick = 0; let memSig = ''; let memCounts = [];

export async function mount(el) {
  root = el;
  els.memory = h('div.model-memory');
  els.tabs = tabs([{ id: 'library', label: 'Library', icon: 'inventory_2' }, { id: 'providers', label: 'Providers', icon: 'hub' }, { id: 'embeddings', label: 'Embedding models', icon: 'database' }], tab, (id) => { tab = id; render(); });
  els.body = h('div.page-body');
  els.downloads = h('div.downloads');
  put(root, h('div.page-scroll', h('div.page-inner',
    h('header.page-head', h('div.grow', h('h1.headline', 'Models'), h('p.body-m.muted', 'One list across MLX, llama.cpp, Ollama, LM Studio and any OpenAI-compatible endpoint. Every conversation has its own model: Astrala loads what a chat needs and frees the memory afterwards.')),
      h('button.btn.tonal', { onclick: () => refresh(true) }, icon('refresh'), 'Rescan'),
      h('button.btn.filled', { onclick: () => openSearch() }, icon('travel_explore'), 'Search Hugging Face')),
    els.memory, els.downloads, els.tabs, els.body)));
  on('status', () => { if (S.page === 'models') renderMemory(); });
  on('models', () => { if (S.page === 'models') render(); });
  on('settings', () => { if (S.page === 'models') { memSig = ''; renderMemory(); render(); } });
  on('open-hub-search', (q) => openSearch(q));
  document.addEventListener('visibilitychange', () => { if (!document.hidden && S.page === 'models') pollMemory(); });
}
export async function show() { pollMemory(); clearInterval(memTick); memTick = setInterval(tickMemory, 500); await refresh(false); pollJobs(); }
export function hide() { clearTimeout(jobTimer); clearTimeout(memTimer); clearInterval(memTick); }

async function refresh(force) {
  try {
    await refreshModels(force);
    [local, embeds, migration, imgStatus] = await Promise.all([api('/api/hub/local' + (force ? '?refresh=1' : '')), api('/api/embeddings'), api('/api/migrate/llama'), api('/api/imagegen/status').catch(() => null)]);
  } catch (e) { toastError(e); }
  renderMemory(); render();
}

// ------------------------------------------------------------------ in memory
/** What is loaded right now. Polled every 2 s, and only while this page is on screen. */
async function pollMemory() {
  clearTimeout(memTimer);
  if (S.page !== 'models' || document.hidden) return;
  try { mem = await api('/api/models/loaded'); memAt = performance.now(); } catch {}
  const sig = mem ? mem.loaded.map((l) => `${l.model}:${l.state}`).join(',') : '';
  if (sig !== (els.memory.dataset.models || '')) { els.memory.dataset.models = sig; refreshModels().catch(() => {}); }
  renderMemory();
  memTimer = setTimeout(pollMemory, 2000);
}
const UNLOAD_REASONS = { idle: 'idle', evicted: 'made room for another model', requested: 'unloaded by hand', manual: 'unloaded by hand', sleep: 'put to sleep', stray: 'left over from an earlier run', shutdown: 'Astrala stopped' };
const policyText = () => {
  const secs = +(S.settings.idle_unload_seconds ?? 5);
  return secs <= 0 ? 'stays loaded until you unload it' : secs <= 5 ? 'is unloaded right after its reply' : `is unloaded after ${duration(secs)} without use`;
};
function memoryRow(l) {
  const p = S.providers.find((x) => x.id === l.provider);
  const facts = [p ? p.label : l.provider, l.memory_gb ? `${l.memory_gb} GB` : null, l.context ? `${ctxShort(l.context)} context` : null].filter(Boolean).join(' · ');
  const count = h('span.body-s.mem-count');
  memCounts.push([count, l]);
  const warnings = S.status.model === l.model ? S.status.warnings || [] : [];
  return h('div.model-row.mem-row',
    h('span.dot.' + (l.state === 'ready' ? 'ready' : 'loading')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s.ellipsis', { title: l.model }, shortModel(l.model)),
      l.generating ? h('span.chip.small.static.ok', h('span.spinner.small'), l.generating > 1 ? `generating × ${l.generating}` : 'generating') : null),
      h('div.body-s.muted', facts), warnings.map((w) => h('div.body-s.mem-warn', icon('warning', 's16'), w))),
    count,
    h('button.btn.small.tonal', { disabled: l.state === 'unloading', onclick: async () => { await unloadModel(l.model); pollMemory(); } }, icon('eject'), 'Unload'));
}
function memoryEvent(e) {
  const failed = e.action === 'load_failed'; const unsure = e.action === 'unload' && e.verified === false;
  return h('div.mem-event' + (failed ? '.err' : unsure ? '.warn' : ''), { title: e.note || e.error || '' },
    icon(failed ? 'error' : unsure ? 'warning' : 'eject', 's18'),
    h('div.grow', h('b', shortModel(e.model)), failed ? ` could not be loaded: ${e.error || 'unknown error'}`
      : ` unloaded · ${UNLOAD_REASONS[e.reason] || e.reason || 'unloaded'}${e.freed_bytes ? ` · ${bytes(e.freed_bytes)} freed` : ''}`,
      unsure ? h('div.mem-note', e.note || 'Astrala could not confirm that the memory was released.') : null),
    h('span.muted.mem-when', ago(e.t)));
}
function renderMemory() {
  const box = els.memory;
  if (!box) return;
  const loaded = mem ? mem.loaded : S.loaded || [];
  const events = mem ? mem.events.filter((e) => e.action !== 'load').slice(-4).reverse() : [];
  const now = Date.now() / 1000;
  const sig = JSON.stringify([loaded.map((l) => [l.model, l.state, l.memory_gb, l.context, l.generating, l.unload_in == null]), events.map((e) => [e.t, Math.floor((now - e.t) / 60)]),
    mem && mem.queue, S.settings.idle_unload_seconds, S.status.model, (S.status.warnings || []).length]);
  if (sig !== memSig) {
    memSig = sig; memCounts = [];
    const total = loaded.reduce((t, l) => t + (l.memory_gb || 0), 0);
    const queue = (mem && mem.queue) || 0;
    els.sysMem = h('b');
    box.textContent = '';
    put(box, h('div.card.filled.mem-card',
      h('div.row.wrap',
        h('span.status-orb' + (loaded.length ? '.ready' : ''), icon('memory')),
        h('div.grow', h('div.title-m', 'In memory'),
          h('div.body-s.muted', loaded.length ? `${loaded.length} model${loaded.length === 1 ? '' : 's'} loaded${total ? ` · ${total.toFixed(1)} GB` : ''}${queue ? ` · ${queue} request${queue === 1 ? '' : 's'} waiting` : ''}`
            : `Nothing is loaded right now. A model loads when a chat needs it and ${policyText()}.`)),
        h('div.status-facts', h('div', els.sysMem, h('span', 'system memory'))),
        h('button.btn.small.text', { onclick: () => openSettings('generation') }, icon('settings'), 'Memory settings'),
        h('button.btn.tonal', { disabled: !loaded.length, onclick: async () => { await unloadModel(); pollMemory(); } }, icon('eject'), 'Unload all')),
      loaded.length ? h('div.mem-list', loaded.map(memoryRow)) : null,
      events.length ? h('div.mem-events', h('div.label-s.muted', 'RECENTLY'), events.map(memoryEvent)) : null));
  }
  const sys = S.status.system_memory;
  els.sysMem.textContent = sys ? `${sys.used_gb} / ${sys.total_gb} GB` : '–';
  tickMemory();
}
/** Count the "unloads in N s" labels down between polls. */
function tickMemory() {
  const since = (performance.now() - memAt) / 1000;
  for (const [el, l] of memCounts) {
    const left = l.unload_in == null ? null : Math.max(0, l.unload_in - since);
    el.textContent = l.state === 'unloading' ? 'Unloading…' : l.state === 'downloading' ? 'Downloading…' : l.state !== 'ready' ? 'Loading…'
      : l.generating ? 'In use' : left == null ? 'Stays loaded' : left < 1 ? 'Unloading…' : `Unloads in ${left < 60 ? `${Math.ceil(left)} s` : duration(left)}`;
  }
}

// ------------------------------------------------------------------ library
function modelRow(m) {
  const loaded = m.state === 'ready';
  const busy = ['loading', 'downloading', 'unloading'].includes(m.state);
  const isDefault = m.id === defaultModel();
  const typeChip = h('span.chip.small.static.type-' + m.type, m.type === 'gguf' ? 'GGUF' : m.type === 'mlx' ? 'MLX' : (m.format || 'remote').toUpperCase());
  const facts = [m.size ? bytes(m.size) : null, m.quant, m.params, m.context ? `${ctxShort(m.context)} context` : null].filter(Boolean).join(' · ');
  const canDelete = m.provider === 'mlx' || m.provider === 'llamacpp';
  const makeDefault = async () => { await patchSettings({ default_model: m.id }, true); toast(`New chats will start with ${shortModel(m.id)}.`); };
  return h('div.model-row' + (loaded || busy ? '.active' : ''),
    h('span.model-ico', icon(m.vision ? 'visibility' : 'deployed_code')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s.ellipsis', { title: m.id }, m.label), typeChip,
      isDefault ? h('span.chip.small.static.tonal', { title: 'New chats start with this model' }, icon('star'), 'Default') : null,
      m.missing ? h('span.chip.small.static.err', 'file missing') : null, (m.extras || []).filter((x) => x !== 'mmproj').map((x) => h('span.chip.small.static.tonal', x.replace('spec-draft-model', 'draft').replace('-scaled', '')))),
      h('div.body-s.muted', facts || m.provider_label),
      h('div.caps', capChips(m.capabilities))),
    loaded ? h('span.chip.small.static.ok', icon('check_circle'), 'In memory') : busy ? h('span.chip.small.static', h('span.spinner.small'), m.state === 'unloading' ? 'Unloading' : m.state === 'downloading' ? 'Downloading' : 'Loading')
      : m.state === 'asleep' ? h('span.chip.small.static', { title: 'Its memory was freed. It loads again when a chat needs it.' }, 'Asleep') : null,
    loaded ? h('button.btn.small.tonal', { onclick: async () => { await unloadModel(m.id); pollMemory(); } }, 'Unload')
      : h('button.btn.small.filled', { disabled: busy || m.missing, title: 'Load it into memory now. A chat loads its model by itself when you send a message.', onclick: async () => { await loadModel(m.id); pollMemory(); } }, 'Load'),
    h('button.icon-btn', { title: 'Startup settings', onclick: () => openPreset(m.id) }, icon('tune')),
    h('button.icon-btn', { title: 'More', onclick: (e) => menu(e.currentTarget, [
      m.id === S.settings.default_model ? { label: 'Default for new chats', icon: 'star', disabled: true } : { label: 'Use for new chats', sub: 'Make it the default model', icon: 'star', run: makeDefault },
      { label: 'Startup settings', icon: 'tune', run: () => openPreset(m.id) },
      { label: 'Copy model id', icon: 'content_copy', run: () => { navigator.clipboard.writeText(m.id); toast('Copied'); } },
      m.path ? { label: 'Copy file path', icon: 'folder', run: () => { navigator.clipboard.writeText(m.path); toast('Copied'); } } : null,
      canDelete ? 'divider' : null,
      canDelete ? { label: 'Delete from disk…', icon: 'delete', danger: true, run: () => deleteModel(m) } : null,
    ].filter(Boolean), { alignRight: true }) }, icon('more_vert')));
}
async function deleteModel(m) {
  const kind = m.type === 'gguf' ? 'gguf' : 'mlx';
  const info = (local?.models || []).find((x) => x.type === kind && x.name === m.name);
  const where = info ? (info.shared_cache ? 'the shared Hugging Face cache (other apps that use this model will lose it too)' : info.root) : 'disk';
  if (!(await confirmDialog({ title: 'Delete this model?', danger: true, confirm: 'Delete files', iconName: 'delete',
    message: h('div.col', h('p', h('b', m.label)), h('p.body-m', `${m.size ? bytes(m.size) + ' will be removed from ' : 'Its files will be removed from '}${where}. Its startup settings are removed as well. This cannot be undone.`)) }))) return;
  try {
    const r = await api('/api/models/delete', 'POST', { type: kind, name: m.name, confirm: m.name });
    toast(`Deleted ${shortModel(m.id)} (${bytes(r.freed)} freed)`);
    refresh(true); pollStatus(); pollMemory();
  } catch (e) { toastError(e); }
}
const TYPE_LABEL = { mlx: 'MLX', gguf: 'GGUF', stt: 'WHISPER', tts: 'TTS', embedding: 'EMBEDDING', image: 'IMAGE', reranker: 'RERANKER' };
const TASK_LABEL = { chat: 'Chat', embedding: 'Embedding', reranker: 'Reranker', stt: 'Speech to text', tts: 'Text to speech', image: 'Image generation' };
const TASK_ICON = { stt: 'mic', tts: 'record_voice_over', image: 'image', reranker: 'sort', embedding: 'database' };
function taskChip(task) {
  if (!task || task === 'chat') return null;
  return h('span.chip.small.static.task-' + task, { title: TASK_LABEL[task] }, icon(TASK_ICON[task] || 'category'), TASK_LABEL[task] || task);
}
let taskFilter = 'all';
const downloading = (repo) => (jobs || []).some((j) => j.repo === repo && ['queued', 'downloading'].includes(j.status));
/** An image model's state from /api/imagegen/status: ready, or which parts it still waits for (and whether they are on
 *  their way). A part file (VAE, text encoder) is not a model of its own: it says which model it belongs to. */
function imageState(m) {
  const familyLabel = (id) => (imgStatus?.families || []).find((f) => f.id === id)?.label || (m.reason || '').match(/Companion files for (.+?) \(/)?.[1] || 'an image model';
  if (m.component || /^Companion files/.test(m.reason || '')) {
    return { chip: h('span.chip.small.static.tonal', { title: m.reason || '' }, `part of ${familyLabel(m.family)}`), note: 'Used by the image model; not something to run on its own.' };
  }
  const mine = (imgStatus?.models || []).filter((x) => x.repo === m.repo && !x.remote);
  if (!mine.length) return null;
  if (mine.some((x) => x.ready)) {
    return { chip: h('span.chip.small.static.ok', 'ready'), note: 'Make pictures on the Create page, or ask for one in any chat with Tools on.',
      action: h('button.btn.small.tonal', { onclick: () => go('/create') }, icon('auto_awesome'), 'Create') };
  }
  const missing = [...new Set(mine.flatMap((x) => x.missing || []))];
  const busy = (imgStatus?.bundle || []).some((b) => !b.installed && downloading(b.repo)) || (jobs || []).some((j) => ['queued', 'downloading'].includes(j.status) && j.kind === 'image');
  return { chip: h('span.chip.small.static.warn', busy ? 'parts downloading' : 'needs parts'),
    note: `Waiting for: ${missing.join(', ') || 'its companion files'}${busy ? ' (downloading now; see Search Hugging Face → Downloads)' : '. Download it again from Search Hugging Face to fetch them.'} It becomes usable on the Create page and in chats when they are in.` };
}
function mediaRow(m) {
  const img = m.task === 'image' ? imageState(m) : null;
  return h('div.model-row', h('span.model-ico', icon(TASK_ICON[m.task] || 'category')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s.ellipsis', { title: m.repo }, m.repo), taskChip(m.task),
      img ? img.chip : m.runnable === false ? h('span.chip.small.static.warn', { title: m.reason || '' }, 'not runnable here') : null,
      m.complete === false ? h('span.chip.small.static.err', 'incomplete') : null),
    h('div.body-s.muted', [m.size ? bytes(m.size) : null, m.voices?.length ? `${m.voices.length} voices` : null, m.task === 'stt' || m.task === 'tts' ? 'Used by dictation / read aloud (Settings → Voice & images)' : img ? img.note : m.reason].filter(Boolean).join(' · '))),
    img?.action || null,
    h('button.icon-btn', { title: 'Voice & images settings', 'aria-label': 'Voice & images settings', onclick: () => openSettings('media') }, icon('tune')));
}
function renderLibrary() {
  loadCss('/static/css/media.css');
  const box = h('div.col.gap16');
  const media = (local?.models || []).filter((m) => ['stt', 'tts', 'image', 'reranker'].includes(m.task));
  const tasks = ['chat', ...['stt', 'tts', 'image', 'reranker'].filter((t) => media.some((m) => m.task === t))];
  if (tasks.length > 1) {
    put(box, segmented([{ value: 'all', label: 'All' }, ...tasks.map((t) => ({ value: t, label: TASK_LABEL[t] }))], tasks.includes(taskFilter) ? taskFilter : 'all', (v) => { taskFilter = v; render(); }));
  }
  const want = tasks.includes(taskFilter) ? taskFilter : 'all';
  const shown = media.filter((m) => want === 'all' || m.task === want);
  if (shown.length) put(box, h('div.col.gap8.media-models', h('div.section-title', 'Voice, images and rerankers'), h('div.card.outlined.model-list', shown.map(mediaRow))));
  if (want !== 'all' && want !== 'chat') return box;
  const chat = S.models.filter((m) => !m.embedding);
  if (!chat.length && !shown.length) { put(box, emptyState('deployed_code', 'No models yet', 'Search Hugging Face to download an MLX or GGUF model, or start Ollama or LM Studio and they will appear here.', h('button.btn.filled', { onclick: () => openSearch() }, icon('travel_explore'), 'Search Hugging Face'))); return box; }
  for (const p of S.providers) {
    const list = chat.filter((m) => m.provider === p.id);
    if (!list.length) continue;
    put(box, h('div.col.gap8', h('div.section-title', p.label, h('span.chip.small.static' + (p.available ? '.ok' : ''), p.available ? p.detail || 'available' : 'not running')),
      h('div.card.outlined.model-list', list.map(modelRow))));
  }
  return box;
}

// ------------------------------------------------------------------ providers
function providerCard(p) {
  const remote = !p.managed;
  const url = remote ? h('input.input.dense', { type: 'url', value: p.url || '', placeholder: 'http://127.0.0.1:8000', spellcheck: 'false' }) : null;
  const key = remote ? h('input.input.dense', { type: 'password', placeholder: p.has_key ? 'API key saved (leave empty to keep)' : 'API key (optional)', autocomplete: 'off' }) : null;
  const save = async () => {
    try {
      const body = { url: url.value };
      if (key.value) body.api_key = key.value;
      await api(`/api/providers/${p.id}`, 'PUT', body);
      toast('Saved'); refresh(true);
    } catch (e) { toastError(e); }
  };
  return h('div.card.outlined.provider-card',
    h('div.row', h('span.avatar', { style: { background: p.available ? 'var(--primary)' : 'var(--outline)' } }, icon({ mlx: 'memory', llamacpp: 'terminal', ollama: 'dns', lmstudio: 'dns' }[p.kind] || 'link')),
      h('div.grow', h('div.title-s', p.label), h('div.body-s.muted', p.managed ? (p.kind === 'mlx' ? 'Runs in this process' : 'Server started and stopped by Astrala') : p.kind === 'custom' ? 'OpenAI-compatible endpoint' : 'Detected automatically when it is running')),
      h('span.chip.small.static' + (p.available ? '.ok' : ''), h('span.dot' + (p.available ? '.ok' : '')), p.available ? 'available' : 'not running'),
      remote ? switchEl(p.enabled, async (v) => { try { await api(`/api/providers/${p.id}`, 'PUT', { enabled: v }); refresh(true); } catch (e) { toastError(e); } }, { label: `Use ${p.label}` }) : null),
    h('div.body-s.muted', p.detail || ''),
    remote ? h('div.col.gap8', h('div.grid2', field('Address', url), field('API key', key)),
      h('div.row', h('span.body-s.muted.grow', `${p.models || 0} model${p.models === 1 ? '' : 's'} listed`),
        p.kind === 'custom' ? h('button.btn.small.text.danger', { onclick: async () => { if (await confirmDialog({ title: `Remove ${p.label}?`, confirm: 'Remove', danger: true, message: 'The endpoint is removed from Astrala. Nothing changes on the server itself.' })) { await api(`/api/providers/${p.id}`, 'DELETE'); refresh(true); } } }, 'Remove') : null,
        h('button.btn.small.tonal', { onclick: save }, 'Save'))) : null);
}
function addEndpoint() {
  const name = h('input', { type: 'text', placeholder: 'e.g. vLLM on the Mac mini' });
  const url = h('input', { type: 'url', placeholder: 'http://127.0.0.1:8000', spellcheck: 'false' });
  const key = h('input', { type: 'password', placeholder: 'Only if the server needs one', autocomplete: 'off' });
  dialog({ title: 'Add an OpenAI-compatible endpoint', iconName: 'link',
    body: h('div.col', h('p.body-m.muted', 'Any local server that speaks the OpenAI chat API: llama-server, vLLM, mlx_lm.server, text-generation-webui, and so on. Astrala lists its models and uses native tool calls and reasoning when the server provides them.'),
      field('Name', name), field('Address', url, 'With or without /v1.'), field('API key', key)),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Add endpoint', kind: 'filled', run: async (x) => {
      try { const p = await api('/api/providers', 'POST', { name: name.value, url: url.value, api_key: key.value }); x.close(); toast(p.available ? `${p.label} is reachable` : `${p.label} added, but it is not answering yet`); refresh(true); } catch (e) { toastError(e); }
    } }] });
}
function renderProviders() {
  const st = S.status || {};
  return h('div.col.gap16',
    h('div.row.wrap', h('p.body-m.muted.grow', 'Astrala checks which backends are running each time the model list is refreshed.'),
      h('button.btn.tonal', { onclick: () => refresh(true) }, icon('sync'), 'Detect again'), h('button.btn.filled', { onclick: addEndpoint }, icon('add'), 'Add endpoint')),
    h('div.provider-grid', S.providers.map(providerCard)),
    h('div.section-title', 'llama.cpp presets'),
    h('div.card.outlined.col',
      h('div.row.wrap', h('div.grow', h('div.title-s', 'Startup settings file'), h('div.body-s.muted.mono', 'data/models.ini'), h('div.body-s.muted', `Runtime: ${st.llama_runtime || 'not found'}`)),
        h('button.btn.small.tonal', { onclick: () => openPreset('*') }, icon('tune'), 'Defaults for all llama.cpp models'),
        h('button.btn.small.tonal', { onclick: openRawFile }, icon('code'), 'Edit the whole file')),
      migration && (migration.available || migration.imported) ? h('div.banner', icon('swap_horiz'),
        h('div.grow', h('div', migration.imported ? `Models and settings from the Llama app were imported on ${migration.imported}.` : 'A Llama app configuration was found on this Mac.'),
          h('div.body-s.muted', 'Imports models.ini and your models.user.ini (your overrides win) and copies LoRA files into Astrala’s data folder. The originals are only read.')),
        migration.available ? h('button.btn.small.text', { onclick: async () => {
          try { const r = await api('/api/migrate/llama', 'POST', {}); toast(`Imported: ${r.added.length} added, ${r.updated.length} updated`); refresh(true); } catch (e) { toastError(e); }
        } }, migration.imported ? 'Import again' : 'Import') : null) : null));
}

// ------------------------------------------------------------------ embeddings
function renderEmbeddings() {
  const list = (embeds?.models || []);
  return h('div.col.gap16',
    h('p.body-m.muted', 'Embedding models turn text into vectors for knowledge bases. The built-in encoder runs BERT-family sentence-embedding models on the CPU with no extra server; Ollama, LM Studio and custom endpoints can serve embeddings too.'),
    h('div.card.outlined.model-list', list.length ? list.map((m) => h('div.model-row',
      h('span.model-ico', icon('database')),
      h('div.grow', h('div.row.gap8.wrap', h('span.title-s', m.label), h('span.chip.small.static.tonal', m.provider), m.default ? h('span.chip.small.static.ok', 'default') : null,
        m.usable === false ? h('span.chip.small.static.err', 'unsupported architecture') : null),
        h('div.body-s.muted', [m.size ? bytes(m.size) : null, m.dim ? `${m.dim} dimensions` : null].filter(Boolean).join(' · '))),
      m.id.startsWith('builtin::') && !m.default ? h('button.icon-btn', { title: 'Delete', onclick: async () => {
        const name = m.id.split('::')[1];
        if (!(await confirmDialog({ title: 'Delete this embedding model?', danger: true, confirm: 'Delete', message: `${name}\n\nKnowledge bases that use it will fall back to keyword search until you pick another model and re-index.` }))) return;
        try { await api('/api/models/delete', 'POST', { type: 'embedding', name, confirm: name }); refresh(true); } catch (e) { toastError(e); }
      } }, icon('delete')) : null)) : emptyState('database', 'No embedding model installed', 'Knowledge bases will use keyword search (BM25) until one is added.')),
    h('div.row.wrap', h('button.btn.tonal', { onclick: () => startDownload({ repo: embeds.default_repo }) }, icon('download'), `Get the default (${embeds?.default_repo.split('/')[1]}, 91 MB)`),
      h('button.btn.text', { onclick: () => openSearch('sentence-transformers') }, icon('travel_explore'), 'Find another on Hugging Face')));
}

function render() {
  if (!els.body) return;
  els.body.textContent = '';
  put(els.body, tab === 'library' ? renderLibrary() : tab === 'providers' ? renderProviders() : renderEmbeddings());
  renderDownloads();
}

// ------------------------------------------------------------------ downloads
async function pollJobs() {
  clearTimeout(jobTimer);
  if (S.page !== 'models' && !$('.hub-window')) return;
  let r;
  try { r = await api('/api/hub/downloads'); } catch { jobTimer = setTimeout(pollJobs, 3000); return; }
  const wasActive = jobs.some((j) => j.status === 'downloading' || j.status === 'queued');
  const doneBefore = new Set(jobs.filter((j) => j.status === 'done').map((j) => j.id));
  jobs = r.downloads;
  renderDownloads();
  const active = jobs.some((j) => j.status === 'downloading' || j.status === 'queued');
  for (const j of jobs) if (j.status === 'done' && !doneBefore.has(j.id) && wasActive) { toast(`Downloaded ${j.repo}`); refresh(true); }
  jobTimer = setTimeout(pollJobs, active ? 500 : 4000);
}
function jobCard(j) {
  const frac = j.total ? j.done / j.total : null;
  const active = j.status === 'downloading' || j.status === 'queued';
  const line = j.status === 'downloading'
    ? `${bytes(j.done)} of ${bytes(j.total)} · ${bytes(j.speed)}/s${j.eta != null ? ` · ${duration(j.eta)} left` : ''}${j.files > 1 ? ` · file ${j.file_index + 1} of ${j.files}` : ''}`
    : j.status === 'done' ? `Finished · ${bytes(j.total)}` : j.status === 'cancelled' ? `Paused at ${bytes(j.done)} of ${bytes(j.total)}${j.resumable ? ' · can be resumed' : ''}` : j.status === 'error' ? j.error : 'Waiting…';
  return h('div.card.outlined.job.' + j.status,
    h('div.row', icon(j.status === 'done' ? 'check_circle' : j.status === 'error' ? 'error' : j.status === 'cancelled' ? 'pause' : 'cloud_download', j.status === 'done' ? 'fill' : ''),
      h('div.grow', h('div.title-s.ellipsis', j.repo), h('div.body-s.muted.ellipsis', { title: j.current }, line)),
      frac != null && active ? h('span.label-l.mono', `${Math.floor(frac * 100)}%`) : null,
      active ? h('button.btn.small.text', { onclick: async () => { await api(`/api/hub/downloads/${j.id}/cancel`, 'POST', {}); pollJobs(); } }, icon('pause'), 'Cancel') : null,
      j.status === 'cancelled' || j.status === 'error' ? h('button.btn.small.tonal', { onclick: async () => { await api(`/api/hub/downloads/${j.id}/resume`, 'POST', {}); pollJobs(); } }, icon('play_arrow'), j.resumable && j.done ? 'Resume' : 'Retry') : null,
      !active ? h('button.icon-btn.small', { title: j.status === 'done' ? 'Dismiss' : 'Dismiss and discard the partial file', onclick: async () => { await api(`/api/hub/downloads/${j.id}?discard=${j.status === 'done' ? 0 : 1}`, 'DELETE'); pollJobs(); } }, icon('close')) : null),
    j.status !== 'done' ? progress(active && !j.total ? null : frac || 0, 'thick' + (j.status === 'error' ? '.err' : j.status === 'cancelled' ? '.warn' : '')) : null);
}
function renderDownloads() {
  for (const box of [els.downloads, $('.hub-window .hub-jobs')]) {
    if (!box) continue;
    box.textContent = '';
    if (jobs.length) put(box, h('div.section-title', icon('cloud_download', 's16'), 'Downloads'), h('div.col.gap8', jobs.map(jobCard)));
  }
}
async function startDownload(body) {
  try {
    const j = await api('/api/hub/download', 'POST', body);
    toast(`Downloading ${j.repo} (${bytes(j.total)})`);
    pollJobs();
    return j;
  } catch (e) { toastError(e); return null; }
}

// ------------------------------------------------------------------ Hugging Face search window
const SORTS = [['downloads', 'Most downloads'], ['likes', 'Most likes'], ['trendingScore', 'Trending'], ['lastModified', 'Recently updated'], ['createdAt', 'Newest']];
function openSearch(initial = '') {
  let type = 'all'; let sort = 'downloads'; let seq = 0; let selected = null;
  const input = h('input', { type: 'search', placeholder: 'Search models, e.g. qwen, gemma, llama 8b…', value: initial, autofocus: true });
  const results = h('div.hub-results');
  const detail = h('div.hub-detail');
  const jobsBox = h('div.hub-jobs');
  const run = async () => {
    const my = ++seq;
    results.textContent = ''; put(results, h('div.empty', h('span.spinner'), h('div.body-m', 'Searching Hugging Face…')));
    try {
      const r = await api(`/api/hub/search?q=${encodeURIComponent(input.value.trim())}&type=${type}&sort=${sort}&limit=30`);
      if (my !== seq) return;
      results.textContent = '';
      if (!r.results.length) { put(results, emptyState('search', 'Nothing found', 'Try a shorter query or another type filter.')); return; }
      for (const m of r.results) {
        const size = m.size_min == null ? '' : m.size_min === m.size_max ? bytes(m.size_min) : `${bytes(m.size_min)} – ${bytes(m.size_max)}`;
        const row = h('button.hub-row.state', { onclick: () => { selected = m.id; [...results.children].forEach((c) => c.classList.toggle('on', c === row)); showRepo(m.id); } },
          h('div.grow', h('div.row.gap8', h('span.title-s.ellipsis', m.id), m.installed ? h('span.chip.small.static.ok', 'installed') : null),
            h('div.row.gap8.wrap.hub-meta', h('span.chip.small.static.type-' + m.type, m.type === 'unsupported' ? 'unsupported' : TYPE_LABEL[m.type] || m.type.toUpperCase()), taskChip(m.task), m.vision ? h('span.chip.small.static.tonal', 'vision') : null,
              m.audio ? h('span.chip.small.static.tonal', 'audio in') : null,
              m.gated ? h('span.chip.small.static.warn', 'gated') : null,
              h('span', icon('download', 's16'), compact(m.downloads || 0)), h('span', icon('star', 's16'), compact(m.likes || 0)),
              size ? h('span', icon('hard_drive', 's16'), size + (m.variants > 1 ? ` · ${m.variants} files` : '')) : null,
              m.context ? h('span', `${compact(m.context)} ctx`) : null,
              m.updated ? h('span', ago(new Date(m.updated).getTime() / 1000)) : null)),
          icon('chevron_right'));
        row.dataset.fitId = m.id;
        put(results, row);
      }
      // modelsx: will it fit (weights + KV cache estimate against the RAM limit)
      api('/api/modelsx/fit/sizes', 'POST', { items: r.results.filter((m) => m.size_min).map((m) => ({ id: m.id, size: m.size_min, params: m.params, context: m.context })) })
        .then((f) => {
          if (my !== seq) return;
          const label = { ok: ['ok', 'fits'], tight: ['warn', 'tight fit'], 'too-large': ['err', 'too large'] };
          for (const it of f.items) {
            const meta = [...results.children].find((c) => c.dataset.fitId === it.id)?.querySelector('.hub-meta');
            if (meta && label[it.verdict]) put(meta, h('span.chip.small.static.' + label[it.verdict][0], { title: `about ${bytes(it.total)} with ${compact(it.context)} tokens of context` }, label[it.verdict][1]));
          }
        }).catch(() => {});
    } catch (e) { if (my === seq) { results.textContent = ''; put(results, emptyState('cloud_off', 'Search failed', e.message)); } }
  };
  const showRepo = async (id) => {
    detail.textContent = ''; put(detail, h('div.empty', h('span.spinner'), h('div.body-m', 'Reading the repository…')));
    let d;
    try { d = await api(`/api/hub/repo?id=${encodeURIComponent(id)}`); } catch (e) { detail.textContent = ''; put(detail, emptyState('error', 'Could not read this repo', e.message)); return; }
    if (selected !== id) return;
    detail.textContent = '';
    const fitChip = (f) => (f === 'ok' ? h('span.chip.small.static.ok', 'fits in memory') : f === 'tight' ? h('span.chip.small.static.warn', 'tight fit') : f === 'too-large' ? h('span.chip.small.static.err', 'too large for this Mac') : null);
    const head = h('div.col.gap8', h('div.row.gap8.wrap', h('h3.title-l.ellipsis.grow', id.split('/')[1]), h('a.btn.small.text', { href: `https://huggingface.co/${id}`, target: '_blank', rel: 'noopener noreferrer' }, icon('open_in_new'), 'Model card')),
      h('div.body-s.muted', id.split('/')[0]),
      h('div.banner' + (d.type === 'unsupported' ? '.warn' : '.info'), icon(d.type === 'unsupported' ? 'block' : 'verified_user'),
        h('div', h('b', d.type === 'gguf' ? 'Detected: GGUF → llama.cpp' : d.type === 'mlx' ? 'Detected: MLX → runs in-process' : d.type === 'embedding' ? 'Detected: embedding model' : d.type === 'stt' ? 'Detected: speech-to-text → whisper.cpp (ggml-*.bin files)' : d.type === 'tts' ? 'Detected: text-to-speech · not runnable here (local text-to-speech was removed)' : d.type === 'image' ? `Detected: ${d.edit ? 'image generation and editing' : 'image generation'} → stable-diffusion.cpp` : d.type === 'video' ? 'Detected: video generation → stable-diffusion.cpp' : d.type === 'reranker' ? 'Detected: reranker → llama.cpp' : d.task && d.task !== 'chat' ? `Detected: ${TASK_LABEL[d.task] || d.task} · not runnable here` : 'Not supported'),
          h('div.body-s', `${d.reason}${d.vision ? ' Includes vision support.' : ''}${d.audio ? ' Takes audio input.' : ''}`))),
      d.gated ? h('div.banner.warn', icon('lock'), 'This repo is gated. Accept its terms on Hugging Face and add your access token in Settings → Downloads.') : null,
      d.skipped_unsafe?.length ? h('div.body-s.muted', `${d.skipped_unsafe.length} file${d.skipped_unsafe.length === 1 ? ' is' : 's are'} left out of the download (pickle or code files). Astrala only loads safetensors and GGUF weights and never runs code that comes with a model.`) : null);
    put(detail, head);
    if (d.type === 'gguf') {
      let pick = (d.quants.find((q) => q.recommended) || d.quants[0] || {}).label;
      let mm = d.mmproj.length ? d.mmproj[0].path : null;
      const list = h('div.quant-list');
      const draw = () => {
        list.textContent = '';
        for (const q of d.quants) {
          put(list, h('label.quant-row' + (q.label === pick ? '.on' : ''), h('input', { type: 'radio', name: 'quant', checked: q.label === pick, onchange: () => { pick = q.label; draw(); } }),
            h('span.mono.title-s', q.label), q.recommended ? h('span.chip.small.static.tonal', 'suggested') : null, q.installed ? h('span.chip.small.static.ok', 'installed') : null,
            h('span.grow'), fitChip(q.fit), h('span.body-s.muted.mono', bytes(q.size) + (q.files.length > 1 ? ` · ${q.files.length} parts` : ''))));
        }
      };
      draw();
      const mmSel = d.mmproj.length ? select([{ value: '', label: 'No vision projector (text only)' }, ...d.mmproj.map((m) => ({ value: m.path, label: `${m.path} (${bytes(m.size)})` }))], mm, (v) => { mm = v || null; }) : null;
      put(detail, h('div.section-title', 'Choose a quantization'), list,
        mmSel ? field('Vision projector (mmproj)', mmSel, 'Downloaded alongside the model so it can read images.') : null,
        h('div.row', h('span.grow'), h('button.btn.filled', { onclick: () => {
          const q = d.quants.find((x) => x.label === pick);
          if (q) startDownload({ repo: id, files: [...q.files, ...(mm ? [mm] : [])] });
        } }, icon('download'), 'Download')));
    } else if (d.type === 'image' || d.type === 'video') {
      // Diffusion weights for stable-diffusion.cpp: the picked quant (or the repo's weights) from this repo, then the
      // family's companion files (VAE, text encoder, vision encoder) from its pinned bundle, so the model is ready
      // on the Create page without a second trip.
      const setupPath = d.type === 'video' ? '/api/videogen/setup' : '/api/imagegen/setup';
      const companions = async () => {
        if (!d.family) return;
        try {
          const r = await api(setupPath, 'POST', { what: 'models', family: d.family, companions_only: true });
          const n = (r.downloads || []).filter(Boolean).length;
          toast(n ? `Also downloading ${n} companion file${n === 1 ? '' : 's'} (VAE, text encoder) for this model.` : 'Its companion files (VAE, text encoder) are already here.');
          pollJobs();
        } catch (e) { toast(`The model is downloading, but its companion files were not: ${e.message}. Download them from the Create page.`, { error: true }); }
      };
      const go2 = async (body) => { if (await startDownload(body)) await companions(); };
      const note = h('div.body-s.muted', d.family
        ? 'Download also fetches the companion files this family needs (VAE, text encoder), once; files shared with other models are not fetched again. When they are in, the model appears on the Create page.'
        : 'This model needs companion files (VAE, text encoder) that Astrala has no pinned download for: add them to the model folder from the family\'s own repos.');
      if (d.quants?.length) {
        let pick = (d.quants.find((q) => q.recommended) || d.quants[0] || {}).label;
        const list = h('div.quant-list');
        const draw = () => {
          list.textContent = '';
          for (const q of d.quants) {
            put(list, h('label.quant-row' + (q.label === pick ? '.on' : ''), h('input', { type: 'radio', name: 'quant', checked: q.label === pick, onchange: () => { pick = q.label; draw(); } }),
              h('span.mono.title-s', q.label), q.recommended ? h('span.chip.small.static.tonal', 'suggested') : null, q.installed ? h('span.chip.small.static.ok', 'installed') : null,
              h('span.grow'), fitChip(q.fit), h('span.body-s.muted.mono', bytes(q.size) + (q.files.length > 1 ? ` · ${q.files.length} parts` : ''))));
          }
        };
        draw();
        put(detail, h('div.section-title', 'Choose a quantization'), list, note,
          h('div.row', h('span.grow'), h('button.btn.filled', { onclick: () => {
            const q = d.quants.find((x) => x.label === pick);
            if (q) go2({ repo: id, files: q.files });
          } }, icon('download'), 'Download')));
      } else {
        put(detail, h('div.row.gap8.wrap', h('span.title-m', bytes(d.total)), h('span.body-s.muted', `${(d.files || []).length} files`), fitChip(d.fit), d.installed ? h('span.chip.small.static.ok', 'installed') : null),
          h('div.file-list', (d.files || []).slice(0, 40).map((f) => h('div.row', h('span.grow.mono.body-s.ellipsis', f.path), h('span.body-s.muted.mono', bytes(f.size))))), note,
          h('div.row', h('span.grow'), h('button.btn.filled', { onclick: () => go2({ repo: id }) }, icon('download'), d.installed ? 'Download again' : 'Download')));
      }
    } else if (['mlx', 'embedding', 'stt', 'tts'].includes(d.type)) {
      put(detail, h('div.row.gap8.wrap', h('span.title-m', bytes(d.total)), h('span.body-s.muted', `${d.files.length} files`), fitChip(d.fit), d.installed ? h('span.chip.small.static.ok', 'installed') : null),
        h('div.file-list', d.files.slice(0, 40).map((f) => h('div.row', h('span.grow.mono.body-s.ellipsis', f.path), h('span.body-s.muted.mono', bytes(f.size))))),
        h('div.row', h('span.grow'), h('button.btn.filled', { onclick: () => startDownload({ repo: id }) }, icon('download'), d.installed ? 'Download again' : 'Download')));
    }
  };
  const typeSeg = segmented([{ value: 'all', label: 'All' }, { value: 'mlx', label: 'MLX' }, { value: 'gguf', label: 'GGUF' },
    { value: 'stt', label: 'Speech in' }, { value: 'tts', label: 'Speech out' }, { value: 'image', label: 'Image' }], type, (v) => { type = v; run(); });
  const sortSel = select(SORTS.map(([value, label]) => ({ value, label })), sort, (v) => { sort = v; run(); }, 'input.dense');
  const d = dialog({ title: 'Search Hugging Face', iconName: 'travel_explore', size: 'xwide', className: 'hub-window',
    body: h('div.hub', h('div.hub-bar', h('div.search.grow', icon('search'), input), typeSeg, h('div.hub-sort', sortSel)),
      h('div.hub-cols', h('div.hub-left', results), h('div.hub-right', jobsBox, detail))),
    onClose: () => { refresh(false); } });
  put(detail, emptyState('deployed_code', 'Pick a model', 'Astrala reads the repo, works out whether it is MLX or GGUF, vision or text, and offers the right files.'));
  input.addEventListener('input', debounce(run, 350));
  input.addEventListener('keydown', (e) => { if (e.key === 'Enter') run(); });
  run(); pollJobs();
  return d;
}

// ------------------------------------------------------------------ per-model startup settings
async function openPreset(modelId) {
  let data;
  try { data = await api(`/api/preset?model=${encodeURIComponent(modelId)}`); } catch (e) { toastError(e); return; }
  const isGlobal = modelId === '*';
  const inMemory = () => (S.loaded || []).some((l) => l.model === modelId);
  let mode = 'form';
  const changes = {};
  const formBox = h('div.preset-form');
  const raw = h('textarea.input.mono.preset-raw', { spellcheck: 'false', rows: 18 });
  const warnBox = h('div.col.gap8');
  const drawWarnings = () => {
    warnBox.textContent = '';
    for (const w of data.warnings || []) put(warnBox, h('div.banner.warn', icon('warning'), w));
  };
  const control = (f) => {
    const cur = data.values[f.key] ?? '';
    const inherited = data.inherited && data.inherited[f.key];
    const ph = inherited != null ? `${inherited} (from defaults)` : f.placeholder || '';
    const set = (v) => { changes[f.key] = v; };
    if (f.key === 'astrala-idle-unload') {      // when this model leaves memory, overriding Settings → Memory
      const now = ['0', 'off'].includes(String(cur).toLowerCase()) ? 'never' : String(cur).toLowerCase();
      const opts = [['', 'Use global setting'], ['5', 'Right after each reply'], ['60', 'After 1 minute'], ['300', 'After 5 minutes'], ['900', 'After 15 minutes'], ['3600', 'After 60 minutes'], ['never', 'Never']];
      if (!opts.some(([v]) => v === now)) opts.push([now, `After ${now} seconds`]);
      return select(opts.map(([value, label]) => ({ value, label })), now, set);
    }
    if (f.type === 'bool') return select([{ value: '', label: inherited != null ? `Default (${inherited === '1' ? 'on' : 'off'})` : 'Default' }, { value: '1', label: 'On' }, { value: '0', label: 'Off' }], ['1', 'true', 'on'].includes(String(cur).toLowerCase()) ? '1' : cur === '' ? '' : '0', set);
    if (f.type === 'select') return select(f.options.map((o) => ({ value: o, label: o || (inherited != null ? `Default (${inherited})` : 'Default') })), cur, set);
    if (f.type === 'textarea') { const t = h('textarea', { rows: 4, placeholder: ph, oninput: (e) => set(e.target.value) }); t.value = cur; return t; }
    return h('input' + (f.type === 'path' || f.type === 'json' ? '.mono' : ''), { type: f.type === 'int' || f.type === 'float' ? 'number' : 'text', value: cur, placeholder: ph,
      step: f.step || (f.type === 'float' ? 'any' : null), min: f.min, max: f.max, spellcheck: 'false', oninput: (e) => set(e.target.value) });
  };
  const drawForm = () => {
    formBox.textContent = '';
    for (const g of data.form) put(formBox, h('div.section-title', g.title), h('div.grid2', g.fields.map((f) => h('label.field' + (f.wide ? '.wide' : ''), h('span.lab', f.key === 'astrala-idle-unload' ? 'Unload from memory' : f.label, h('span.mono.muted.key', f.key)), control(f),
      f.key === 'astrala-idle-unload' ? h('span.help', 'Overrides Settings → Generation → Memory for this model.') : f.help ? h('span.help', f.help) : null))));
    const known = new Set(data.form.flatMap((g) => g.fields.map((f) => f.key)));
    const extra = Object.entries(data.values).filter(([k]) => !known.has(k));
    if (extra.length) put(formBox, h('div.section-title', 'Other keys in this section'), h('div.kv.mono', extra.map(([k, v]) => [h('span', k), h('b.ellipsis', { title: v }, v)])), h('div.body-s.muted', 'Edit these in the raw view.'));
  };
  const view = h('div');
  const draw = () => { view.textContent = ''; put(view, mode === 'form' ? formBox : h('div.col.gap8', h('div.body-s.muted', `Section [${data.section}] of data/models.ini. Keys are llama serve options without the leading dashes; keys starting with astrala- are Astrala's own.`), raw)); };
  const save = async (reload, x) => {
    try {
      const body = { model: modelId, reload };
      if (mode === 'raw') body.raw = raw.value; else body.values = changes;
      const willLoad = reload && !isGlobal && !inMemory();
      data = await api('/api/preset', 'PUT', body);
      for (const k of Object.keys(changes)) delete changes[k];
      raw.value = data.raw; drawForm(); drawWarnings();
      if (willLoad) await loadModel(modelId);
      toast(reload ? (data.reloaded || willLoad ? 'Saved. Reloading the model with the new settings…' : 'Saved.') : 'Saved. Applies the next time the model loads.');
      pollStatus(); refreshModels(true).catch(() => {}); pollMemory();
      if (reload) x.close();
    } catch (e) { toastError(e); }
  };
  raw.value = data.raw; drawForm(); drawWarnings(); draw();
  const t = tabs([{ id: 'form', label: 'Options', icon: 'tune' }, { id: 'raw', label: 'Raw ini', icon: 'code' }], mode, async (id) => {
    if (id === 'raw' && Object.keys(changes).length) { await save(false); }
    if (id === 'form' && raw.value !== data.raw) { mode = 'raw'; await save(false); }
    mode = id; draw();
  });
  dialog({ title: isGlobal ? 'Defaults for all llama.cpp models' : `Startup settings · ${shortModel(modelId)}`, iconName: 'tune', size: 'wide',
    body: h('div.col', isGlobal ? h('p.body-m.muted', 'The [*] section applies to every llama.cpp model unless the model sets its own value.') : h('div.body-s.muted.mono', modelId), warnBox, t, view),
    actions: [{ label: 'Close', run: (x) => x.close() }, 'spacer', { label: 'Save', kind: 'tonal', run: (x) => save(false, x) },
      { label: isGlobal || inMemory() ? 'Save & Reload' : 'Save & Load', kind: 'filled', icon: 'restart_alt', run: (x) => save(true, x) }] });
}
async function openRawFile() {
  let data;
  try { data = await api('/api/presets'); } catch (e) { toastError(e); return; }
  const ta = h('textarea.input.mono.preset-raw', { spellcheck: 'false', rows: 24 });
  ta.value = data.text;
  dialog({ title: 'models.ini', iconName: 'code', size: 'wide', body: h('div.col.gap8', h('div.body-s.muted.mono', data.path), ta),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Save file', kind: 'filled', run: async (x) => { try { await api('/api/presets', 'PUT', { text: ta.value }); toast('Saved'); x.close(); refresh(true); } catch (e) { toastError(e); } } }] });
}
export { openPreset, openSearch };
