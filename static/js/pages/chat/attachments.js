// Files attached to the next message: pictures, video frames, documents and sound.

import { h, icon, put, bytes, shortModel } from '../../core.js';
import { toast } from '../../ui.js';
import { isAudio } from '../../audio-input.js';
import { C, canSee, effectiveModel, els } from './state.js';
import { updateSend } from './input.js';

export function renderAttachments() {
  const box = els.attachments;
  box.textContent = '';
  C.attachments.forEach((src, i) => put(box, h('div.thumb', h('img', { src, alt: '' }),
    h('button', { title: 'Remove', onclick: () => { C.attachments.splice(i, 1); renderAttachments(); updateSend(); } }, icon('close', 's16')))));
  C.files.forEach((f, i) => put(box, h('div.cx-file-chip', { title: f.truncated ? 'Long file: only the beginning is sent' : f.name },
    icon(f.pending ? 'schedule' : f.kind === 'image' || f.kind === 'video' ? 'image' : f.kind === 'archive' ? 'inventory_2' : f.kind === 'sqlite' ? 'database' : f.kind === 'binary' ? 'terminal' : f.kind === 'xls' || f.kind === 'ods' || f.kind === 'numbers' ? 'table_chart' : f.kind === 'doc' || f.kind === 'odt' || f.kind === 'pages' ? 'description' : f.kind === 'pdf' || f.kind === 'docx' ? 'description' : f.kind === 'xlsx' || f.kind === 'csv' ? 'table_chart' : 'article', 's18'),
    h('span.cx-file-name', f.name), h('span.cx-file-size', f.pending ? 'reading…' : `${bytes(f.size)}${f.truncated ? ' · shortened' : ''}`),
    f.pending ? null : h('button.icon-btn.small', { title: `Remove ${f.name}`, onclick: () => { C.files.splice(i, 1); renderAttachments(); updateSend(); } }, icon('close', 's16')))));
}
/** Every kind of file has a way in:
 *  - audio: heard by a model that hears audio, otherwise its transcript (audio-input.js);
 *  - pictures: sent as pictures to a model that can see (formats this page cannot draw, such as Photoshop and camera
 *    RAW, are converted on this Mac first); otherwise the text in them is recognised on this Mac;
 *  - videos: frames taken here (sent as pictures, or the text in them) and the soundtrack (heard or transcribed);
 *  - everything else goes to the server, which reads PDF (scans too), Word, Excel and PowerPoint (old .doc/.xls/.ppt
 *    too), Outlook, OpenDocument, Pages/Numbers/Keynote, EPUB, email, RTF, CSV, SQLite, archives (the files inside),
 *    code and text, and the strings of programs; the pictures inside documents come back as pictures for a model that
 *    sees, or as their text. Only what this Mac cannot open at all is refused, with the reason. */
