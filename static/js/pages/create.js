// Create page: image generation and editing with the local engine (stable-diffusion.cpp) or an image endpoint,
// live progress with preview, the account's own gallery (paginated), plus a transcription tab (speech-to-text with whisper.cpp).

import { h, icon, api, put, emit, on, ago, bytes, loadCss, copyText } from '../core.js';
import { toast, toastError, confirmDialog, dialog, tabs, select, field, progress, emptyState } from '../ui.js';
import { go } from '../app.js';

const PAGE = 24;
const CREATE_EXT = ['video', 'audio'];   // extension tabs, see mount()
const ext = [];
let root; let els = {}; let st = null; let tab = 'image'; let job = null; let poll = null; let offset = 0;
let gallery = { images: [], total: 0 }; let source = null; let mediaSt = null;

export async function mount(el) {
  root = el;
  loadCss('/static/css/create.css');
  // Extension tabs: static/js/pages/create/<name>.js exports { id, label, icon, order?, available?(), mount(el), show?(), hide?() }.
  // A file that is missing or fails to load is skipped (the tab does not appear).
  for (const name of CREATE_EXT) {
    try {
      const m = await import(`./create/${name}.js`);
      const x = m.default || m;
      if (x && x.id && x.mount && (!x.available || await x.available())) ext.push(x);
    } catch (e) { /* not installed */ }
  }
  const base = [{ id: 'image', label: 'Image', icon: 'image', order: 10 }, { id: 'listen', label: 'Transcribe', icon: 'mic', order: 60 }];
  const all = [...base, ...ext.map((x) => ({ id: x.id, label: x.label, icon: x.icon, order: x.order ?? 40 }))].sort((a, b) => a.order - b.order);
  els.tabs = tabs(all, tab, (id) => { const was = ext.find((x) => x.id === tab); if (was && was.hide) was.hide(); tab = id; render(); });
  els.body = h('div.create-body');
  put(root, h('div.page-scroll', h('div.page-inner.create-page',
    h('header.page-head', h('div.grow', h('h1.headline', 'Create'), h('p.body-m.muted', 'Make images, video clips and music on this Mac, and turn speech back into text. Everything you make stays in your own gallery.'))),
    els.tabs, els.body)));
}

export async function show() { await refresh(); }
export function hide() { stopPoll(); const x = ext.find((e) => e.id === tab); if (x && x.hide) x.hide(); }

async function refresh() {
  try {
    [st, mediaSt] = await Promise.all([api('/api/imagegen/status'), api('/api/media/status').catch(() => null)]);
  } catch (e) { toastError(e); return; }
  await loadGallery();
  const mine = await api('/api/imagegen/jobs').catch(() => ({ jobs: [] }));
  const live = (mine.jobs || []).find((j) => j.status === 'queued' || j.status === 'running');
  if (live) { job = live; startPoll(); }
  render();
}

function render() {
  els.body.textContent = '';
  const x = ext.find((e) => e.id === tab);
  if (x) { const box = h('div.create-ext', { dataset: { tab: x.id } }); put(els.body, box); Promise.resolve(x.mount(box)).then(() => x.show && x.show()).catch((e) => toastError(e)); return; }
  if (tab === 'image') put(els.body, imageTab());
  else put(els.body, listenTab());
}

// ---------------------------------------------------------------- image
function model() { return (st?.models || []).find((m) => m.id === els.model?.value) || (st?.models || [])[0] || null; }

