// Runs page (#/runs): background runs that keep going when the tab closes, their live transcript, the pending
// approvals inbox, batches (one prompt after another, or a template over CSV / JSON-lines inputs or files) with a
// result table, and schedules. Routes: #/runs, #/runs/<run id>, #/runs/batch/<batch id>.
// `watch()` polls for finished runs and notifies (toast + browser notification when allowed); the page starts it on
// mount, the shell may start it at boot.

import { h, icon, S, api, put, ago, dateTime, shortModel, compact, debounce, BOOT, loadCss, downloadUrl, copyText, refreshModels, refreshAgents } from '../core.js';
import { toast, toastError, confirmDialog, dialog, field, select, segmented, tabs, emptyState, switchEl } from '../ui.js';
import { md } from '../md.js';
import { go } from '../app.js';

const STATUS = {
  queued: { label: 'Queued', icon: 'schedule', cls: 'tonal' }, running: { label: 'Running', icon: 'sync', cls: 'on' },
  waiting: { label: 'Needs approval', icon: 'shield', cls: 'warn' }, done: { label: 'Done', icon: 'check_circle', cls: 'ok' },
  failed: { label: 'Failed', icon: 'error', cls: 'err' }, cancelled: { label: 'Cancelled', icon: 'cancel', cls: 'tonal' },
};
const ACTIVE = new Set(['queued', 'running', 'waiting']);
const DAY = 86400;
let root; let els = {}; let tab = 'runs'; let filt = { status: '', agent: '', range: '', q: '' }; let limit = 50;
let listTimer = 0; let es = null; let current = null; let visible = false;

const isAdmin = () => !BOOT.me || BOOT.me.role === 'admin' || (BOOT.config && BOOT.config.mode !== 'server');
const chip = (st) => { const s = STATUS[st] || { label: st, icon: 'help', cls: 'tonal' }; return h(`span.chip.small.static.${s.cls}.run-st`, { dataset: { st } }, icon(s.icon), s.label); };
const agentName = (id) => (!id || id === 'default' ? 'Astrala' : (S.agents.find((a) => a.id === id) || {}).name || id);

export async function mount(el) {
  root = el;
  loadCss('/static/css/runs.css');
  els.tabs = h('div');
  els.body = h('div.runs-body');
  els.notify = h('button.btn.text', { onclick: askNotify, hidden: !('Notification' in window) || Notification.permission !== 'default' }, 'Notify me');
  put(root, h('div.page-scroll', h('div.page-inner.runs',
    h('header.page-head', h('div.grow', h('h1.headline', 'Runs'),
      h('p.body-m.muted', 'Background runs keep going when you close the tab. Approvals they need wait here; schedules start runs on their own.')),
    h('div.row.gap8.wrap', els.notify,
      h('button.btn.tonal', { onclick: newBatch }, icon('playlist_add'), 'Batch'),
      h('button.btn.tonal', { onclick: () => editSchedule(null) }, icon('timer'), 'Schedule'),
      h('button.btn.filled', { onclick: newRun }, icon('play_arrow'), 'New run'))),
    els.tabs, els.body)));
  if (!S.models.length) refreshModels().catch(() => {});
  if (!S.agents.length) refreshAgents().catch(() => {});
  watch();
}

export async function show(params = []) {
  visible = true;
  closeStream();
  if (params[0] === 'batch' && params[1]) return showBatch(params[1]);
  if (params[0]) return showRun(params[0]);
  current = null;
  await renderTabs();
}
export function hide() { visible = false; closeStream(); clearTimeout(listTimer); }

// ------------------------------------------------------------------ tabs and lists
async function renderTabs() {
  let inbox = [];
  try { inbox = (await api('/api/runs/inbox')).approvals; } catch (e) { toastError(e); }
  els.tabs.textContent = '';
  put(els.tabs, tabs([{ id: 'runs', label: 'Runs', icon: 'task_alt' }, { id: 'inbox', label: 'Approvals', icon: 'shield', count: inbox.length || null },
    { id: 'schedules', label: 'Schedules', icon: 'timer' }], tab, (id) => { tab = id; renderTabs(); }));
  if (tab === 'inbox') return renderInbox(inbox);
  if (tab === 'schedules') return renderSchedules();
  return renderRuns();
}

