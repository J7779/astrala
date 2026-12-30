// Settings → Memory & performance (package modelsx): will-it-fit and RAM budget, memory pressure, battery, preload
// schedule, benchmark, arena, library notes / disk usage / updates / import, chat templates, routing and fallback,
// LoRA adapters for llama.cpp models. Backend: feat_modelsx (cpp/src/feat_modelsx). Admin-only parts are hidden for
// others.
// Simple mode shows memory in short and the disk usage; everything else, and every setting that is not at its default
// value, is behind "More options" or Advanced mode. Parts are hidden, not left out, so switching loses no input.

import { h, icon, api, BOOT, put, on, loadCss, dateTime, num } from '../core.js';
import { toast, toastError, dialog, confirmDialog, select, switchEl, tabs, progress, emptyState } from '../ui.js';
import { isAdvanced } from '../mode.js';

const isServer = () => (BOOT.config || {}).mode === 'server';
const isAdmin = () => !isServer() || !!(BOOT.me && (BOOT.me.role === 'admin' || BOOT.me.is_admin));
const gb = (b) => (b == null ? '–' : `${(b / 1e9).toFixed(1)} GB`);
const VERDICT = { ok: ['ok', 'fits'], tight: ['warn', 'tight fit'], 'too-large': ['err', 'too large'], remote: ['', 'not managed here'], unknown: ['', 'unknown'] };
const vChip = (v) => { const [c, t] = VERDICT[v] || VERDICT.unknown; return h('span.mx-chip' + (c ? '.' + c : ''), t); };

let box = null, bar = null, pane = null, moreBtn = null, tab = 'memory', models = [], S = {}, more = false, offMode = null;

// ------------------------------------------------------------------ what Simple mode leaves out
const parts = new Map();   // node → () => boolean: show it in Simple mode too
/** Mark a node as an advanced part. `force` is asked again on every update, so a changed setting stays in view. */
const adv = (node, force = () => false) => { parts.set(node, force); return node; };
const showAll = () => isAdvanced() || more;
function applyMode() {
  for (const [node, force] of parts) {
    if (box.contains(node)) node.hidden = !showAll() && !force(); else parts.delete(node);
  }
  moreBtn.hidden = isAdvanced() || more;
}
/** Which tabs Simple mode shows: the first two, the open one, and routing when it changes which model answers. */
const TABS = [{ id: 'memory', label: 'Memory', icon: 'memory' }, { id: 'bench', label: 'Benchmark', icon: 'speed' },
  { id: 'arena', label: 'Arena', icon: 'swap_horiz' }, { id: 'library', label: 'Library', icon: 'inventory_2' },
  { id: 'templates', label: 'Templates & routing', icon: 'route' }, { id: 'lora', label: 'LoRA adapters', icon: 'model_training' }];
const usualTab = (id) => id === 'memory' || id === 'library' || id === tab || (id === 'templates' && !!(S.routing?.enabled || S.fallback?.length));

export const section = {
  id: 'modelsx', label: 'Memory & performance', icon: 'speed',
  render() {
    loadCss('/static/css/modelsx.css');
    parts.clear(); more = false;
    pane = h('div.mx-pane');
    bar = tabs(TABS.filter((t) => t.id !== 'lora' || isAdmin()), tab, (id) => { tab = id; draw(); });
    moreBtn = h('button.btn.text.mx-more', { type: 'button', onclick: () => { more = true; applyMode(); } }, icon('expand_more'), 'More options');
    box = h('div.col.gap16.mx-sec', bar, pane, moreBtn);
    for (const b of bar.children) adv(b, () => usualTab(b.dataset.id));
    applyMode();
    offMode?.();
    offMode = on('mode', () => { if (live()) applyMode(); });
    init();
    return box;
  },
};

async function init() {
  try {
    models = (await api('/api/models')).models.filter((m) => !m.embedding && !m.missing);
    if (isAdmin()) S = await api('/api/modelsx/settings');
  } catch (e) { toastError(e); }
  draw();
}

const modelOptions = (blank = '(none)') => [{ value: '', label: blank }, ...models.map((m) => ({ value: m.id, label: m.label || m.id }))];
const live = () => box && box.isConnected;