function imageTab() {
  const models = st?.models || [];
  const ready = models.filter((m) => m.ready);
  if (!ready.length) return setupCard(models);
  els.prompt = h('textarea.create-prompt', { rows: 3, maxlength: 4000, placeholder: 'Describe the image: subject, setting, style, light, text to show…', 'aria-label': 'Prompt',
    onkeydown: (e) => { if (e.key === 'Enter' && (e.metaKey || e.ctrlKey)) submit(); } });
  els.negative = h('input', { type: 'text', maxlength: 4000, placeholder: 'Optional: what to avoid', 'aria-label': 'Negative prompt' });
  els.model = modelPicker(models, st.default && ready.some((m) => m.id === st.default) ? st.default : ready[0].id);
  els.size = select([], '', null, 'input.dense');
  els.steps = h('input.dense', { type: 'number', min: 1, max: 100, 'aria-label': 'Steps' });
  els.cfg = h('input.dense', { type: 'number', min: 0, max: 30, step: 0.5, 'aria-label': 'Guidance' });
  els.seed = h('input.dense', { type: 'number', min: -1, max: 2147483647, value: -1, 'aria-label': 'Seed (-1 = random)' });
  els.n = select(['1', '2', '3', '4'].slice(0, st.max_n || 4), '1', null, 'input.dense');
  els.go = h('button.btn.filled', { onclick: submit }, icon('auto_awesome'), 'Generate');
  els.source = h('div.create-source');
  els.strength = h('input.dense', { type: 'number', min: 0.05, max: 1, step: 0.05, value: 0.6, 'aria-label': 'Strength' });
  els.note = h('p.body-s.muted.create-note');
  els.progress = h('div.create-progress');
  els.grid = h('div.create-grid');
  els.more = h('div.create-more');
  const form = h('div.card.outlined.create-form',
    els.prompt, els.source, els.note,
    h('div.create-controls',
      field('Model', els.model), field('Size', els.size), field('Images', els.n),
      field('Steps', els.steps), field('Guidance', els.cfg), field('Seed', els.seed)),
    field('Negative prompt', els.negative),
    h('div.row.gap8.create-actions', h('span.grow.body-s.muted', '⌘/Ctrl + Enter generates'),
      st?.can_setup ? h('button.btn.text', { onclick: () => setupDialog() }, icon('add'), 'More models') : null, els.go));
  applyDefaults();
  renderSource(); renderProgress();
  els.count = h('span.body-s.muted');
  renderGallery();
  return h('div.create-image', form, els.progress, h('h2.title-m.create-gal-head', 'Your images ', els.count), els.grid, els.more);
}

// One option per installed model, grouped by family (<optgroup>); models with missing companion files are listed
// but disabled, and families without a verified run here say "not tested".
function modelPicker(models, value) {
  const el = h('select.input.dense.create-model', { 'aria-label': 'Model', onchange: () => { applyDefaults(); renderSource(); } });
  const groups = new Map();
  for (const m of models) {
    const g = m.remote ? 'Image endpoint' : `${m.family_label || m.family || 'Local'}${m.tested === false ? ' (not tested)' : ''}`;
    if (!groups.has(g)) groups.set(g, []);
    groups.get(g).push(m);
  }
  for (const [g, ms] of groups) {
    const og = h('optgroup', { label: g });
    for (const m of ms) {
      const extra = !m.ready ? ` — missing ${(m.missing || []).join(', ')}` : m.edit_only ? ' — edits only' : '';
      put(og, h('option', { value: m.id, disabled: !m.ready, selected: m.id === value }, (m.label || m.id) + extra));
    }
    put(el, og);
  }
  return el;
}

function applyDefaults() {
  const m = model(); if (!m) return;
  const d = m.defaults || {};
  const sizes = (m.sizes && m.sizes.length ? m.sizes : ['1024x1024', '768x768', '512x512']);
  els.size.textContent = '';
  for (const s of sizes) put(els.size, h('option', { value: s }, s.replace('x', ' × ')));
  els.steps.value = d.steps ?? 20; els.cfg.value = d.cfg ?? 4;
  els.steps.disabled = !!d.fixed_steps;
  els.steps.title = d.fixed_steps ? 'This model uses its own fixed step schedule' : '';
  els.negative.disabled = (Number(els.cfg.value) || 0) <= 1;
  els.negative.title = els.negative.disabled ? 'Negative prompts need guidance above 1' : '';
  els.cfg.oninput = () => { els.negative.disabled = (Number(els.cfg.value) || 0) <= 1; };
  const notes = [];
  if (m.tested === false) notes.push('Not tested here: this family runs with the engine\'s documented settings, but Astrala has not verified a picture from it.');
  if (m.edit_only) notes.push('This model edits pictures: open an image from your gallery and choose Edit.');
  els.note.textContent = notes.join(' ');
}

