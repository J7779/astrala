// Settings → Voice & images: which speech-to-text, text-to-speech and image model the app uses, the reading voice,
// and one-click downloads of recommended local speech-to-text models (whisper.cpp). Text-to-speech runs only on an
// OpenAI-compatible endpoint (local text-to-speech was removed with MLX). Deployment settings: admin-only in server mode.
// Simple mode: one card per task with its state, model and voice. The endpoint fields, engine notes and exact file
// names are Advanced; an endpoint that is in use always shows.
// Backend: astrala/features/media.py (/api/media/status), PUT /api/settings, POST /api/hub/download.

import { h, icon, S, api, BOOT, put, on, loadCss } from '../core.js';
import { isAdvanced, advancedOnly } from '../mode.js';
import { toast, toastError, field, select } from '../ui.js';
import { mediaStatus } from '../media.js';

const RECOMMENDED = {
  // whisper.cpp models: one file each from ggerganov/whisper.cpp (only that file is downloaded).
  stt: [{ repo: 'ggerganov/whisper.cpp', files: ['ggml-base.bin'], size: '148 MB', name: 'Whisper base', note: 'fast, good for dictation' },
    { repo: 'ggerganov/whisper.cpp', files: ['ggml-large-v3-turbo-q8_0.bin'], size: '874 MB', name: 'Whisper large v3 turbo (Q8)', note: 'much more accurate' }],
};
const LABEL = { stt: 'Speech to text', tts: 'Text to speech', image: 'Image generation' };
const ABOUT = { stt: 'Dictate messages and transcribe audio files.', tts: 'Read replies aloud. Needs an OpenAI-compatible endpoint from Models → Providers.', image: 'Make and edit pictures, on the Create page or by asking an agent.' };
const EXAMPLE = { stt: 'whisper-1', tts: 'tts-1', image: 'gpt-image-1' };

const canEdit = () => !(BOOT.config && BOOT.config.mode === 'server') || BOOT.me?.role === 'admin';
let box = null; let status = null;

export const section = {
  id: 'media', label: 'Voice & images', icon: 'vital_signs',
  render() {
    loadCss('/static/css/media.css');
    box = h('div.col.gap16.media-settings', h('div.muted', 'Loading…'));
    status = null;
    refresh();
    return box;
  },
};
on('mode', () => { if (box?.isConnected && status) draw(); });

async function refresh() {
  const el = box;
  let st;
  try { st = await mediaStatus(true); } catch (e) { toastError(e); return; }
  if (el !== box || !el.isConnected) return;
  status = st;
  draw();
}

function draw() {
  // an endpoint name typed but not saved yet survives a change of mode
  const typed = Object.fromEntries([...box.querySelectorAll('.media-card')].filter((c) => c.pending?.()).map((c) => [c.dataset.kind, c.pending()]));
  box.replaceChildren();
  put(box,
    h('p.body-m.muted', isAdvanced() ? 'Dictation, reading replies aloud and image generation. Local dictation runs whisper.cpp on this Mac; reading aloud needs an OpenAI-compatible endpoint from Models → Providers, which can serve the others too.'
      : 'Dictation, reading replies aloud and image generation.'),
    canEdit() ? null : h('div.banner.info', icon('lock'), h('div', 'Only an administrator can change these.')),
    ['stt', 'tts', 'image'].map((kind) => card(kind, status, typed[kind])));
}

async function save(patch) {
  try {
    Object.assign(S.settings, await api('/api/settings', 'PUT', patch));
    toast('Saved');
    refresh();
  } catch (e) { toastError(e); }
}

const remoteProviders = () => (S.providers || []).filter((p) => !p.managed && p.enabled !== false);

