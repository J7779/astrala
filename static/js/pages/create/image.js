// Create page tab "Image": generation and editing with the local engine (stable-diffusion.cpp) or an image endpoint,
// live progress with a preview, and the account's own gallery.

import { h, icon, api, put, emit, ago, bytes } from '../../core.js';
import { isAdvanced } from '../../mode.js';
import { toast, toastError, dialog, select, field, emptyState } from '../../ui.js';
import { go } from '../../app.js';
import { jobRunner, jobCard, phaseLabel, isActive, isFresh } from './jobs.js';
import { pagedGallery, download } from './gallery.js';
import { setupCard, startSetup, familyRows, withFiles, WHERE_NOTE } from './setup.js';
import { readForm, writeForm, keptModel, numberInput, seedInput, promptBox, goButton, moreOptions, isOpen, avoiding, shapePicker, fillSizes } from './form.js';

const BASE = '/api/imagegen';
let root = null; let st = null; let els = {};
let source = null;      // the gallery image being edited

const card = jobCard(() => jobs.cancel());
const gallery = pagedGallery({ url: `${BASE}/images`, items: 'images', size: 24, grid: 'create-grid', noun: 'images', what: 'image', heading: 'Your images', tile,
  empty: () => emptyState('image', 'No images yet', 'What you generate appears here. Images follow the data retention setting.') });
const jobs = jobRunner({ base: BASE, every: 700, draw: drawJob, onDone: () => gallery.newest(), failText: 'Image generation failed' });

async function mount(el) {
  root = el;
  const before = st?.default;
  try { st = await api(`${BASE}/status`); } catch (e) {
    if (el === root) { toastError(e); el.replaceChildren(emptyState('image', 'Images are unavailable', e.message)); }
    return;
  }
  if (el !== root) return;
  await Promise.all([gallery.load(), jobs.show()]);
  if (el === root) render(before);
}
function hide() { root = null; jobs.hide(); }

const readyModels = () => (st?.models || []).filter((m) => m.ready);
const model = () => (st?.models || []).find((m) => m.id === els.model?.value) || (st?.models || [])[0] || null;