function draw() {
  if (!live()) return;
  pane.textContent = '';
  const fn = { memory: drawMemory, bench: drawBench, arena: drawArena, library: drawLibrary, templates: drawTemplates, lora: drawLoraTab }[tab];
  fn(pane);
  applyMode();
}

function card(title, ...kids) { return h('section.mx-card', h('h4.title-s', title), ...kids); }
function row(label, control, help) { return h('label.mx-row', h('span.mx-lab', label), control, help ? h('span.body-s.muted.mx-help', help) : null); }

// ------------------------------------------------------------------ memory
async function drawMemory(el) {
  const status = h('div.mx-status', h('span.muted', 'Reading memory…'));
  const fitBox = h('div.col.gap8');
  put(el, card('Now', status), card('Will it fit?', fitCalculator(fitBox), fitBox), adv(card('Hugging Face model', hfEstimator())));
  applyMode();
  try {
    const st = await api('/api/modelsx/status');
    status.textContent = '';
    const mem = st.memory || {};
    put(status, adv(h('span.mx-chip.' + ({ normal: 'ok', warn: 'warn', critical: 'err' }[st.pressure.level] || ''), `pressure: ${st.pressure.level}`), () => st.pressure.level !== 'normal'),
      h('span', `RAM ${gb(mem.used)} used of ${gb(mem.total)}`),
      h('span', `one model may use ${gb(st.limit)} (${st.limit_reason})`),
      st.power && st.power.has_battery ? h('span.mx-chip', st.power.on_battery ? `on battery ${st.power.percent ?? ''}%` : 'on power') : null);
  } catch (e) { status.textContent = e.message; }
  if (isAdmin()) await drawMemorySettings(el);
  applyMode();
}

function fitCalculator(out) {
  const m = select(modelOptions('Choose a model'), '', () => run());
  const ctx = h('input', { type: 'number', min: 512, step: 1024, placeholder: 'default', 'aria-label': 'Context tokens', style: { width: '120px' }, onchange: () => run() });
  async function run() {
    out.textContent = '';
    if (!m.value) return;
    try {
      const f = await api(`/api/modelsx/fit?model=${encodeURIComponent(m.value)}${ctx.value ? '&context=' + Number(ctx.value) : ''}`);
      const sizes = [['weights', f.weights], ['KV cache', f.kv], ['projector', f.projector], ['draft', f.draft], ['LoRA', f.lora], ['overhead', f.overhead]].filter((p) => p[1]);
      put(out, h('div.mx-fit', vChip(f.verdict), h('b', gb(f.total)), h('span.muted', `at ${num(f.context)} tokens · limit ${gb(f.limit)} (${f.limit_reason})`),
        f.factor !== 1 ? adv(h('span.muted', `calibrated ×${f.factor} from ${f.samples} measured load(s)`)) : null,
        f.approximate ? h('span.muted', 'approximate') : null),
      adv(h('div.mx-bars', sizes.map(([k, v]) => h('div.mx-bar', h('span', k), h('i', { style: { width: `${Math.max(2, (v / f.raw) * 100)}%` } }), h('span.mono', gb(v)))))));
      applyMode();
      if (isAdmin() && f.managed) {
        put(out, h('div.row.gap8', h('button.btn.small.tonal', { type: 'button', onclick: async () => {
          try {
            const a = await api(`/api/modelsx/autocontext?model=${encodeURIComponent(m.value)}`);
            if (!a.context) { toast(a.note); return; }
            if (await confirmDialog({ title: 'Auto-size context', message: `Save ${num(a.context)} tokens as this model's default context? It fits in ${gb(a.free)}.`, confirm: 'Save' })) {
              await api('/api/models/context', 'PUT', { model: m.value, context: a.context }); ctx.value = a.context; run(); toast('Saved');
            }
          } catch (e) { toastError(e); }
        } }, icon('compress'), 'Auto-size context to free memory')));
      }
    } catch (e) { put(out, h('span.mx-err', e.message)); }
  }
  return h('div.row.gap8.wrap', m, ctx);
}