async function renderRuns() {
  clearTimeout(listTimer);
  const p = new URLSearchParams({ limit: String(limit) });
  if (filt.status) p.set('status', filt.status);
  if (filt.agent) p.set('agent_id', filt.agent);
  if (filt.range) p.set('since', String(Date.now() / 1000 - Number(filt.range) * DAY));
  if (filt.q) p.set('q', filt.q);
  if (filt.schedule) p.set('schedule_id', filt.schedule);
  let r;
  try { r = await api('/api/runs?' + p); } catch (e) { toastError(e); return; }
  if (current || tab !== 'runs' || !visible) return;
  const bar = h('div.filter-bar.wrap',
    h('div.search.grow', icon('search'), h('input', { type: 'search', placeholder: 'Search titles and results', 'aria-label': 'Search runs', value: filt.q,
      oninput: debounce((e) => { filt.q = e.target.value.trim(); renderRuns(); }, 300) })),
    select([{ value: '', label: 'Any status' }, ...Object.entries(STATUS).map(([v, s]) => ({ value: v, label: `${s.label} (${r.counts[v] || 0})` }))],
      filt.status, (v) => { filt.status = v; renderRuns(); }, 'input.dense'),
    select([{ value: '', label: 'All agents' }, { value: 'default', label: 'Astrala (default)' }, ...S.agents.map((a) => ({ value: a.id, label: a.name }))],
      filt.agent, (v) => { filt.agent = v; renderRuns(); }, 'input.dense'),
    select([{ value: '', label: 'Any time' }, { value: '1', label: 'Last 24 hours' }, { value: '7', label: 'Last 7 days' }, { value: '30', label: 'Last 30 days' }],
      filt.range, (v) => { filt.range = v; renderRuns(); }, 'input.dense'),
    filt.schedule ? h('button.chip.small.on', { onclick: () => { filt.schedule = ''; renderRuns(); }, title: 'Clear the schedule filter' }, icon('close'), 'One schedule') : null);
  const list = h('div.run-list', { role: 'list' });
  if (!r.runs.length) put(list, emptyState('schedule', 'No runs yet', 'Start a run, a batch or a schedule. Runs keep going after you close this tab.'));
  for (const x of r.runs) put(list, runRow(x));
  if (r.runs.length < r.total) put(list, h('div.row.center', h('button.btn.tonal', { onclick: () => { limit += 50; renderRuns(); } }, `Show more (${r.total - r.runs.length})`)));
  els.body.textContent = '';
  put(els.body, bar, list);
  if (r.runs.some((x) => ACTIVE.has(x.status))) listTimer = setTimeout(() => { if (visible && !current && tab === 'runs') renderRuns(); }, 3000);
}

function runRow(x) {
  return h('div.card.outlined.run-row.state', { role: 'listitem', tabindex: 0, dataset: { id: x.id }, onclick: () => go(`/runs/${x.id}`),
    onkeydown: (e) => { if (e.key === 'Enter') go(`/runs/${x.id}`); } },
  chip(x.status),
  h('div.grow.min0', h('div.title-s.ellipsis', x.title || 'Run'),
    x.error ? h('div.body-s.err-text.ellipsis', x.error) : x.summary ? h('div.body-s.muted.ellipsis', x.summary) : null,
    h('div.row.gap8.wrap.run-meta', h('span', agentName(x.agent_id)), x.model ? h('span', shortModel(x.model)) : null,
      x.kind !== 'run' ? h('span', x.kind) : null, x.output_tokens ? h('span', `${compact(x.output_tokens)} tokens out`) : null,
      x.pending ? h('span.warn-text', `waits for ${x.pending.name}`) : null)),
  h('div.run-when.body-s.muted', h('div', ago(x.created)), x.finished && x.started ? h('div', `${Math.max(0, Math.round(x.finished - x.started))} s`) : null));
}

function renderInbox(items) {
  els.body.textContent = '';
  if (!items.length) { put(els.body, emptyState('shield', 'Nothing to approve', 'When a background run wants to use a tool that needs your approval, it waits here.')); return; }
  for (const a of items) put(els.body, approvalCard(a, () => renderTabs()));
}

