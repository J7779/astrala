// The "Library" tab: the models this computer has, with Use, Load and Unload. Simple mode says in words what a model
// can do; Advanced adds its format, quantisation, context and the startup settings button.

import { h, icon, put, S, api, loadCss, bytes, shortModel, ctxShort, defaultModel, patchSettings, copyText } from '../../core.js';
import { toast, toastError, confirmDialog, menu, segmented, emptyState, capChips } from '../../ui.js';
import { loadModel, unloadModel, pollStatus, openSettings, go, newTask } from '../../app.js';
import { isAdvanced, advancedOnly } from '../../mode.js';
import { M, refresh } from './state.js';
import { TASK_LABEL, TASK_ICON, describeCaps } from './describe.js';
import { downloading, downloadingKind } from './downloads.js';
import { pollMemory } from './memory.js';
import { openPreset } from './preset-editor.js';
import { openSearch, recommendedCards } from './hub-search.js';
import { providerNotices } from './providers.js';

const BUSY = { loading: 'Loading', downloading: 'Downloading', unloading: 'Unloading' };

async function useModel(m) {
  await patchSettings({ default_model: m.id }, true);
  toast(`New chats will start with ${shortModel(m.id)}.`, { action: { label: 'New chat', run: newTask } });
}
const copy = async (text) => { if (await copyText(text)) toast('Copied'); };

function stateChip(m) {
  if (m.state === 'ready') return h('span.chip.small.static.ok', icon('check_circle'), 'In memory');
  if (BUSY[m.state]) return h('span.chip.small.static', h('span.spinner.small'), BUSY[m.state]);
  return m.state === 'asleep' ? h('span.chip.small.static', { title: 'Its memory was freed. It loads again when a chat needs it.' }, 'Asleep') : null;
}
function modelMenu(m) {
  const canDelete = m.provider === 'mlx' || m.provider === 'llamacpp';
  return [
    m.id === S.settings.default_model ? { label: 'Default for new chats', icon: 'star', disabled: true } : { label: 'Use for new chats', sub: 'Make it the default model', icon: 'star', run: () => useModel(m) },
    { label: 'Startup settings', icon: 'tune', run: () => openPreset(m.id) },
    { label: 'Copy model id', icon: 'content_copy', run: () => copy(m.id) },
    m.path ? { label: 'Copy file path', icon: 'folder', run: () => copy(m.path) } : null,
    canDelete ? 'divider' : null,
    canDelete ? { label: 'Delete from disk…', icon: 'delete', danger: true, run: () => deleteModel(m) } : null,
  ].filter(Boolean);
}
function modelRow(m) {
  const full = isAdvanced();
  const loaded = m.state === 'ready';
  const busy = !!BUSY[m.state];
  const isDefault = m.id === defaultModel();
  const facts = full ? [m.size ? bytes(m.size) : null, m.quant, m.params, m.context ? `${ctxShort(m.context)} context` : null] : [m.size ? bytes(m.size) : null, describeCaps(m.capabilities)];
  return h('div.model-row' + (loaded || busy ? '.active' : ''),
    h('span.model-ico', icon(m.vision ? 'visibility' : 'deployed_code')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s.ellipsis', { title: m.id }, m.label),
      full ? h('span.chip.small.static.type-' + m.type, m.type === 'gguf' ? 'GGUF' : m.type === 'mlx' ? 'MLX' : (m.format || 'remote').toUpperCase()) : null,
      isDefault ? h('span.chip.small.static.tonal', { title: 'New chats start with this model' }, icon('star'), 'Default') : null,
      m.missing ? h('span.chip.small.static.err', 'file missing') : null,
      M.tooLarge.has(m.id) ? h('span.chip.small.static.err', { title: 'An estimate from the size of its files. It may be very slow or fail to load.' }, 'too large for this computer') : null,
      full ? (m.extras || []).filter((x) => x !== 'mmproj').map((x) => h('span.chip.small.static.tonal', x.replace('spec-draft-model', 'draft').replace('-scaled', ''))) : null),
      h('div.body-s.muted', facts.filter(Boolean).join(' · ') || m.provider_label),
      full ? h('div.caps', capChips(m.capabilities)) : null),
    stateChip(m),
    isDefault ? null : h('button.btn.small.tonal', { disabled: m.missing, title: 'Start new chats with this model', 'aria-label': `Use ${m.label} for new chats`, onclick: () => useModel(m) }, 'Use'),
    loaded ? h('button.btn.small.outlined', { title: 'Free the memory it uses', 'aria-label': `Unload ${m.label}`, onclick: async () => { await unloadModel(m.id); pollMemory(); } }, 'Unload')
      : h('button.btn.small.outlined', { disabled: busy || m.missing, 'aria-label': `Load ${m.label}`, title: 'Load it into memory now. A chat loads its model by itself when you send a message.', onclick: async () => { await loadModel(m.id); pollMemory(); } }, 'Load'),
    advancedOnly(() => h('button.icon-btn', { title: 'Startup settings', 'aria-label': `Startup settings for ${m.label}`, onclick: () => openPreset(m.id) }, icon('tune'))),
    h('button.icon-btn', { title: 'More', 'aria-label': `More for ${m.label}`, 'aria-haspopup': 'menu', onclick: (e) => menu(e.currentTarget, modelMenu(m), { alignRight: true }) }, icon('more_vert')));
}
async function deleteModel(m) {
  const kind = m.type === 'gguf' ? 'gguf' : 'mlx';
  const info = (M.local?.models || []).find((x) => x.type === kind && x.name === m.name);
  const where = info ? (info.shared_cache ? 'the shared Hugging Face cache (other apps that use this model will lose it too)' : info.root) : 'disk';
  if (!(await confirmDialog({ title: 'Delete this model?', danger: true, confirm: 'Delete files', iconName: 'delete',
    message: h('div.col', h('p', h('b', m.label)), h('p.body-m', `${m.size ? bytes(m.size) + ' will be removed from ' : 'Its files will be removed from '}${where}. Its startup settings are removed as well. This cannot be undone.`)) }))) return;
  try {
    const r = await api('/api/models/delete', 'POST', { type: kind, name: m.name, confirm: m.name });
    toast(`Deleted ${shortModel(m.id)} (${bytes(r.freed)} freed)`);
    refresh(true); pollStatus(); pollMemory();
  } catch (e) { toastError(e); }
}