const SHARED = ['prompt', 'negative', 'seed', 'n', 'strength'];          // kept when the model changes
const OF_MODEL = ['size', 'steps', 'cfg'];
/** Draw the tab. What is typed is kept; `before` is the server's default model at the last drawing. */
function render(before = st?.default) {
  if (!root || !st) return;
  root.textContent = '';
  const ready = readyModels();
  if (!ready.length) { put(root, setup()); return; }
  const kept = readForm(els, ['model', ...SHARED, ...OF_MODEL]); const wasOpen = isOpen(els.options);
  const byDefault = st.default && ready.some((m) => m.id === st.default) ? st.default : ready[0].id;
  els = {
    prompt: promptBox({ maxlength: 4000, placeholder: 'Describe the image: subject, setting, style, light, text to show…' }, submit),
    negative: h('input', { type: 'text', maxlength: 4000, placeholder: 'Optional: what to avoid', 'aria-label': 'Negative prompt' }),
    model: modelPicker(st.models, keptModel(kept.model, ready, before, byDefault)),
    size: select([], '', null, 'input.dense'),
    steps: numberInput('Steps', { min: 1, max: 100 }),
    cfg: numberInput('Guidance', { min: 0, max: 30, step: 0.5 }),
    seed: seedInput(),
    n: select(['1', '2', '3', '4'].slice(0, st.max_n || 4), '1', null, 'input.dense'),
    strength: numberInput('Strength', { min: 0.05, max: 1, step: 0.05, value: 0.6 }),
    go: goButton(submit), source: h('div.create-source'), note: h('p.body-s.muted.create-note'),
  };
  els.shape = shapePicker(els.size, sync);
  const modelField = field('Model', els.model); const several = ready.length > 1;
  const simple = !isAdvanced();
  els.options = moreOptions(wasOpen,
    h('div.create-controls', simple && several ? null : modelField, field(simple ? 'Exact size' : 'Size', els.size), field('Images', els.n),
      field('Steps', els.steps), field('Guidance', els.cfg), field('Seed', els.seed)),
    field('Negative prompt', els.negative));
  const form = h('div.card.outlined.create-form', { oninput: sync, onchange: sync },
    els.prompt, els.source, els.note,
    simple ? h('div.create-main', several ? modelField : null, els.shape.el) : null,
    els.options.el,
    h('div.row.gap8.create-actions', h('span.grow.body-s.muted', simple ? '' : '⌘/Ctrl + Enter generates'),
      st.can_setup ? h('button.btn.text', { onclick: () => setupDialog() }, icon('add'), 'More models') : null, els.go));
  applyDefaults();
  writeForm(els, Object.fromEntries(Object.entries(kept).filter(([k]) => SHARED.includes(k) || (OF_MODEL.includes(k) && kept.model === els.model.value))));
  renderSource(); sync(); jobs.draw(); gallery.draw();
  put(root, h('div.create-image', form, card.el, gallery.nodes));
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

const defaultSteps = (m) => m?.defaults?.steps ?? 20;
const defaultCfg = (m) => m?.defaults?.cfg ?? 4;

/** The server's defaults for the selected model. */
function applyDefaults() {
  const m = model(); if (!m) return;
  const sizes = m.sizes && m.sizes.length ? m.sizes : ['1024x1024', '768x768', '512x512'];
  fillSizes(els.size, sizes);
  els.shape.setSizes(sizes, sizes[0]);
  els.steps.value = defaultSteps(m); els.cfg.value = defaultCfg(m);
  els.steps.disabled = !!m.defaults?.fixed_steps;
  els.steps.title = els.steps.disabled ? 'This model uses its own fixed step schedule' : '';
  const notes = [];
  if (m.tested === false) notes.push('Not tested here: this family runs with the engine\'s documented settings, but Astrala has not verified a picture from it.');
  if (m.edit_only) notes.push('This model edits pictures: open an image from your gallery and choose Edit.');
  els.note.textContent = notes.join(' ');
  sync();
}

/** Bring what depends on the controls up to date: the shape, the negative prompt and the summary of changes. */
function sync() {
  const m = model();
  els.negative.disabled = (Number(els.cfg.value) || 0) <= 1;
  els.negative.title = els.negative.disabled ? 'Negative prompts need guidance above 1' : '';
  els.shape.sync();
  els.options.changed([els.shape.other(), els.n.value !== '1' && `${els.n.value} images`,
    !els.steps.disabled && Number(els.steps.value) !== defaultSteps(m) && `${els.steps.value} steps`,
    Number(els.cfg.value) !== defaultCfg(m) && `Guidance ${els.cfg.value}`,
    Number(els.seed.value) !== -1 && `Seed ${els.seed.value}`, !els.negative.disabled && avoiding(els.negative.value)]);
}

function renderSource() {
  if (!els.source) return;
  els.source.textContent = '';
  if (!source) return;
  const img2img = model()?.edit_mode === 'img2img';
  put(els.source, h('div.chip-row', h('img', { src: source.url, alt: '', width: 40, height: 40 }),
    h('span.body-s', img2img ? 'Image to image from this picture' : 'Editing this image'), h('button.icon-btn', { title: 'Stop editing', 'aria-label': 'Stop editing', onclick: () => { source = null; renderSource(); els.prompt.focus(); } }, icon('close', 's20'))),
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
  const button = els.go;
  button.disabled = true;
  try { await jobs.submit(body); } catch (e) { toastError(e); } finally { button.disabled = false; }
}

function drawJob(job) {
  if (!job || (['done', 'cancelled'].includes(job.status) && !isFresh(job))) { card.update(null); return; }
  const sampling = job.status === 'running' && job.phase === 'sampling';
  const phase = job.status === 'running' ? phaseLabel(job.phase, { sampling: 'Drawing' })
    : { queued: `Waiting in line (position ${job.position || 1})`, done: `Done in ${job.seconds}s`, error: 'Failed', cancelled: 'Cancelled' }[job.status] || job.status;
  card.update({ phase, label: `${phase}${sampling && job.steps ? ` — step ${job.step} of ${job.steps}` : ''}${job.status === 'running' && job.n > 1 ? ` · ${job.n} images` : ''}`,
    prompt: job.prompt, fraction: sampling && job.steps ? job.step / job.steps : job.status === 'done' ? 1 : job.status === 'error' || job.status === 'cancelled' ? 0 : null,
    preview: job.preview ? `${BASE}/jobs/${job.id}/preview?t=${Date.now()}` : null, active: isActive(job) });
}

// ---------------------------------------------------------------- setting up
// Administrators: the pinned download bundle of each family (what it needs, what is on disk).
const families = () => (st.families || []).map((f) => withFiles({ ...f,
  name: f.id === 'qwen-image-2.1' ? 'Qwen-Image 2.1 Turbo' : f.label,
  sub: f.edit_mode === 'ref' ? 'Text to image and editing' : f.edit_mode === 'img2img' ? 'Text to image and image to image' : 'Text to image' }, st.bundle));
const refreshSoon = () => setTimeout(() => { if (root) mount(root); }, 1500);
async function getFamily(f) { if (await startSetup(`${BASE}/setup`, { what: 'models', family: f.id })) refreshSoon(); }
async function getEngine() { if (await startSetup(`${BASE}/setup`, { what: 'engine' }, 'Installing the engine…')) refreshSoon(); }

function setupDialog() {
  dialog({ title: 'Image models', iconName: 'download', size: 'large', className: 'create-setup-dialog',
    body: h('div.create-setup', h('p.body-s.muted', WHERE_NOTE), familyRows(families(), getFamily)),
    actions: [{ label: 'Open Models', run: (d) => { d.close(); go('/models'); } }, 'spacer', { label: 'Close', kind: 'tonal', run: (d) => d.close() }] });
}

function setup() {
  const eng = st.engine || {}; const doing = st.setup?.state && st.setup.state !== 'idle';
  const engine = st.can_setup ? [
    eng.installed && !isAdvanced() ? null : h('div.row.gap8.create-engine', icon(eng.installed ? 'check_circle' : 'warning', 's16'),
      h('span.grow.body-s', eng.installed ? `Engine: stable-diffusion.cpp ${eng.release || ''}` : 'The image engine (stable-diffusion.cpp) is not installed. Pictures need it as well as a model.'),
      eng.installed ? null : h('button.btn.tonal', { onclick: getEngine }, icon('build'), 'Install engine')),
    doing ? h('p.body-s', `Engine setup: ${st.setup.state}${st.setup.detail ? ' — ' + st.setup.detail : ''}`) : null] : null;
  return setupCard({ iconName: 'image', title: 'No image model is ready',
    text: st.can_setup ? 'Pictures are made on this computer. Download a model once to start; the suggested one is best at text in pictures.'
      : 'Ask an administrator to set up local image generation or an image endpoint.',
    engine, found: (st.models || []).filter((m) => !m.ready), families: st.can_setup ? families() : [], start: st.can_setup ? getFamily : null });
}

// ---------------------------------------------------------------- gallery
function tile(img) {
  const name = img.prompt || 'Generated image';
  return h('figure.create-tile',
    h('button.create-thumb', { title: name, 'aria-label': `Open: ${name}`, onclick: () => openImage(img) }, h('img', { src: img.url, alt: name, loading: 'lazy' })),
    h('figcaption.body-s.ellipsis', { 'aria-hidden': 'true' }, img.prompt));
}

function openImage(img) {
  const m = (st?.models || []).find((x) => x.id === img.model);
  const meta = [img.width && `${img.width} × ${img.height}`, img.steps && `${img.steps} steps`, img.seed != null && `seed ${img.seed}`,
    img.seconds && `${img.seconds}s`, img.bytes && bytes(img.bytes), ago(img.created)].filter(Boolean).join(' · ');
  dialog({ title: 'Image', iconName: 'image', size: 'large', className: 'create-dialog', body: h('div.create-view',
    h('img', { src: img.url, alt: img.prompt || 'Generated image' }), h('p.body-m', img.prompt), h('p.body-s.muted', meta), m ? h('p.body-s.muted', m.label) : null),
  actions: [
    { label: 'Delete', icon: 'delete', danger: true, run: (d) => gallery.remove(img, () => d.close()) },
    'spacer',
    { label: 'Download', icon: 'download', run: () => download(img.url, `astrala-${img.id}.png`) },
    { label: 'Use in chat', icon: 'chat', run: (d) => { d.close(); useInChat(img); } },
    ...(els.prompt && model()?.edit ? [{ label: 'Edit', icon: 'edit', run: (d) => { d.close(); source = img; renderSource(); els.prompt.focus(); } }] : []),
    { label: 'Reuse prompt', icon: 'history', kind: 'tonal', run: (d) => { d.close(); if (els.prompt) { els.prompt.value = img.prompt || ''; if (img.seed != null) els.seed.value = img.seed; sync(); els.prompt.focus(); } } },
  ] });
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

export default { id: 'image', label: 'Image', icon: 'image', order: 10, mount, hide, redraw: () => render() };
