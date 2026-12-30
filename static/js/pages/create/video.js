// Create page tab "Video": short clips from a description (text to video) or from a first frame (image to video)
// with the local engine (stable-diffusion.cpp, Wan and LTX models). Progress with step, percent, elapsed and estimate;
// cancel; the account's own video gallery. Clips are WebM (VP8), played by the browser's own <video>.

import { h, icon, api, put, ago, bytes, loadCss } from '../../core.js';
import { isAdvanced } from '../../mode.js';
import { toast, toastError, dialog, select, field, emptyState } from '../../ui.js';
import { jobRunner, jobCard, phaseLabel, isActive, isFresh } from './jobs.js';
import { pagedGallery, download } from './gallery.js';
import { setupCard, startSetup, withFiles } from './setup.js';
import { readForm, writeForm, keptModel, numberInput, seedInput, promptBox, goButton, moreOptions, isOpen, avoiding, shapePicker, fillSizes, lengthPicker } from './form.js';

const BASE = '/api/videogen';
let root = null; let st = null; let els = {};
let first = null;   // { data: base64 data URL, name } or { id, url } of a gallery image

const card = jobCard(() => jobs.cancel());
const gallery = pagedGallery({ url: `${BASE}/videos`, items: 'videos', size: 12, grid: 'vid-grid', noun: 'videos', what: 'video', heading: 'Your videos', tile,
  empty: () => emptyState('layers', 'No videos yet', 'Clips you generate appear here. They follow the data retention setting.') });
const jobs = jobRunner({ base: BASE, every: 1000, draw: drawJob, onDone: () => gallery.newest(), failText: 'Video generation failed' });

async function available() { try { st = await api(`${BASE}/status`); return true; } catch { return false; } }

async function mount(el) {
  root = el;
  loadCss('/static/css/create-video.css');
  const before = st?.default;
  try { st = await api(`${BASE}/status`); } catch (e) { if (el === root) el.replaceChildren(emptyState('layers', 'Video is unavailable', String(e.message || e))); return; }
  if (el !== root) return;
  await Promise.all([gallery.load(), jobs.show()]);
  if (el === root) render(before);
}
function hide() { root = null; jobs.hide(); }

const model = () => (st?.models || []).find((m) => m.id === els.model?.value) || null;

const SHARED = ['prompt', 'negative', 'seed'];                           // kept when the model changes
const OF_MODEL = ['size', 'frames', 'fps', 'steps', 'cfg'];
/** Draw the tab. What is typed is kept; `before` is the server's default model at the last drawing. */
function render(before = st?.default) {
  if (!root || !st) return;
  root.textContent = '';
  const ready = (st.models || []).filter((m) => m.ready);
  if (!ready.length || !st.engine?.installed) { put(root, setup()); return; }
  const kept = readForm(els, ['model', ...SHARED, ...OF_MODEL]); const wasOpen = isOpen(els.options);
  els = {
    prompt: promptBox({ maxlength: st.limits.max_prompt, placeholder: 'Describe the clip: subject, motion, camera, setting, light…' }, submit),
    negative: h('input', { type: 'text', maxlength: st.limits.max_prompt, placeholder: 'Optional: what to avoid (a sensible default is used)', 'aria-label': 'Negative prompt' }),
    model: select(ready.map((m) => ({ value: m.id, label: m.label })), keptModel(kept.model, ready, before, st.default || ready[0].id), applyDefaults, 'input.dense'),
    size: select([], '', null, 'input.dense'),
    frames: numberInput('Frames', { min: 5, max: st.limits.max_frames, step: 4 }),
    fps: numberInput('Frames per second', { min: 4, max: 30 }),
    steps: numberInput('Steps', { min: 1, max: st.limits.max_steps }),
    cfg: numberInput('Guidance', { min: 0, max: 20, step: 0.5 }),
    seed: seedInput(),
    seconds: h('span.body-s.muted'), first: h('div.vid-first'), go: goButton(submit),
    file: h('input', { type: 'file', accept: 'image/png,image/jpeg,image/webp', hidden: true, onchange: pickFile }),
  };
  els.shape = shapePicker(els.size, sync);
  els.length = lengthPicker((frames) => { els.frames.value = frames; sync(); });
  const simple = !isAdvanced(); const modelField = field('Model', els.model); const several = ready.length > 1;
  els.options = moreOptions(wasOpen,
    h('div.create-controls', simple && several ? null : modelField, field(simple ? 'Exact size' : 'Size', els.size), field('Frames', els.frames), field('FPS', els.fps),
      field('Steps', els.steps), field('Guidance', els.cfg), field('Seed', els.seed)),
    field('Negative prompt', els.negative));
  const form = h('div.card.outlined.create-form', { oninput: sync, onchange: sync },
    els.prompt, els.first,
    simple ? h('div.create-main', several ? modelField : null, els.shape.el, field('Length', els.length.el)) : null,
    els.options.el,
    h('div.row.gap8.create-actions', els.seconds, h('span.grow'), els.file, els.go));
  applyDefaults();
  writeForm(els, Object.fromEntries(Object.entries(kept).filter(([k]) => SHARED.includes(k) || (OF_MODEL.includes(k) && kept.model === els.model.value))));
  sync(); jobs.draw(); gallery.draw();
  put(root, h('div.create-video', form, card.el, gallery.nodes));
}