// Admin: the pinned download bundle of each family (what it needs, what is on disk), one Download button each.
function familyRows() {
  const fams = st?.families || [];
  const bundle = st?.bundle || [];
  return h('div.create-families', ...fams.map((f) => {
    const files = bundle.filter((b) => b.family === f.id);
    const done = files.length && files.every((b) => b.installed);
    const todo = files.filter((b) => !b.installed).reduce((a, b) => a + b.size, 0);
    return h('section.create-family', { dataset: { family: f.id } },
      h('div.row.gap8', h('div.grow', h('div.title-s', f.label, f.tested ? null : h('span.create-tag', 'not tested')),
        h('div.body-s.muted', `${f.edit_mode === 'ref' ? 'Text to image and editing' : f.edit_mode === 'img2img' ? 'Text to image and image to image' : 'Text to image'} · ${bytes(f.size)}`)),
      done ? h('span.body-s.create-ok', icon('check_circle', 's16'), ' Downloaded')
        : h('button.btn.tonal', { onclick: () => setup('models', f.id), title: `Download ${bytes(todo)}` }, icon('download'), `Download ${bytes(todo)}`)),
      h('ul.create-bundle', ...files.map((b) => h('li', icon(b.installed ? 'check_circle' : 'download', 's16'), ` ${b.role}: ${b.repo}/${b.path} (${bytes(b.size)})`))));
  }));
}

function setupDialog() {
  dialog({ title: 'Image models', iconName: 'download', size: 'large', className: 'create-setup-dialog',
    body: h('div.create-setup', h('p.body-s.muted', 'Each family downloads a pinned set of files from Hugging Face into the shared model cache. Files shared between families are downloaded once. Follow the downloads on the Models page.'), familyRows()),
    actions: [{ label: 'Open Models', run: (d) => { d.close(); go('/models'); } }, 'spacer', { label: 'Close', kind: 'tonal', run: (d) => d.close() }] });
}

function setupCard(models) {
  const card = h('div.card.outlined.create-setup');
  const missing = models.filter((m) => !m.ready);
  put(card, emptyState('image', 'No image model is ready', st?.can_setup
    ? 'Image models run on this Mac with stable-diffusion.cpp. Pick a family below: Qwen-Image 2.1 Turbo (best text in pictures, ~18 GB), Z-Image Turbo, FLUX.1 schnell, FLUX.2 klein, SDXL or Stable Diffusion 1.5.'
    : 'Ask an administrator to set up local image generation or an image endpoint.'));
  if (missing.length) put(card, h('p.body-s.muted', `Found ${missing.map((m) => m.label).join(', ')} — missing: ${[...new Set(missing.flatMap((m) => m.missing))].join(', ')}.`));
  if (st?.can_setup) {
    const eng = st.engine || {};
    put(card, h('ul.create-bundle', h('li', icon(eng.installed ? 'check_circle' : 'download', 's16'), ` Engine: stable-diffusion.cpp ${eng.release || ''}`)));
    put(card, h('div.row.gap8',
      eng.installed ? null : h('button.btn.tonal', { onclick: () => setup('engine') }, icon('build'), 'Install engine'),
      h('button.btn.filled', { onclick: () => setup('models') }, icon('download'), 'Download Qwen-Image 2.1 Turbo'),
      h('button.btn.text', { onclick: () => go('/models') }, 'Open Models')));
    put(card, familyRows());
    if (st.setup?.state && st.setup.state !== 'idle') put(card, h('p.body-s', `Engine setup: ${st.setup.state}${st.setup.detail ? ' — ' + st.setup.detail : ''}`));
  }
  return card;
}

async function setup(what, family) {
  try {
    const r = await api('/api/imagegen/setup', 'POST', family ? { what, family } : { what });
    toast(what === 'engine' ? 'Installing the engine…' : `${(r.downloads || []).length} download(s) started; follow them on the Models page.`);
    setTimeout(refresh, 1500);
  } catch (e) { toastError(e); }
}

function renderSource() {
  if (!els.source) return;
  els.source.textContent = '';
  if (!source) return;
  const img2img = model()?.edit_mode === 'img2img';
  put(els.source, h('div.chip-row', h('img', { src: source.url, alt: '', width: 40, height: 40 }),
    h('span.body-s', img2img ? 'Image to image from this picture' : 'Editing this image'), h('button.icon-btn', { title: 'Stop editing', 'aria-label': 'Stop editing', onclick: () => { source = null; renderSource(); } }, icon('close', 's20'))),
  img2img ? h('label.row.gap8.body-s.create-strength', 'Strength (how much to change)', els.strength) : null);
}

