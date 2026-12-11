// Voice and images for the chat page: microphone dictation, read-aloud, image generation.
// Backend: astrala/features/media.py (/api/media/status, /v1/audio/transcriptions, /v1/audio/speech, /v1/images/generations).
//
//   mediaStatus(force)            cached GET /api/media/status
//   micButton({ onText, onError }) icon button; click starts/stops recording, then transcribes and calls onText(text)
//   speak(text, { button })       read aloud; calling it again while playing stops; toggles the button's icon
//   generateImage(prompt, opts)   -> { url, prompt, model }

import { h, icon, api, loadCss } from './core.js';
import { toastError } from './ui.js';

let statusCache = null; let statusAt = 0;

export async function mediaStatus(force = false) {
  if (!force && statusCache && Date.now() - statusAt < 30000) return statusCache;
  statusCache = await api('/api/media/status');
  statusAt = Date.now();
  return statusCache;
}

async function failText(r) {
  try { const j = await r.json(); return j.detail || j.error?.message || `HTTP ${r.status}`; } catch { return `HTTP ${r.status}`; }
}

// ------------------------------------------------------------------ microphone

/** Decode whatever MediaRecorder produced (webm/opus, mp4/aac) and re-encode as 16 kHz mono WAV, which the
 *  server decodes without ffmpeg. */