function approvalCard(a, after) {
  const answer = async (decision) => {
    try { await api(`/api/runs/${a.run_id}/approve`, 'POST', { call_id: a.id, decision }); toast(decision === 'deny' ? 'Refused' : 'Allowed'); } catch (e) { toastError(e); }
    after && after();
  };
  const left = a.expires ? Math.max(0, Math.round((a.expires - Date.now() / 1000) / 60)) : null;
  return h('div.card.outlined.approval', { dataset: { run: a.run_id } },
    h('div.row.gap8', icon('shield'), h('div.grow.min0', h('div.title-s', `${a.title || 'Run'} wants to use ${a.name}`),
      h('div.body-s.muted', left != null ? `Refused automatically in ${left} min if nobody answers.` : ''))),
    h('pre.approval-args', JSON.stringify(a.arguments, null, 2).slice(0, 4000)),
    h('div.row.gap8.wrap', h('button.btn.filled', { onclick: () => answer('allow') }, 'Allow once'),
      h('button.btn.tonal', { onclick: () => answer('always'), title: 'Allow this tool for the rest of this run' }, 'Allow for this run'),
      h('button.btn.text.danger', { onclick: () => answer('deny') }, 'Deny'), h('span.grow'),
      h('button.btn.text', { onclick: () => go(`/runs/${a.run_id}`) }, 'Open run')));
}

// ------------------------------------------------------------------ one run
async function showRun(id) {
  current = id;
  clearTimeout(listTimer);
  els.tabs.textContent = '';
  let run;
  try { run = await api(`/api/runs/${id}`); } catch (e) { toastError(e); go('/runs'); return; }
  const head = h('div.run-head');
  const pend = h('div');
  const log = h('div.run-log', { 'aria-live': 'polite' });
  els.body.textContent = '';
  put(els.body, h('button.btn.text', { onclick: () => go('/runs') }, icon('arrow_back'), 'All runs'), head, pend,
    h('div.card.outlined.run-prompt', h('div.lab.body-s.muted', 'Prompt'), h('div.body-m.pre', run.spec?.prompt || '')), log);
  const tr = transcript(log);
  const paint = (r) => {
    run = r;
    head.textContent = '';
    put(head, h('div.row.gap8.wrap', chip(r.status), h('h2.title-l.grow.min0.ellipsis', r.title || 'Run'),
      ACTIVE.has(r.status) ? h('button.btn.tonal', { onclick: () => cancel(r.id) }, icon('stop'), 'Cancel') : null,
      !ACTIVE.has(r.status) ? h('button.btn.tonal', { onclick: () => retry(r.id) }, icon('restart_alt'), 'Retry') : null,
      r.session_id && !ACTIVE.has(r.status) ? h('button.btn.tonal', { onclick: () => go(`/chat/${r.session_id}`) }, icon('chat_bubble'), 'Continue in chat') : null,
      r.result ? h('button.icon-btn', { title: 'Copy the result', onclick: () => copyText(r.result).then(() => toast('Copied')) }, icon('content_copy')) : null,
      !ACTIVE.has(r.status) ? h('button.icon-btn', { title: 'Delete this run', onclick: () => remove(r.id) }, icon('delete')) : null),
    h('div.row.gap8.wrap.run-meta.body-s.muted', h('span', agentName(r.agent_id)), r.model ? h('span', shortModel(r.model)) : null,
      h('span', `mode ${r.mode}`), h('span', `started ${r.started ? dateTime(r.started) : '–'}`),
      r.finished ? h('span', `finished ${dateTime(r.finished)}`) : null,
      h('span', `${compact(r.prompt_tokens || 0)} in · ${compact(r.output_tokens || 0)} out`)),
    r.error ? h('div.body-m.err-text', r.error) : null);
    pend.textContent = '';
    if (r.pending && r.status === 'waiting') put(pend, approvalCard({ ...r.pending, run_id: r.id, title: r.title }, () => {}));
  };
  paint(run);
  const refresh = debounce(async () => { if (current !== id) return; try { paint(await api(`/api/runs/${id}`)); } catch {} }, 150);
  es = new EventSource(`/api/runs/${encodeURIComponent(id)}/events`);
  es.onmessage = (m) => {
    let ev; try { ev = JSON.parse(m.data); } catch { return; }
    if (ev.type === 'end') { closeStream(); refresh(); return; }
    tr(ev);
    if (ev.type === 'run_status' || ev.type === 'permission') refresh();
  };
  es.onerror = () => { if (es && es.readyState === EventSource.CLOSED) closeStream(); };
}
function closeStream() { if (es) { es.close(); es = null; } }

