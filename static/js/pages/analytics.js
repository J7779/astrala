// Analytics page: charts over the stored per-reply metrics, tool events, approvals and
// downloads, with date / agent / model filters, exports and clear-data controls.

import { h, icon, S, api, on, emit, num, compact, bytes, duration, shortModel, downloadUrl, dateTime, put, BOOT, loadCss } from '../core.js';
import { toast, toastError, confirmDialog, menu, select, segmented, emptyState, tabs, field } from '../ui.js';
import { lineChart, barChart, histogram, hbars, donut, sparkline, responsive, legend, COLORS, heatmapGrid, timeChart } from '../charts.js';

let root; let els = {}; let data = null; let observers = [];
const F = { range: '7d', agent: '', model: '', from: '', to: '' };
const IS_SERVER = (BOOT.config || {}).mode === 'server';
const IS_ADMIN = !IS_SERVER || (BOOT.me || {}).role === 'admin';
const TABS = [{ id: 'overview', label: 'Overview', icon: 'monitoring' }, { id: 'performance', label: 'Performance', icon: 'speed' },
  { id: 'usage', label: 'Usage', icon: 'schedule' }, { id: 'cost', label: 'Energy & cost', icon: 'bolt' },
  ...(IS_ADMIN ? [{ id: 'system', label: 'System', icon: 'memory' }] : []),
  ...(IS_SERVER && IS_ADMIN ? [{ id: 'admin', label: 'Admin', icon: 'shield' }] : []),
  { id: 'alerts', label: 'Alerts', icon: 'warning' }];
let tab = 'overview'; let live = { timer: null, hist: [] }; let tokDim = 'model'; let heatMode = 'replies';
const RANGES = [['24h', '24 hours', 1], ['7d', '7 days', 7], ['28d', '28 days', 28]];

export async function mount(el) {
  root = el;
  els.filters = h('div.filter-bar');
  els.body = h('div.analytics');
  put(root, h('div.page-scroll', h('div.page-inner.wide',
    h('header.page-head', h('div.grow', h('h1.headline', 'Analytics'), h('p.body-m.muted', 'Every reply, tool call, approval and download is recorded locally and kept for 28 days.')),
      h('button.btn.tonal', { onclick: (e) => exportMenu(e.currentTarget) }, icon('download'), 'Export'),
      h('button.btn.text.danger', { onclick: (e) => clearMenu(e.currentTarget) }, icon('delete'), 'Clear data')),
    els.banner = h('div.ins-banners'), els.filters, els.tabs = tabs(TABS, tab, (id) => { tab = id; stopLive(); render(); }), els.body)));
  loadCss('/static/css/insights.css');
  on('theme', () => { if (S.page === 'analytics' && data) render(); });
  on('data-cleared', () => { if (S.page === 'analytics') load(); });
  document.addEventListener('visibilitychange', () => { if (document.hidden) stopLive(); else if (S.page === 'analytics' && tab === 'system') startLive(); });
}
export async function show() { await load(); }
export function hide() { observers.forEach((o) => o.disconnect()); observers = []; stopLive(); }

function bounds() {
  const now = Date.now() / 1000;
  if (F.range === 'custom') {
    const from = F.from ? new Date(F.from + 'T00:00:00').getTime() / 1000 : now - 28 * 86400;
    const to = F.to ? new Date(F.to + 'T23:59:59').getTime() / 1000 : now;
    return [from, to];
  }
  const days = (RANGES.find((r) => r[0] === F.range) || RANGES[1])[2];
  return [now - days * 86400, now];
}
function query() {
  const [from, to] = bounds();
  const p = new URLSearchParams({ start: String(from), end: String(to) });
  if (F.agent) p.set('agent', F.agent);
  if (F.model) p.set('model', F.model);
  return p;
}
async function load() {
  try { data = await api('/api/analytics?' + query()); } catch (e) { toastError(e); return; }
  drawFilters(); render(); banners();
}
function render() { stopLive(); if (tab === 'overview') draw(); else drawInsights(tab); }
function drawFilters() {
  const box = els.filters;
  box.textContent = '';
  const agents = [{ value: '', label: 'All agents' }, ...data.filters.agents.map((a) => ({ value: a.id, label: a.name || a.id }))];
  const models = [{ value: '', label: 'All models' }, ...data.filters.models.map((m) => ({ value: m, label: shortModel(m) }))];
  const iso = (ts) => new Date(ts * 1000 - new Date().getTimezoneOffset() * 60000).toISOString().slice(0, 10);
  const [from, to] = bounds();
  put(box, 
    segmented([...RANGES.map(([value, label]) => ({ value, label })), { value: 'custom', label: 'Custom' }], F.range, (v) => { F.range = v; if (v === 'custom') { F.from = iso(from); F.to = iso(to); } load(); }),
    F.range === 'custom' ? h('div.row.gap8', h('input.input.dense', { type: 'date', value: F.from, 'aria-label': 'From', onchange: (e) => { F.from = e.target.value; load(); } }), h('span.muted', 'to'),
      h('input.input.dense', { type: 'date', value: F.to, 'aria-label': 'To', onchange: (e) => { F.to = e.target.value; load(); } })) : null,
    h('div.filter-sel', select(agents, F.agent, (v) => { F.agent = v; load(); }, 'input.dense')),
    h('div.filter-sel', select(models, F.model, (v) => { F.model = v; load(); }, 'input.dense')),
    h('span.grow'), h('button.icon-btn', { title: 'Refresh', 'aria-label': 'Refresh', onclick: load }, icon('refresh')));
}
function exportMenu(anchor) {
  const q = query(); const agent = F.agent ? `&agent=${encodeURIComponent(F.agent)}` : '';
  const scope = F.agent ? 'this agent' : 'all agents';
  menu(anchor, [{ header: `Metrics (${scope}, current filters)` },
    { label: 'Replies as CSV', sub: 'One row per model reply with tokens, speed and timings', icon: 'table_chart', run: () => downloadUrl(`/api/export/metrics?format=csv&table=replies&${q}`) },
    { label: 'Tool calls as CSV', icon: 'build', run: () => downloadUrl(`/api/export/metrics?format=csv&table=tool_events&${q}`) },
    { label: 'Approvals as CSV', icon: 'shield', run: () => downloadUrl(`/api/export/metrics?format=csv&table=approvals&${q}`) },
    { label: 'Everything as JSON', sub: 'Replies, tool calls, approvals and downloads', icon: 'code', run: () => downloadUrl(`/api/export/metrics?format=json&${q}`) },
    { header: `Sessions (${scope})` },
    { label: 'Transcripts as JSON', icon: 'forum', run: () => downloadUrl(`/api/export/sessions?format=json${agent}`) },
    { label: 'Transcripts as Markdown', icon: 'article', run: () => downloadUrl(`/api/export/sessions?format=md${agent}`) }], { alignRight: true, width: 360 });
}
function clearMenu(anchor) {
  const items = [{ header: 'Delete sessions and metrics' }];
  for (const a of data.filters.agents) items.push({ label: `Clear ${a.name || a.id}`, sub: 'Only this agent’s sessions and metrics', icon: 'smart_toy', run: () => clearData('agent', a) });
  items.push('divider', { label: 'Clear everything', sub: 'All sessions, metrics and download history', icon: 'delete', danger: true, run: () => clearData('all') });
  menu(anchor, items, { alignRight: true, width: 340 });
}
async function clearData(scope, a) {
  const what = scope === 'all' ? 'all sessions, metrics and download history for every agent' : `the sessions and metrics of ${a.name || a.id}`;
  if (!(await confirmDialog({ title: scope === 'all' ? 'Clear everything?' : `Clear ${a.name || a.id}?`, danger: true, confirm: 'Delete', iconName: 'delete',
    message: `This permanently deletes ${what}. Agents, knowledge bases, models and settings are not touched. Export first if you want a copy.` }))) return;
  try {
    const r = await api('/api/data/clear', 'POST', scope === 'all' ? { scope: 'all', confirm: 'all' } : { scope: 'agent', agent: a.id });
    toast(`Deleted ${r.deleted.sessions || 0} sessions and ${r.deleted.replies || 0} reply records`);
    if (scope === 'agent' && F.agent === a.id) F.agent = '';
    emit('data-cleared');
    load();
  } catch (e) { toastError(e); }
}

