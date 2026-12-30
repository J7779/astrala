// Create page tab "Music": music and songs with ACE-Step 1.5 (acestep.cpp, run by the server as a child process) and
// the account's own audio library. Text-to-speech and custom voices were removed with MLX (no C++ engine for them
// yet); audio made with them earlier stays in the library. Server: cpp/src/feat_audio3d/audiogen.cpp.

import { h, icon, api, put, ago, loadCss } from '../../core.js';
import { isAdvanced } from '../../mode.js';
import { toast, toastError, field, select } from '../../ui.js';
import { jobRunner, jobCard, phaseLabel, isActive } from './jobs.js';
import { pagedGallery } from './gallery.js';
import { setupCard, startSetup, familyRows } from './setup.js';
import { readForm, writeForm, keptModel, numberInput, seedInput, goButton, moreOptions, isOpen, lengthPicker } from './form.js';

const BASE = '/api/audiogen';
let root = null; let st = null; let els = {};
let setupTimer = 0;

const card = jobCard(() => jobs.cancel());
const library = pagedGallery({ url: `${BASE}/items`, items: 'items', size: 20, grid: 'cra-lib', noun: 'audio', what: 'audio', heading: 'Your audio', tile: itemRow, append: true,
  empty: () => h('p.body-s.muted', 'Nothing yet. What you make is kept here, visible only to you.') });
const jobs = jobRunner({ base: BASE, every: 700, draw: drawJob, onDone: () => library.newest(), failText: 'The audio job failed.', forget: true });

async function available() { try { await api(`${BASE}/status`); return true; } catch { return false; } }

async function mount(el) {
  root = el;
  loadCss('/static/css/create-audio.css');
  try { st = await api(`${BASE}/status`); } catch (e) { if (el === root) toastError(e); return; }
  if (el !== root) return;
  await Promise.all([library.load(0), jobs.show()]);
  if (el !== root) return;
  render();
  if (models().some(installing)) watchSetup();
}
function hide() { root = null; clearInterval(setupTimer); jobs.hide(); }

const models = () => (st?.models || []).filter((m) => m.kind === 'music');
const model = () => models().find((m) => m.id === els.model?.value);
const installing = (m) => m.setup?.state === 'running';

const SHARED = ['caption', 'lyrics', 'instrumental', 'seed'];            // kept when the model changes
const OF_MODEL = ['duration', 'steps'];
/** Draw the tab. What is typed is kept. */
function render() {
  if (!root || !st) return;
  root.textContent = '';
  put(root, h('div.cra', models().some((m) => m.ready) ? form() : [setup(), recognised()], card.el, library.nodes));
  jobs.draw(); library.draw();
}

// ---------------------------------------------------------------- the form
function form() {
  const list = models(); const ready = list.filter((m) => m.ready);
  const kept = readForm(els, ['model', ...SHARED, ...OF_MODEL]); const wasOpen = isOpen(els.options);
  els = {
    model: modelSelect(list, keptModel(kept.model, ready, null, ready[0].id)),
    caption: h('textarea.cra-text', { rows: 3, maxlength: st.limits.caption, placeholder: 'Style, instruments, mood, tempo, voice: e.g. "warm acoustic folk, finger-picked guitar, soft female vocals, 90 bpm"', 'aria-label': 'Music description' }),
    lyrics: h('textarea.cra-text.cra-lyrics', { rows: isAdvanced() ? 8 : 5, maxlength: st.limits.lyrics, placeholder: '[verse]\nFirst line of the verse\nSecond line\n\n[chorus]\nThe chorus line', 'aria-label': 'Lyrics' }),
    instrumental: h('input', { type: 'checkbox' }),
    duration: numberInput('Duration in seconds', { min: 5, step: 1 }),
    steps: numberInput('Steps', { min: 1 }),
    seed: seedInput(), note: h('p.body-s.muted.cra-note'), go: goButton(submit),
  };
  const tags = h('div.cra-tags', (st.lyric_tags || []).map((t) => h('button.chip', { type: 'button', onclick: () => insertTag(t) }, t)));
  els.lyricsBox = h('div.cra-lyrics-box', field('Lyrics', els.lyrics, 'Section tags on their own lines; the model sings the lines under them.'), tags);
  els.instBox = h('label.row.gap8.body-m.cra-check', els.instrumental, 'Instrumental (no vocals)');
  els.length = lengthPicker((seconds) => { els.duration.value = seconds; sync(); });
  const simple = !isAdvanced(); const several = ready.length > 1; const modelField = field('Model', els.model);
  els.options = moreOptions(wasOpen, h('div.create-controls', simple && several ? null : modelField, field(simple ? 'Exact seconds' : 'Seconds', els.duration), field('Steps', els.steps), field('Seed', els.seed)));
  const missing = list.filter((m) => !m.ready && m.repo);
  const node = h('div.card.outlined.create-form', { oninput: sync, onchange: sync }, field('Description', els.caption), els.instBox, els.lyricsBox, els.note,
    simple ? h('div.create-main', several ? modelField : null, field('Length', els.length.el)) : null,
    els.options.el,
    h('div.row.gap8.create-actions', h('span.grow'), els.go),
    missing.length ? h('div.cra-setup', h('p.body-s.muted', st.can_setup ? 'Not downloaded yet:' : 'Not downloaded yet — ask an administrator to add:'), familyRows(missing.map(asFamily), start())) : null,
    recognised());
  applyDefaults();
  writeForm(els, Object.fromEntries(Object.entries(kept).filter(([k]) => SHARED.includes(k) || (OF_MODEL.includes(k) && kept.model === els.model.value))));
  sync();
  return node;
}