/** Renders run events into `box` (assistant text as Markdown, reasoning and tool calls folded). */
function transcript(box) {
  let msg = null; let text = ''; let body = null; const calls = {};
  const newMsg = () => { text = ''; body = h('div.md'); msg = h('div.run-msg', body); put(box, msg); };
  return (ev) => {
    if (ev.parent) { if (ev.type === 'tool_call' || ev.type === 'tool_result') { /* subagent steps: summarised by its delegate call */ } return; }
    switch (ev.type) {
      case 'assistant_start': newMsg(); break;
      case 'text': if (!msg) newMsg(); text += ev.text || ''; body.innerHTML = md(text); break;
      case 'reasoning': if (!msg) newMsg(); { let d = msg.querySelector('details.reason'); if (!d) { d = h('details.reason', h('summary', 'Thinking'), h('div.pre.body-s')); msg.prepend(d); } d.lastChild.textContent += ev.text || ''; } break;
      case 'tool_call': { const d = h('details.tool', h('summary', icon('build'), ev.name), h('pre', JSON.stringify(ev.arguments, null, 2).slice(0, 8000))); calls[ev.id] = d; put(box, d); msg = null; break; }
      case 'tool_result': { const d = calls[ev.id]; const out = h('pre.result' + (ev.is_error ? '.err-text' : ''), String(ev.content ?? '').slice(0, 8000)); if (d) put(d, out); else put(box, out); break; }
      case 'permission': put(box, h('div.run-note.warn-text', icon('shield'), `Asked to use ${ev.name}`)); break;
      case 'notice': put(box, h('div.run-note', icon('info'), ev.message)); break;
      case 'error': put(box, h('div.run-note.err-text', icon('error'), ev.message)); break;
      case 'run_status': put(box, h('div.run-note.muted', icon((STATUS[ev.status] || {}).icon || 'info'), (STATUS[ev.status] || {}).label || ev.status)); break;
      default: break;
    }
  };
}

async function cancel(id) { try { await api(`/api/runs/${id}/cancel`, 'POST', {}); toast('Cancelling'); } catch (e) { toastError(e); } }
async function retry(id) { try { const r = await api(`/api/runs/${id}/retry`, 'POST', {}); go(`/runs/${r.id}`); } catch (e) { toastError(e); } }
async function remove(id) {
  if (!(await confirmDialog({ title: 'Delete this run?', message: 'Its transcript in Runs is removed. The chat it wrote stays in Sessions.', confirm: 'Delete', danger: true }))) return;
  try { await api(`/api/runs/${id}`, 'DELETE'); go('/runs'); } catch (e) { toastError(e); }
}

// ------------------------------------------------------------------ forms
function runFields(opts = {}) {
  const models = [{ value: '', label: 'Default model' }, ...S.models.filter((m) => !m.embedding && !m.missing).map((m) => ({ value: m.id, label: m.label || shortModel(m.id) }))];
  const agents = [{ value: '', label: 'Astrala (default)' }, ...S.agents.map((a) => ({ value: a.id, label: a.name }))];
  const v = { model: opts.model || '', agent_id: opts.agent_id || '', mode: opts.mode || 'ask', cwd: opts.cwd || '', max_turns: opts.max_turns || '', tools: opts.tools !== false };
  const modes = opts.schedule ? [{ value: 'plan', label: 'Plan' }, { value: 'ask', label: 'Ask' }] : [{ value: 'plan', label: 'Plan' }, { value: 'ask', label: 'Ask' }, { value: 'auto', label: 'Auto' }];
  const node = h('div.col.gap12',
    h('div.grid2', field('Model', select(models, v.model, (x) => { v.model = x; }, 'input')), field('Agent', select(agents, v.agent_id, (x) => { v.agent_id = x; }, 'input'))),
    field('Permission mode', segmented(modes, v.mode, async (x) => {
      if (x === 'auto' && !(await confirmDialog({ title: 'Run in Auto mode?', message: 'Every tool runs without asking, including commands and file writes, while nobody is watching.', confirm: 'Use Auto', danger: true }))) return false;
      v.mode = x; return true;
    }, 'danger-on'), opts.schedule ? 'Scheduled runs cannot ask: tools that need approval are refused unless you pre-approve them below.' : 'A tool that needs approval makes the run wait in Approvals.'),
    isAdmin() ? field('Working directory (optional)', h('input.input', { value: v.cwd, placeholder: '~/project', oninput: (e) => { v.cwd = e.target.value.trim(); } })) : null,
    opts.schedule ? null : h('div.grid2', field('Max steps', h('input.input', { type: 'number', min: 1, max: 200, value: v.max_turns, placeholder: '30', oninput: (e) => { v.max_turns = e.target.value; } })),
      h('label.row.gap8.tools-switch', switchEl(v.tools, (x) => { v.tools = x; }, { label: 'Tools' }), h('span.body-m', 'Tools on'))));
  const value = () => {
    const o = { mode: v.mode };
    if (v.model) o.model = v.model;
    if (v.agent_id) o.agent_id = v.agent_id;
    if (v.cwd) o.cwd = v.cwd;
    if (!opts.schedule) { if (v.max_turns) o.max_turns = Number(v.max_turns); if (!v.tools) o.tools = false; }
    return o;
  };
  return { node, value };
}