function card(title, sub, body, cls = '') {
  return h('div.card.outlined.chart-card' + (cls ? '.' + cls : ''), h('div.chart-head', h('div.title-s', title), sub ? h('div.body-s.muted', sub) : null), body);
}
function chart(drawFn, extra) {
  const box = h('div.chart-box');
  queueMicrotask(() => observers.push(responsive(box, drawFn)));
  return extra ? h('div.col.gap8', box, extra) : box;
}
function draw() {
  observers.forEach((o) => o.disconnect()); observers = [];
  const d = data; const t = d.totals; const box = els.body;
  box.textContent = '';
  const hourly = d.range.bucket === 'hour';
  const labels = d.series.map((p) => { const dt = new Date(p.t * 1000); return hourly ? dt.toLocaleTimeString(undefined, { hour: '2-digit' }) : dt.toLocaleDateString(undefined, { month: 'short', day: 'numeric' }); });
  const kpi = (label, value, sub, spark, ic) => h('div.card.filled.kpi', h('div.row', icon(ic, 's20'), h('span.label-m.muted', label)), h('div.kpi-v', value), h('div.body-s.muted.kpi-sub', sub || ''), spark ? h('div.kpi-spark', spark) : null);
  put(box, h('div.kpi-grid',
    kpi('Tokens generated', compact(t.output_tokens), `${compact(t.prompt_tokens)} prompt · ${compact(t.cached_tokens)} cached`, sparkline(d.series.map((p) => p.output_tokens), { width: 160 }), 'token'),
    kpi('Replies', num(t.replies), `${num(t.sessions)} sessions · ${t.errors} errors`, sparkline(d.series.map((p) => p.replies), { color: COLORS[1], width: 160 }), 'chat_bubble'),
    kpi('Speed', t.median_tps ? `${t.median_tps.toFixed(0)} tok/s` : '–', t.avg_tps ? `median · mean ${t.avg_tps.toFixed(0)} · p95 ${t.p95_tps.toFixed(0)}` : 'no data yet', sparkline(d.series.map((p) => p.tps), { color: COLORS[2], width: 160 }), 'speed'),
    kpi('First token', t.median_ttft != null ? duration(t.median_ttft) : '–', t.avg_ttft != null ? `median · p95 ${duration(t.p95_ttft)}` : 'no data yet', sparkline(d.series.map((p) => p.ttft), { color: COLORS[3], width: 160 }), 'timer'),
    kpi('Tool calls', num(t.tool_calls), t.tool_calls ? `${((100 * t.tool_failures) / t.tool_calls).toFixed(0)}% failed · ${t.approvals} approvals` : 'none yet', sparkline(d.series.map((p) => p.tool_calls), { color: COLORS[4], width: 160 }), 'build'),
    kpi('Generation time', duration(t.gen_seconds), t.max_memory_gb ? `peak model memory ${t.max_memory_gb} GB` : `${num(t.subagent_replies)} subagent replies`, null, 'schedule')));
  if (!t.replies && !t.tool_calls && !d.downloads.length) {
    put(box, emptyState('monitoring', 'Nothing recorded in this range', 'Chat with a model and the charts fill in. Data older than 28 days is removed automatically.'));
    return;
  }
  const unitTime = hourly ? 'per hour' : 'per day';
  put(box, h('div.chart-grid',
    card('Tokens over time', `Prompt vs output tokens ${unitTime}`, chart((c, w) => barChart(c, w, { labels, series: [{ name: 'Prompt', color: 'var(--chart-8)', values: d.series.map((p) => p.prompt_tokens) }, { name: 'Output', color: 'var(--chart-1)', values: d.series.map((p) => p.output_tokens) }] }),
      legend([{ name: 'Prompt', color: 'var(--chart-8)' }, { name: 'Output', color: 'var(--chart-1)' }])), 'span2'),
    card('Output tokens', `Generated ${unitTime}`, chart((c, w) => lineChart(c, w, { labels, area: true, series: [{ name: 'Output tokens', values: d.series.map((p) => p.output_tokens) }] }))),
    card('Speed trend', 'Mean tokens per second', chart((c, w) => lineChart(c, w, { labels, unit: ' tok/s', fmt: (v) => v.toFixed(v < 10 ? 1 : 0), series: [{ name: 'tok/s', color: COLORS[2], values: d.series.map((p) => p.tps) }] }))),
    card('Time to first token', 'Mean seconds until the first token', chart((c, w) => lineChart(c, w, { labels, unit: ' s', fmt: (v) => v.toFixed(v < 10 ? 2 : 0), series: [{ name: 'First token', color: COLORS[3], values: d.series.map((p) => p.ttft) }] }))),
    card('Speed distribution', 'Replies by tokens per second', chart((c, w) => histogram(c, w, { bins: d.tps_hist, color: COLORS[2], fmtX: (v) => v.toFixed(0), unit: ' tok/s' }))),
    card('First-token distribution', 'Replies by seconds to first token', chart((c, w) => histogram(c, w, { bins: d.ttft_hist, color: COLORS[3], fmtX: (v) => (v < 10 ? v.toFixed(1) : v.toFixed(0)), unit: ' s' }))),
    card('Sessions and replies', `Active sessions and replies ${unitTime}`, chart((c, w) => lineChart(c, w, { labels, series: [{ name: 'Replies', color: COLORS[1], values: d.series.map((p) => p.replies) }, { name: 'Sessions', color: COLORS[4], values: d.series.map((p) => p.sessions) }] }),
      legend([{ name: 'Replies', color: COLORS[1] }, { name: 'Sessions', color: COLORS[4] }]))),
    card('By model', 'Output tokens, with mean speed', (() => { const c = h('div'); hbars(c, { rows: d.by_model.map((m) => ({ label: shortModel(m.key), title: m.key, value: m.output_tokens, sub: `${m.replies} replies${m.tps ? ` · ${m.tps.toFixed(0)} tok/s` : ''}${m.ttft != null ? ` · ${duration(m.ttft)} first token` : ''}` })) }); return c; })()),
    card('By provider', 'Share of generated tokens', (() => { const c = h('div'); donut(c, { parts: d.by_provider.map((p) => ({ name: (S.providers.find((x) => x.id === p.key) || {}).label || p.key, value: p.output_tokens })) }); return c; })()),
    card('By agent', 'Output tokens per agent', (() => { const c = h('div'); hbars(c, { rows: d.by_agent.map((a) => ({ label: a.label || a.key, value: a.output_tokens, sub: `${a.replies} replies · ${duration(a.seconds)}` })) }); return c; })()),
    card('Tool usage', 'Calls per tool; failures in red', (() => { const c = h('div'); hbars(c, { rows: d.tools.slice(0, 12).map((x) => ({ label: x.name, value: x.calls, parts: [{ value: x.calls - x.failures, color: 'var(--chart-2)' }, { value: x.failures, color: 'var(--error)' }],
      sub: `${(x.fail_rate * 100).toFixed(0)}% failed${x.avg_duration != null ? ` · ${duration(x.avg_duration)} avg` : ''}` })), fmt: num }); return c; })()),
    card('Approvals', 'How tool approvals were decided', (() => { const c = h('div'); const names = { allow: 'Allowed', always: 'Always in chat', deny: 'Denied', auto: 'Auto mode', preapproved: 'Pre-approved' };
      const colors = { allow: 'var(--chart-2)', always: 'var(--chart-5)', deny: 'var(--error)', auto: 'var(--chart-3)', preapproved: 'var(--chart-7)' };
      donut(c, { parts: d.approvals.map((a) => ({ name: names[a.decision] || a.decision, value: a.n, color: colors[a.decision] })), fmt: num, centre: { value: num(t.approvals), label: 'decisions' } }); return c; })()),
    card('Session length', 'Sessions by number of messages', chart((c, w) => histogram(c, w, { bins: d.session_lengths, color: COLORS[4], fmtX: (v) => v.toFixed(0), unit: ' messages' }))),
    card('Context used', 'Replies by share of the context window filled', chart((c, w) => histogram(c, w, { bins: d.context_hist, color: COLORS[6], fmtX: (v) => `${v.toFixed(0)}%` }),
      d.context_by_model.length ? h('div.body-s.muted', d.context_by_model.map((m) => `${shortModel(m.model)}: peak ${compact(m.max_used)}${m.size ? ` of ${compact(m.size)}` : ''}`).join(' · ')) : null)),
    card('Activity by hour', 'Replies by hour of day', chart((c, w) => barChart(c, w, { labels: d.hours.map((_, i) => String(i).padStart(2, '0')), series: [{ name: 'Replies', color: COLORS[5], values: d.hours }], height: 180, fmt: num }))),
    card('Downloads', `${bytes(t.download_bytes)} in ${t.downloads} download${t.downloads === 1 ? '' : 's'}`, d.downloads.length ? h('div.table-wrap', h('table.table', h('thead', h('tr', h('th', 'Model'), h('th.num', 'Size'), h('th.num', 'Time'), h('th', 'Result'), h('th', 'When'))),
      h('tbody', d.downloads.slice().reverse().slice(0, 8).map((x) => h('tr', h('td.ellipsis', x.repo), h('td.num', bytes(x.bytes)), h('td.num', duration(x.seconds)), h('td', h('span.chip.small.static.' + (x.status === 'done' ? 'ok' : x.status === 'error' ? 'err' : 'tonal'), x.status)), h('td.muted', dateTime(x.ts))))))) : h('div.chart-empty', 'No downloads in this range')),
    d.by_subagent.length ? card('Subagents', 'Replies generated inside delegated tasks', (() => { const c = h('div'); hbars(c, { rows: d.by_subagent.map((x) => ({ label: x.key, value: x.output_tokens, sub: `${x.replies} replies` })) }); return c; })()) : null,
    card('Finish reasons', 'Why replies ended', (() => { const c = h('div'); hbars(c, { rows: d.finish_reasons.map((x) => ({ label: x.reason, value: x.n })), fmt: num }); return c; })())));
}