async function submit() {
  const prompt = els.prompt.value.trim();
  if (!prompt) { els.prompt.focus(); return; }
  const [w, hgt] = els.size.value.split('x').map(Number);
  const body = { prompt, model: els.model.value, width: w, height: hgt, n: Number(els.n.value), seed: Number(els.seed.value) };
  if (!els.steps.disabled) body.steps = Number(els.steps.value);
  body.cfg_scale = Number(els.cfg.value);
  if (!els.negative.disabled && els.negative.value.trim()) body.negative_prompt = els.negative.value.trim();
  if (source) { body.source_image = source.id; if (model()?.edit_mode === 'img2img') body.strength = Number(els.strength.value) || 0.6; }
  els.go.disabled = true;
  try { job = await api('/api/imagegen/jobs', 'POST', body); startPoll(); renderProgress(); }
  catch (e) { toastError(e); }
  finally { els.go.disabled = false; }
}

function startPoll() {
  stopPoll();
  poll = setInterval(async () => {
    if (!job) return stopPoll();
    try { job = await api(`/api/imagegen/jobs/${job.id}`); } catch (e) { stopPoll(); return; }
    renderProgress();
    if (['done', 'error', 'cancelled'].includes(job.status)) {
      stopPoll();
      if (job.status === 'error') toast(job.error || 'Image generation failed', { error: true });
      if (job.status === 'done') { offset = 0; await loadGallery(); renderGallery(); }
    }
  }, 700);
}
function stopPoll() { if (poll) clearInterval(poll); poll = null; }

const PHASES = { queued: 'Waiting', waiting: 'Waiting for another generation to finish', loading: 'Loading the model', encoding: 'Reading the prompt', sampling: 'Drawing', decoding: 'Finishing', saving: 'Saving' };
function renderProgress() {
  const box = els.progress; if (!box) return;
  box.textContent = '';
  if (!job || ['done', 'cancelled'].includes(job.status) && Date.now() / 1000 - (job.finished || 0) > 4) return;
  const frac = job.steps ? job.step / job.steps : null;
  const bar = progress(job.status === 'running' && job.phase === 'sampling' ? frac : (job.status === 'done' ? 1 : null));
  const label = job.status === 'running'
    ? `${PHASES[job.phase] || job.phase}${job.phase === 'sampling' && job.steps ? ` — step ${job.step} of ${job.steps}` : ''}${job.n > 1 ? ` · ${job.n} images` : ''}`
    : job.status === 'queued' ? `Waiting in line (position ${job.position || 1})` : job.status === 'done' ? `Done in ${job.seconds}s` : job.status;
  const preview = job.preview ? h('img.create-preview', { src: `/api/imagegen/jobs/${job.id}/preview?t=${Date.now()}`, alt: 'Preview', onerror: (e) => e.target.remove() }) : null;
  put(box, h('div.card.filled.create-job', preview, h('div.grow', h('div.title-s', label), h('div.body-s.muted.ellipsis', job.prompt), bar),
    ['queued', 'running'].includes(job.status) ? h('button.btn.text', { onclick: cancel }, icon('stop'), 'Cancel') : null));
}

async function cancel() {
  try { await api(`/api/imagegen/jobs/${job.id}/cancel`, 'POST', {}); } catch (e) { toastError(e); }
}

async function loadGallery() {
  try { gallery = await api(`/api/imagegen/images?offset=${offset}&limit=${PAGE}`); } catch (e) { gallery = { images: [], total: 0 }; }
}

function renderGallery() {
  const g = els.grid; if (!g) return;
  g.textContent = '';
  if (els.count) els.count.textContent = String(gallery.total || 0);
  if (!gallery.images.length) { put(g, emptyState('image', 'No images yet', 'What you generate appears here. Images follow the data retention setting.')); els.more.textContent = ''; return; }
  for (const img of gallery.images) {
    put(g, h('figure.create-tile',
      h('button.create-thumb', { title: img.prompt, onclick: () => openImage(img) }, h('img', { src: img.url, alt: img.prompt || 'Generated image', loading: 'lazy' })),
      h('figcaption.body-s.ellipsis', img.prompt)));
  }
  els.more.textContent = '';
  const pages = Math.ceil(gallery.total / PAGE);
  if (pages > 1) {
    const cur = Math.floor(offset / PAGE) + 1;
    put(els.more, h('div.row.gap8', { style: { justifyContent: 'center' } },
      h('button.icon-btn', { title: 'Newer', disabled: cur <= 1, onclick: async () => { offset -= PAGE; await loadGallery(); renderGallery(); } }, icon('chevron_left')),
      h('span.body-s', `Page ${cur} of ${pages}`),
      h('button.icon-btn', { title: 'Older', disabled: cur >= pages, onclick: async () => { offset += PAGE; await loadGallery(); renderGallery(); } }, icon('chevron_right'))));
  }
}