function hfEstimator() {
  const input = h('input', { type: 'text', placeholder: 'owner/repo (GGUF or MLX)', 'aria-label': 'Hugging Face repo', style: { flex: '1 1 220px' } });
  const out = h('div.col.gap4');
  const go = async () => {
    out.textContent = '';
    if (!/^[\w.-]+\/[\w.-]+$/.test(input.value.trim())) { toast('Enter a repo id such as owner/name'); return; }
    if (!isAdmin()) { put(out, h('span.muted', 'Only an administrator can look up repos on Hugging Face.')); return; }
    put(out, progress(null));
    try {
      const d = await api(`/api/hub/repo?id=${encodeURIComponent(input.value.trim())}`);
      const items = d.quants ? d.quants.map((q) => ({ id: q.label, size: q.size })) : [{ id: d.id, size: d.total }];
      const r = await api('/api/modelsx/fit/sizes', 'POST', { items });
      out.textContent = '';
      put(out, ...r.items.map((it, i) => h('div.mx-fit', vChip(it.verdict), h('b', it.id), h('span.muted', `about ${gb(it.total)} with ${num(it.context)} tokens (file ${gb(items[i].size)})`))));
    } catch (e) { out.textContent = ''; put(out, h('span.mx-err', e.message)); }
  };
  return h('div.col.gap8', h('div.row.gap8.wrap', input, h('button.btn.tonal', { type: 'button', onclick: go }, icon('data_usage'), 'Estimate')), out);
}

async function drawMemorySettings(el) {
  try { S = await api('/api/modelsx/settings'); } catch (e) { toastError(e); return; }
  const save = async (patch) => { try { S = await api('/api/modelsx/settings', 'PUT', patch); toast('Saved'); applyMode(); } catch (e) { toastError(e); } };
  const num_ = (v, k, step = 0.5) => h('input', { type: 'number', step, min: 0, value: v, style: { width: '110px' }, 'aria-label': k, onchange: (e) => save({ [k]: Number(e.target.value) }) });
  const pairOut = h('div.body-s.muted');
  const helper = select(modelOptions(), S.helper_model, async (v) => { await save({ helper_model: v }); pair(); });
  async function pair() {
    pairOut.textContent = '';
    let main = (models[0] || {}).id;
    try { main = (await api('/api/status')).default_model || main; } catch {}
    if (!S.helper_model || !main || main === S.helper_model) return;
    try {
      const p = await api(`/api/modelsx/fit/pair?main=${encodeURIComponent(main)}&helper=${encodeURIComponent(S.helper_model)}`);
      put(pairOut, `Main + helper need about ${gb(p.need)}. `, p.budget_gb >= p.suggested_budget_gb ? 'The budget lets both stay loaded.' :
        h('button.btn.small.text', { type: 'button', onclick: () => save({ memory_budget_gb: p.suggested_budget_gb }).then(draw) }, `Set the budget to ${p.suggested_budget_gb} GB so both stay loaded`));
    } catch (e) { pairOut.textContent = e.message; }
  }
  put(el, card('Limits',
    row('When a model would not fit', select([{ value: 'warn', label: 'Warn and load' }, { value: 'refuse', label: 'Refuse to load' }, { value: 'off', label: 'Do nothing' }], S.fit_mode, (v) => save({ fit_mode: v }))),
    adv(row('Memory budget (GB)', num_(S.memory_budget_gb, 'memory_budget_gb'), '0 = one model at a time. Above 0, models that fit together stay loaded together.'), () => S.memory_budget_gb > 0),
    adv(row('Share of RAM one model may use', num_(S.ram_fraction, 'ram_fraction', 0.05), 'Used when no budget is set (macOS lets the GPU use about 75%).'), () => S.ram_fraction !== 0.75),
    adv(row('Helper model', helper, 'A small model for titles and subagents that can stay next to the main one.'), () => !!S.helper_model), adv(pairOut, () => !!S.helper_model)),
  card('Automatic',
    row('Unload idle models under memory pressure', switchEl(S.pressure_unload, (v) => save({ pressure_unload: v }), { label: 'Unload idle models under memory pressure' }), 'Frees memory when the computer runs short of it.'),
    row('Battery mode', switchEl(S.battery_mode, (v) => save({ battery_mode: v }), { label: 'Battery mode' }), 'On battery, refuse larger models and prefer the battery model in Auto.'),
    adv(row('Largest model on battery (GB)', num_(S.battery_max_gb, 'battery_max_gb')), () => S.battery_mode || S.battery_max_gb !== 8),
    adv(row('Battery model', select(modelOptions(), S.battery_model, (v) => save({ battery_model: v }))), () => S.battery_mode || !!S.battery_model),
    adv(row('Auto-size context in Auto routing', switchEl(S.auto_context, (v) => save({ auto_context: v }), { label: 'Auto-size context' })), () => S.auto_context)),
  adv(card('Preload schedule', preloadEditor(save)), () => S.preload_enabled || S.preload?.length > 0), adv(card('Recent memory events', eventsBox())));
  pair();
}

