// Settings → About & open source: the components Astrala ships with (name, purpose, licence, repository, installed
// version) — the attribution list of a commercial app. Read-only: Astrala is updated as one app (Settings → Updates).
// When the server runs from a source checkout with ASTRALA_MAINTAINER=1, the old per-component tools (check, version
// pick with preview, install, llama.cpp runtime, restart, history) appear under "Maintainer tools".
// A machine with no llama.cpp at all gets one button: install the pinned release (checksum verified).
// Backend: astrala/features/engines.py, logic astrala/engines.py. Admin-only.

import { h, icon, api, BOOT, put, loadCss, dateTime, bytes } from '../core.js';
import { toast, toastError, dialog, select, progress, emptyState } from '../ui.js';

const isServer = () => (BOOT.config || {}).mode === 'server';
const isAdmin = () => !isServer() || !!(BOOT.me && (BOOT.me.role === 'admin' || BOOT.me.is_admin));

let box = null;
let state = { components: [], kinds: [], policy: { can_change: false }, runtimes: [], job: null, boot: null, maintainer: false, llama: null };
let query = '';
let checking = new Set();
let events = null;
let needsRestart = false;
let maintOpen = false;
let llamaTimer = 0;

export const section = {
  id: 'engines', label: 'About & open source', icon: 'article',
  visible: isAdmin,
  onMode() {},   // the same in both modes; what was typed stays
  render() {
    loadCss('/static/css/engines.css');
    box = h('div.col.gap16.eng-sec', h('div.muted', 'Loading…'));
    load();
    return box;
  },
};

async function load() {
  try { state = await api('/api/engines'); } catch (e) { toastError(e); return; }
  if (state.maintainer && state.job && state.job.state === 'running') follow();
  if (state.llama && state.llama.job && state.llama.job.state === 'running') pollLlama();
  draw();
}

const tools = () => state.maintainer && maintOpen;

function draw() {
  const el = box;
  if (!el || !el.isConnected) return;
  el.textContent = '';
  put(el, intro(), llamaCard(), state.maintainer ? maintainerTools() : null, toolbar(), list());
}

function intro() {
  return h('div.col.gap8',
    h('div.body-m', `Astrala ${(BOOT.app && BOOT.app.version) || ''} is built on the open-source projects below. Thank you to everyone who makes them.`),
    h('div.body-s.muted', 'Each entry shows what it does, its licence, the version that ships with this copy of Astrala, and a link to its source code. ',
      'These components are part of the app and are updated together with it: see Settings → Updates.'));
}

// ------------------------------------------------------------------ llama.cpp first run (pinned release)
function llamaCard() {
  const L = state.llama;
  if (!L) return null;
  const job = L.job;
  if (L.available && !(job && job.state === 'running')) {
    return job && job.state === 'done' ? h('div.eng-banner.info.eng-setup', icon('check_circle'), h('span', job.result || 'llama.cpp is installed.')) : null;
  }
  const running = job && job.state === 'running';
  const btn = L.can_install && !running ? h('button.btn.filled', { onclick: setupLlama }, icon('download'), `Install llama.cpp ${L.pin}`) : null;
  return h('div.eng-setup.card.outlined.col.gap8', { role: 'status', 'aria-live': 'polite' },
    h('div.title-s', 'llama.cpp is not installed'),
    h('div.body-s.muted', `GGUF models run with llama.cpp. Astrala installs the official release it was tested with (${L.pin}, Apple silicon), checks its SHA-256 against the digest recorded in Astrala, and uses it from then on.`),
    running ? h('div.col.gap8', h('div.body-s', job.step || 'Working…'), progress(null)) : null,
    job && (job.state === 'failed') ? h('div.eng-banner.error', icon('error'), h('span', job.result || 'The install failed.')) : null,
    !L.can_install ? h('div.eng-banner.info', icon('info'), h('span', L.reason)) : null,
    btn ? h('div.row', btn) : null);
}

async function setupLlama() {
  try { state.llama = await api('/api/engines/setup-llama', 'POST', {}); } catch (e) { toastError(e); return; }
  draw();
  if (state.llama.job && state.llama.job.state === 'running') pollLlama();
}

function pollLlama() {
  clearTimeout(llamaTimer);
  llamaTimer = setTimeout(async () => {
    if (!box || !box.isConnected) return;
    try { state.llama = await api('/api/engines/setup-llama'); } catch { /* keep polling */ }
    const j = state.llama && state.llama.job;
    if (j && j.state === 'running') pollLlama();
    else if (j) { toast(j.result || 'Done.', j.state === 'done' ? {} : { error: true }); }
    draw();
  }, 1000);
}