// ------------------------------------------------------------------ insights tabs
// Performance, usage, energy & cost, live system, admin views and alerts (astrala/features/insights.py).

const tz = () => -new Date().getTimezoneOffset();
function iq(extra = {}) {
  const p = query(); p.set('tz', String(tz()));
  for (const [k, v] of Object.entries(extra)) if (v != null && v !== '') p.set(k, v);
  return p;
}
const tLabel = (t, hourly) => { const dt = new Date(t * 1000); return hourly ? dt.toLocaleTimeString(undefined, { hour: '2-digit' }) : dt.toLocaleDateString(undefined, { month: 'short', day: 'numeric' }); };
const fx = (v, d = 1) => (v == null ? '–' : Number(v).toFixed(d));
const secs = (v) => (v == null ? '–' : v < 10 ? `${v.toFixed(2)} s` : duration(v));
const PARTS = [['queue', 'Queue wait', 'var(--chart-8)'], ['load', 'Model load', 'var(--chart-3)'], ['prompt', 'Prompt processing', 'var(--chart-5)'],
  ['first_token', 'First token (rest)', 'var(--chart-7)'], ['generation', 'Generation', 'var(--chart-1)'], ['tools', 'Tool time', 'var(--chart-2)']];
let seq = 0;

/** Sortable table: cols [{key, label, num, fmt}], rows [obj]. Header buttons sort; optional CSV link. */
function sortTable(cols, rows, { csv, empty = 'No data in this range', limit = 200 } = {}) {
  let key = cols.find((c) => c.num)?.key || cols[0].key; let dir = -1;
  const body = h('tbody'); const head = h('tr');
  const fill = () => {
    body.textContent = '';
    const sorted = rows.slice().sort((a, b) => { const x = a[key]; const y = b[key]; if (x == null) return 1; if (y == null) return -1; return (x > y ? 1 : x < y ? -1 : 0) * dir; });
    put(body, sorted.slice(0, limit).map((r) => h('tr', cols.map((c) => h(c.num ? 'td.num' : 'td.ellipsis', { title: c.num ? null : String(r[c.key] ?? '') }, c.fmt ? c.fmt(r[c.key], r) : (r[c.key] ?? '–'))))));
    [...head.children].forEach((th, i) => th.setAttribute('aria-sort', cols[i].key === key ? (dir > 0 ? 'ascending' : 'descending') : 'none'));
  };
  put(head, cols.map((c) => h(c.num ? 'th.num' : 'th', h('button.th-sort', { type: 'button', onclick: () => { dir = key === c.key ? -dir : (c.num ? -1 : 1); key = c.key; fill(); } }, c.label))));
  fill();
  return h('div.col.gap8', rows.length ? h('div.table-wrap', h('table.table.ins-table', h('thead', head), body)) : h('div.chart-empty', empty),
    csv && rows.length ? h('div.row', h('button.btn.text.small', { onclick: () => downloadUrl(csv) }, icon('download'), 'CSV')) : null);
}