function preloadEditor(save) {
  const list = h('div.col.gap4');
  const rows = (S.preload || []).map((e) => ({ ...e }));
  const DAYS = ['Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat', 'Sun'];
  const drawRows = () => {
    list.textContent = '';
    rows.forEach((e, i) => put(list, h('div.row.gap8.wrap.mx-prow',
      select(modelOptions('Choose a model'), e.model, (v) => { e.model = v; }),
      h('input', { type: 'time', value: e.time, 'aria-label': 'Time', onchange: (ev) => { e.time = ev.target.value; } }),
      h('span.mx-days', DAYS.map((d, k) => h('label', h('input', { type: 'checkbox', checked: e.days.includes(k), onchange: (ev) => { e.days = ev.target.checked ? [...e.days, k] : e.days.filter((x) => x !== k); } }), d))),
      h('button.icon-btn.small', { type: 'button', title: 'Remove', 'aria-label': 'Remove', onclick: () => { rows.splice(i, 1); drawRows(); } }, icon('close')))));
  };
  drawRows();
  return h('div.col.gap8', h('div.row.gap8', switchEl(S.preload_enabled, (v) => save({ preload_enabled: v }), { label: 'Preload at set times' }), h('span', 'Warm a model at set times (no days ticked = every day). It never pushes out a model in use.')),
    list, h('div.row.gap8', h('button.btn.small.text', { type: 'button', onclick: () => { rows.push({ model: '', time: '08:00', days: [] }); drawRows(); } }, icon('add'), 'Add time'),
      h('button.btn.small.tonal', { type: 'button', onclick: () => save({ preload: rows.filter((r) => r.model) }) }, 'Save schedule')));
}

function eventsBox() {
  const el = h('div.mx-events.body-s', h('span.muted', 'Loading…'));
  api('/api/modelsx/events?limit=20').then((r) => {
    el.textContent = '';
    const evs = [...r.events.map((e) => ({ t: e.ts, action: e.kind, model: e.model, detail: e.detail })),
      ...r.scheduler.filter((e) => e.action !== 'load').map((e) => ({ t: e.t, action: e.action + (e.reason ? ` (${e.reason})` : ''), model: e.model }))]
      .sort((a, b) => b.t - a.t).slice(0, 20);
    if (!evs.length) { put(el, h('span.muted', 'Nothing yet.')); return; }
    put(el, ...evs.map((e) => h('div.mx-ev', h('span.muted', dateTime(e.t)), h('b', e.action), h('span', e.model || ''))));
  }).catch((e) => { el.textContent = e.message; });
  return el;
}

// ------------------------------------------------------------------ benchmark
async function drawBench(el) {
  if (!isAdmin()) { put(el, emptyState('lock', 'Administrators only', 'A benchmark loads models and can push out others.')); return; }
  const m = select(modelOptions('Choose a model'), '');
  const job = h('div.mx-job');
  const table = h('div.mx-table-wrap');
  const runBtn = h('button.btn.filled', { type: 'button', onclick: async () => {
    if (!m.value) { toast('Choose a model'); return; }
    try { await api('/api/modelsx/bench', 'POST', { model: m.value }); poll(); } catch (e) { toastError(e); }
  } }, icon('play_arrow'), 'Benchmark');
  put(el, card('Run', h('p.body-s.muted', 'Loads the model cold, then measures time to first token, prompt processing and generation speed on a short and a long fixed prompt, and peak memory. Runs through the normal queue: chats are never pushed aside mid-reply.'),
    h('div.row.gap8.wrap', m, runBtn), job), card('Comparison (latest run per model)', table));
  async function poll() {
    if (!live()) return;
    let r;
    try { r = await api('/api/modelsx/bench'); } catch (e) { toastError(e); return; }
    job.textContent = '';
    const j = r.job;
    if (j && j.state === 'running') {
      put(job, progress(null), h('span.body-s', `${j.model}: ${j.step}`), h('button.btn.small.text', { type: 'button', onclick: () => api('/api/modelsx/bench/cancel', 'POST', {}) }, 'Cancel'));
      runBtn.disabled = true;
      setTimeout(poll, 1000);
    } else {
      runBtn.disabled = false;
      if (j && j.state === 'error') put(job, h('span.mx-err', j.error));
    }
    drawTable(table, r.table);
  }
  poll();
}