// ------------------------------------------------------------------ maintainer tools (ASTRALA_MAINTAINER=1, source checkout)
function maintainerTools() {
  const det = h('details.eng-maint', { open: maintOpen, ontoggle: (e) => { if (e.target.open !== maintOpen) { maintOpen = e.target.open; draw(); } } },
    h('summary', icon('build'), h('span', 'Maintainer tools'), h('span.body-s.muted', ' (source checkout with ASTRALA_MAINTAINER=1; never in the app)')),
    maintOpen ? h('div.col.gap16',
      h('div.body-s.muted', 'Check each component for newer versions, pick a version (preview, snapshot, automatic rollback), choose the llama.cpp runtime, restart. Use this to bump components before a release; then ship a new Astrala build.'),
      state.policy.can_change ? null : h('div.eng-banner.info', icon('info'), h('span', state.policy.reason)),
      jobCard(), runtimesCard(), historyCard()) : null);
  return det;
}

// ------------------------------------------------------------------ list
function toolbar() {
  const search = h('input.eng-search', { type: 'search', placeholder: 'Search components', 'aria-label': 'Search components', value: query,
    oninput: (e) => { query = e.target.value; const l = box.querySelector('.eng-list'); if (l) l.replaceWith(list()); } });
  if (!tools()) return h('div.eng-toolbar', search);
  const all = h('button.btn.tonal', { onclick: () => check(''), disabled: checking.has('*') }, icon('refresh'), checking.has('*') ? 'Checking…' : 'Check all');
  const restart = state.policy.can_change ? h('button.btn.text', { onclick: restartFlow, title: 'Restart the Astrala server' }, icon('restart_alt'), 'Restart Astrala') : null;
  return h('div.eng-toolbar', search, all, restart);
}

function list() {
  const q = query.trim().toLowerCase();
  const items = state.components.filter((c) => !q || `${c.name} ${c.id} ${c.purpose} ${c.kind} ${c.license}`.toLowerCase().includes(q));
  const wrap = h('div.col.gap16.eng-list');
  if (!items.length) return put(wrap, emptyState('search', 'Nothing matches', 'Try another name.'));
  for (const kind of state.kinds) {
    const rows = items.filter((c) => c.kind === kind);
    if (!rows.length) continue;
    put(wrap, h('section.eng-group', { 'aria-label': kind }, h('h3.title-s', kind), h('div.col.eng-rows', rows.map(row))));
  }
  return wrap;
}

function row(c) {
  const maint = tools();
  const busy = checking.has(c.id) || checking.has('*');
  const versions = maint ? (c.versions || []) : [];
  // Start on the newest version when there is an update, otherwise on the installed one.
  let picked = c.update_available && c.latest && versions.includes(c.latest) ? c.latest
    : versions.includes(c.installed) ? c.installed : (c.latest || versions[0] || '');
  const canInstall = maint && state.policy.can_change && c.updatable && versions.length && !(state.job && state.job.state === 'running');
  const picker = canInstall ? select(versions.map((v) => ({ value: v, label: v + (v === c.latest ? ' (latest)' : '') + (v === c.installed ? ' (installed)' : '') })),
    picked, (v) => { picked = v; syncInstall(); }, 'eng-pick') : null;
  const installBtn = picker ? h('button.btn.filled', { onclick: () => openPreview(c, picked), 'aria-label': `Install the chosen version of ${c.name}` }, 'Install…') : null;
  function syncInstall() {   // nothing to do when the chosen version is the one already installed
    if (!installBtn) return;
    const same = picked === c.installed;
    installBtn.disabled = same; installBtn.title = same ? 'This version is already installed. Pick another version to change it.' : '';
  }
  syncInstall();
  if (picker) picker.setAttribute('aria-label', `Version of ${c.name}`);
  return h('div.eng-row', { dataset: { id: c.id } },
    h('div.eng-main',
      h('div.eng-name', h('strong', c.name), h('span.eng-lic', { title: 'Licence' }, c.license), c.core ? h('span.eng-core', { title: 'Astrala needs this to start' }, 'core') : null),
      h('div.body-s.muted', c.purpose)),
    h('div.eng-vers',
      c.installed ? h('div', h('span.muted', 'Version '), h('code', c.installed)) : h('div.muted', 'Not installed'),
      c.note ? h('div.body-s.muted', c.note) : null,
      maint && c.latest ? h('div', h('span.muted', 'Latest '), h('code', c.latest), c.update_available ? h('span.eng-chip', 'Update available') : null) : null,
      maint && c.error ? h('div.body-s.eng-err', c.error) : null),
    h('div.eng-actions',
      c.repo ? h('a.icon-btn', { href: c.repo, target: '_blank', rel: 'noopener noreferrer', title: `${c.name} source code`, 'aria-label': `${c.name} source code (opens a new tab)` }, icon('open_in_new')) : null,
      maint && c.checkable ? h('button.btn.text', { onclick: () => check(c.id), disabled: busy, 'aria-label': `Check ${c.name} for newer versions` }, busy ? 'Checking…' : 'Check') : null,
      picker,
      installBtn));
}

