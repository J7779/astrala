// Audio as chat input: attach audio files and record voice messages in the composer, play them back in the
// conversation. Backend: astrala/features/audioin.py (/api/audioin/*), logic in astrala/audioin.py.
//
//   audioComposer({ onChange })  -> { box, button, add(file), take(), count(), busy(), clear() }
//   isAudio(file)                   true for audio files (by type or extension)
//   audioPlayers(list)              the players shown in a user bubble ({ id, name, seconds, via, transcript })
//   applyAudioEvent(chat, ev)       the `audio_input` event: label each clip "heard" or "read a transcript"
//   recordVoice(stream, opts)       the recorder (MediaRecorder on a stream; exported for tests)

import { h, icon, loadCss, put } from './core.js';
import { toast } from './ui.js';
// Icons: only names listed in static/vendor/fonts/icons.txt exist in the bundled font subset.

const AUDIO_EXT = /\.(wav|wave|mp3|m4a|aac|mp4|flac|ogg|oga|opus|webm|weba|aif|aiff|caf)$/i;
const SERVER_EXT = /\.(wav|wave|mp3|m4a|aac|flac|aif|aiff|caf)$/i;   // decoded by the server without ffmpeg
const MAX_MB = 25;
let limits = { recorder_seconds: 180, max_seconds: 300, per_message: 4 };
let limitsAt = 0;

export const isAudio = (file) => !!file && ((file.type || '').startsWith('audio/') || AUDIO_EXT.test(file.name || ''));
const mmss = (s) => { s = Math.max(0, Math.round(s || 0)); return `${Math.floor(s / 60)}:${String(s % 60).padStart(2, '0')}`; };

async function loadLimits() {
  if (Date.now() - limitsAt < 60000) return limits;
  try { const r = await fetch('/api/audioin/status'); if (r.ok) { limits = { ...limits, ...(await r.json()) }; limitsAt = Date.now(); } } catch {}
  return limits;
}

/** Whatever the browser can decode (WebM/Opus, OGG, ...) -> 16 kHz mono WAV, which the server reads without ffmpeg. */
export async function toWav(blob) {
  const Ctx = window.AudioContext || window.webkitAudioContext;
  const ctx = new Ctx();
  try {
    const decoded = await ctx.decodeAudioData(await blob.arrayBuffer());
    const rate = 16000;
    const off = new OfflineAudioContext(1, Math.max(1, Math.ceil(decoded.duration * rate)), rate);
    const src = off.createBufferSource(); src.buffer = decoded; src.connect(off.destination); src.start();
    const pcm = (await off.startRendering()).getChannelData(0);
    const buf = new ArrayBuffer(44 + pcm.length * 2); const v = new DataView(buf);
    const str = (o, s) => { for (let i = 0; i < s.length; i++) v.setUint8(o + i, s.charCodeAt(i)); };
    str(0, 'RIFF'); v.setUint32(4, 36 + pcm.length * 2, true); str(8, 'WAVE'); str(12, 'fmt ');
    v.setUint32(16, 16, true); v.setUint16(20, 1, true); v.setUint16(22, 1, true); v.setUint32(24, rate, true);
    v.setUint32(28, rate * 2, true); v.setUint16(32, 2, true); v.setUint16(34, 16, true); str(36, 'data'); v.setUint32(40, pcm.length * 2, true);
    for (let i = 0; i < pcm.length; i++) v.setInt16(44 + i * 2, Math.max(-1, Math.min(1, pcm[i])) * 0x7fff, true);
    return new Blob([buf], { type: 'audio/wav' });
  } finally { ctx.close(); }
}

/** Record from `stream` until stop() / cancel() / the cap. Resolves with a Blob, or null when cancelled. */
export function recordVoice(stream, { maxSeconds = 180, onTick } = {}) {
  const rec = new MediaRecorder(stream);
  const chunks = []; const t0 = performance.now(); let cancelled = false; let timer = null;
  const done = new Promise((resolve, reject) => {
    rec.ondataavailable = (e) => { if (e.data && e.data.size) chunks.push(e.data); };
    rec.onerror = (e) => reject(e.error || new Error('Recording failed'));
    rec.onstop = () => {
      clearInterval(timer);
      stream.getTracks().forEach((t) => t.stop());
      resolve(cancelled ? null : new Blob(chunks, { type: rec.mimeType || 'audio/webm' }));
    };
  });
  const stop = () => { if (rec.state !== 'inactive') rec.stop(); };
  timer = setInterval(() => {
    const s = (performance.now() - t0) / 1000;
    if (onTick) onTick(s);
    if (s >= maxSeconds) stop();
  }, 250);
  rec.start(1000);
  return { done, stop, cancel: () => { cancelled = true; stop(); }, elapsed: () => (performance.now() - t0) / 1000 };
}