const IMAGE_EXT = /\.(png|jpe?g|jpe|gif|webp|bmp|tiff?|heic|heif|avif|svg|psd|psb|jp2|j2k|ico|icns|tga|exr|dng|cr2|cr3|crw|nef|nrw|arw|srf|sr2|raf|orf|rw2|pef|srw|erf|3fr|mrw|x3f)$/i;
const DRAWABLE = /\.(png|jpe?g|jpe|gif|webp|bmp|tiff?|heic|heif|avif|svg)$/i;   // what this page draws itself
const VIDEO_EXT = /\.(mp4|m4v|mov|webm|mkv|avi|wmv|flv|mpe?g|3gp|ogv|mts|m2ts)$/i;
const isImage = (file) => (file.type || '').startsWith('image/') || IMAGE_EXT.test(file.name || '');
const isVideo = (file) => (file.type || '').startsWith('video/') || (VIDEO_EXT.test(file.name || '') && !(file.type || '').startsWith('audio/'));
const mmss = (s) => { s = Math.max(0, Math.round(s || 0)); return `${Math.floor(s / 60)}:${String(s % 60).padStart(2, '0')}`; };
export function addFile(file, opts = {}) {
  if (!file) return;
  const name = file.name || 'This file';
  if (!opts.asText && isVideo(file)) { addVideo(file); return; }
  if (isAudio(file)) { els.audioIn.add(file); return; }   // audioin
  const drawable = DRAWABLE.test(file.name || '') || /^image\/(png|jpeg|gif|webp|bmp|svg|avif|heic|heif|tiff)/.test(file.type || '');
  if (isImage(file) && !opts.asText && !opts.viaServer && canSee() && drawable) { addImage(file); return; }
  if (!file.size) { toast(`${name} is empty${file.type === '' ? ' (folders cannot be attached: attach the files inside)' : ''}.`, { error: true }); return; }
  if (file.size > 25 * 1048576) { toast(`${name} is larger than 25 MB. Attach a smaller file or split it.`, { error: true }); return; }
  const picture = isImage(file);
  const vision = canSee() && !opts.asText;
  const entry = { name: file.name || 'file', size: file.size, pending: true, kind: picture ? 'image' : '' };
  C.files.push(entry); C.extracting++; renderAttachments(); updateSend();
  fetch(`/api/attachments/extract?vision=${vision ? 1 : 0}&name=${encodeURIComponent(file.name || 'file')}`, { method: 'POST', headers: { 'Content-Type': 'application/octet-stream' }, body: file })
    .then(async (r) => {
      const j = await r.json().catch(() => ({}));
      if (!r.ok) throw new Error(`${name}: ${j.detail || (r.status === 415 ? 'this file type cannot be read.' : `the file could not be read (HTTP ${r.status}).`)}`);
      const pics = Array.isArray(j.pictures) ? j.pictures.filter((p) => typeof p === 'string' && p.startsWith('data:image/')) : [];
      pics.forEach((p) => C.attachments.push(p));
      Object.assign(entry, { text: j.text || '', chars: j.chars, truncated: !!j.truncated, kind: j.kind, scanned: !!j.scanned, pending: false });
      if (!entry.text.trim()) {
        if (pics.length) { const i = C.files.indexOf(entry); if (i >= 0) C.files.splice(i, 1); return; }   // a picture, now drawable
        throw new Error(`${name}: no text found in this file.`);
      }
      if (picture && !vision && !opts.asText) toast(`${shortModel(effectiveModel())} cannot see pictures, so the text in ${name} was read instead.`);
      else if (pics.length && !picture) toast(`${pics.length} picture${pics.length === 1 ? '' : 's'} from ${name} ${pics.length === 1 ? 'is' : 'are'} attached too.`);
    })
    .catch((e) => { const i = C.files.indexOf(entry); if (i >= 0) C.files.splice(i, 1); toast(e.message || String(e), { error: true }); })
    .finally(() => { C.extracting--; renderAttachments(); updateSend(); });
}
/** A picture bundle for the server (ocr_vision.hpp): magic, then little-endian u32-prefixed names and bytes. */
function pictureBundle(items) {
  const enc = new TextEncoder();
  const parts = [enc.encode('ASTRALA-PICTURES-1\n')];
  const u32 = (n) => { const b = new Uint8Array(4); new DataView(b.buffer).setUint32(0, n, true); return b; };
  for (const [name, bytes] of items) { const nb = enc.encode(name); parts.push(u32(nb.length), nb, u32(bytes.length), bytes); }
  return new Blob(parts, { type: 'application/octet-stream' });
}
const dataUrlBytes = (url) => { const bin = atob(url.slice(url.indexOf(',') + 1)); const out = new Uint8Array(bin.length); for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i); return out; };
/** A video: up to 8 frames spread over it (pictures for a model that sees, otherwise the text in them) and its
 *  soundtrack (heard or transcribed by audio-input.js). Read here, so a video of any size works without uploading it. */