function drawTable(el, rows) {
  el.textContent = '';
  if (!rows.length) { put(el, h('span.body-s.muted', 'No benchmarks yet.')); return; }
  const f = (v, d = 1) => (v == null ? '–' : Number(v).toFixed(d));
  put(el, h('table.mx-table', h('thead', h('tr', ['Model', 'Quant', 'Load s', 'TTFT s', 'Prompt t/s (long)', 'Gen t/s', 'Gen t/s (long)', 'Peak', 'When'].map((t) => h('th', t)))),
    h('tbody', rows.map((r) => h('tr', h('td', r.model.split('::').pop()), h('td', r.quant || ''), h('td', f(r.load_s)), h('td', f(r.ttft_short, 2)),
      h('td', f(r.pp_long, 0)), h('td', f(r.tg_short)), h('td', f(r.tg_long)), h('td', gb(r.peak_bytes)), h('td', dateTime(r.ts)))))));
}

// ------------------------------------------------------------------ arena
function drawArena(el) {
  put(el, card('Blind arena', h('p.body-s.muted', 'The same prompt goes to two models picked at random from your pool, one after another. Their names stay hidden until you vote. Your votes build a personal leaderboard.'),
    h('button.btn.filled', { type: 'button', onclick: openArena }, icon('swap_horiz'), 'Open the arena')));
}

export async function openArena() {
  const host = h('div.mx-arena-host');
  const mod = await import('../pages/arena.js');
  dialog({ title: 'Arena', iconName: 'swap_horiz', body: host, size: 'large', className: 'mx-arena-dialog', onClose: () => mod.hide() });
  await mod.mount(host);
}

// ------------------------------------------------------------------ library
async function drawLibrary(el) {
  const notesBox = h('div.col.gap4');
  let notes = [];
  put(el, adv(card('Favourites, tags, notes and aliases', notesBox), () => !isAdmin() || notes.length > 0));   // without the rest, it is all this tab has
  try { notes = (await api('/api/modelsx/notes')).notes; } catch (e) { toastError(e); }
  const byModel = Object.fromEntries(notes.map((n) => [n.model, n]));
  const sorted = [...models].sort((a, b) => (byModel[b.id]?.favorite ? 1 : 0) - (byModel[a.id]?.favorite ? 1 : 0));
  put(notesBox, ...sorted.slice(0, 200).map((m) => noteRow(m, byModel[m.id] || { favorite: false, tags: [], note: '', alias: '' })));
  applyMode();
  if (!isAdmin()) return;
  const disk = h('div.col.gap8', h('span.muted', 'Measuring…'));
  const upd = h('div.col.gap4', h('button.btn.tonal', { type: 'button', onclick: () => checkUpdates(upd) }, icon('refresh'), 'Check for newer revisions'));
  const imp = h('div.col.gap4', h('span.muted', 'Looking for Ollama and LM Studio models…'));
  put(el, card('Disk usage', disk), adv(card('Updates', upd)), card('Import from Ollama / LM Studio', imp));
  applyMode();
  drawDisk(disk, 30);
  drawImport(imp);
}