/** The server's defaults for the selected model. */
function applyDefaults() {
  const m = model(); if (!m) return;
  const d = m.defaults || {}; const size = `${d.width}x${d.height}`;
  fillSizes(els.size, m.sizes || []);
  els.size.value = size;
  els.shape.setSizes(m.sizes || [], size);
  els.frames.value = d.frames; els.fps.value = d.fps; els.steps.value = d.steps; els.cfg.value = d.cfg;
  if (!m.i2v) first = null;
  renderFirst(); sync();
}

const inSeconds = (frames, fps) => { const s = frames / fps; return `${s < 10 && Math.abs(s - Math.round(s)) >= 0.15 ? s.toFixed(1) : Math.round(s)} s`; };

/** Bring what depends on the controls up to date: shape, length and the summary of changes. */
function sync() {
  const m = model(); if (!m) return;
  const d = m.defaults || {}; const step = m.frame_step || 4;
  const frames = Number(els.frames.value) || 0; const fps = Number(els.fps.value) || 1;
  els.shape.sync();
  // whole seconds, as the frame counts the model can make (a multiple of its step, plus one)
  const choices = [1, 2, 3, 4, 5, 6, 8].map((s) => 1 + step * Math.max(1, Math.round((s * fps - 1) / step))).filter((n) => n <= st.limits.max_frames);
  els.length.sync([...new Set(choices)], frames, (n) => inSeconds(n, fps));
  els.seconds.textContent = !frames ? '' : isAdvanced() ? `≈ ${(frames / fps).toFixed(1)} s clip · ⌘/Ctrl + Enter generates`
    : frames > d.frames ? 'Longer clips need more memory and time.' : '';
  els.options.changed([els.shape.other(), fps !== d.fps && `${els.fps.value} frames per second`,
    Number(els.steps.value) !== d.steps && `${els.steps.value} steps`, Number(els.cfg.value) !== d.cfg && `Guidance ${els.cfg.value}`,
    Number(els.seed.value) !== -1 && `Seed ${els.seed.value}`, avoiding(els.negative.value)]);
}

