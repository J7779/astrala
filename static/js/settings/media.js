// Settings → Voice & images: which speech-to-text, text-to-speech and image model the app uses, the reading voice,
// and one-click downloads of recommended local speech-to-text models (whisper.cpp). Text-to-speech runs only on an
// OpenAI-compatible endpoint (local text-to-speech was removed with MLX). Deployment settings: admin-only in server mode.
// Backend: astrala/features/media.py (/api/media/status), PUT /api/settings, POST /api/hub/download.

import { h, icon, S, api, BOOT, put, loadCss } from '../core.js';
import { toast, toastError, field, select } from '../ui.js';
import { mediaStatus } from '../media.js';

const RECOMMENDED = {
  // whisper.cpp models: one file each from ggerganov/whisper.cpp (only that file is downloaded).
  stt: [{ repo: 'ggerganov/whisper.cpp', files: ['ggml-base.bin'], size: '148 MB', note: 'Whisper base: fast, good for dictation' },
    { repo: 'ggerganov/whisper.cpp', files: ['ggml-large-v3-turbo-q8_0.bin'], size: '874 MB', note: 'Whisper large v3 turbo (Q8): much more accurate' }],
};
const LABEL = { stt: 'Speech to text', tts: 'Text to speech', image: 'Image generation' };

const canEdit = () => !(BOOT.config && BOOT.config.mode === 'server') || BOOT.me?.role === 'admin';
let box = null;

export const section = {
  id: 'media', label: 'Voice & images', icon: 'vital_signs',
  render() {
    loadCss('/static/css/media.css');
    box = h('div.col.gap16.media-settings', h('div.muted', 'Loading…'));
    refresh();
    return box;
  },
};

async function refresh() {
  const el = box;
  let st;
  try { st = await mediaStatus(true); } catch (e) { toastError(e); return; }
  if (el !== box || !el.isConnected) return;
  el.textContent = '';
  put(el,
    h('p.body-m.muted', 'Dictation, reading replies aloud and image generation. Local dictation runs whisper.cpp on this Mac; reading aloud needs an OpenAI-compatible endpoint from Models → Providers, which can serve the others too.'),
    canEdit() ? null : h('div.banner.info', icon('lock'), h('div', 'Only an administrator can change these.')),
    card('stt', st), card('tts', st), card('image', st));
}

async function save(patch) {
  try {
    Object.assign(S.settings, await api('/api/settings', 'PUT', patch));
    toast('Saved');
    refresh();
  } catch (e) { toastError(e); }
}

function remoteProviders() {
  return (S.providers || []).filter((p) => !p.managed && p.enabled !== false);
}

function card(kind, st) {
  const s = st[kind] || {};
  const key = `media_${kind}_model`;
  const cur = S.settings[key] || '';
  const local = st.local?.[kind] || [];
  const isRemote = cur && !cur.startsWith('local::');
  const opts = [{ value: '', label: 'Automatic (first local model)' },
    ...local.map((r) => ({ value: 'local::' + r, label: r }))];
  if (remoteProviders().length) opts.push({ value: '__remote', label: 'OpenAI-compatible endpoint…' });
  const pick = select(opts, isRemote ? '__remote' : cur, (v) => {
    if (v === '__remote') { remoteBox.hidden = false; return; }
    remoteBox.hidden = true; save({ [key]: v });
  });
  pick.disabled = !canEdit();
  pick.setAttribute('aria-label', LABEL[kind] + ' model');
  const [rpid, rname] = isRemote ? [cur.split('::')[0], cur.split('::').slice(1).join('::')] : [remoteProviders()[0]?.id || '', ''];
  const prov = select(remoteProviders().map((p) => ({ value: p.id, label: p.label || p.id })), rpid, null);
  const name = h('input', { type: 'text', value: rname, placeholder: kind === 'stt' ? 'whisper-1' : kind === 'tts' ? 'tts-1' : 'gpt-image-1', spellcheck: 'false', 'aria-label': 'Model name on the endpoint' });
  prov.disabled = name.disabled = !canEdit();
  const remoteBox = h('div.row.media-pick', field('Endpoint', prov), field('Model name', name),
    h('button.btn.tonal', { disabled: !canEdit(), onclick: () => { if (name.value.trim()) save({ [key]: `${prov.value}::${name.value.trim()}` }); } }, 'Use'));
  remoteBox.hidden = !isRemote;

  const state = s.available
    ? h('span.chip.small.static.ok.media-state', icon('check_circle'), s.loaded ? 'In memory' : 'Ready')
    : h('span.chip.small.static.media-state', icon('block'), 'Not set up');
  const kids = [h('div.row.gap8', h('div.title-s.grow', LABEL[kind]), state), field('Model', pick), remoteBox];

  if (kind === 'tts' && s.available) {
    const voices = s.voices || [];
    const v = select(voices.map((x) => ({ value: x, label: x })), s.voice || '', (val) => save({ media_tts_voice: val }));
    v.disabled = !canEdit() || !voices.length;
    v.setAttribute('aria-label', 'Voice');
    kids.push(field('Voice', v));
  }
  if (kind === 'image') {
    kids.push(h('div.body-s.muted', 'Local image models (Qwen-Image 2.1, GGUF) run with stable-diffusion.cpp, one job at a time; chat models are unloaded first and the engine exits after each job. Set it up and generate on the Create page. An OpenAI-compatible /v1/images/generations endpoint works too. When a model is ready, agents get a "Generate image" tool.'),
      h('div', h('a.btn.text', { href: '#/create' }, icon('auto_awesome'), 'Open Create')));
  }
  for (const rec of RECOMMENDED[kind] || []) {
    if (local.includes(rec.repo)) continue;
    kids.push(h('div.media-rec.body-s', icon('download'), h('span.grow', h('b', rec.files ? `${rec.repo} · ${rec.files.join(', ')}` : rec.repo), ` · ${rec.size} · ${rec.note}`),
      h('button.btn.small.tonal', { disabled: !canEdit(), onclick: async (e) => {
        e.currentTarget.disabled = true;
        try { await api('/api/hub/download', 'POST', { repo: rec.repo, ...(rec.files ? { files: rec.files } : {}), label: LABEL[kind] }); toast('Download started: see Models'); } catch (err) { toastError(err); e.currentTarget.disabled = false; }
      } }, 'Download')));
  }
  return h('div.card.outlined.col.gap8', ...kids);
}