async function drawInsights(which) {
  observers.forEach((o) => o.disconnect()); observers = [];
  const my = ++seq; const box = els.body;
  box.textContent = '';
  put(box, h('div.ins-loading.body-m.muted', 'Loading…'));
  try {
    const node = await ({ performance: tabPerformance, usage: tabUsage, cost: tabCost, system: tabSystem, admin: tabAdmin, alerts: tabAlerts }[which] || tabPerformance)();
    if (my !== seq) return;
    box.textContent = ''; put(box, node);
    if (which === 'system') startLive();
  } catch (e) { if (my === seq) { box.textContent = ''; put(box, emptyState('error', 'Could not load this view', e.message)); } }
}

async function tabPerformance() {
  const [lat, quant, ctx] = await Promise.all([api('/api/insights/latency?' + iq()), api('/api/insights/quantization?' + iq()), api('/api/insights/context?' + iq())]);
  const hourly = lat.range.bucket === 'hour';
  const parts = PARTS.filter(([k]) => k !== 'queue' || lat.measured.queue);
  const stack = (rows, labels, height) => (c, w) => barChart(c, w, { labels, height, fmt: (v) => (v < 1 ? v.toFixed(2) : v < 10 ? v.toFixed(1) : v.toFixed(0)), unit: ' s',
    series: parts.map(([k, name, color]) => ({ name, color, values: rows.map((r) => r[k] || 0) })) });
  const leg = legend(parts.map(([, name, color]) => ({ name, color })));
  const note = lat.measured.queue ? null : h('div.body-s.muted', 'Queue wait is not recorded yet, so it is left out (a request’s wait for a free model slot).');
  const empty = !lat.replies.length;
  const qrows = quant.groups.flatMap((g) => g.variants.map((v) => ({ ...v, base: g.base, n: g.variants.length })));
  const ctxN = Math.max(0, ...ctx.chats.map((c) => c.points.length));
  return h('div.chart-grid',
    card('Latency breakdown over time', `Mean seconds per reply ${hourly ? 'per hour' : 'per day'}, by part`, empty ? h('div.chart-empty', 'No replies in this range') : chart(stack(lat.series, lat.series.map((p) => tLabel(p.t, hourly))), h('div.col.gap8', leg, note)), 'span2'),
    card('Latency by model', 'Mean seconds per reply, by part', lat.by_model.length ? (() => { const c = h('div'); hbars(c, { fmt: (v) => (v < 1 ? v.toFixed(2) : v.toFixed(1)), unit: ' s',
      rows: lat.by_model.map((m) => ({ label: shortModel(m.model), title: m.model, value: m.total, sub: `${m.n} replies`, parts: parts.map(([k, , color]) => ({ value: m[k] || 0, color })) })) }); return h('div.col.gap8', c, legend(parts.map(([, name, color]) => ({ name, color })))); })() : h('div.chart-empty', 'No replies in this range')),
    card('Recent replies', `Each of the last ${lat.replies.length} replies, by part`, empty ? h('div.chart-empty', 'No replies in this range') : chart(stack(lat.replies, lat.replies.map((r) => new Date(r.ts * 1000).toLocaleTimeString(undefined, { hour: '2-digit', minute: '2-digit' })), 200))),
    card('Quantization comparison', 'Speed and memory of different quantizations of the same base model', sortTable([
      { key: 'base', label: 'Base model' }, { key: 'quant', label: 'Quantization' }, { key: 'replies', label: 'Replies', num: true, fmt: num },
      { key: 'tps', label: 'tok/s', num: true, fmt: (v) => fx(v) }, { key: 'prompt_tps', label: 'Prompt tok/s', num: true, fmt: (v) => fx(v, 0) },
      { key: 'ttft', label: 'First token', num: true, fmt: secs }, { key: 'memory_gb', label: 'Peak memory', num: true, fmt: (v) => (v == null ? '–' : `${v} GB`) }],
    qrows, { empty: 'No replies in this range' }), 'span2'),
    card('Context growth', `Tokens in context after each reply, for the ${ctx.chats.length} busiest chats`, ctx.chats.length ? chart((c, w) => lineChart(c, w, {
      labels: Array.from({ length: ctxN }, (_, i) => `#${i + 1}`), series: ctx.chats.map((ch, i) => ({ name: ch.title, color: COLORS[i % COLORS.length], values: Array.from({ length: ctxN }, (_, j) => (ch.points[j] ? ch.points[j][1] : null)) })) }),
    legend(ctx.chats.map((ch, i) => ({ name: `${ch.title}${ch.size ? ` · peak ${compact(ch.peak)} of ${compact(ch.size)}` : ''}`, color: COLORS[i % COLORS.length] })))) : h('div.chart-empty', 'No chats in this range'), 'span2'));
}