function noteRow(m, n) {
  const star = h('button.icon-btn.small' + (n.favorite ? '.on' : ''), { type: 'button', title: 'Favourite', 'aria-label': `Favourite ${m.label || m.id}`, 'aria-pressed': String(!!n.favorite),
    onclick: () => { n.favorite = !n.favorite; star.classList.toggle('on', n.favorite); star.setAttribute('aria-pressed', String(n.favorite)); save(); } }, icon('star'));
  const alias = h('input', { type: 'text', value: n.alias || '', placeholder: 'alias', maxlength: 80, 'aria-label': 'Alias', onchange: (e) => { n.alias = e.target.value; save(); } });
  const tags = h('input', { type: 'text', value: (n.tags || []).join(', '), placeholder: 'tags, comma separated', 'aria-label': 'Tags',
    onchange: (e) => { n.tags = e.target.value.split(',').map((t) => t.trim()).filter(Boolean).slice(0, 20); save(); } });
  const note = h('input', { type: 'text', value: n.note || '', placeholder: 'note', maxlength: 4000, 'aria-label': 'Note', onchange: (e) => { n.note = e.target.value; save(); } });
  async function save() { try { await api('/api/modelsx/notes', 'PUT', { model: m.id, ...n }); } catch (e) { toastError(e); } }
  return h('div.mx-note', star, h('span.mx-mname', { title: m.id }, m.label || m.id), alias, tags, note);
}

async function drawDisk(el, days) {
  let d;
  try { d = await api(`/api/modelsx/disk?days=${days}`); } catch (e) { el.textContent = e.message; return; }
  el.textContent = '';
  const del = async (m) => {
    if (m.external) { toast('Imported models are only referenced; remove them in Ollama or LM Studio.'); return; }
    if (!(await confirmDialog({ title: `Delete ${m.name}?`, message: `${gb(m.size)} of model files are deleted from disk. This cannot be undone.`, confirm: 'Delete', danger: true }))) return;
    try { const r = await api('/api/models/delete', 'POST', { type: m.type, name: m.name, confirm: m.name }); toast(`Freed ${gb(r.freed)}`); drawDisk(el, days); } catch (e) { toastError(e); }
  };
  const daysIn = h('input', { type: 'number', min: 1, value: days, style: { width: '80px' }, 'aria-label': 'Days unused', onchange: (e) => drawDisk(el, Number(e.target.value) || 30) });
  put(el, h('div.row.gap8.wrap', h('b', `${gb(d.total)} in ${d.models.length} models`), h('span.muted', 'Unused for'), daysIn, h('span.muted', 'days')),
    d.duplicates.length ? h('div.col.gap4', h('b.body-s', 'Duplicates'), ...d.duplicates.slice(0, 20).map((x) => h('div.body-s', `${x.file || x.repo}: ${x.models.join(', ')} — ${gb(x.wasted)} could be freed`))) : null,
    h('table.mx-table', h('thead', h('tr', ['Model', 'Type', 'Size', 'Last used', ''].map((t) => h('th', t)))),
      h('tbody', d.models.slice(0, 200).map((m) => h('tr' + (d.unused.some((u) => u.name === m.name) ? '.mx-unused' : ''),
        h('td', { title: m.root || '' }, m.name), h('td', m.type + (m.external ? ' (ref)' : '')), h('td', gb(m.size)),
        h('td', m.last_used ? `${m.days_unused} d ago` : 'never'),
        h('td', m.external ? null : h('button.btn.small.text.danger', { type: 'button', onclick: () => del(m) }, 'Delete')))))));
}

async function checkUpdates(el) {
  el.textContent = '';
  put(el, progress(null));
  try {
    const r = await api('/api/modelsx/updates');
    el.textContent = '';
    const newer = r.repos.filter((x) => x.update);
    put(el, h('span', newer.length ? `${newer.length} of ${r.repos.length} repos have a newer revision upstream:` : `All ${r.repos.length} repos are current.`),
      ...newer.map((x) => h('div.body-s', h('b', x.repo), ` local ${x.local.slice(0, 8)} → ${x.upstream.slice(0, 8)}`)),
      ...r.repos.filter((x) => x.error).slice(0, 10).map((x) => h('div.body-s.muted', `${x.repo}: ${x.error}`)));
  } catch (e) { el.textContent = e.message; }
}

