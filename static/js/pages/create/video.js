// Create page tab "Video": short clips from a description (text to video) or from a first frame (image to video)
// with the local engine (stable-diffusion.cpp, Wan models). Progress with step, percent, elapsed and estimate;
// cancel; the account's own paginated video gallery. Clips are WebM (VP8), played by the browser's own <video>.

import { h, icon, api, put, ago, bytes, loadCss } from '../../core.js';
import { toast, toastError, confirmDialog, dialog, select, field, progress, emptyState } from '../../ui.js';

const PAGE = 12;
let st = null; let els = {}; let job = null; let poll = null; let offset = 0; let gallery = { videos: [], total: 0 };
let first = null;   // { data: base64 data URL, name } or { id, url } of a gallery image

async function status() { st = await api('/api/videogen/status'); return st; }

async function mount(el) {
  loadCss('/static/css/create-video.css');
  els = { root: el };
  try { await status(); } catch (e) { put(el, emptyState('layers', 'Video is unavailable', String(e.message || e))); return; }
  await loadGallery();
  const mine = await api('/api/videogen/jobs').catch(() => ({ jobs: [] }));
  job = (mine.jobs || []).find((j) => j.status === 'queued' || j.status === 'running') || null;
  render();
  if (job) startPoll();
}

function hide() { stopPoll(); }

function model() { return (st?.models || []).find((m) => m.id === els.model?.value) || null; }

function render() {
  const el = els.root; el.textContent = '';
  const ready = (st.models || []).filter((m) => m.ready);
  if (!ready.length || !st.engine?.installed) { put(el, setupCard()); return; }
  els.prompt = h('textarea.create-prompt', { rows: 3, maxlength: st.limits.max_prompt, 'aria-label': 'Prompt',
    placeholder: 'Describe the clip: subject, motion, camera, setting, light…',
    onkeydown: (e) => { if (e.key === 'Enter' && (e.metaKey || e.ctrlKey)) submit(); } });
  els.negative = h('input', { type: 'text', maxlength: st.limits.max_prompt, placeholder: 'Optional: what to avoid (a sensible default is used)', 'aria-label': 'Negative prompt' });
  els.model = select(ready.map((m) => ({ value: m.id, label: m.label })), st.default || ready[0].id, applyDefaults, 'input.dense');
  els.size = select([], '', null, 'input.dense');
  els.frames = h('input.dense', { type: 'number', min: 5, max: st.limits.max_frames, step: 4, 'aria-label': 'Frames' });
  els.fps = h('input.dense', { type: 'number', min: 4, max: 30, 'aria-label': 'Frames per second' });
  els.steps = h('input.dense', { type: 'number', min: 1, max: st.limits.max_steps, 'aria-label': 'Steps' });
  els.cfg = h('input.dense', { type: 'number', min: 0, max: 20, step: 0.5, 'aria-label': 'Guidance' });
  els.seed = h('input.dense', { type: 'number', min: -1, max: 2147483647, value: -1, 'aria-label': 'Seed (-1 = random)' });
  els.length = h('span.body-s.muted');
  els.frames.oninput = els.fps.oninput = showLength;
  els.file = h('input', { type: 'file', accept: 'image/png,image/jpeg,image/webp', hidden: true, onchange: pickFile });
  els.first = h('div.vid-first');
  els.go = h('button.btn.filled', { onclick: submit }, icon('auto_awesome'), 'Generate');
  els.progress = h('div.create-progress');
  els.grid = h('div.vid-grid');
  els.more = h('div.create-more');
  els.count = h('span.body-s.muted');
  const form = h('div.card.outlined.create-form',
    els.prompt, els.first,
    h('div.create-controls',
      field('Model', els.model), field('Size', els.size), field('Frames', els.frames), field('FPS', els.fps),
      field('Steps', els.steps), field('Guidance', els.cfg), field('Seed', els.seed)),
    field('Negative prompt', els.negative),
    h('div.row.gap8.create-actions', els.length, h('span.grow'), els.file, els.go));
  applyDefaults();
  put(el, h('div.create-video', form, els.progress, h('h2.title-m.create-gal-head', 'Your videos ', els.count), els.grid, els.more));
  renderFirst(); renderProgress(); renderGallery();
}

function applyDefaults() {
  const m = model(); if (!m) return;
  const d = m.defaults || {};
  els.size.textContent = '';
  for (const s of m.sizes || []) put(els.size, h('option', { value: s }, s.replace('x', ' × ')));
  els.size.value = `${d.width}x${d.height}`;
  els.frames.value = d.frames; els.fps.value = d.fps; els.steps.value = d.steps; els.cfg.value = d.cfg;
  if (!m.i2v) first = null;
  renderFirst(); showLength();
}

