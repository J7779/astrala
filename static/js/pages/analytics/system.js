// Analytics → System: live CPU, memory, queue and speed (polled only while the tab is open and visible), and the memory
// timeline.

import { h, num, duration, shortModel, api, put } from '../../core.js';
import { sparkline, legend, COLORS, timeChart } from '../../charts.js';
import { card, chart, kpi, iq, fx } from './shared.js';

const els = {}; let hist = []; let timer = 0; let run = 0;

export async function build() {
  const mem = await api('/api/insights/memory?' + iq());
  hist = [];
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

/** Poll the live numbers until stop(). Starting again never leaves two loops running. */
export function start() {
  stop();
  const mine = run;
  const tick = async () => {
    try { const d = await api('/api/insights/live'); if (mine === run) drawLive(d); } catch { /* keep the last numbers */ }
    if (mine === run) timer = setTimeout(tick, 2000);
  };
  tick();
}
export function stop() { run += 1; clearTimeout(timer); }

function drawLive(d) {
  hist.push(d); if (hist.length > 60) hist.shift();
  const hs = (f) => hist.map(f);
  const tile = (label, value, sub, vals, color, ic) => kpi(label, value, sub, sparkline(vals, { width: 160, color }), ic);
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