function renderFirst() {
  const box = els.first; if (!box) return;
  box.textContent = '';
  const m = model();
  if (!m?.i2v) { put(box, h('p.body-s.muted', `${m?.label || 'This model'} makes video from text only. Wan 2.2 TI2V 5B and LTX-2.5 can also start from an image.`)); return; }
  if (first) {
    put(box, h('div.chip-row', h('img', { src: first.url || first.data, alt: '', width: 48, height: 48 }),
      h('span.body-s', 'First frame: the clip starts from this image'),
      h('button.icon-btn', { title: 'Remove the first frame', 'aria-label': 'Remove the first frame', onclick: () => { first = null; renderFirst(); box.querySelector('button')?.focus(); } }, icon('close', 's20'))));
    return;
  }
  put(box, h('div.row.gap8.wrap',
    h('button.btn.tonal', { onclick: () => els.file.click() }, icon('upload'), 'Start from an image…'),
    h('button.btn.text', { onclick: pickFromGallery }, icon('image'), 'From my images')));
}

function pickFile() {
  const f = els.file.files && els.file.files[0]; els.file.value = '';
  if (!f) return;
  if (f.size > st.limits.max_upload) { toast('The image is too large (20 MB at most).', { error: true }); return; }
  const r = new FileReader();
  r.onload = () => { first = { data: r.result, name: f.name }; renderFirst(); };
  r.readAsDataURL(f);
}

async function pickFromGallery() {
  let imgs;
  try { imgs = (await api('/api/imagegen/images?offset=0&limit=24')).images || []; } catch (e) { toastError(e); return; }
  if (!imgs.length) { toast('No images yet: make one on the Image tab.'); return; }
  const grid = h('div.vid-pick');
  const d = dialog({ title: 'Choose the first frame', iconName: 'image', body: grid, actions: [{ label: 'Close', run: (x) => x.close() }] });
  for (const img of imgs) {
    put(grid, h('button.vid-pick-item', { title: img.prompt || '', onclick: () => { first = { id: img.id, url: img.url }; d.close(); renderFirst(); } },
      h('img', { src: img.url, alt: img.prompt || 'Image', loading: 'lazy' })));
  }
}

async function submit() {
  const prompt = els.prompt.value.trim();
  if (!prompt) { els.prompt.focus(); return; }
  const [w, hh] = els.size.value.split('x').map(Number);
  const body = { prompt, model: els.model.value, width: w, height: hh, frames: Number(els.frames.value), fps: Number(els.fps.value),
    steps: Number(els.steps.value), cfg_scale: Number(els.cfg.value), seed: Number(els.seed.value) };
  if (els.negative.value.trim()) body.negative_prompt = els.negative.value.trim();
  if (first?.id) body.source_image = first.id; else if (first?.data) body.image_b64 = first.data;
  const button = els.go;
  button.disabled = true;
  try { await jobs.submit(body); } catch (e) { toastError(e); } finally { button.disabled = false; }
}

function dur(s) { s = Math.round(s || 0); return s >= 60 ? `${Math.floor(s / 60)} min ${s % 60} s` : `${s} s`; }

function drawJob(job) {
  if (!job || (['done', 'cancelled'].includes(job.status) && !isFresh(job))) { card.update(null); return; }
  const running = job.status === 'running';
  const phase = running ? phaseLabel(job.phase, { decoding: 'Decoding frames' })
    : job.status === 'queued' ? (job.phase === 'waiting' ? phaseLabel('waiting') : `Waiting in line (position ${job.position || 1})`)
      : job.status === 'done' ? `Done in ${dur(job.elapsed)}` : job.status === 'error' ? 'Failed' : 'Cancelled';
  card.update({ phase, label: running ? `${phase}${job.phase === 'sampling' && job.steps ? ` — step ${job.step} of ${job.steps}` : ''} · ${job.percent}%` : phase,
    prompt: job.prompt, fraction: running ? (job.percent || 0) / 100 : job.status === 'done' ? 1 : job.status === 'queued' ? null : 0, active: isActive(job),
    meta: [running && job.elapsed != null && `elapsed ${dur(job.elapsed)}`, running && job.eta != null && `about ${dur(job.eta)} left`,
      `${job.width} × ${job.height}`, `${job.frames} frames at ${job.fps} fps`, job.i2v && 'from an image'].filter(Boolean).join(' · ') });
}