async function tabUsage() {
  const [heat, toks, rat] = await Promise.all([api('/api/insights/heatmap?' + iq()), api('/api/insights/tokens?' + iq({ dim: tokDim })), api('/api/insights/ratings?' + iq())]);
  const days = ['Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat', 'Sun'];
  const heatBox = h('div');
  const drawHeat = () => { heatBox.textContent = ''; put(heatBox, heat.total ? chart((c, w) => heatmapGrid(c, w, { rows: heat[heatMode], rowLabels: days, colLabels: Array.from({ length: 24 }, (_, i) => String(i).padStart(2, '0')), fmt: num, unit: heatMode === 'replies' ? ' replies' : ' tokens', color: heatMode === 'replies' ? 'var(--chart-1)' : 'var(--chart-5)' })) : h('div.chart-empty', 'No replies in this range')); };
  drawHeat();
  const tokBox = h('div');
  const dims = [['model', 'Model'], ['provider', 'Provider'], ['agent', 'Agent'], ['channel', 'Published key'], ['apikey', 'API key']];
  const drawTok = (d) => { tokBox.textContent = ''; put(tokBox, sortTable([{ key: 'label', label: dims.find((x) => x[0] === tokDim)[1] }, { key: 'replies', label: 'Requests', num: true, fmt: num },
    { key: 'prompt_tokens', label: 'Prompt', num: true, fmt: compact }, { key: 'cached_tokens', label: 'Cached', num: true, fmt: compact }, { key: 'output_tokens', label: 'Output', num: true, fmt: compact },
    { key: 'total_tokens', label: 'Total', num: true, fmt: compact }, { key: 'avg_tps', label: 'tok/s', num: true, fmt: (v) => fx(v) }], d.rows,
  { csv: '/api/insights/tokens?' + iq({ dim: tokDim, format: 'csv' }) })); };
  drawTok(toks);
  const hourly = rat.range.bucket === 'hour';
  const ratingCols = [{ key: 'label', label: 'Name' }, { key: 'up', label: 'Up', num: true, fmt: num }, { key: 'down', label: 'Down', num: true, fmt: num }, { key: 'share_up', label: 'Positive', num: true, fmt: (v) => (v == null ? '–' : `${Math.round(v * 100)}%`) }];
  return h('div.chart-grid',
    card('When it is used', 'Replies by weekday and hour (your time zone)', h('div.col.gap8', segmented([{ value: 'replies', label: 'Replies' }, { value: 'tokens', label: 'Output tokens' }], heatMode, (v) => { heatMode = v; drawHeat(); }), heatBox), 'span2'),
    card('Tokens by…', 'Sort by any column; export what you see as CSV', h('div.col.gap8', segmented(dims.map(([value, label]) => ({ value, label })), tokDim, async (v) => { tokDim = v; try { drawTok(await api('/api/insights/tokens?' + iq({ dim: v }))); } catch (e) { toastError(e); } }), tokBox), 'span2'),
    card('Ratings over time', `Thumbs up and down on published agents ${hourly ? 'per hour' : 'per day'} (${rat.totals.up} up · ${rat.totals.down} down)`, rat.series.length ? chart((c, w) => barChart(c, w, { labels: rat.series.map((p) => tLabel(p.t, hourly)), fmt: num,
      series: [{ name: 'Up', color: 'var(--chart-2)', values: rat.series.map((p) => p.up) }, { name: 'Down', color: 'var(--error)', values: rat.series.map((p) => p.down) }] }), legend([{ name: 'Up', color: 'var(--chart-2)' }, { name: 'Down', color: 'var(--error)' }])) : h('div.chart-empty', 'No ratings in this range')),
    card('Ratings by agent', 'Published-agent feedback', sortTable(ratingCols, rat.by_agent, { empty: 'No ratings in this range' })),
    card('Ratings by model', 'Model of the rated conversation', sortTable(ratingCols, rat.by_model, { empty: 'No ratings in this range' })));
}

async function tabCost() {
  const e = await api('/api/insights/energy?' + iq());
  const p = e.prefs; const cur = p.currency || '';
  const money = (v) => (v == null ? '–' : `${cur}${Math.abs(v) < 1 ? Number(v).toFixed(4) : Number(v).toFixed(2)}`);
  const t = e.totals;
  const kpi = (label, value, sub, ic) => h('div.card.filled.kpi', h('div.row', icon(ic, 's20'), h('span.label-m.muted', label)), h('div.kpi-v', value), h('div.body-s.muted.kpi-sub', sub));
  const form = prefsForm(p);
  return h('div.col.gap16',
    h('div.ins-note' + (p.examples ? '.warn' : ''), icon('info'), h('div', h('b', 'Estimates, not measurements. '),
      'Energy is generation time × the watts you set per model size; the cloud comparison uses your price table. ',
      p.examples ? h('b', 'The figures below are examples, not current prices or measured power: edit them for your machine and the API you compare against.') : 'Using your own figures.')),
    h('div.kpi-grid',
      kpi('Energy (estimate)', `${fx(t.wh, t.wh < 10 ? 2 : 0)} Wh`, `${duration(t.seconds)} of generation`, 'bolt'),
      kpi('Electricity (estimate)', money(t.electricity), `at ${cur}${p.electricity_per_kwh}/kWh`, 'bolt'),
      kpi('Same tokens via API', money(t.cloud), e.compare.name, 'table_chart'),
      kpi('Saved (estimate)', money(t.saved), 'API price minus electricity', 'insights')),
    h('div.chart-grid',
      card('By model', 'Estimated energy and API-equivalent cost', sortTable([{ key: 'model', label: 'Model', fmt: (v) => shortModel(v) }, { key: 'class', label: 'Size class' },
        { key: 'seconds', label: 'Generation', num: true, fmt: duration }, { key: 'wh', label: 'Wh', num: true, fmt: (v) => fx(v, 2) },
        { key: 'cloud', label: 'API cost', num: true, fmt: money }, { key: 'saved', label: 'Saved', num: true, fmt: money }], e.by_model), 'span2'),
      card('Your figures', 'Watts per model size class, electricity price and the API price table (per million tokens)', form, 'span2')));
}