async function drawImport(el) {
  let r;
  try { r = await api('/api/modelsx/import'); } catch (e) { el.textContent = e.message; return; }
  el.textContent = '';
  put(el, h('p.body-s.muted', 'Plain GGUF files found in Ollama and LM Studio folders can be used by llama.cpp without copying. Astrala only reads these folders.'));
  if (!r.items.length) { put(el, h('span.body-s.muted', 'No GGUF models found.')); return; }
  put(el, ...r.items.map((it) => h('div.row.gap8.mx-imp', h('span.mx-chip', it.source), h('span.grow', it.name), h('span.muted', gb(it.size)),
    it.imported ? h('span.mx-chip.ok', 'imported') : h('button.btn.small.tonal', { type: 'button', onclick: async () => {
      try { await api('/api/modelsx/import', 'POST', { path: it.path }); toast(`Added ${it.section}`); drawImport(el); } catch (e) { toastError(e); }
    } }, 'Import'))));
}

// ------------------------------------------------------------------ templates, routing, fallback
async function drawTemplates(el) {
  const m = select(modelOptions('Choose a model'), '', () => load());
  const info = h('div.body-s.muted');
  const ta = h('textarea.mx-tpl', { rows: 10, spellcheck: false, 'aria-label': 'Chat template' });
  const out = h('pre.mx-render', { 'aria-label': 'Rendered prompt' });
  const conv = h('textarea.mx-conv', { rows: 4, spellcheck: false, 'aria-label': 'Sample conversation (JSON)', placeholder: 'Sample conversation as JSON (empty = a built-in sample)' });
  let t = null;
  async function load() {
    out.textContent = ''; ta.value = ''; info.textContent = '';
    if (!m.value) return;
    try { t = await api(`/api/modelsx/template?model=${encodeURIComponent(m.value)}`); } catch (e) { toastError(e); return; }
    ta.value = (t.override_kind === 'file' ? t.override : t.template) || '';
    info.textContent = t.override_kind ? `Overridden (${t.override_kind}${t.override_kind === 'builtin' ? ': ' + t.override : ''}).` : (t.template ? 'The template from the model files.' : 'No template found in the model files.');
    if (t.note) info.textContent += ' ' + t.note;
    saveBtn.hidden = clearBtn.hidden = !(isAdmin() && t.can_override);
  }
  const render = async () => {
    let messages;
    if (conv.value.trim()) { try { messages = JSON.parse(conv.value); } catch { toast('The sample conversation is not valid JSON'); return; } }
    try { out.textContent = (await api('/api/modelsx/template/render', 'POST', { template: ta.value, messages })).text; } catch (e) { out.textContent = e.message; }
  };
  const saveBtn = h('button.btn.tonal', { type: 'button', hidden: true, onclick: async () => {
    try { const r = await api('/api/modelsx/template/override', 'PUT', { model: m.value, template: ta.value }); toast(r.reload_needed ? 'Saved. Reload the model to use it.' : 'Saved'); load(); } catch (e) { toastError(e); }
  } }, icon('save'), 'Use this template');
  const clearBtn = h('button.btn.text', { type: 'button', hidden: true, onclick: async () => {
    try { await api('/api/modelsx/template/override', 'PUT', { model: m.value, clear: true }); toast('Override removed'); load(); } catch (e) { toastError(e); }
  } }, 'Remove override');
  put(el, card('Chat template', h('div.row.gap8.wrap', m), info, ta, conv,
    h('div.row.gap8.wrap', h('button.btn.filled', { type: 'button', onclick: render }, icon('visibility'), 'Render'), saveBtn, clearBtn), out));
  if (isAdmin()) await drawRouting(el);
  put(el, card('Try the Auto choice', routeTester()));
}