// ------------------------------------------------------------------ voice, image and reranker models
/** An image model's state from /api/imagegen/status: ready, or which parts it still waits for (and whether they are on
 *  their way). A part file (VAE, text encoder) is not a model of its own: it says which model it belongs to. */
function imageState(m) {
  const { imgStatus } = M;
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
  const busy = (imgStatus?.bundle || []).some((b) => !b.installed && downloading(b.repo)) || downloadingKind('image');
  return { chip: h('span.chip.small.static.warn', busy ? 'parts downloading' : 'needs parts'),
    note: `Waiting for: ${missing.join(', ') || 'its companion files'}${busy ? ' (downloading now; see Downloads)' : '. Download it again from Find a model to fetch them.'} It becomes usable on the Create page and in chats when they are in.` };
}
function mediaRow(m) {
  const img = m.task === 'image' ? imageState(m) : null;
  const chip = TASK_LABEL[m.task] ? h('span.chip.small.static.task-' + m.task, { title: TASK_LABEL[m.task] }, icon(TASK_ICON[m.task] || 'deployed_code'), TASK_LABEL[m.task]) : null;
  return h('div.model-row', h('span.model-ico', icon(TASK_ICON[m.task] || 'deployed_code')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s.ellipsis', { title: m.repo }, m.repo), chip,
      img ? img.chip : m.runnable === false ? h('span.chip.small.static.warn', { title: m.reason || '' }, 'not runnable here') : null,
      m.complete === false ? h('span.chip.small.static.err', 'incomplete') : null),
    h('div.body-s.muted', [m.size ? bytes(m.size) : null, m.voices?.length ? `${m.voices.length} voices` : null, m.task === 'stt' || m.task === 'tts' ? 'Used by dictation / read aloud (Settings → Voice & images)' : img ? img.note : m.reason].filter(Boolean).join(' · '))),
    img?.action || null,
    h('button.icon-btn', { title: 'Voice & images settings', 'aria-label': 'Voice & images settings', onclick: () => openSettings('media') }, icon('tune')));
}

// ------------------------------------------------------------------ the tab
function firstModel() {
  return h('div.col.gap16',
    emptyState('deployed_code', 'No models yet', 'Pick one below, search for another, or start Ollama or LM Studio and their models appear here.'),
    h('div.card.outlined.mp-rec', recommendedCards((r) => openSearch('', { pick: r }))));
}
export function renderLibrary(redraw, showProviders) {
  loadCss('/static/css/media.css');
  const full = isAdvanced();
  const box = h('div.col.gap16', providerNotices(showProviders));
  const media = (M.local?.models || []).filter((m) => ['stt', 'tts', 'image', 'reranker'].includes(m.task));
  const tasks = ['chat', ...['stt', 'tts', 'image', 'reranker'].filter((t) => media.some((m) => m.task === t))];
  const want = tasks.includes(M.taskFilter) ? M.taskFilter : 'all';
  if (tasks.length > 1 && (full || want !== 'all')) {
    put(box, segmented([{ value: 'all', label: 'All' }, ...tasks.map((t) => ({ value: t, label: TASK_LABEL[t] }))], want, (v) => { M.taskFilter = v; redraw(); }));
  }
  const shown = media.filter((m) => want === 'all' || m.task === want);
  const mediaCard = shown.length ? h('div.col.gap8.media-models', h('div.section-title', 'Voice, images and rerankers'), h('div.card.outlined.model-list', shown.map(mediaRow))) : null;
  if (full || !['all', 'chat'].includes(want)) put(box, mediaCard);
  if (want !== 'all' && want !== 'chat') return box;
  const chat = S.models.filter((m) => !m.embedding);
  const groups = S.providers.map((p) => [p, chat.filter((m) => m.provider === p.id)]).filter(([, list]) => list.length);
  if (!chat.length && (!shown.length || !full)) put(box, firstModel());
  for (const [p, list] of groups) {
    put(box, h('div.col.gap8', h('div.section-title', !full && groups.length === 1 ? 'Your models' : p.label,
      full || !p.available ? h('span.chip.small.static' + (p.available ? '.ok' : ''), p.available ? p.detail || 'available' : 'not running') : null),
      h('div.card.outlined.model-list', list.map(modelRow))));
  }
  if (!full && want === 'all') put(box, mediaCard);
  return box;
}