function prefsForm(p) {
  const st = JSON.parse(JSON.stringify(p));
  const numIn = (val, set, label, step = '0.01') => h('input.input.dense', { type: 'number', min: 0, step, value: val, 'aria-label': label, oninput: (e) => set(e.target.value) });
  const classes = [['small', 'Small (≤ 4B)'], ['medium', 'Medium (≤ 14B)'], ['large', 'Large (≤ 40B)'], ['xl', 'Very large'], ['unknown', 'Unknown size']];
  const rows = h('div.col.gap8');
  const drawRows = () => { rows.textContent = ''; put(rows, st.prices.map((pr, i) => h('div.price-row',
    h('input.input.dense', { value: pr.name, 'aria-label': 'Name', oninput: (e) => { pr.name = e.target.value; } }),
    numIn(pr.input, (v) => { pr.input = v; }, 'Input price per million tokens'), numIn(pr.output, (v) => { pr.output = v; }, 'Output price per million tokens'),
    h('label.row.gap4.body-s', h('input', { type: 'radio', name: 'ins-compare', checked: st.compare === i, onchange: () => { st.compare = i; } }), 'compare'),
    h('button.icon-btn', { title: 'Remove', 'aria-label': 'Remove price row', disabled: st.prices.length < 2, onclick: () => { st.prices.splice(i, 1); st.compare = Math.min(st.compare, st.prices.length - 1); drawRows(); } }, icon('close'))))); };
  drawRows();
  const save = async () => {
    try {
      await api('/api/insights/prefs', 'PUT', { ...st, exclude_providers: String(st.exclude_providers).split(',').map((x) => x.trim()).filter(Boolean) });
      toast('Saved'); drawInsights('cost');
    } catch (e) { toastError(e); }
  };
  return h('div.col.gap12',
    h('div.watts-grid', classes.map(([k, label]) => field(`${label}, W`, numIn(st.watts[k], (v) => { st.watts[k] = v; }, `${label} watts`, '1')))),
    h('div.row.gap12.wrap', field('Electricity per kWh', numIn(st.electricity_per_kwh, (v) => { st.electricity_per_kwh = v; }, 'Electricity price per kWh')),
      field('Currency symbol', h('input.input.dense', { value: st.currency, maxlength: 4, 'aria-label': 'Currency symbol', oninput: (e) => { st.currency = e.target.value; } })),
      field('Not counted as saved (providers)', h('input.input.dense', { value: (st.exclude_providers || []).join(', '), placeholder: 'e.g. openrouter', 'aria-label': 'Providers not counted', oninput: (e) => { st.exclude_providers = e.target.value; } }))),
    h('div.label-m.muted', 'API prices per million tokens: name · input · output'), rows,
    h('div.row.gap8', h('button.btn.text', { onclick: () => { st.prices.push({ name: 'My API', input: 0, output: 0 }); drawRows(); } }, icon('add'), 'Add price'), h('span.grow'), h('button.btn.filled', { onclick: save }, 'Save')));
}

async function tabSystem() {
  const mem = await api('/api/insights/memory?' + iq());
  live.hist = [];
  els.live = h('div.live-grid');
  els.loaded = h('div');
  const markers = mem.events.map((ev) => ({ t: ev.ts, color: ev.action === 'load' ? 'var(--chart-2)' : 'var(--chart-4)',
    label: `${ev.action === 'load' ? 'Loaded' : 'Unloaded'} ${shortModel(ev.model || '')}${ev.seconds ? ` in ${ev.seconds} s` : ''}${ev.reason ? ` (${ev.reason})` : ''}` }));
  const series = [{ name: 'System used', color: 'var(--chart-1)', points: mem.samples.map((x) => [x.ts, x.used_gb]) },
    { name: 'Models', color: 'var(--chart-3)', points: mem.samples.map((x) => [x.ts, x.models_gb]) },
    { name: 'Swap', color: 'var(--chart-4)', points: mem.samples.map((x) => [x.ts, x.swap_gb]) }];
  const total = Math.max(0, ...mem.samples.map((x) => x.total_gb || 0));
  return h('div.col.gap16',
    h('div.card.outlined.chart-card', h('div.chart-head.row', h('div.grow', h('div.title-s', 'Live'), h('div.body-s.muted', 'Updates every 2 seconds while this tab is open and visible')), h('span.live-dot', { 'aria-hidden': 'true' })), els.live, els.loaded),
    card('Memory timeline', `Sampled every minute${total ? ` · ${total} GB installed` : ''}; dashed lines mark model loads (teal) and unloads (pink)`,
      chart((c, w) => timeChart(c, w, { series, markers, x0: mem.range.from, x1: mem.range.to, fmt: (v) => v.toFixed(v < 10 ? 1 : 0), unit: ' GB', max: total || undefined }),
        legend([...series.map((x) => ({ name: x.name, color: x.color })), { name: 'Load', color: 'var(--chart-2)' }, { name: 'Unload', color: 'var(--chart-4)' }]))));
}