function openImage(img) {
  const m = (st?.models || []).find((x) => x.id === img.model);
  const meta = [img.width && `${img.width} × ${img.height}`, img.steps && `${img.steps} steps`, img.seed != null && `seed ${img.seed}`,
    img.seconds && `${img.seconds}s`, img.bytes && bytes(img.bytes), ago(img.created)].filter(Boolean).join(' · ');
  const d = dialog({ title: 'Image', iconName: 'image', size: 'large', className: 'create-dialog', body: h('div.create-view',
    h('img', { src: img.url, alt: img.prompt || '' }), h('p.body-m', img.prompt), h('p.body-s.muted', meta), m ? h('p.body-s.muted', m.label) : null),
  actions: [
    { label: 'Delete', icon: 'delete', danger: true, run: async (d) => { if (await confirmDialog({ title: 'Delete this image?', message: 'It is removed from your gallery and from disk.', confirm: 'Delete', danger: true })) { d.close(); remove(img); } } },
    'spacer',
    { label: 'Download', icon: 'download', run: () => { const a = h('a', { href: img.url, download: `astrala-${img.id}.png` }); document.body.append(a); a.click(); a.remove(); } },
    { label: 'Use in chat', icon: 'chat', run: (d) => { d.close(); useInChat(img); } },
    ...(model()?.edit ? [{ label: 'Edit', icon: 'edit', run: (d) => { d.close(); source = img; renderSource(); els.prompt?.focus(); } }] : []),
    { label: 'Reuse prompt', icon: 'history', kind: 'tonal', run: (d) => { d.close(); if (els.prompt) { els.prompt.value = img.prompt || ''; if (img.seed != null) els.seed.value = img.seed; els.prompt.focus(); } } },
  ] });
  return d;
}

async function remove(img) {
  try { await api(`/api/imagegen/images/${img.id}`, 'DELETE'); toast('Deleted'); await loadGallery(); if (!gallery.images.length && offset) { offset = Math.max(0, offset - PAGE); await loadGallery(); } renderGallery(); }
  catch (e) { toastError(e); }
}

async function useInChat(img) {
  // The chat page takes the picture through the `attach-image` event when it listens for it; otherwise the image
  // goes to the clipboard so it can be pasted into the message box.
  try {
    const blob = await (await fetch(img.url)).blob();
    const url = await new Promise((res) => { const r = new FileReader(); r.onload = () => res(r.result); r.readAsDataURL(blob); });
    const taken = { done: false };
    emit('attach-image', { dataUrl: url, taken });
    go('/chat');
    if (!taken.done) {
      try { await navigator.clipboard.write([new ClipboardItem({ [blob.type]: blob })]); toast('Image copied: paste it into the message box.'); }
      catch { toast('Download the image and attach it in the chat.', { error: true }); }
    }
  } catch (e) { toastError(e); }
}

// ---------------------------------------------------------------- speech
function listenTab() {
  const stt = mediaSt?.stt;
  if (!stt?.available) return h('div.card.outlined', emptyState('mic', 'No speech-to-text model', 'Download one in Settings → Voice & images.'));
  const file = h('input', { type: 'file', accept: 'audio/*', 'aria-label': 'Audio file' });
  const out = h('div.create-transcript');
  const goBtn = h('button.btn.filled', { onclick: async () => {
    const f = file.files[0]; if (!f) { file.click(); return; }
    goBtn.disabled = true; out.textContent = ''; put(out, progress(null));
    try {
      const fd = new FormData(); fd.append('file', f, f.name); fd.append('response_format', 'json');
      const r = await fetch('/v1/audio/transcriptions', { method: 'POST', body: fd });
      const j = await r.json().catch(() => ({}));
      if (!r.ok) throw new Error(j.detail || `HTTP ${r.status}`);
      out.textContent = '';
      put(out, h('p.body-m.create-text', j.text || '(no speech found)'), h('button.btn.text', { onclick: () => copyText(j.text || '') }, icon('content_copy'), 'Copy'));
    } catch (e) { out.textContent = ''; toastError(e); } finally { goBtn.disabled = false; }
  } }, icon('text_snippet'), 'Transcribe');
  return h('div.card.outlined.create-form', field('Audio file (WAV, MP3, FLAC, M4A)', file), h('div.row.gap8.create-actions', h('span.body-s.muted.grow', stt.model || ''), goBtn), out);
}

on('settings', () => { if (root && !root.hidden) refresh(); });