function showLength() {
  const f = Number(els.frames.value) || 0; const fps = Number(els.fps.value) || 1;
  els.length.textContent = f ? `≈ ${(f / fps).toFixed(1)} s clip · ⌘/Ctrl + Enter generates` : '';
}

function renderFirst() {
  const box = els.first; if (!box) return;
  box.textContent = '';
  const m = model();
  if (!m?.i2v) { put(box, h('p.body-s.muted', `${m?.label || 'This model'} makes video from text only. Wan 2.2 TI2V 5B and LTX-2.5 can also start from an image.`)); return; }
  if (first) {
    put(box, h('div.chip-row', h('img', { src: first.url || first.data, alt: '', width: 48, height: 48 }),
      h('span.body-s', 'First frame: the clip starts from this image'),
      h('button.icon-btn', { title: 'Remove the first frame', 'aria-label': 'Remove the first frame', onclick: () => { first = null; renderFirst(); } }, icon('close', 's20'))));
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
  const d = dialog({ title: 'Choose the first frame', iconName: 'image', body: grid, actions: [{ label: 'Close', run: (d) => d.close() }] });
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
  els.go.disabled = true;
  try { job = await api('/api/videogen/jobs', 'POST', body); startPoll(); renderProgress(); }
  catch (e) { toastError(e); }
  finally { els.go.disabled = false; }
}

function startPoll() {
  stopPoll();
  poll = setInterval(async () => {
    if (!job) return stopPoll();
    try { job = await api(`/api/videogen/jobs/${job.id}`); } catch (e) { stopPoll(); return; }
    renderProgress();
    if (['done', 'error', 'cancelled'].includes(job.status)) {
      stopPoll();
      if (job.status === 'error') toast(job.error || 'Video generation failed', { error: true });
      if (job.status === 'done') { offset = 0; await loadGallery(); renderGallery(); }
    }
  }, 1000);
}
function stopPoll() { if (poll) clearInterval(poll); poll = null; }

const PHASES = { queued: 'Waiting', waiting: 'Waiting for another generation to finish', loading: 'Loading the model', encoding: 'Reading the prompt',
  sampling: 'Generating', decoding: 'Decoding frames', saving: 'Saving' };
function dur(s) { s = Math.round(s || 0); return s >= 60 ? `${Math.floor(s / 60)} min ${s % 60} s` : `${s} s`; }

function renderProgress() {
  const box = els.progress; if (!box) return;
  box.textContent = '';
  if (!job || (['done', 'cancelled'].includes(job.status) && Date.now() / 1000 - (job.finished || 0) > 4)) return;
  const running = job.status === 'running';
  const label = running
    ? `${PHASES[job.phase] || job.phase}${job.phase === 'sampling' && job.steps ? ` — step ${job.step} of ${job.steps}` : ''} · ${job.percent}%`
    : job.status === 'queued' ? (job.phase === 'waiting' ? PHASES.waiting : `Waiting in line (position ${job.position || 1})`)
      : job.status === 'done' ? `Done in ${dur(job.elapsed)}` : job.status === 'error' ? 'Failed' : 'Cancelled';
  const meta = [running && job.elapsed != null && `elapsed ${dur(job.elapsed)}`, running && job.eta != null && `about ${dur(job.eta)} left`,
    `${job.width} × ${job.height}`, `${job.frames} frames at ${job.fps} fps`, job.i2v && 'from an image'].filter(Boolean).join(' · ');
  const bar = progress(running ? (job.percent || 0) / 100 : job.status === 'done' ? 1 : null);
  put(box, h('div.card.filled.create-job', { role: 'status', 'aria-live': 'polite' },
    h('div.grow', h('div.title-s.vid-job-label', label), h('div.body-s.muted.ellipsis', job.prompt), h('div.body-s.muted', meta), bar),
    ['queued', 'running'].includes(job.status) ? h('button.btn.text', { onclick: cancel }, icon('stop'), 'Cancel') : null));
}

async function cancel() {
  try { await api(`/api/videogen/jobs/${job.id}/cancel`, 'POST', {}); } catch (e) { toastError(e); }
}

async function loadGallery() {
  try { gallery = await api(`/api/videogen/videos?offset=${offset}&limit=${PAGE}`); } catch (e) { gallery = { videos: [], total: 0 }; }
}

function renderGallery() {
  const g = els.grid; if (!g) return;
  g.textContent = '';
  els.count.textContent = String(gallery.total || 0);
  if (!gallery.videos.length) { put(g, emptyState('layers', 'No videos yet', 'Clips you generate appear here. They follow the data retention setting.')); els.more.textContent = ''; return; }
  for (const v of gallery.videos) {
    put(g, h('figure.vid-tile',
      h('button.vid-thumb', { title: v.prompt, 'aria-label': `Play: ${v.prompt}`, onclick: () => openVideo(v) },
        v.poster ? h('img', { src: v.poster, alt: '', loading: 'lazy' }) : icon('layers'),
        h('span.vid-badge', `${v.duration ?? '?'} s${v.audio ? ' · sound' : ''}`)),
      h('figcaption.body-s.ellipsis', v.prompt)));
  }
  els.more.textContent = '';
  const pages = Math.ceil(gallery.total / PAGE);
  if (pages > 1) {
    const cur = Math.floor(offset / PAGE) + 1;
    put(els.more, h('div.row.gap8', { style: { justifyContent: 'center' } },
      h('button.icon-btn', { title: 'Newer', 'aria-label': 'Newer videos', disabled: cur <= 1, onclick: async () => { offset -= PAGE; await loadGallery(); renderGallery(); } }, icon('chevron_left')),
      h('span.body-s', `Page ${cur} of ${pages}`),
      h('button.icon-btn', { title: 'Older', 'aria-label': 'Older videos', disabled: cur >= pages, onclick: async () => { offset += PAGE; await loadGallery(); renderGallery(); } }, icon('chevron_right'))));
  }
}

function openVideo(v) {
  const m = (st?.models || []).find((x) => x.id === v.model);
  const meta = [`${v.width} × ${v.height}`, `${v.frames} frames at ${v.fps} fps`, v.audio && 'with sound (press play to hear it)', v.steps && `${v.steps} steps`, v.seed != null && `seed ${v.seed}`,
    v.seconds && `made in ${dur(v.seconds)}`, v.bytes && bytes(v.bytes), ago(v.created)].filter(Boolean).join(' · ');
  // A clip with sound keeps it as a separate WAV (the engine cannot put sound in a WebM without FFmpeg): the <audio>
  // follows the <video>'s play, pause, seek and loop.
  const vid = h('video', { src: v.url, poster: v.poster || undefined, controls: true, autoplay: !v.audio_url, loop: true, muted: true, playsInline: true });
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
    { label: 'Delete', icon: 'delete', danger: true, run: async (d) => { if (await confirmDialog({ title: 'Delete this video?', message: 'It is removed from your gallery and from disk.', confirm: 'Delete', danger: true })) { d.close(); remove(v); } } },
    'spacer',
    { label: 'Download', icon: 'download', run: () => { const a = h('a', { href: v.url, download: `astrala-${v.id}.webm` }); document.body.append(a); a.click(); a.remove(); } },
    { label: 'Reuse prompt', icon: 'history', kind: 'tonal', run: (d) => { d.close(); if (els.prompt) { els.prompt.value = v.prompt || ''; if (v.seed != null) els.seed.value = v.seed; els.prompt.focus(); } } },
  ] });
}