function startLive() {
  stopLive();
  if (document.hidden || S.page !== 'analytics' || tab !== 'system') return;
  const tick = async () => {
    if (document.hidden || S.page !== 'analytics' || tab !== 'system' || !els.live?.isConnected) { stopLive(); return; }
    try { drawLive(await api('/api/insights/live')); } catch { /* keep the last numbers */ }
    if (live.timer !== null) live.timer = setTimeout(tick, 2000);
  };
  live.timer = 0; tick();
}
function stopLive() { if (live.timer) clearTimeout(live.timer); live.timer = null; }
function drawLive(d) {
  live.hist.push(d); if (live.hist.length > 60) live.hist.shift();
  const hs = (f) => live.hist.map(f);
  const tile = (label, value, sub, vals, color, ic) => h('div.card.filled.kpi', h('div.row', icon(ic, 's20'), h('span.label-m.muted', label)), h('div.kpi-v', value), h('div.body-s.muted.kpi-sub', sub), vals ? h('div.kpi-spark', sparkline(vals, { width: 160, color })) : null);
  els.live.textContent = '';
  put(els.live,
    tile('CPU', d.cpu_percent == null ? '–' : `${d.cpu_percent.toFixed(0)}%`, 'all processes, all cores', hs((x) => x.cpu_percent), COLORS[0], 'insights'),
    tile('Memory', d.memory ? `${d.memory.used_gb} GB` : '–', d.memory ? `of ${d.memory.total_gb} GB` : 'unavailable', hs((x) => x.memory?.used_gb), COLORS[2], 'memory'),
    tile('Swap', d.swap ? `${d.swap.used_gb} GB` : '–', d.swap ? `of ${d.swap.total_gb} GB` : 'unavailable', hs((x) => x.swap?.used_gb), COLORS[3], 'swap_horiz'),
    tile('Queue', num(d.queue), `${num(d.in_flight)} generating now`, hs((x) => x.queue + x.in_flight), COLORS[4], 'schedule'),
    tile('Tokens/s', fx(d.rate.tokens_per_s), d.rate.last_reply_tps ? `last minute · last reply ${d.rate.last_reply_tps} tok/s` : 'last minute average', hs((x) => x.rate.tokens_per_s), COLORS[1], 'speed'));
  els.loaded.textContent = '';
  put(els.loaded, d.loaded.length ? h('div.table-wrap', h('table.table', h('thead', h('tr', h('th', 'Loaded model'), h('th', 'State'), h('th.num', 'Memory'), h('th.num', 'Generating'), h('th.num', 'Idle'))),
    h('tbody', d.loaded.map((m) => h('tr', h('td.ellipsis', { title: m.model }, shortModel(m.model)), h('td', m.state), h('td.num', m.memory_gb != null ? `${m.memory_gb} GB` : '–'), h('td.num', num(m.generating)), h('td.num', duration(m.idle_seconds || 0)))))))
    : h('div.chart-empty', 'No model loaded'));
}

async function tabAdmin() {
  const d = await api('/api/insights/admin/usage?' + iq());
  const q = iq();
  const csv = (table) => `/api/insights/admin/usage?format=csv&table=${table}&${q}`;
  const pct = (v) => (v == null ? '–' : `${(v * 100).toFixed(v < 0.1 ? 1 : 0)}%`);
  const base = [{ key: 'replies', label: 'Requests', num: true, fmt: num }, { key: 'prompt_tokens', label: 'Prompt', num: true, fmt: compact }, { key: 'output_tokens', label: 'Output', num: true, fmt: compact }];
  return h('div.col.gap16',
    h('div.kpi-grid', h('div.card.filled.kpi', h('span.label-m.muted', 'Reply error rate'), h('div.kpi-v', pct(d.error_rates.replies))), h('div.card.filled.kpi', h('span.label-m.muted', 'Tool failure rate'), h('div.kpi-v', pct(d.error_rates.tools)))),
    h('div.chart-grid',
      card('Usage per account', 'Everyone on this server', sortTable([{ key: 'label', label: 'Account' }, ...base, { key: 'error_rate', label: 'Errors', num: true, fmt: pct }], d.per_user, { csv: csv('per_user') }), 'span2'),
      card('Quota consumption', 'Tokens in the last 24 hours against each account’s daily quota', sortTable([{ key: 'label', label: 'Account' }, { key: 'role', label: 'Role' },
        { key: 'used_24h', label: 'Used', num: true, fmt: compact }, { key: 'quota', label: 'Quota', num: true, fmt: (v) => (v ? compact(v) : 'none') },
        { key: 'share', label: 'Share', num: true, fmt: (v) => (v == null ? '–' : h('span.quota', h('span.quota-bar', h('i', { style: { width: `${Math.min(100, v * 100)}%`, background: v >= 0.9 ? 'var(--error)' : 'var(--chart-1)' } })), pct(v))) }], d.quotas, { csv: csv('quotas') }), 'span2'),
      card('Per personal API key', 'OpenAI / Ollama-compatible API traffic', sortTable([{ key: 'label', label: 'Key' }, { key: 'owner', label: 'Owner' }, ...base, { key: 'error_rate', label: 'Errors', num: true, fmt: pct }], d.per_api_key, { csv: csv('per_api_key') })),
      card('Per published-agent key', 'Conversations through published agents', sortTable([{ key: 'label', label: 'Key' }, ...base], d.per_published_key, { csv: csv('per_published_key') })),
      card('Top agents', 'By total tokens', sortTable([{ key: 'label', label: 'Agent' }, ...base], d.top_agents, { csv: csv('top_agents') })),
      card('Errors by model', 'Replies that ended in an error', sortTable([{ key: 'key', label: 'Model', fmt: (v) => shortModel(v || 'unknown') }, { key: 'replies', label: 'Replies', num: true, fmt: num }, { key: 'errors', label: 'Errors', num: true, fmt: num }, { key: 'error_rate', label: 'Rate', num: true, fmt: pct }], d.errors_by_model, { csv: csv('errors_by_model') }))));
}