async function addVideo(file) {
  const name = file.name || 'video';
  const entry = { name, size: file.size, pending: true, kind: 'video' };
  C.files.push(entry); C.extracting++; renderAttachments(); updateSend();
  const url = URL.createObjectURL(file);
  try {
    const v = document.createElement('video');
    v.muted = true; v.playsInline = true; v.preload = 'auto'; v.src = url;
    await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error(`${name}: the video took too long to open.`)), 20000);
      v.onloadeddata = () => { clearTimeout(timer); resolve(); };
      v.onerror = () => { clearTimeout(timer); reject(new Error(`${name}: this video could not be played here, so its frames and sound could not be taken. Convert it to MP4 (H.264) and attach it again.`)); };
    });
    const d = Number.isFinite(v.duration) ? v.duration : 0;
    const n = Math.max(1, Math.min(8, Math.ceil(d / 10)));
    const frames = [];
    for (let i = 0; i < n; i++) {
      const t = d ? Math.min((i + 0.5) * d / n, Math.max(0, d - 0.05)) : 0;
      if (t > 0 || i > 0) {
        await new Promise((resolve) => {
          const done = () => { v.removeEventListener('seeked', done); clearTimeout(timer); resolve(); };
          const timer = setTimeout(done, 5000);
          v.addEventListener('seeked', done);
          v.currentTime = t;
        });
      }
      const w0 = v.videoWidth, h0 = v.videoHeight;
      if (!w0 || !h0) break;
      const s = Math.min(1, 1568 / Math.max(w0, h0));
      const c = h('canvas', { width: Math.max(1, Math.round(w0 * s)), height: Math.max(1, Math.round(h0 * s)) });
      c.getContext('2d').drawImage(v, 0, 0, c.width, c.height);
      frames.push({ t, url: c.toDataURL('image/jpeg', 0.85) });
    }
    const sound = v.audioTracks ? v.audioTracks.length > 0 : true;
    const head = `Video ${name}: ${mmss(d)} long${v.videoWidth ? `, ${v.videoWidth}×${v.videoHeight}` : ''}${sound ? '' : ', no sound'}.`;
    if (!frames.length && !sound) throw new Error(`${name}: no picture or sound could be taken from this video.`);
    if (canSee()) {
      frames.forEach((f) => C.attachments.push(f.url));
      entry.text = frames.length ? `${head} ${frames.length} frame${frames.length === 1 ? ' from it is' : 's from it are'} attached as images (at ${frames.map((f) => mmss(f.t)).join(', ')}).` : head;
    } else if (frames.length) {
      const r = await fetch('/api/attachments/pictures', { method: 'POST', headers: { 'Content-Type': 'application/octet-stream' }, body: pictureBundle(frames.map((f) => [mmss(f.t), dataUrlBytes(f.url)])) });
      const j = await r.json().catch(() => ({}));
      if (!r.ok) throw new Error(`${name}: ${j.detail || `the frames could not be read (HTTP ${r.status}).`}`);
      const seen = (j.items || []).filter((it) => (it.text || '').trim()).map((it) => `[at ${it.name}]\n${it.text.trim()}`);
      entry.text = `${head}\n${seen.length ? `Text seen in its frames:\n\n${seen.join('\n\n')}` : `No text was seen in its frames (${shortModel(effectiveModel())} cannot see pictures; pick a model with vision to look at them).`}`;
    } else entry.text = head;
    Object.assign(entry, { chars: entry.text.length, truncated: false, pending: false });
    if (sound) els.audioIn.add(file, `${name} (sound)`);
  } catch (e) {
    const i = C.files.indexOf(entry); if (i >= 0) C.files.splice(i, 1);
    toast(e.message || String(e), { error: true });
  } finally {
    URL.revokeObjectURL(url);
    C.extracting--; renderAttachments(); updateSend();
  }
}
function addImage(file) {
  if (!file) return;
  const reader = new FileReader();
  const fallback = () => addFile(file, { viaServer: true });   // a format this page cannot draw: drawn on this Mac instead
  reader.onerror = fallback;
  reader.onload = () => {
    const img = new Image();
    img.onerror = () => { fallback(); };
    img.onload = () => {
      const max = 1568;
      const w0 = img.naturalWidth || img.width || 1024, h0 = img.naturalHeight || img.height || 1024;   // an SVG may have no size
      const scale = Math.min(1, max / Math.max(w0, h0));
      if (scale === 1 && file.size < 1_500_000 && /png|jpeg|webp/.test(file.type)) C.attachments.push(reader.result);
      else {
        const c = h('canvas', { width: Math.max(1, Math.round(w0 * scale)), height: Math.max(1, Math.round(h0 * scale)) });
        const g = c.getContext('2d');
        g.fillStyle = '#fff'; g.fillRect(0, 0, c.width, c.height);   // JPEG has no transparency: white, not black
        g.drawImage(img, 0, 0, c.width, c.height);
        C.attachments.push(c.toDataURL('image/jpeg', 0.9));
      }
      renderAttachments(); updateSend();
    };
    img.src = reader.result;
  };
  reader.readAsDataURL(file);
}
