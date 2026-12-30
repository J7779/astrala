// One Hugging Face repo in the "Find a model" window: what it is, whether it fits, which version to take, and Download.
// Simple mode offers the suggested version with the others one click away; Advanced shows every choice at once.

import { h, icon, put, S, api, bytes } from '../../core.js';
import { toast, select, field, emptyState } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { TASK_LABEL } from './describe.js';
import { pollJobs, startDownload } from './downloads.js';

const FIT = { ok: ['ok', 'fits in memory'], tight: ['warn', 'tight fit'], 'too-large': ['err', 'too large for this computer'] };
const fitChip = (f) => (FIT[f] ? h('span.chip.small.static.' + FIT[f][0], FIT[f][1]) : null);
const installedChip = () => h('span.chip.small.static.ok', 'installed');
const RUNS = ['gguf', 'mlx', 'embedding', 'stt', 'image', 'video', 'reranker'];
const PURPOSE = { gguf: 'A chat model.', mlx: 'A chat model.', embedding: 'Lets knowledge bases find text by meaning. Not a chat model.', stt: 'Turns speech into text.', image: 'Makes pictures.', video: 'Makes videos.', reranker: 'Improves knowledge base search. Not a chat model.' };
const canRunMlx = () => S.providers.some((p) => p.kind === 'mlx');

/** Files that only help another model: the vision part (mmproj-*) and draft models that speed up replies. They are never
 *  offered as a model of their own. The server sorts them too; this also covers the newer draft names. */
export const helperRole = (path) => {
  const name = path.split('/').pop().toLowerCase();
  return name.includes('mmproj') ? 'mmproj' : /^(mtp|draft|dflash|eagle\d*)-/.test(name) || name.includes('-draft') ? 'draft' : null;
};
/** The versions to choose from, and which one to suggest: the recommended entry's, the server's, then the usual ones. */
function versions(d, suggested) {
  const list = (d.quants || []).filter((q) => !helperRole(q.files[0] || ''));
  const best = list.find((q) => q.label === suggested) || list.find((q) => q.recommended) || list.find((q) => q.label === 'Q4_K_M') || list.filter((q) => q.fit === 'ok').at(-1) || list[0];
  return { list, best };
}

function detected(d) {
  switch (d.type) {
    case 'gguf': return 'Detected: GGUF → llama.cpp';
    case 'mlx': return 'Detected: MLX → runs in-process';
    case 'embedding': return 'Detected: embedding model';
    case 'stt': return 'Detected: speech-to-text → whisper.cpp (ggml-*.bin files)';
    case 'tts': return 'Detected: text-to-speech · not runnable here (local text-to-speech was removed)';
    case 'image': return `Detected: ${d.edit ? 'image generation and editing' : 'image generation'} → stable-diffusion.cpp`;
    case 'video': return 'Detected: video generation → stable-diffusion.cpp';
    case 'reranker': return 'Detected: reranker → llama.cpp';
    default: return d.task && d.task !== 'chat' ? `Detected: ${TASK_LABEL[d.task] || d.task} · not runnable here` : 'Not supported';
  }
}
function head(id, d) {
  const plain = !isAdvanced() && RUNS.includes(d.type);
  const senses = `${d.vision ? ' Includes vision support.' : ''}${d.audio ? ' Takes audio input.' : ''}`;
  return h('div.col.gap8',
    h('div.row.gap8.wrap', h('h3.title-l.ellipsis.grow', id.split('/')[1]), h('a.btn.small.text', { href: `https://huggingface.co/${id}`, target: '_blank', rel: 'noopener noreferrer' }, icon('open_in_new'), plain ? 'About this model' : 'Model card')),
    h('div.body-s.muted', plain ? `By ${id.split('/')[0]} on Hugging Face` : id.split('/')[0]),
    plain ? h('div.body-m', `${d.embedding ? PURPOSE.embedding : PURPOSE[d.type]}${d.vision ? ' It can see pictures.' : ''}${d.audio ? ' It can hear audio.' : ''}`)
      : h('div.banner' + (d.type === 'unsupported' ? '.warn' : '.info'), icon(d.type === 'unsupported' ? 'block' : 'verified_user'), h('div', h('b', detected(d)), h('div.body-s', `${d.reason}${senses}`))),
    d.type === 'mlx' && !canRunMlx() ? h('div.banner.warn', icon('warning'), 'This copy of Astrala cannot run MLX models. Look for a GGUF version of the same model.') : null,
    d.type === 'gguf' && d.embedding ? h('div.banner.warn', icon('info'), 'Knowledge bases do not use GGUF embedding models that Astrala downloads. Pick a sentence-transformers model instead.') : null,
    d.gated ? h('div.banner.warn', icon('lock'), 'This repo is gated. Accept its terms on Hugging Face and add your access token in Settings → Downloads.') : null,
    d.skipped_unsafe?.length ? h('div.body-s.muted', `${d.skipped_unsafe.length} file${d.skipped_unsafe.length === 1 ? ' is' : 's are'} left out of the download (pickle or code files). Astrala only loads safetensors and GGUF weights and never runs code that comes with a model.`) : null);
}

