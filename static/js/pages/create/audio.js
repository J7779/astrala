// Create page tab "Audio": music and songs with ACE-Step 1.5 (acestep.cpp, run by the server as a child process) and
// the account's own audio library. Text-to-speech and custom voices were removed with MLX (no C++ engine for them
// yet); audio made with them earlier stays in the library. Server: cpp/src/feat_audio3d/audiogen.cpp.

import { h, icon, api, put, ago, loadCss } from '../../core.js';
import { toast, toastError, confirmDialog, field, emptyState, progress, select } from '../../ui.js';

const PAGE = 20;
let root = null; let st = null; let job = null; let poll = null;
let lib = { items: [], total: 0 }; let els = {};

async function available() {
  try { await api('/api/audiogen/status'); return true; } catch { return false; }
}

async function mount(el) {
  root = el;
  loadCss('/static/css/create-audio.css');
  await refresh();
}

function show() { if (job && !poll) startPoll(); }
function hide() { stopPoll(); }

async function refresh() {
  try {
    st = await api('/api/audiogen/status');
    const mine = await api('/api/audiogen/jobs');
    job = (mine.jobs || []).find((j) => j.status === 'queued' || j.status === 'running') || null;
  } catch (e) { toastError(e); return; }
  render();
  await loadLibrary();
  if (job) startPoll();
}

const models = (kind) => (st?.models || []).filter((m) => m.kind === kind);

function render() {
  if (!root) return;
  root.textContent = '';
  els = {};
  els.form = h('div.cra-form');
  els.progress = h('div.cra-progress');
  els.lib = h('div.cra-lib');
  els.more = h('div.cra-more');
  put(root, h('div.cra', els.form, els.progress, h('div.cra-lib-wrap', h('h3.title-s.cra-lib-head', 'Your audio'), els.lib, els.more)));
  put(els.form, musicForm());
  renderProgress();
}

// ---------------------------------------------------------------- model picker and setup
function modelSelect(kind, onChange) {
  const list = models(kind);
  const ready = list.filter((m) => m.ready);
  const opts = list.map((m) => ({ value: m.id, label: `${m.label}${m.tested ? '' : ' (installed, not tested)'}${m.ready ? '' : ' (not downloaded)'}` }));
  const sel = select(opts, (ready[0] || list[0] || {}).id, onChange, 'input.dense');
  [...sel.options].forEach((o) => { const m = list.find((x) => x.id === o.value); if (m && !m.ready) o.disabled = true; });
  return sel;
}

function setupRows(kind) {
  const missing = models(kind).filter((m) => !m.ready && m.repo);
  if (!missing.length) return null;
  return h('div.cra-setup',
    h('p.body-s.muted', st.can_setup ? 'Not downloaded yet (an administrator action):' : 'Not downloaded yet — ask an administrator to add:'),
    missing.map((m) => h('div.row.gap8.cra-setup-row', h('span.grow.body-s', h('b', m.label), ` · ${m.size_gb} GB · ${m.note || ''}`),
      m.setup ? h('span.body-s.muted', `${m.setup.state}: ${m.setup.detail || ''}`) : null,
      st.can_setup && (!m.setup || m.setup.state !== 'running') ? h('button.btn.tonal.small', { onclick: () => setup(m) }, icon('download'), 'Download') : null)));
}

async function setup(m) {
  try { await api('/api/audiogen/setup', 'POST', { model: m.id }); toast(`Downloading ${m.label}…`); } catch (e) { toastError(e); return; }
  const t = setInterval(async () => {
    try { st = await api('/api/audiogen/status'); } catch { clearInterval(t); return; }
    const s = st.models.find((x) => x.id === m.id);
    if (!s?.setup || s.setup.state !== 'running') { clearInterval(t); if (root?.isConnected) render(); }
  }, 3000);
}