// ---------------------------------------------------------------- gallery
function tile(v) {
  const name = v.prompt || 'Generated video';
  return h('figure.vid-tile',
    h('button.vid-thumb', { title: name, 'aria-label': `Play: ${name}, ${v.duration ?? '?'} s${v.audio ? ', with sound' : ''}`, onclick: () => openVideo(v) },
      v.poster ? h('img', { src: v.poster, alt: name, loading: 'lazy' }) : icon('layers'),
      h('span.vid-badge', `${v.duration ?? '?'} s${v.audio ? ' · sound' : ''}`)),
    h('figcaption.body-s.ellipsis', { 'aria-hidden': 'true' }, v.prompt));
}

function openVideo(v) {
  const m = (st?.models || []).find((x) => x.id === v.model);
  const meta = [`${v.width} × ${v.height}`, `${v.frames} frames at ${v.fps} fps`, v.audio && 'with sound (press play to hear it)', v.steps && `${v.steps} steps`, v.seed != null && `seed ${v.seed}`,
    v.seconds && `made in ${dur(v.seconds)}`, v.bytes && bytes(v.bytes), ago(v.created)].filter(Boolean).join(' · ');
  // A clip with sound keeps it as a separate WAV (the engine cannot put sound in a WebM without FFmpeg): the <audio>
  // follows the <video>'s play, pause, seek and loop.
  const vid = h('video', { src: v.url, poster: v.poster || undefined, controls: true, autoplay: !v.audio_url, loop: true, muted: true, playsInline: true, 'aria-label': v.prompt || 'Generated video' });
  if (v.audio_url) {
    const snd = h('audio', { src: v.audio_url, preload: 'auto' });
    const sync = () => { if (Math.abs(snd.currentTime - vid.currentTime) > 0.15) snd.currentTime = vid.currentTime; };
    vid.addEventListener('play', () => { sync(); snd.play().catch(() => {}); });
    vid.addEventListener('pause', () => snd.pause());
    vid.addEventListener('seeked', sync);
    vid.addEventListener('timeupdate', sync);
    vid.addEventListener('volumechange', () => { snd.volume = vid.volume; });
    vid.append(snd);
  }
  dialog({ title: 'Video', iconName: 'layers', size: 'large', className: 'create-dialog', onClose: () => vid.pause(), body: h('div.vid-view',
    vid,
    h('p.body-m', v.prompt), h('p.body-s.muted', meta), m ? h('p.body-s.muted', m.label) : null),
  actions: [
    { label: 'Delete', icon: 'delete', danger: true, run: (d) => gallery.remove(v, () => d.close()) },
    'spacer',
    { label: 'Download', icon: 'download', run: () => download(v.url, `astrala-${v.id}.webm`) },
    { label: 'Reuse prompt', icon: 'history', kind: 'tonal', run: (d) => { d.close(); if (els.prompt) { els.prompt.value = v.prompt || ''; if (v.seed != null) els.seed.value = v.seed; sync(); els.prompt.focus(); } } },
  ] });
}

// ---------------------------------------------------------------- setting up
function setup() {
  const families = (st.families || []).map((f) => withFiles({ ...f, size: f.download_gb * 1e9, sub: f.i2v ? 'Text or image to video' : 'Text to video' }, st.bundle));
  return setupCard({ iconName: 'layers', title: 'No video model is ready',
    text: st.can_setup ? 'Short clips are made on this computer. Download a model once to start; the text encoder is shared between models.' : 'Ask an administrator to set up local video generation.',
    engine: st.engine?.installed ? null : h('div.row.gap8.create-engine', icon('warning', 's16'), h('span.grow.body-s', 'The engine (stable-diffusion.cpp) is not installed: install it from the Image tab first.')),
    found: (st.models || []).filter((m) => !m.ready), families: st.can_setup ? families : [],
    start: st.can_setup ? (f) => startSetup(`${BASE}/setup`, { family: f.id }) : null });
}

export default { id: 'video', label: 'Video', icon: 'layers', order: 20, available, mount, hide, redraw: () => render() };