async function tabAlerts() {
  const a = await api('/api/insights/alerts');
  const kinds = Object.entries(a.kinds).filter(([k]) => k !== 'disk_free_below' || a.host_kinds.includes(k));
  const nf = { kind: kinds[0][0], model: data.filters.models[0] || '', threshold: '', window_hours: 24 };
  const modelSel = h('div.filter-sel', select(data.filters.models.map((m) => ({ value: m, label: shortModel(m) })), nf.model, (v) => { nf.model = v; }, 'input.dense'));
  const sync = () => { modelSel.hidden = nf.kind !== 'tps_below'; };
  sync();
  const add = async () => {
    try { await api('/api/insights/alerts', 'POST', { ...nf, threshold: Number(nf.threshold), window_hours: Number(nf.window_hours) }); await api('/api/insights/alerts/check', 'POST', {}); drawInsights('alerts'); banners(); } catch (e) { toastError(e); }
  };
  const rows = a.alerts.map((x) => h('div.list-item.static.alert-row',
    h('span.chip.small.static.' + (!x.state ? 'tonal' : x.state.firing ? 'err' : 'ok'), !x.state ? 'not checked' : x.state.firing ? 'firing' : x.state.value == null ? 'no data' : 'ok'),
    h('span.tx', h('div.h', `${x.label}: ${x.threshold}${x.model ? ` · ${shortModel(x.model)}` : ''}`), h('div.s', `${x.state ? x.state.message : 'Waiting for the next check'} · window ${x.window_hours} h`)),
    h('button.btn.text.small', { onclick: async () => { try { await api(`/api/insights/alerts/${encodeURIComponent(x.id)}`, 'PUT', { enabled: !x.enabled }); drawInsights('alerts'); } catch (e) { toastError(e); } } }, x.enabled ? 'Pause' : 'Resume'),
    h('button.icon-btn', { title: 'Delete alert', 'aria-label': 'Delete alert', onclick: async () => { try { await api(`/api/insights/alerts/${encodeURIComponent(x.id)}`, 'DELETE'); drawInsights('alerts'); banners(); } catch (e) { toastError(e); } } }, icon('delete'))));
  const out = h('div.col.gap16',
    card('Alerts', 'Checked every ten minutes, in the daily maintenance, and when you press Check now. Firing alerts show as a banner here.', h('div.col.gap12',
      rows.length ? h('div.col', rows) : h('div.chart-empty', 'No alerts yet'),
      h('div.alert-form',
        h('div.filter-sel', select(kinds.map(([value, label]) => ({ value, label })), nf.kind, (v) => { nf.kind = v; sync(); }, 'input.dense')), modelSel,
        h('input.input.dense', { type: 'number', min: 0, step: 'any', placeholder: 'Threshold', 'aria-label': 'Threshold', oninput: (e) => { nf.threshold = e.target.value; } }),
        h('input.input.dense', { type: 'number', min: 0.25, step: 'any', value: 24, 'aria-label': 'Window in hours', title: 'Window in hours', oninput: (e) => { nf.window_hours = e.target.value; } }),
        h('button.btn.tonal', { onclick: add }, icon('add'), 'Add'),
        h('button.btn.text', { onclick: async () => { try { await api('/api/insights/alerts/check', 'POST', {}); drawInsights('alerts'); banners(); } catch (e) { toastError(e); } } }, icon('refresh'), 'Check now')),
      a.queue_measured ? null : h('div.body-s.muted', 'Queue wait is not recorded yet: a queue-wait alert reports “no data” until it is.'))));
  if (IS_ADMIN) put(out, await reportsCard());
  return out;
}

async function reportsCard() {
  const [sch, list] = await Promise.all([api('/api/insights/reports/schedule'), api('/api/insights/reports')]);
  const st = { frequency: sch.frequency, format: sch.format, keep: sch.keep };
  const save = async () => { try { await api('/api/insights/reports/schedule', 'PUT', { ...st, keep: Number(st.keep) }); toast('Saved'); drawInsights('alerts'); } catch (e) { toastError(e); } };
  return card('Scheduled reports', 'A usage summary written to the data folder’s reports/ folder; the newest are kept', h('div.col.gap12',
    h('div.alert-form',
      h('div.filter-sel', select([{ value: 'off', label: 'Off' }, { value: 'daily', label: 'Daily' }, { value: 'weekly', label: 'Weekly' }], st.frequency, (v) => { st.frequency = v; }, 'input.dense')),
      h('div.filter-sel', select([{ value: 'md', label: 'Markdown' }, { value: 'csv', label: 'CSV' }, { value: 'json', label: 'JSON' }], st.format, (v) => { st.format = v; }, 'input.dense')),
      field('Keep', h('input.input.dense', { type: 'number', min: 1, max: 365, value: st.keep, 'aria-label': 'Reports to keep', oninput: (e) => { st.keep = e.target.value; } })),
      h('button.btn.tonal', { onclick: save }, 'Save'),
      h('button.btn.text', { onclick: async () => { try { await api('/api/insights/reports', 'POST', { format: st.format }); drawInsights('alerts'); } catch (e) { toastError(e); } } }, icon('description'), 'Generate now')),
    list.reports.length ? h('div.table-wrap', h('table.table', h('thead', h('tr', h('th', 'Report'), h('th.num', 'Size'), h('th', ''))),
      h('tbody', list.reports.map((r) => h('tr', h('td.ellipsis', r.name), h('td.num', bytes(r.size)), h('td.num',
        h('button.icon-btn', { title: 'Download', 'aria-label': `Download ${r.name}`, onclick: () => downloadUrl(`/api/insights/reports/${encodeURIComponent(r.name)}`) }, icon('download')),
        h('button.icon-btn', { title: 'Delete', 'aria-label': `Delete ${r.name}`, onclick: async () => { try { await api(`/api/insights/reports/${encodeURIComponent(r.name)}`, 'DELETE'); drawInsights('alerts'); } catch (e) { toastError(e); } } }, icon('delete'))))))))
      : h('div.chart-empty', 'No reports yet')));
}

async function banners() {
  if (!els.banner) return;
  let act = [];
  try { act = (await api('/api/insights/alerts/active')).active; } catch { return; }
  els.banner.textContent = '';
  if (act.length) put(els.banner, h('div.ins-banner', { role: 'status' }, icon('warning'), h('div.grow', h('b', `${act.length} alert${act.length === 1 ? '' : 's'} firing`), h('div.body-s', act.slice(0, 3).map((x) => x.message).join(' · '))),
    h('button.btn.text.small', { onclick: () => { tab = 'alerts'; els.tabs.set('alerts'); render(); } }, 'Open')));
}