function newRun() {
  const prompt = h('textarea.input.mono-ish', { rows: 6, placeholder: 'What should the run do?', 'aria-label': 'Prompt' });
  const f = runFields();
  dialog({ title: 'New background run', iconName: 'play_arrow', size: 'wide', body: h('div.col.gap12', field('Prompt', prompt), f.node),
    actions: ['spacer', { label: 'Cancel' }, { label: 'Start', kind: 'filled', run: async (d) => {
      if (!prompt.value.trim()) { toast('Write a prompt first.'); return; }
      try { const r = await api('/api/runs', 'POST', { prompt: prompt.value, ...f.value() }); d.close(); toast('Run started'); go(`/runs/${r.id}`); } catch (e) { toastError(e); }
    } }] });
}

function newBatch() {
  let kind = 'prompts'; let fmt = 'csv';
  const text = h('textarea.input', { rows: 6, 'aria-label': 'Batch input' });
  const template = h('textarea.input', { rows: 3, placeholder: 'Summarise the feedback from {{name}}: {{comment}}', 'aria-label': 'Prompt template' });
  const file = h('input', { type: 'file', accept: '.csv,.jsonl,.json,.txt', 'aria-label': 'Load inputs from a file',
    onchange: async (e) => { const fl = e.target.files[0]; if (!fl) return; if (fl.size > 2e6) { toast('That file is larger than 2 MB.'); return; } text.value = await fl.text(); if (/\.jsonl?$/i.test(fl.name)) { fmt = 'jsonl'; fmtSeg.set('jsonl'); } } });
  const fmtSeg = segmented([{ value: 'csv', label: 'CSV' }, { value: 'jsonl', label: 'JSON lines' }], fmt, (x) => { fmt = x; });
  const title = h('input.input', { placeholder: 'Optional name' });
  const extra = h('div.col.gap12');
  const help = h('div.body-s.muted');
  const paint = () => {
    extra.textContent = '';
    if (kind === 'prompts') { text.placeholder = 'One prompt per line'; help.textContent = 'Each line becomes one run; they run one after another.'; put(extra, field('Prompts', text)); }
    if (kind === 'inputs') { text.placeholder = 'name,comment\nAda,Loved it'; help.textContent = 'Each row becomes one run. Use {{column}} in the template; without placeholders the row is appended as JSON.'; put(extra, field('Template', template), h('div.row.gap8.wrap', fmtSeg, file), field('Inputs', text)); }
    if (kind === 'files') { text.placeholder = '~/notes/a.md\n~/notes/b.md'; help.textContent = 'One server path per line; the file is attached to the prompt (or use {{file}}).'; put(extra, field('Template', template), field('Files', text)); }
  };
  const f = runFields();
  paint();
  const kinds = [{ value: 'prompts', label: 'Prompts' }, { value: 'inputs', label: 'Template × inputs' }];
  if (isAdmin()) kinds.push({ value: 'files', label: 'Template × files' });
  dialog({ title: 'New batch', iconName: 'playlist_add', size: 'wide',
    body: h('div.col.gap12', segmented(kinds, kind, (x) => { kind = x; paint(); }), help, extra, field('Name', title), f.node),
    actions: ['spacer', { label: 'Cancel' }, { label: 'Start batch', kind: 'filled', run: async (d) => {
      const body = { ...f.value(), title: title.value.trim() || undefined };
      const lines = text.value.split('\n').map((s) => s.trim()).filter(Boolean);
      if (kind === 'prompts') body.prompts = lines;
      else { body.template = template.value; if (kind === 'inputs') body.inputs = { text: text.value, format: fmt }; else body.files = lines; }
      try { const r = await api('/api/runs/batch', 'POST', body); d.close(); toast(`${r.runs.length} runs queued`); go(`/runs/batch/${r.batch_id}`); } catch (e) { toastError(e); }
    } }] });
}