/** The model list of a task, and the endpoint fields that its last entry opens. `typed`: values not saved yet. */
function modelPick(kind, local, typed) {
  const key = `media_${kind}_model`;
  const cur = S.settings[key] || '';
  const isRemote = !!cur && !cur.startsWith('local::');
  const saved = { provider: isRemote ? cur.split('::')[0] : remoteProviders()[0]?.id || '', name: isRemote ? cur.split('::').slice(1).join('::') : '' };
  const opts = [{ value: '', label: 'Automatic (first local model)' }, ...local.map((r) => ({ value: 'local::' + r, label: r }))];
  // text to speech only runs on an endpoint, so its entry shows in both modes; so does any endpoint already in use
  if (remoteProviders().length && (isAdvanced() || isRemote || typed || kind === 'tts')) opts.push({ value: '__remote', label: 'OpenAI-compatible endpoint…' });
  const pick = select(opts, isRemote || typed ? '__remote' : cur, (v) => {
    if (v === '__remote') { remote.hidden = false; name.focus(); return; }
    remote.hidden = true; save({ [key]: v });
  });
  pick.setAttribute('aria-label', LABEL[kind] + ' model');
  const prov = select(remoteProviders().map((p) => ({ value: p.id, label: p.label || p.id })), typed?.provider ?? saved.provider, null);
  const name = h('input', { type: 'text', value: typed?.name ?? saved.name, placeholder: EXAMPLE[kind], spellcheck: 'false', 'aria-label': 'Model name on the endpoint' });
  pick.disabled = prov.disabled = name.disabled = !canEdit();
  const remote = h('div.row.media-pick', { hidden: !isRemote && !typed }, field('Endpoint', prov), field('Model name', name),
    h('button.btn.tonal', { disabled: !canEdit(), onclick: () => { if (name.value.trim()) save({ [key]: `${prov.value}::${name.value.trim()}` }); } }, 'Use'));
  const changed = () => !remote.hidden && (name.value !== saved.name || prov.value !== saved.provider);
  return { nodes: [field('Model', pick), remote], pending: () => (changed() ? { provider: prov.value, name: name.value } : null) };
}

function card(kind, st, typed) {
  const s = st[kind] || {}; const local = st.local?.[kind] || [];
  const model = modelPick(kind, local, typed);
  const state = s.available
    ? h('span.chip.small.static.ok.media-state', icon('check_circle'), s.loaded ? 'In memory' : 'Ready')
    : h('span.chip.small.static.media-state', icon('block'), 'Not set up');
  const el = h('section.card.outlined.col.gap8.media-card', { dataset: { kind }, 'aria-label': LABEL[kind] },
    h('div.row.gap8', h('div.title-s.grow', LABEL[kind]), state),
    h('div.body-s.muted', ABOUT[kind]), model.nodes,
    kind === 'tts' && s.available ? voicePick(s) : null,
    kind === 'image' ? [
      advancedOnly(() => h('div.body-s.muted', 'Local image models (Qwen-Image 2.1, GGUF) run with stable-diffusion.cpp, one job at a time; chat models are unloaded first and the engine exits after each job. Set it up and generate on the Create page. An OpenAI-compatible /v1/images/generations endpoint works too. When a model is ready, agents get a "Generate image" tool.')),
      h('div', h('a.btn.text', { href: '#/create' }, icon('auto_awesome'), 'Open Create'))] : null,
    (RECOMMENDED[kind] || []).filter((rec) => !local.includes(rec.repo)).map((rec) => download(kind, rec)));
  el.pending = model.pending;
  return el;
}

function voicePick(s) {
  const voices = s.voices || [];
  const v = select(voices.map((x) => ({ value: x, label: x })), s.voice || '', (val) => save({ media_tts_voice: val }));
  v.disabled = !canEdit() || !voices.length;
  v.setAttribute('aria-label', 'Voice');
  return field('Voice', v);
}

function download(kind, rec) {
  return h('div.media-rec.body-s', icon('download'), h('span.grow', h('b', rec.name), ` · ${rec.size} · ${rec.note}`, advancedOnly(() => h('div.muted', `${rec.repo} · ${rec.files.join(', ')}`))),
    h('button.btn.small.tonal', { disabled: !canEdit(), 'aria-label': `Download ${rec.name}, ${rec.size}`, onclick: async (e) => {
      const button = e.currentTarget;
      button.disabled = true;
      try { await api('/api/hub/download', 'POST', { repo: rec.repo, files: rec.files, label: LABEL[kind] }); toast('Download started: see Models'); } catch (err) { toastError(err); button.disabled = false; }
    } }, 'Download'));
}