async function upload(blob, name) {
  const r = await fetch(`/api/audioin/clips?name=${encodeURIComponent(name.slice(0, 80))}`,
    { method: 'POST', headers: { 'Content-Type': 'application/octet-stream' }, body: blob });
  const j = await r.json().catch(() => ({}));
  if (!r.ok) throw new Error(`${name}: ${j.detail || `HTTP ${r.status}`}`);
  return j;
}

export function audioComposer({ onChange } = {}) {
  loadCss('/static/css/audio-input.css');
  const items = [];   // { name, status: 'uploading'|'ready', clip, local }
  let recording = null;
  const box = h('div.ai-chips', { hidden: true });
  const button = h('button.icon-btn.ai-rec-btn', { type: 'button', title: 'Record a voice message', 'aria-label': 'Record a voice message' }, icon('radio_button_unchecked'));
  const changed = () => { render(); if (onChange) onChange(); };

  function render() {
    box.textContent = '';
    box.hidden = !items.length && !recording;
    if (recording) {
      put(box, h('div.ai-recording', { role: 'status', 'aria-live': 'polite' },
        h('span.ai-dot', { 'aria-hidden': 'true' }), h('span.ai-rec-label', 'Recording'),
        recording.timeEl,
        h('button.icon-btn.small', { type: 'button', title: 'Stop and attach', 'aria-label': 'Stop and attach the recording', onclick: () => recording && recording.r.stop() }, icon('check', 's18')),
        h('button.icon-btn.small', { type: 'button', title: 'Cancel the recording', 'aria-label': 'Cancel the recording', onclick: () => recording && recording.r.cancel() }, icon('close', 's18'))));
    }
    items.forEach((it, i) => put(box, h('div.ai-chip' + (it.status === 'uploading' ? '.pending' : ''), { title: it.clip?.transcript ? `Transcript: ${it.clip.transcript}` : it.name },
      icon(it.status === 'uploading' ? 'schedule' : 'mic', 's18'),
      h('span.ai-name', it.name),
      h('span.ai-size', it.status === 'uploading' ? 'preparing…' : mmss(it.clip.seconds)),
      it.status === 'ready' && it.local ? h('audio.ai-mini', { controls: true, preload: 'metadata', src: it.local, 'aria-label': `Play ${it.name}` }) : null,
      it.status === 'uploading' ? null : h('button.icon-btn.small', { type: 'button', title: `Remove ${it.name}`, 'aria-label': `Remove ${it.name}`, onclick: () => remove(i) }, icon('close', 's16')))));
  }

  function remove(i) {
    const [it] = items.splice(i, 1);
    if (it?.local) URL.revokeObjectURL(it.local);
    if (it?.clip) fetch(`/api/audioin/clips/${encodeURIComponent(it.clip.id)}`, { method: 'DELETE' }).catch(() => {});
    changed();
  }

  async function add(file, name = file?.name || 'audio') {
    if (!file) return;
    const lim = await loadLimits();
    if (items.length >= (lim.per_message || 4)) { toast(`At most ${lim.per_message || 4} audio clips per message.`, { error: true }); return; }
    if (file.size > MAX_MB * 1048576) { toast(`${name} is larger than ${MAX_MB} MB.`, { error: true }); return; }
    const it = { name, status: 'uploading' };
    items.push(it); changed();
    try {
      let blob = file;
      if (!SERVER_EXT.test(name) && !/^audio\/(wav|x-wav|wave|mpeg|mp3|flac|x-flac|mp4|x-m4a|aac|aiff|x-aiff)$/.test(file.type || '')) {
        try { blob = await toWav(file); } catch { throw new Error(`${name}: this browser cannot decode it; use WAV, MP3, FLAC or M4A.`); }
      }
      it.clip = await upload(blob, name);
      it.local = URL.createObjectURL(blob);
      it.status = 'ready';
      if (it.clip.transcript_error && !it.clip.transcript) toast(`${name}: no transcript (${it.clip.transcript_error}). Only models that hear audio can use it.`);
    } catch (e) {
      const i = items.indexOf(it); if (i >= 0) items.splice(i, 1);
      toast(e.message || String(e), { error: true });
    }
    changed();
  }

  async function startRecording() {
    if (recording) return;
    if (!navigator.mediaDevices?.getUserMedia || !window.MediaRecorder) { toast('This browser cannot record audio here.', { error: true }); return; }
    const lim = await loadLimits();
    let stream;
    try { stream = await navigator.mediaDevices.getUserMedia({ audio: true }); } catch (e) { toast(`Microphone: ${e.message || e.name}`, { error: true }); return; }
    const cap = Math.min(lim.recorder_seconds || 180, lim.max_seconds || 300);
    const timeEl = h('span.ai-time', `0:00 / ${mmss(cap)}`);
    const r = recordVoice(stream, { maxSeconds: cap, onTick: (s) => { timeEl.textContent = `${mmss(s)} / ${mmss(cap)}`; } });
    recording = { r, timeEl };
    button.classList.add('recording'); button.replaceChildren(icon('stop')); button.setAttribute('aria-pressed', 'true'); button.title = 'Stop and attach the recording';
    changed();
    let blob = null;
    try { blob = await r.done; } catch (e) { toast(e.message || String(e), { error: true }); }
    recording = null;
    button.classList.remove('recording'); button.replaceChildren(icon('radio_button_unchecked')); button.setAttribute('aria-pressed', 'false'); button.title = 'Record a voice message';
    changed();
    if (!blob || !blob.size) return;
    let wav = null;
    try { wav = await toWav(blob); } catch { wav = null; }
    if (!wav) { toast('The recording could not be converted.', { error: true }); return; }
    const stamp = new Date().toTimeString().slice(0, 5).replace(':', '');
    await add(new File([wav], `voice-message-${stamp}.wav`, { type: 'audio/wav' }));
  }

  button.addEventListener('click', () => (recording ? recording.r.stop() : startRecording()));
  button.setAttribute('aria-pressed', 'false');

  return {
    box, button, add,
    count: () => items.length,
    busy: () => !!recording || items.some((it) => it.status !== 'ready'),
    take: () => {
      const out = items.filter((it) => it.status === 'ready').map((it) => ({ id: it.clip.id, name: it.name, seconds: it.clip.seconds, transcript: it.clip.transcript || null }));
      items.forEach((it) => it.local && URL.revokeObjectURL(it.local));
      items.length = 0; changed();
      return out;
    },
    clear: () => { while (items.length) remove(0); },
  };
}