async function toWav(blob) {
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

export async function transcribe(blob, filename = 'speech.wav') {
  const fd = new FormData();
  fd.append('file', blob, filename);
  fd.append('model', 'default');
  fd.append('response_format', 'json');
  const r = await fetch('/v1/audio/transcriptions', { method: 'POST', body: fd });
  if (!r.ok) throw new Error(await failText(r));
  return (await r.json()).text || '';
}

export function micButton({ onText, onError } = {}) {
  loadCss('/static/css/media.css');
  let rec = null; let chunks = []; let stream = null; let busy = false;
  const btn = h('button.icon-btn.media-mic', { type: 'button', title: 'Dictate (speech to text)', 'aria-label': 'Dictate', 'aria-pressed': 'false' }, icon('mic'));
  const setState = (state) => {
    btn.classList.toggle('recording', state === 'recording');
    btn.classList.toggle('busy', state === 'busy');
    btn.setAttribute('aria-pressed', state === 'recording' ? 'true' : 'false');
    btn.title = state === 'recording' ? 'Stop and transcribe' : state === 'busy' ? 'Transcribing…' : 'Dictate (speech to text)';
    btn.replaceChildren(icon(state === 'recording' ? 'stop_circle' : state === 'busy' ? 'hourglass_top' : 'mic'));
  };
  const fail = (e) => { setState('idle'); (onError || console.error)(e instanceof Error ? e : new Error(String(e))); };
  btn.addEventListener('click', async () => {
    if (busy) return;
    if (rec && rec.state === 'recording') { rec.stop(); return; }
    try {
      const st = await mediaStatus();
      if (!st.stt || !st.stt.available) throw new Error('No speech-to-text model is set up (Settings → Voice & images).');
      if (!navigator.mediaDevices?.getUserMedia || !window.MediaRecorder) throw new Error('This browser cannot record audio here.');
      stream = await navigator.mediaDevices.getUserMedia({ audio: true });
      chunks = [];
      rec = new MediaRecorder(stream);
      rec.ondataavailable = (e) => { if (e.data && e.data.size) chunks.push(e.data); };
      rec.onstop = async () => {
        stream.getTracks().forEach((t) => t.stop());
        busy = true; setState('busy');
        try {
          const raw = new Blob(chunks, { type: rec.mimeType || 'audio/webm' });
          let wav = null;
          try { wav = await toWav(raw); } catch { wav = null; }
          const text = (await transcribe(wav || raw, wav ? 'speech.wav' : 'speech.' + ((rec.mimeType || '').includes('mp4') ? 'm4a' : 'webm'))).trim();
          setState('idle');
          if (text && onText) onText(text);
        } catch (e) { fail(e); } finally { busy = false; }
      };
      rec.start();
      setState('recording');
    } catch (e) { if (stream) stream.getTracks().forEach((t) => t.stop()); fail(e); }
  });
  return btn;
}

// ------------------------------------------------------------------ read aloud

/** Markdown -> plain speakable text: no code blocks, links keep their label, no emphasis marks or tables. */
export function speakable(md) {
  return String(md || '')
    .replace(/```[\s\S]*?(```|$)/g, ' ')
    .replace(/<think>[\s\S]*?(<\/think>|$)/g, ' ')
    .replace(/`([^`]*)`/g, '$1')
    .replace(/!\[[^\]]*\]\([^)]*\)/g, ' ')
    .replace(/\[([^\]]+)\]\([^)]*\)/g, '$1')
    .replace(/^\s{0,3}#{1,6}\s+/gm, '')
    .replace(/^\s*[-*+]\s+/gm, '')
    .replace(/^\s*\d+\.\s+/gm, '')
    .replace(/^\s*>\s?/gm, '')
    .replace(/^\s*\|?[\s:-]+\|[\s|:-]*$/gm, ' ')
    .replace(/\|/g, ', ')
    .replace(/(\*\*|__|\*|_|~~)(?=\S)([\s\S]*?\S)\1/g, '$2')
    .replace(/https?:\/\/\S+/g, 'link')
    .replace(/[ \t]+/g, ' ')
    .replace(/ ?\n ?/g, '\n')
    .replace(/\n{2,}/g, '\n')
    .trim();
}

/** Sentence chunks: small first chunk so playback starts quickly, then larger ones. */
export function chunks(text) {
  const parts = text.split(/(?<=[.!?;:])\s+|\n+/).map((s) => s.trim()).filter(Boolean);
  const out = []; let cur = '';
  for (const p of parts) {
    const limit = out.length === 0 ? 160 : 500;
    if (cur && (cur + ' ' + p).length > limit) { out.push(cur); cur = p; } else cur = cur ? cur + ' ' + p : p;
  }
  if (cur) out.push(cur);
  return out;
}

let playing = null; // { stop(), button }

function setSpeakIcon(button, on) {
  if (!button) return;
  button.replaceChildren(icon(on ? 'stop_circle' : 'play_arrow'));
  button.title = on ? 'Stop reading' : 'Read aloud';
  button.setAttribute('aria-pressed', on ? 'true' : 'false');
  button.classList.toggle('speaking', on);
}

export function speak(text, { button } = {}) {
  loadCss('/static/css/media.css');
  const wasSame = playing && playing.button === button;
  if (playing) { playing.stop(); if (wasSame || !button) return Promise.resolve(); }
  const parts = chunks(speakable(text));
  if (!parts.length) return Promise.resolve();
  const ctl = new AbortController();
  let audio = null; let stopped = false; const urls = [];
  const fetchPart = (s) => fetch('/v1/audio/speech', { method: 'POST', headers: { 'Content-Type': 'application/json' }, signal: ctl.signal,
    body: JSON.stringify({ model: 'default', input: s, response_format: 'wav' }) })
    .then(async (r) => { if (!r.ok) throw new Error(await failText(r)); const u = URL.createObjectURL(await r.blob()); urls.push(u); return u; });
  const me = {
    button,
    stop() {
      stopped = true; ctl.abort();
      if (audio) { audio.pause(); audio.src = ''; }
      urls.forEach((u) => URL.revokeObjectURL(u));
      setSpeakIcon(button, false);
      if (playing === me) playing = null;
    },
  };
  playing = me;
  setSpeakIcon(button, true);
  return (async () => {
    try {
      let next = fetchPart(parts[0]);
      for (let i = 0; i < parts.length && !stopped; i++) {
        const url = await next;
        next = i + 1 < parts.length ? fetchPart(parts[i + 1]) : null;   // synthesise the next chunk while this one plays
        if (next) next.catch(() => {});
        if (stopped) break;
        audio = new Audio(url);
        await new Promise((res, rej) => { audio.onended = res; audio.onerror = () => rej(new Error('Could not play the audio.')); audio.play().catch(rej); });
      }
    } catch (e) {
      if (!stopped && e.name !== 'AbortError') { me.stop(); toastError(e); }
    }
    if (!stopped) me.stop();
  })();
}

// ------------------------------------------------------------------ images

export async function generateImage(prompt, opts = {}) {
  const st = await mediaStatus();
  const body = { prompt, n: 1, response_format: 'url' };
  if (opts.size) body.size = opts.size;
  if (opts.model) body.model = opts.model;
  const r = await fetch('/v1/images/generations', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body), signal: opts.signal });
  if (!r.ok) throw new Error(await failText(r));
  const j = await r.json();
  const abs = j.data?.[0]?.url || '';
  const url = abs.includes('/api/media/files/') ? abs.slice(abs.indexOf('/api/media/files/')) : abs;
  return { url, prompt, model: opts.model || st.image?.model || null };
}