async function check(id) {
  checking.add(id || '*');
  draw();
  try {
    const r = await api('/api/engines/check', 'POST', id ? { id, force: true } : {});
    state.components = r.components;
    const failed = r.components.filter((c) => c.error && (!id || c.id === id));
    if (failed.length) toast(failed.length === 1 ? `${failed[0].name}: ${failed[0].error}` : `${failed.length} could not be checked: ${failed[0].error}`, { error: true });
  } catch (e) { toastError(e); }
  checking.delete(id || '*');
  draw();
}

// ------------------------------------------------------------------ preview + install
async function openPreview(c, version) {
  const body = h('div.col.gap12.eng-preview', h('div.muted', 'Working out what would change…'), progress(null));
  let confirmed = false;
  const go = h('button.btn.filled', { disabled: true, onclick: () => install(c, version, confirmed, dlg) }, 'Install');
  const dlg = dialog({ title: `Change ${c.name}`, iconName: 'download', body, actions: ['spacer', { label: 'Cancel' }, go] });
  let pv;
  try { pv = await api('/api/engines/preview', 'POST', { id: c.id, version }); } catch (e) {
    body.textContent = '';
    put(body, h('div.eng-banner.error', icon('error'), h('span', e.message)));
    return;
  }
  body.textContent = '';
  put(body, h('div.eng-fromto', h('code', pv.from || 'not installed'), icon('arrow_forward'), h('code', pv.to)));
  if (pv.kind === 'pip') {
    const others = pv.changes.filter((x) => x.name.toLowerCase().replace(/[-_.]+/g, '-') !== c.id && x.to !== version);
    put(body, h('div.body-m', others.length ? `${others.length} other package${others.length > 1 ? 's' : ''} would change too:` : 'Nothing else would change.'));
    if (pv.changes.length) {
      put(body, h('div.eng-table-wrap', h('table.eng-table', h('thead', h('tr', h('th', 'Package'), h('th', 'Now'), h('th', 'After'))),
        h('tbody', pv.changes.map((x) => h('tr' + (x.core ? '.core' : ''), h('td', x.name, x.core ? h('span.eng-core', 'core') : null), h('td', x.from || '—'), h('td', x.to)))))));
    }
    put(body, h('div.body-s.muted', 'A snapshot (pip freeze) is saved first. If the install or the import check fails, the snapshot is restored automatically. Restart Astrala afterwards to use the new version.'));
  }
  if (pv.notice) put(body, h('div.eng-banner.' + (pv.core ? 'error' : 'info'), icon(pv.core ? 'warning' : 'info'), h('span', pv.notice)));
  if (pv.core) {
    const cb = h('input', { type: 'checkbox', id: 'eng-core-ok', onchange: (e) => { confirmed = e.target.checked; go.disabled = !confirmed; } });
    put(body, h('label.eng-confirm', { for: 'eng-core-ok' }, cb, 'I understand that a core package changes'));
  } else go.disabled = false;
}

async function install(c, version, confirmCore, dlg) {
  try {
    state.job = await api('/api/engines/install', 'POST', { id: c.id, version, confirm_core: confirmCore });
    dlg.close();
    follow();
    draw();
  } catch (e) { toastError(e); }
}

function follow() {
  if (events) events.close();
  events = new EventSource('/api/engines/job/events');
  events.onmessage = (m) => {
    let ev; try { ev = JSON.parse(m.data); } catch { return; }
    const j = state.job || (state.job = { log: [] });
    if (ev.type === 'job' && ev.job) state.job = ev.job;
    else if (ev.type === 'step') j.step = ev.text;
    else if (ev.type === 'log') { j.log = [...(j.log || []), ev.text].slice(-400); }
    else if (ev.type === 'progress') j.progress = ev;
    else if (ev.type === 'done') {
      j.state = ev.state; j.result = ev.result; events.close(); events = null;
      if (ev.state === 'done') { needsRestart = true; toast(ev.result); } else toast(ev.result, { error: true });
      load();
      return;
    }
    if (!state.job || state.job.state !== 'running') { events && events.close(); events = null; }
    const card = box && box.querySelector('.eng-job');
    if (card) card.replaceWith(jobCard()); else draw();
  };
  events.onerror = () => { if (events) { events.close(); events = null; } setTimeout(load, 1500); };
}