const VIA = {
  audio: ['check_circle', 'Heard by the model'],
  transcript: ['text_snippet', 'The model read a transcript, not the sound'],
  none: ['warning', 'Not heard: this model cannot take audio and there is no transcript'],
  missing: ['error', 'This audio is no longer stored'],
};

function badge(via) {
  const v = VIA[via];
  return v ? h('span.ai-via.' + via, icon(v[0], 's16'), v[1]) : h('span.ai-via');
}

function transcriptEl(text) {
  if (!text) return null;
  const d = h('details.ai-transcript', h('summary.body-s', 'Transcript'));
  put(d, h('div.body-s', text));
  return d;
}

export function audioPlayers(list) {
  loadCss('/static/css/audio-input.css');
  return h('div.ai-players', (list || []).filter((a) => a && typeof a.id === 'string').map((a) => h('div.ai-player', { 'data-audio-id': a.id },
    h('div.ai-head', icon('mic', 's18'), h('span.ai-name', a.name || 'audio'), a.seconds ? h('span.ai-size', mmss(a.seconds)) : null, badge(a.via)),
    h('audio', { controls: true, preload: 'none', src: `/api/audioin/clips/${encodeURIComponent(a.id)}/audio`, 'aria-label': `Play ${a.name || 'audio'}` }),
    transcriptEl(a.transcript))));
}

export function applyAudioEvent(chat, ev) {
  const byId = new Map((ev.clips || []).map((c) => [c.id, c]));
  const msg = [...(chat?.messages || [])].reverse().find((m) => m.role === 'user' && (m.audio || []).some((a) => byId.has(a.id)));
  if (!msg) return;
  for (const a of msg.audio) {
    const c = byId.get(a.id); if (!c) continue;
    a.via = c.via;
    if (c.transcript) a.transcript = c.transcript;
    document.querySelectorAll(`.ai-player[data-audio-id="${CSS.escape(a.id)}"]`).forEach((node) => {
      const old = node.querySelector('.ai-via'); if (old) old.replaceWith(badge(a.via));
      if (a.transcript && !node.querySelector('.ai-transcript')) put(node, transcriptEl(a.transcript));
    });
  }
}