async function drawRouting(el) {
  try { S = await api('/api/modelsx/settings'); } catch (e) { toastError(e); return; }
  const r = { ...S.routing };
  const fb = [...(S.fallback || [])];
  const save = async () => { try { S = await api('/api/modelsx/settings', 'PUT', { routing: r, fallback: fb.filter(Boolean) }); toast('Saved'); } catch (e) { toastError(e); } };
  const pick = (k) => select(modelOptions(), r[k], (v) => { r[k] = v; });
  const n = (k) => h('input', { type: 'number', min: 1, value: r[k], style: { width: '110px' }, 'aria-label': k, onchange: (e) => { r[k] = Number(e.target.value); } });
  const fbList = h('div.col.gap4');
  const drawFb = () => { fbList.textContent = ''; fb.forEach((x, i) => put(fbList, h('div.row.gap8', h('span.muted', `${i + 1}.`), select(modelOptions(), x, (v) => { fb[i] = v; }),
    h('button.icon-btn.small', { type: 'button', 'aria-label': 'Remove', onclick: () => { fb.splice(i, 1); drawFb(); } }, icon('close'))))); };
  drawFb();
  put(el, card('Routing rules (Auto)',
    row('Use Auto routing', switchEl(r.enabled, (v) => { r.enabled = v; }, { label: 'Use Auto routing' })),
    row('Default', pick('default')), row('When an image is attached', pick('vision')),
    row('Short questions', pick('small')), row('… up to tokens', n('small_max_tokens')),
    row('Long inputs', pick('long')), row('… from tokens', n('long_min_tokens')),
    h('b.body-s', 'Fallback chain when a model fails to load'), fbList,
    h('div.row.gap8', h('button.btn.small.text', { type: 'button', onclick: () => { if (fb.length < 8) { fb.push(''); drawFb(); } } }, icon('add'), 'Add fallback'),
      h('button.btn.tonal', { type: 'button', onclick: save }, 'Save rules'))));
}

function routeTester() {
  const text = h('input', { type: 'text', placeholder: 'A question', 'aria-label': 'Question', style: { flex: '1 1 220px' } });
  const img = h('input', { type: 'checkbox', 'aria-label': 'With an image' });
  const out = h('span.body-s');
  const go = async () => {
    try { const r = await api('/api/modelsx/route', 'POST', { text: text.value, has_image: img.checked }); out.textContent = r.model ? `${r.model} (${r.reason}${r.note ? ': ' + r.note : ''})${r.enabled ? '' : ' — Auto routing is off'}` : (r.note || 'No model'); } catch (e) { out.textContent = e.message; }
  };
  return h('div.col.gap8', h('div.row.gap8.wrap', text, h('label.row.gap4', img, 'image attached'), h('button.btn.tonal', { type: 'button', onclick: go }, 'Which model?')), out);
}

// ------------------------------------------------------------------ LoRA adapters (admin)
function drawLoraTab(el) {
  const lora = h('div.col.gap8');
  put(el, card('LoRA adapters (llama.cpp)', lora));
  drawLora(lora);
}

async function drawLora(el) {
  const llama = models.filter((m) => m.id.startsWith('llamacpp::'));
  const m = select([{ value: '', label: 'Choose a llama.cpp model' }, ...llama.map((x) => ({ value: x.id, label: x.label || x.id }))], '', () => load());
  const body = h('div.col.gap4');
  put(el, m, body);
  async function load() {
    body.textContent = '';
    let r;
    try { r = await api('/api/modelsx/lora' + (m.value ? `?model=${encodeURIComponent(m.value)}` : '')); } catch (e) { toastError(e); return; }
    if (!r.files.length) { put(body, h('span.body-s.muted', `No .gguf adapters in ${r.folder}.`)); return; }
    if (!m.value) { put(body, h('span.body-s.muted', `${r.files.length} adapter(s) in ${r.folder}.`)); return; }
    const att = Object.fromEntries((r.attached || []).map((a) => [a.file, a.scale]));
    const rows = r.files.map((f) => {
      const on = h('input', { type: 'checkbox', checked: f.file in att, 'aria-label': `Attach ${f.file}` });
      const sc = h('input', { type: 'number', step: 0.1, min: -4, max: 4, value: att[f.file] ?? 1, style: { width: '80px' }, 'aria-label': `Scale for ${f.file}` });
      put(body, h('div.row.gap8', on, h('span.grow', f.file), h('span.muted', gb(f.size)), sc));
      return { f, on, sc };
    });
    put(body, h('button.btn.tonal', { type: 'button', onclick: async () => {
      try {
        const res = await api('/api/modelsx/lora', 'PUT', { model: m.value, adapters: rows.filter((x) => x.on.checked).map((x) => ({ file: x.f.file, scale: Number(x.sc.value) })) });
        toast(res.reload_needed ? 'Saved. Reload the model to apply.' : 'Saved');
      } catch (e) { toastError(e); }
    } }, 'Save adapters'));
  }
  load();
}