// ---------------------------------------------------------------- music
function musicForm() {
  const list = models('music');
  if (!list.some((m) => m.ready)) return h('div.card.outlined', emptyState('vital_signs', 'No music model is downloaded', 'An administrator can download one here.'), setupRows('music'), recognised());
  els.model = modelSelect('music', () => musicOptions());
  els.caption = h('textarea.cra-text', { rows: 3, maxlength: st.limits.caption, placeholder: 'Style, instruments, mood, tempo, voice: e.g. "warm acoustic folk, finger-picked guitar, soft female vocals, 90 bpm"', 'aria-label': 'Music description' });
  els.lyrics = h('textarea.cra-text.cra-lyrics', { rows: 8, maxlength: st.limits.lyrics, placeholder: '[verse]\nFirst line of the verse\nSecond line\n\n[chorus]\nThe chorus line', 'aria-label': 'Lyrics' });
  els.tags = h('div.cra-tags', (st.lyric_tags || []).map((t) => h('button.chip', { type: 'button', onclick: () => insertTag(t) }, t)));
  els.instrumental = h('input', { type: 'checkbox', onchange: () => { els.lyricsBox.hidden = els.instrumental.checked; } });
  els.lyricsBox = h('div.cra-lyrics-box', field('Lyrics', els.lyrics, 'Section tags on their own lines; the model sings the lines under them.'), els.tags);
  els.instBox = h('label.row.gap8.body-m.cra-check', els.instrumental, 'Instrumental (no vocals)');
  els.duration = h('input.dense', { type: 'number', min: 5, step: 1, 'aria-label': 'Duration in seconds' });
  els.steps = h('input.dense', { type: 'number', min: 1, 'aria-label': 'Steps' });
  els.seed = h('input.dense', { type: 'number', min: -1, max: 2147483647, value: -1, 'aria-label': 'Seed (-1 = random)' });
  els.note = h('p.body-s.muted.cra-note');
  els.go = h('button.btn.filled', { onclick: submitMusic }, icon('auto_awesome'), 'Generate');
  const card = h('div.card.outlined.cra-card', field('Description', els.caption), els.instBox, els.lyricsBox, els.note,
    h('div.cra-controls', field('Model', els.model), field('Seconds', els.duration), field('Steps', els.steps), field('Seed', els.seed)),
    h('div.row.gap8.cra-actions', h('span.grow'), els.go), setupRows('music'), recognised());
  musicOptions();
  return card;
}

function musicOptions() {
  const m = models('music').find((x) => x.id === els.model.value);
  if (!m) return;
  els.instBox.hidden = !m.lyrics;
  els.lyricsBox.hidden = !m.lyrics || els.instrumental.checked;
  els.duration.max = m.max_duration; els.duration.value = m.default_duration;
  els.steps.max = m.max_steps; els.steps.value = m.steps;
  els.note.textContent = `${m.note} Up to ${m.max_duration} s per piece.${m.lyrics ? " The length is a maximum: a song ends when its lyrics have been sung." : ""}`;
}

function insertTag(t) {
  const ta = els.lyrics; const pos = ta.selectionStart ?? ta.value.length;
  const before = ta.value.slice(0, pos); const add = (before && !before.endsWith('\n') ? '\n' : '') + t + '\n';
  ta.value = before + add + ta.value.slice(pos); ta.focus(); ta.selectionStart = ta.selectionEnd = pos + add.length;
}

function recognised() {
  if (!st?.recognised?.length) return null;
  return h('details.cra-recognised', h('summary.body-s', 'Other song models (recognised, not runnable here)'),
    h('ul.body-s.muted', st.recognised.map((r) => h('li', h('b', r.name), ': ', r.reason))));
}

async function submitMusic() {
  const caption = els.caption.value.trim();
  if (!caption) { els.caption.focus(); return; }
  const m = models('music').find((x) => x.id === els.model.value);
  const body = { kind: 'music', model: m.id, caption, duration: Number(els.duration.value), steps: Number(els.steps.value), seed: Number(els.seed.value) };
  if (m.lyrics) body.lyrics = els.instrumental.checked ? '[instrumental]' : els.lyrics.value.trim();
  await submit(body);
}

// ---------------------------------------------------------------- jobs
async function submit(body) {
  if (job) { toast('One audio job at a time: wait for the current one or cancel it.'); return; }
  els.go.disabled = true;
  try { job = await api('/api/audiogen/jobs', 'POST', body); renderProgress(); startPoll(); }
  catch (e) { toastError(e); } finally { els.go.disabled = false; }
}