function modelSelect(list, value) {
  const el = select(list.map((m) => ({ value: m.id, label: `${m.label}${m.tested ? '' : ' (installed, not tested)'}${m.ready ? '' : ' (not downloaded)'}` })), value, applyDefaults, 'input.dense');
  el.setAttribute('aria-label', 'Model');
  [...el.options].forEach((o) => { o.disabled = !list.find((m) => m.id === o.value)?.ready; });
  return el;
}

/** The server's defaults for the selected model. */
function applyDefaults() {
  const m = model(); if (!m) return;
  els.duration.max = m.max_duration; els.duration.value = m.default_duration;
  els.steps.max = m.max_steps; els.steps.value = m.steps;
  const limit = `Up to ${m.max_duration} s per piece.${m.lyrics ? ' The length is a maximum: a song ends when its lyrics have been sung.' : ''}`;
  els.note.textContent = isAdvanced() ? `${m.note} ${limit}` : limit;
  sync();
}

const minutes = (s) => (s < 60 ? `${s} s` : `${Math.floor(s / 60)} min${s % 60 ? ` ${s % 60} s` : ''}`);
/** Bring what depends on the controls up to date: the lyrics box, the length and the summary of changes. */
function sync() {
  const m = model(); if (!m) return;
  els.instBox.hidden = !m.lyrics;
  els.lyricsBox.hidden = !m.lyrics || els.instrumental.checked;
  els.length.sync([15, 30, 60, 90, 120, 180, 240].filter((s) => s <= m.max_duration), Number(els.duration.value) || 0, minutes);
  els.options.changed([Number(els.steps.value) !== m.steps && `${els.steps.value} steps`, Number(els.seed.value) !== -1 && `Seed ${els.seed.value}`]);
}

function insertTag(t) {
  const ta = els.lyrics; const pos = ta.selectionStart ?? ta.value.length;
  const before = ta.value.slice(0, pos); const add = (before && !before.endsWith('\n') ? '\n' : '') + t + '\n';
  ta.value = before + add + ta.value.slice(pos); ta.focus(); ta.selectionStart = ta.selectionEnd = pos + add.length;
}

function recognised() {
  if (!st?.recognised?.length || !isAdvanced()) return null;
  return h('details.cra-recognised', h('summary.body-s', 'Other song models (recognised, not runnable here)'),
    h('ul.body-s.muted', st.recognised.map((r) => h('li', h('b', r.name), ': ', r.reason))));
}

async function submit() {
  const caption = els.caption.value.trim();
  if (!caption) { els.caption.focus(); return; }
  if (isActive(jobs.job)) { toast('One audio job at a time: wait for the current one or cancel it.'); return; }
  const m = model();
  const body = { kind: 'music', model: m.id, caption, duration: Number(els.duration.value), steps: Number(els.steps.value), seed: Number(els.seed.value) };
  if (m.lyrics) body.lyrics = els.instrumental.checked ? '[instrumental]' : els.lyrics.value.trim();
  const button = els.go;
  button.disabled = true;
  try { await jobs.submit(body); } catch (e) { toastError(e); } finally { button.disabled = false; }
}