function jobCard() {
  const j = state.job;
  if (!j || j.component === 'llama-cpp' && !state.maintainer) return needsRestart ? restartBanner() : null;
  const running = j.state === 'running';
  const p = j.progress;
  const bar = running ? progress(p && p.total ? p.bytes / p.total : null) : null;
  const label = { running: 'Working', done: 'Done', failed: 'Failed', rolled_back: 'Rolled back' }[j.state] || j.state;
  return h('div.eng-job.' + j.state, { role: 'status', 'aria-live': 'polite' },
    h('div.eng-job-head', icon(running ? 'sync' : j.state === 'done' ? 'check_circle' : 'error'),
      h('strong', `${j.name}: ${j.from || '—'} → ${j.to}`), h('span.eng-state', label)),
    running ? h('div.body-s', j.step || 'Starting', p && p.total ? ` (${bytes(p.bytes)} of ${bytes(p.total)})` : '') : h('div.body-s', j.result || ''),
    bar,
    (j.log || []).length ? h('details', { open: running }, h('summary', 'Output'), h('pre.eng-log', (j.log || []).slice(-60).join('\n'))) : null,
    !running && (j.state === 'done' || needsRestart) && state.policy.can_change ? restartBanner() : null);
}

function restartBanner() {
  return h('div.eng-banner.info.eng-restart', icon('restart_alt'), h('span', 'Restart Astrala to use the new version.'),
    h('button.btn.filled', { onclick: restartFlow }, 'Restart now'));
}

// ------------------------------------------------------------------ restart
async function restartFlow() {
  const before = (state.boot || {}).id;
  const body = h('div.col.gap12', h('div.body-m', 'Astrala is stopping its models and restarting…'), progress(null));
  const dlg = dialog({ title: 'Restarting…', iconName: 'restart_alt', body, dismissable: false });
  try { await api('/api/engines/restart', 'POST', {}); } catch (e) { dlg.close(); toastError(e); return; }
  const t0 = Date.now();
  while (Date.now() - t0 < 180000) {
    await new Promise((r) => setTimeout(r, 1000));
    try {
      const r = await fetch('/api/engines/boot', { cache: 'no-store' });
      if (r.ok) { const b = await r.json(); if (b.id && b.id !== before) { dlg.close(); needsRestart = false; state.job = null; toast('Astrala restarted.'); load(); return; } }
    } catch { /* still down */ }
  }
  body.textContent = '';
  put(body, h('div.eng-banner.error', icon('error'), h('span', 'Astrala did not come back within 3 minutes. Check the terminal it runs in.')));
  dlg.close();
  toast('Astrala did not come back within 3 minutes. Check the terminal it runs in.', { error: true });
}

// ------------------------------------------------------------------ runtimes
function runtimesCard() {
  const rts = state.runtimes || [];
  const rows = rts.map((r) => h('label.eng-rt', h('input', { type: 'radio', name: 'eng-rt', value: r.tag, checked: r.active, disabled: !state.policy.can_change,
    onchange: () => selectRuntime(r.tag) }), h('code', r.tag === 'bundled' ? 'bundled' : r.tag), h('span.muted.body-s', r.path)));
  return h('section.eng-group', { 'aria-label': 'llama.cpp runtime' }, h('h3.title-s', 'Active llama.cpp runtime'),
    h('div.body-s.muted', 'Install an official llama.cpp release from the llama.cpp row above (Install…), then choose it here. The bundled runtime always stays available. ',
      'Upstream releases may not accept every option the bundled build does (for example speculative draft-mtp settings); switch back to bundled if a model will not start. ',
      'The change applies to models loaded after a restart.'),
    h('div.col.eng-rts', rows));
}

async function selectRuntime(tag) {
  try { const r = await api('/api/engines/runtime', 'POST', { tag }); state.runtimes = r.runtimes; needsRestart = true; toast(`llama.cpp runtime: ${tag}. Restart Astrala to apply.`); draw(); } catch (e) { toastError(e); draw(); }
}

// ------------------------------------------------------------------ history
function historyCard() {
  const wrap = h('section.eng-group', { 'aria-label': 'History' }, h('h3.title-s', 'History'), h('div.muted.body-s', 'Loading…'));
  api('/api/engines/history').then((r) => {
    const rows = r.history || [];
    wrap.lastChild.replaceWith(rows.length ? h('div.eng-table-wrap', h('table.eng-table', h('thead', h('tr', h('th', 'When'), h('th', 'Who'), h('th', 'Component'), h('th', 'From → to'), h('th', 'Result'))),
      h('tbody', rows.map((x) => h('tr', h('td.nowrap', dateTime(x.ts)), h('td', x.user_id || ''), h('td', x.component), h('td.nowrap', `${x.from_version || '—'} → ${x.to_version}`),
        h('td', { title: x.detail || '' }, x.result))))))
      : h('div.body-s.muted', 'No changes yet.'));
  }).catch(() => { wrap.lastChild.textContent = 'Could not load the history.'; });
  return wrap;
}