function startPoll() {
  stopPoll();
  poll = setInterval(async () => {
    if (!job) { stopPoll(); return; }
    try { job = await api(`/api/audiogen/jobs/${job.id}`); } catch { job = null; }
    renderProgress();
    if (!job || ['done', 'error', 'cancelled'].includes(job.status)) {
      stopPoll();
      if (job?.status === 'error') toast(job.error || 'The audio job failed.');
      if (job?.status === 'done') await loadLibrary();
      job = null; renderProgress();
    }
  }, 700);
}
function stopPoll() { if (poll) clearInterval(poll); poll = null; }

function renderProgress() {
  const box = els.progress;
  if (!box) return;
  box.textContent = '';
  if (!job || ['done', 'error', 'cancelled'].includes(job.status)) return;
  const frac = job.total ? job.done / job.total : null;
  const what = job.status === 'queued' ? `Waiting${job.position ? ` (#${job.position} in line)` : ''}…`
    : `${job.phase}${job.total ? ` · part ${Math.min(job.done + 1, job.total)} of ${job.total}` : ''}${job.seconds ? ` · ${Math.round(job.seconds)} s` : ''}`;
  put(box, h('div.card.outlined.cra-job', h('div.row.gap8', icon('vital_signs'), h('span.grow.body-m', h('b', job.kind === 'music' ? 'Making music' : 'Working'), ' · ', what),
    h('button.btn.text', { onclick: cancel }, icon('stop'), 'Cancel')), progress(frac),
  job.kind === 'music' && job.status === 'running' ? h('p.body-s.muted', `A ${job.duration} s piece can take several minutes; the page can be left open or closed.`) : null));
}

async function cancel() {
  if (!job) return;
  try { await api(`/api/audiogen/jobs/${job.id}/cancel`, 'POST'); } catch (e) { toastError(e); }
}

// ---------------------------------------------------------------- library
async function loadLibrary(append = false) {
  try {
    const r = await api(`/api/audiogen/items?limit=${PAGE}&offset=${append ? lib.items.length : 0}`);
    lib = { items: append ? [...lib.items, ...r.items] : r.items, total: r.total };
  } catch (e) { toastError(e); return; }
  renderLibrary();
}

function renderLibrary() {
  if (!els.lib) return;
  els.lib.textContent = ''; els.more.textContent = '';
  if (!lib.items.length) { put(els.lib, h('p.body-s.muted', 'Nothing yet. What you make is kept here, visible only to you.')); return; }
  for (const it of lib.items) put(els.lib, itemRow(it));
  if (lib.total > lib.items.length) put(els.more, h('button.btn.text', { onclick: () => loadLibrary(true) }, 'Show more'));
}

function itemRow(it) {
  const sub = [it.kind, it.model, it.voice_name ? `voice: ${it.voice_name}` : '', `${(it.seconds || 0).toFixed(1)} s`, ago(it.created)].filter(Boolean).join(' · ');
  return h('div.cra-item', { dataset: { id: it.id } },
    h('div.cra-item-head', h('div.grow', h('div.body-m.cra-title', it.title || '(untitled)'), h('div.body-s.muted', sub)),
      h('a.btn.icon', { href: it.url + '?download=1', download: '', title: 'Download WAV', 'aria-label': 'Download WAV' }, icon('download')),
      it.m4a_url ? h('a.btn.text.small', { href: it.m4a_url + '&download=1', download: '', title: 'Download M4A (smaller)' }, 'M4A') : null,
      h('button.btn.icon', { title: 'Delete', 'aria-label': 'Delete', onclick: () => delItem(it) }, icon('delete'))),
    h('audio.cra-audio', { controls: true, preload: 'none', src: it.url }),
    it.lyrics ? h('details.body-s', h('summary', 'Lyrics'), h('pre.cra-pre', it.lyrics)) : null);
}

async function delItem(it) {
  if (!await confirmDialog({ title: 'Delete this audio?', message: 'It is removed from your library.', confirm: 'Delete', danger: true })) return;
  try { await api(`/api/audiogen/items/${it.id}`, 'DELETE'); await loadLibrary(); } catch (e) { toastError(e); }
}


export default { id: 'audio', label: 'Music', icon: 'vital_signs', order: 40, available, mount, show, hide };