function drawJob(job) {
  if (!isActive(job)) { card.update(null); return; }
  const phase = job.status === 'queued' ? `Waiting${job.position ? ` (#${job.position} in line)` : ''}…` : phaseLabel(job.phase, { lyrics: 'Writing the song', audio: 'Making the sound' });
  card.update({ phase, active: true, prompt: job.title, fraction: job.total ? job.done / job.total : null,
    label: `${job.kind === 'music' ? 'Making music' : 'Working'} · ${phase}${job.status === 'running' && job.total ? ` · part ${Math.min(job.done + 1, job.total)} of ${job.total}` : ''}${job.status === 'running' && job.seconds ? ` · ${Math.round(job.seconds)} s` : ''}`,
    note: job.kind === 'music' && job.status === 'running' ? `A ${job.duration} s piece can take several minutes; the page can be left open or closed.` : '' });
}

// ---------------------------------------------------------------- setting up
const asFamily = (m) => ({ id: m.id, label: m.label, sub: m.note, tested: m.tested, size: m.size_gb * 1e9, todo: m.size_gb * 1e9, busy: installing(m),
  state: !m.setup ? '' : installing(m) ? m.setup.detail || 'Downloading…' : `${m.setup.state}: ${m.setup.detail || ''}`, files: (m.files || []).map((path) => ({ repo: m.repo, path })) });
const start = () => (st.can_setup ? getModel : null);

function setup() {
  return setupCard({ iconName: 'vital_signs', title: 'No music model is downloaded',
    text: st.can_setup ? 'Music is made on this computer. Download the model once to start.' : 'Ask an administrator to add one of these.',
    families: models().filter((m) => m.repo).map(asFamily), start: start(), here: true });
}

async function getModel(f) {
  if (await startSetup(`${BASE}/setup`, { model: f.id }, `Downloading ${f.label}…`)) watchSetup();
}
/** Follow a running setup while the tab is on screen. */
function watchSetup() {
  clearInterval(setupTimer);
  const look = async () => {
    try { st = await api(`${BASE}/status`); } catch { clearInterval(setupTimer); return; }
    if (!root) return;
    const going = models().filter(installing).map(asFamily);
    if (!going.length) clearInterval(setupTimer);
    const rows = going.map((f) => root.querySelector(`.create-family[data-family="${CSS.escape(f.id)}"] .create-state`));
    if (!going.length || rows.includes(null)) { render(); return; }
    rows.forEach((row, i) => { if (row.textContent !== going[i].state) row.textContent = going[i].state; });
  };
  setupTimer = setInterval(look, 3000);
  look();
}

// ---------------------------------------------------------------- library
function itemRow(it) {
  const name = it.title || '(untitled)';
  const sub = [it.kind, it.model, it.voice_name ? `voice: ${it.voice_name}` : '', `${(it.seconds || 0).toFixed(1)} s`, ago(it.created)].filter(Boolean).join(' · ');
  return h('div.cra-item', { dataset: { id: it.id } },
    h('div.cra-item-head', h('div.grow', h('div.body-m.cra-title', name), h('div.body-s.muted', sub)),
      h('a.btn.icon', { href: it.url + '?download=1', download: '', title: 'Download WAV', 'aria-label': `Download ${name} as WAV` }, icon('download')),
      it.m4a_url ? h('a.btn.text.small', { href: it.m4a_url + '&download=1', download: '', title: 'Download M4A (smaller)' }, 'M4A') : null,
      h('button.btn.icon', { title: 'Delete', 'aria-label': `Delete ${name}`, onclick: () => library.remove(it) }, icon('delete'))),
    h('audio.cra-audio', { controls: true, preload: 'none', src: it.url, 'aria-label': `Play ${name}` }),
    it.lyrics ? h('details.body-s', h('summary', 'Lyrics'), h('pre.cra-pre', it.lyrics)) : null);
}

export default { id: 'audio', label: 'Music', icon: 'vital_signs', order: 40, available, mount, hide, redraw: () => render() };