async function showBatch(id) {
  current = 'batch:' + id;
  els.tabs.textContent = '';
  let b;
  try { b = await api(`/api/runs/batches/${id}`); } catch (e) { toastError(e); go('/runs'); return; }
  if (current !== 'batch:' + id) return;
  const done = b.rows.filter((r) => !ACTIVE.has(r.status)).length;
  const table = h('table.run-table', h('thead', h('tr', h('th', '#'), b.columns.map((c) => h('th', c)), h('th', 'Status'), h('th', 'Result'))),
    h('tbody', b.rows.map((r) => h('tr', h('td', String(r.index)), b.columns.map((c) => h('td.ellipsis', String(r[c] ?? ''))),
      h('td', r.status ? chip(r.status) : '–'),
      h('td', h('a', { href: r.run_id ? `#/runs/${r.run_id}` : null }, (r.error || r.result || '').slice(0, 200)))))));
  els.body.textContent = '';
  put(els.body, h('button.btn.text', { onclick: () => go('/runs') }, icon('arrow_back'), 'All runs'),
    h('div.row.gap8.wrap', h('h2.title-l.grow', b.title), h('span.body-m.muted', `${done} of ${b.total} finished`),
      h('button.btn.tonal', { onclick: () => downloadUrl(`/api/runs/batches/${id}/export?format=csv`) }, icon('download'), 'CSV'),
      h('button.btn.tonal', { onclick: () => downloadUrl(`/api/runs/batches/${id}/export?format=json`) }, icon('download'), 'JSON')),
    h('div.table-wrap', table));
  if (done < b.total) listTimer = setTimeout(() => { if (visible && current === 'batch:' + id) showBatch(id); }, 3000);
}

// ------------------------------------------------------------------ schedules
async function renderSchedules() {
  let r;
  try { r = await api('/api/runs/schedules'); } catch (e) { toastError(e); return; }
  if (tab !== 'schedules' || current) return;
  els.body.textContent = '';
  if (!r.schedules.length) { put(els.body, emptyState('timer', 'No schedules', 'Run a saved prompt every few hours, daily, on weekdays or with a cron line.', h('button.btn.filled', { onclick: () => editSchedule(null) }, icon('add'), 'New schedule'))); return; }
  for (const s of r.schedules) {
    put(els.body, h('div.card.outlined.sched-row', { dataset: { id: s.id } },
      switchEl(s.enabled, async (on) => { try { await api(`/api/runs/schedules/${s.id}`, 'PUT', { enabled: on }); renderSchedules(); } catch (e) { toastError(e); } }, { label: `Enable ${s.name}` }),
      h('div.grow.min0', h('div.title-s.ellipsis', s.name), h('div.body-s.muted', `${s.describe} (${s.tz})`),
        h('div.row.gap8.wrap.run-meta.body-s', s.enabled && s.next_run ? h('span', `next ${dateTime(s.next_run)}`) : h('span', 'paused'),
          s.last_run ? h('span', `last ${ago(s.last_run)}`) : null, s.last_status ? chip(s.last_status) : null,
          s.missed ? h('span.warn-text', `${s.missed} skipped`) : null, s.preapproved.length ? h('span', `pre-approved: ${s.preapproved.join(', ')}`) : null)),
      h('div.row.gap4', h('button.icon-btn', { title: 'Run now', onclick: async () => { try { const x = await api(`/api/runs/schedules/${s.id}/run`, 'POST', {}); go(`/runs/${x.id}`); } catch (e) { toastError(e); } } }, icon('play_arrow')),
        h('button.icon-btn', { title: 'History', onclick: () => { filt = { status: '', agent: '', range: '', q: '', schedule: s.id }; tab = 'runs'; renderTabs(); } }, icon('history')),
        h('button.icon-btn', { title: 'Edit', onclick: () => editSchedule(s) }, icon('edit')),
        h('button.icon-btn', { title: 'Delete', onclick: async () => {
          if (!(await confirmDialog({ title: `Delete “${s.name}”?`, message: 'Runs it already made stay in the list.', confirm: 'Delete', danger: true }))) return;
          try { await api(`/api/runs/schedules/${s.id}`, 'DELETE'); renderSchedules(); } catch (e) { toastError(e); }
        } }, icon('delete')))));
  }
}