/** The list of versions and the Download button. `extras()`: the helper files to fetch as well; `start(body)`: download. */
function versionPicker(id, d, { suggested, picked, onPick, extras = () => [], extraControls = [], note = null, start }) {
  const { list, best } = versions(d, suggested);
  if (!list.length) return emptyState('block', 'Nothing to run here', 'This repo only has helper files for another model.');
  let pick = list.find((q) => q.files[0] === picked) || best;
  const full = isAdvanced();
  const rows = h('div.quant-list', { role: 'radiogroup', 'aria-label': 'Version' });
  const summary = h('div.row.gap8.wrap');
  const label = h('span');
  const update = () => {
    for (const r of rows.children) r.classList.toggle('on', r.dataset.quant === pick.files[0]);
    summary.textContent = '';
    put(summary, h('span.title-m', bytes(pick.size)), h('span.body-s.muted', pick === best ? `Suggested version (${pick.label})` : `Version ${pick.label}`), fitChip(pick.fit), pick.installed ? installedChip() : null);
    label.textContent = `${pick.installed ? 'Download again' : 'Download'} · ${bytes(pick.size + extras().reduce((t, x) => t + x.size, 0))}`;
  };
  for (const q of list) {
    put(rows, h('label.quant-row', { dataset: { quant: q.files[0] } }, h('input', { type: 'radio', name: 'quant', checked: q === pick, onchange: () => { pick = q; onPick?.(q.files[0]); update(); } }),
      h('span.mono.title-s', q.label), q === best ? h('span.chip.small.static.tonal', 'suggested') : null, q.installed ? installedChip() : null,
      h('span.grow'), fitChip(q.fit), h('span.body-s.muted.mono', bytes(q.size) + (q.files.length > 1 ? ` · ${q.files.length} parts` : ''))));
  }
  for (const c of extraControls) c.addEventListener('change', update);
  update();
  const choices = [h('div.section-title', 'Choose a quantization'), rows, ...extraControls];
  return h('div.col.gap12',
    full ? choices : [summary, list.length > 1 || extraControls.length ? h('details.mp-more', h('summary', list.length > 1 ? 'Other versions' : 'Options'),
      h('div.col.gap8', list.length > 1 ? h('p.body-s.muted', 'Smaller versions need less memory and are a little less accurate.') : null, rows, extraControls)) : null],
    note, h('div.row', h('span.grow'), h('button.btn.filled', { onclick: () => start({ repo: id, files: [...pick.files, ...extras().map((x) => x.path)] }) }, icon('download'), label)));
}