async function remove(v) {
  try {
    await api(`/api/videogen/videos/${v.id}`, 'DELETE'); toast('Deleted');
    await loadGallery(); if (!gallery.videos.length && offset) { offset = Math.max(0, offset - PAGE); await loadGallery(); }
    renderGallery();
  } catch (e) { toastError(e); }
}

function setupCard() {
  const card = h('div.card.outlined.create-setup');
  const fams = st.families || [];
  const missing = (st.models || []).filter((m) => !m.ready);
  put(card, emptyState('layers', 'No video model is ready', st.can_setup
    ? `Short clips run on this Mac with stable-diffusion.cpp. ${fams.map((f) => `${f.label}${f.i2v ? ' (text or image to video)' : ' (text to video)'}: about ${f.download_gb} GB`).join('; ')}. The text encoder is shared.`
    : 'Ask an administrator to set up local video generation.'));
  if (!st.engine?.installed) put(card, h('p.body-s', 'The engine (stable-diffusion.cpp) is not installed: install it from the Image tab first.'));
  if (missing.length) put(card, h('p.body-s.muted', `Found ${missing.map((m) => m.label).join(', ')} — missing: ${[...new Set(missing.flatMap((m) => m.missing))].join(', ')}.`));
  if (st.can_setup) {
    for (const f of fams) {
      const rows = (st.bundle || []).filter((b) => b.family === f.id)
        .map((b) => h('li', icon(b.installed ? 'check_circle' : 'download', 's16'), ` ${b.role}: ${b.repo}/${b.path} (${bytes(b.size)})`));
      put(card, h('div.vid-family', h('div.title-s', f.label), h('ul.create-bundle', ...rows),
        h('button.btn.filled', { onclick: () => setup(f.id) }, icon('download'), `Download ${f.label}`)));
    }
  }
  return card;
}

async function setup(family) {
  try {
    const r = await api('/api/videogen/setup', 'POST', { family });
    toast(`${(r.downloads || []).length} download(s) started; follow them on the Models page.`);
  } catch (e) { toastError(e); }
}

export default {
  id: 'video', label: 'Video', icon: 'layers', order: 20,
  available: async () => { try { await status(); return true; } catch { return false; } },
  mount, hide,
};