function editSchedule(s) {
  const name = h('input.input', { value: s?.name || '', placeholder: 'Morning digest', 'aria-label': 'Name' });
  const prompt = h('textarea.input', { rows: 5, value: s?.prompt || '', 'aria-label': 'Prompt' });
  const when = h('input.input', { value: s?.schedule || 'weekdays 08:00', 'aria-label': 'Schedule' });
  const tz = h('input.input', { value: s?.tz || Intl.DateTimeFormat().resolvedOptions().timeZone || '', 'aria-label': 'Time zone' });
  const pre = h('input.input', { value: (s?.preapproved || []).join(', '), placeholder: 'web_search, web_fetch', 'aria-label': 'Pre-approved tools' });
  const preview = h('div.body-s.muted.sched-preview');
  const check = debounce(async () => {
    try {
      const r = await api('/api/runs/schedules/preview', 'POST', { schedule: when.value, tz: tz.value });
      preview.textContent = `${r.describe}. Next: ${r.next.slice(0, 3).map(dateTime).join(' · ')}${r.too_frequent ? ' — too frequent for this server' : ''}`;
      preview.classList.toggle('err-text', r.too_frequent);
    } catch (e) { preview.textContent = e.message; preview.classList.add('err-text'); }
  }, 300);
  when.addEventListener('input', check); tz.addEventListener('input', check); check();
  const f = runFields({ ...(s || {}), schedule: true });
  dialog({ title: s ? 'Edit schedule' : 'New schedule', iconName: 'timer', size: 'wide',
    body: h('div.col.gap12', field('Name', name), field('Prompt', prompt),
      h('div.grid2', field('When', when, 'every 30m · daily 09:00 · weekdays 08:30 · mon,fri 18:00 · */15 * * * *'), field('Time zone', tz)), preview, f.node,
      field('Pre-approved tools', pre, isAdmin() ? 'Comma-separated tool names that may run without asking.' : 'Tools that act on the server can only be pre-approved by an administrator.')),
    actions: ['spacer', { label: 'Cancel' }, { label: 'Save', kind: 'filled', run: async (d) => {
      const body = { name: name.value, prompt: prompt.value, schedule: when.value, tz: tz.value, ...f.value(),
        preapproved: pre.value.split(',').map((x) => x.trim()).filter(Boolean) };
      try { await api(s ? `/api/runs/schedules/${s.id}` : '/api/runs/schedules', s ? 'PUT' : 'POST', body); d.close(); tab = 'schedules'; go('/runs'); renderTabs(); } catch (e) { toastError(e); }
    } }] });
}

// ------------------------------------------------------------------ notifications
let watching = false; let since = 0;
async function askNotify() {
  try { await Notification.requestPermission(); } catch {}
  els.notify.hidden = Notification.permission !== 'default';
}
/** Poll for runs that finished and tell the user (toast, and a system notification when the tab is hidden). */
export function watch() {
  if (watching) return;
  watching = true;
  since = Date.now() / 1000;
  const tick = async () => {
    try {
      const r = await api(`/api/runs/updates?since=${since}`);
      since = r.now - 1;
      for (const x of r.finished) notify(x);
      if (r.finished.length && visible && !current) (tab === 'runs' ? renderRuns() : renderTabs());
    } catch {}
    setTimeout(tick, document.hidden ? 20000 : 6000);
  };
  setTimeout(tick, 4000);
}
const told = new Set();
function notify(x) {
  if (told.has(x.id)) return;
  told.add(x.id);
  const label = `${x.title || 'Run'}: ${(STATUS[x.status] || {}).label || x.status}`;
  if (!(visible && current === x.id)) toast(label, { error: x.status === 'failed', action: { label: 'Open', run: () => go(`/runs/${x.id}`) } });
  if ('Notification' in window && Notification.permission === 'granted' && document.hidden) {
    try { const n = new Notification('Astrala run finished', { body: label, tag: x.id, icon: '/static/brand/icon.svg' }); n.onclick = () => { window.focus(); go(`/runs/${x.id}`); }; } catch {}
  }
}