function chatModel(id, d, choice) {
  const helpers = (d.quants || []).filter((q) => helperRole(q.files[0] || '') === 'draft').map((q) => ({ path: q.files[0], size: q.size }));
  const vision = d.mmproj || []; const drafts = [...(d.drafts || []), ...helpers];
  let mm = vision[0] || null; let draft = null;
  const option = (m) => ({ value: m.path, label: `${m.path} (${bytes(m.size)})` });
  const mmField = vision.length ? field('Vision projector (mmproj)', select([{ value: '', label: 'No vision projector (text only)' }, ...vision.map(option)], mm.path, (v) => { mm = vision.find((m) => m.path === v) || null; }), 'Downloaded alongside the model so it can read images.') : null;
  const draftField = drafts.length && isAdvanced() ? field('Draft model', select([{ value: '', label: 'No draft model' }, ...drafts.map(option)], '', (v) => { draft = drafts.find((m) => m.path === v) || null; }), 'Optional. Can make replies faster; it is set under Startup settings → Speculative decoding.') : null;
  return versionPicker(id, d, { ...choice, extras: () => [mm, draft].filter(Boolean), extraControls: [mmField, draftField].filter(Boolean), start: startDownload,
    note: mm && !isAdvanced() ? h('div.body-s.muted', 'The download includes the part that lets it see pictures.') : null });
}
function wholeRepo(id, d, note, start = startDownload) {
  const files = d.files || [];
  const list = h('div.file-list', files.slice(0, 40).map((f) => h('div.row', h('span.grow.mono.body-s.ellipsis', f.path), h('span.body-s.muted.mono', bytes(f.size)))));
  return h('div.col.gap12',
    h('div.row.gap8.wrap', h('span.title-m', bytes(d.total)), h('span.body-s.muted', `${files.length} files`), fitChip(d.fit), d.installed ? installedChip() : null),
    isAdvanced() ? list : h('details.mp-more', h('summary', 'Show files'), list), note,
    h('div.row', h('span.grow'), h('button.btn.filled', { onclick: () => start({ repo: id }) }, icon('download'), `${d.installed ? 'Download again' : 'Download'} · ${bytes(d.total)}`)));
}
/** Diffusion weights for stable-diffusion.cpp: the picked version (or the repo's weights) from this repo, then the
 *  family's companion files (VAE, text encoder, vision encoder) from its pinned bundle, so the model is ready on the
 *  Create page without a second trip. */
function diffusionModel(id, d, choice) {
  const companions = async () => {
    if (!d.family) return;
    try {
      const r = await api(d.type === 'video' ? '/api/videogen/setup' : '/api/imagegen/setup', 'POST', { what: 'models', family: d.family, companions_only: true });
      const n = (r.downloads || []).filter(Boolean).length;
      toast(n ? `Also downloading ${n} companion file${n === 1 ? '' : 's'} (VAE, text encoder) for this model.` : 'Its companion files (VAE, text encoder) are already here.');
      pollJobs();
    } catch (e) { toast(`The model is downloading, but its companion files were not: ${e.message}. Download them from the Create page.`, { error: true }); }
  };
  const start = async (body) => { if (await startDownload(body)) await companions(); };
  const note = h('div.body-s.muted', d.family
    ? 'Download also fetches the companion files this family needs (VAE, text encoder), once; files shared with other models are not fetched again. When they are in, the model appears on the Create page.'
    : 'This model needs companion files (VAE, text encoder) that Astrala has no pinned download for: add them to the model folder from the family\'s own repos.');
  return d.quants?.length ? versionPicker(id, d, { ...choice, note, start }) : wholeRepo(id, d, note, start);
}

/** Read a repo and draw it into `box`. `suggested`: the version to suggest, by label; `picked` / `onPick`: the version the
 *  person chose, by file, kept when the view is redrawn; `current()`: whether this repo is still the one being looked at. */
export async function repoView(box, id, { suggested = null, picked = null, onPick, current }) {
  const choice = { suggested, picked, onPick };
  const fill = (...nodes) => { box.textContent = ''; put(box, ...nodes); };
  fill(h('div.empty', h('span.spinner'), h('div.body-m', 'Reading the repository…')));
  let d;
  try { d = await api(`/api/hub/repo?id=${encodeURIComponent(id)}`); } catch (e) { if (current()) fill(emptyState('error', 'Could not read this repo', e.message)); return; }
  if (!current()) return;
  fill(head(id, d), d.type === 'gguf' ? chatModel(id, d, choice) : d.type === 'image' || d.type === 'video' ? diffusionModel(id, d, choice)
    : ['mlx', 'embedding', 'stt', 'tts'].includes(d.type) ? wholeRepo(id, d) : null);
}
