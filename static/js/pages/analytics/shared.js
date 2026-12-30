// What every Analytics view shares: the state (filters, open tab, loaded data), the query it gives, cards, charts whose
// observers stop with the view, and the sortable table.

import { h, icon, S, duration, downloadUrl, put, BOOT } from '../../core.js';
import { responsive } from '../../charts.js';

export const IS_SERVER = (BOOT.config || {}).mode === 'server';
export const IS_ADMIN = !IS_SERVER || (BOOT.me || {}).role === 'admin';
export const RANGES = [['24h', '24 hours', 1], ['7d', '7 days', 7], ['28d', '28 days', 28]];
export const F = { range: '7d', agent: '', model: '', from: '', to: '' };
/** tab: the open tab; data: the last /api/analytics answer. */
export const state = { tab: 'overview', data: null };

// ------------------------------------------------------------------ queries
export function bounds() {
  const now = Date.now() / 1000;
  if (F.range === 'custom') {
    const from = F.from ? new Date(F.from + 'T00:00:00').getTime() / 1000 : now - 28 * 86400;
    const to = F.to ? new Date(F.to + 'T23:59:59').getTime() / 1000 : now;
    return [from, to];
  }
  const days = (RANGES.find((r) => r[0] === F.range) || RANGES[1])[2];
  return [now - days * 86400, now];
}
export function query() {
  const [from, to] = bounds();
  const p = new URLSearchParams({ start: String(from), end: String(to) });
  if (F.agent) p.set('agent', F.agent);
  if (F.model) p.set('model', F.model);
  return p;
}
const tz = () => -new Date().getTimezoneOffset();
/** The query of the /api/insights endpoints: the filters, the time zone and `extra`. */
export function iq(extra = {}) {
  const p = query(); p.set('tz', String(tz()));
  for (const [k, v] of Object.entries(extra)) if (v != null && v !== '') p.set(k, v);
  return p;
}

// ------------------------------------------------------------------ labels
/** What the retention setting means for the records shown here. */
export function keptFor() {
  const days = S.settings.retention_days ?? S.status.retention_days ?? 28;
  return days ? `Records older than ${days} days are removed automatically.` : 'Records are kept until you delete them.';
}
export const tLabel = (t, hourly) => { const dt = new Date(t * 1000); return hourly ? dt.toLocaleTimeString(undefined, { hour: '2-digit' }) : dt.toLocaleDateString(undefined, { month: 'short', day: 'numeric' }); };
export const fx = (v, d = 1) => (v == null ? '–' : Number(v).toFixed(d));
export const secs = (v) => (v == null ? '–' : v < 10 ? `${v.toFixed(2)} s` : duration(v));

// ------------------------------------------------------------------ cards and charts
export function card(title, sub, body, cls = '') {
  return h('div.card.outlined.chart-card' + (cls ? '.' + cls : ''), h('div.chart-head', h('div.title-s', title), sub ? h('div.body-s.muted', sub) : null), body);
}
export const kpi = (label, value, sub, spark, ic) => h('div.card.filled.kpi', h('div.row', icon(ic, 's20'), h('span.label-m.muted', label)), h('div.kpi-v', value), h('div.body-s.muted.kpi-sub', sub || ''), spark ? h('div.kpi-spark', spark) : null);
/** A box filled by a drawing function that needs no width: filled((box) => hbars(box, {…})). */
export function filled(draw) { const box = h('div'); draw(box); return box; }

let observers = []; let generation = 0;
/** A chart that redraws when its width changes, until stopCharts(). */
export function chart(drawFn, extra) {
  const box = h('div.chart-box'); const mine = generation;
  queueMicrotask(() => { if (mine === generation) observers.push(responsive(box, drawFn)); });
  return extra ? h('div.col.gap8', box, extra) : box;
}
export function stopCharts() { generation += 1; observers.forEach((o) => o.disconnect()); observers = []; }

/** Sortable table: cols [{key, label, num, fmt}], rows [obj]. Header buttons sort; optional CSV link. */
export function sortTable(cols, rows, { csv, empty = 'No data in this range', limit = 200 } = {}) {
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
