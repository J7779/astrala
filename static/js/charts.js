// Hand-rolled SVG charts: line/area, stacked bars, horizontal bars, histograms and donuts.
// Each function draws into a container at its current width; `responsive()` redraws on resize.
// Every chart is one image to assistive technology, with a sentence that says what it shows.

import { h, compact, put } from './core.js';

const NS = 'http://www.w3.org/2000/svg';
const s = (tag, attrs = {}, ...kids) => {
  const n = document.createElementNS(NS, tag);
  for (const [k, v] of Object.entries(attrs)) if (v != null) n.setAttribute(k, v);
  for (const k of kids.flat()) if (k != null) n.append(k);
  return n;
};
export const COLORS = ['var(--chart-1)', 'var(--chart-2)', 'var(--chart-3)', 'var(--chart-4)', 'var(--chart-5)', 'var(--chart-6)', 'var(--chart-7)', 'var(--chart-8)'];

function niceMax(v) {
  if (!v || v <= 0) return 1;
  const p = Math.pow(10, Math.floor(Math.log10(v)));
  const f = v / p;
  return (f <= 1 ? 1 : f <= 2 ? 2 : f <= 2.5 ? 2.5 : f <= 5 ? 5 : 10) * p;
}
function tooltip() {
  let tip = document.querySelector('.chart-tip');
  if (!tip) { tip = h('div.chart-tip', { hidden: true }); document.body.append(tip); }
  return tip;
}
/** rows: [{name, value, color}] (a swatch, a name and a value) or plain strings. */
function showTip(e, title, rows) {
  const tip = tooltip();
  tip.textContent = ''; tip.hidden = false;
  put(tip, h('b', title), rows.map((r) => (typeof r === 'string' ? h('div', r)
    : h('div', h('i', { style: { background: r.color } }), `${r.name}: `, h('b', r.value)))));
  const w = tip.offsetWidth; const hgt = tip.offsetHeight;
  tip.style.left = Math.min(innerWidth - w - 8, Math.max(8, e.clientX + 14)) + 'px';
  tip.style.top = Math.max(8, e.clientY - hgt - 10) + 'px';
}
const hideTip = () => { const t = document.querySelector('.chart-tip'); if (t) t.hidden = true; };
/** Show a tooltip while the pointer is over `node`: tip(event) → [title, rows]. */
function hover(node, tip, leave) {
  node.addEventListener('mousemove', (e) => showTip(e, ...tip(e)));
  node.addEventListener('mouseleave', () => { if (leave) leave(); hideTip(); });
}
const colorOf = (item, i) => item.color || COLORS[i % COLORS.length];
const label = (svg, text) => svg.setAttribute('aria-label', text);
/** 'Output: highest 1.2k (Tue 2), latest 300' for a series of [label, value] points. */
function summary(name, points, show) {
  const known = points.filter((p) => p[1] != null);
  if (!known.length) return `${name}: no data`;
  const top = known.reduce((a, b) => (b[1] > a[1] ? b : a));
  return `${name}: highest ${show(top[1])} (${top[0]}), latest ${show(known[known.length - 1][1])}`;
}
const span = (labels) => (labels.length ? ` from ${labels[0]} to ${labels[labels.length - 1]}` : '');

export function responsive(container, draw) {
  let w = 0;
  const run = () => { const cw = container.clientWidth; if (cw && cw !== w) { w = cw; container.textContent = ''; draw(container, cw); } };
  const ro = new ResizeObserver(() => requestAnimationFrame(run));
  ro.observe(container);
  run();
  return ro;
}
export function legend(items) {
  return h('div.chart-legend', items.map((it, i) => h('span', h('i', { style: { background: colorOf(it, i) } }), it.name)));
}

function frame(width, height, pad) {
  const svg = s('svg', { width, height, viewBox: `0 0 ${width} ${height}`, class: 'chart', role: 'img' });
  return { svg, x0: pad.l, x1: width - pad.r, y0: pad.t, y1: height - pad.b, w: width - pad.l - pad.r, h: height - pad.t - pad.b };
}
function yAxis(f, max, fmt, ticks = 4) {
  const g = s('g', { class: 'axis' });
  for (let i = 0; i <= ticks; i++) {
    const v = (max * i) / ticks; const y = f.y1 - (f.h * i) / ticks;
    g.append(s('line', { x1: f.x0, x2: f.x1, y1: y, y2: y, class: 'grid' }), s('text', { x: f.x0 - 8, y: y + 4, 'text-anchor': 'end' }, fmt(v)));
  }
  return g;
}
function xLabels(f, labels, band) {
  const g = s('g', { class: 'axis' });
  const n = labels.length;
  const every = Math.max(1, Math.ceil(n / Math.max(2, Math.floor(f.w / 64))));
  labels.forEach((lab, i) => { if (i % every === 0 || i === n - 1 && (n - 1) % every > every / 2) g.append(s('text', { x: f.x0 + band * (i + 0.5), y: f.y1 + 18, 'text-anchor': 'middle' }, lab)); });
  return g;
}

/** series: [{name, color, values: [number|null]}], labels: [string] */
export function lineChart(container, width, { series, labels, height = 220, fmt = compact, area = false, unit = '' }) {
  const f = frame(width, height, { l: 46, r: 12, t: 12, b: 28 });
  const max = niceMax(Math.max(0, ...series.flatMap((x) => x.values.filter((v) => v != null))));
  const n = labels.length; const band = f.w / Math.max(n, 1);
  f.svg.append(yAxis(f, max, fmt), xLabels(f, labels, band));
  const X = (i) => f.x0 + band * (i + 0.5); const Y = (v) => f.y1 - (v / max) * f.h;
  series.forEach((sr, si) => {
    const color = colorOf(sr, si);
    let d = ''; let started = false; const pts = [];
    sr.values.forEach((v, i) => { if (v == null) { started = false; return; } d += `${started ? 'L' : 'M'}${X(i).toFixed(1)},${Y(v).toFixed(1)}`; started = true; pts.push([i, v]); });
    if (area && pts.length > 1) {
      const filled = sr.values.map((v) => v || 0);
      f.svg.append(s('path', { d: `M${X(0)},${f.y1}` + filled.map((v, i) => `L${X(i).toFixed(1)},${Y(v).toFixed(1)}`).join('') + `L${X(n - 1)},${f.y1}Z`, fill: color, opacity: 0.14 }));
    }
    f.svg.append(s('path', { d, fill: 'none', stroke: color, 'stroke-width': 2.2, 'stroke-linejoin': 'round', 'stroke-linecap': 'round' }));
    if (pts.length <= 40) for (const [i, v] of pts) f.svg.append(s('circle', { cx: X(i), cy: Y(v), r: pts.length === 1 ? 4 : 2.6, fill: color }));
  });
  const cursor = s('line', { y1: f.y0, y2: f.y1, class: 'cursor', visibility: 'hidden' });
  const hit = s('rect', { x: f.x0, y: f.y0, width: f.w, height: f.h, fill: 'transparent' });
  hover(hit, (e) => {
    const r = f.svg.getBoundingClientRect();
    const i = Math.min(n - 1, Math.max(0, Math.floor((e.clientX - r.left - f.x0) / band)));
    cursor.setAttribute('x1', X(i)); cursor.setAttribute('x2', X(i)); cursor.setAttribute('visibility', 'visible');
    return [labels[i], series.map((sr, si) => ({ name: sr.name, color: colorOf(sr, si), value: sr.values[i] == null ? '–' : fmt(sr.values[i]) + unit }))];
  }, () => cursor.setAttribute('visibility', 'hidden'));
  label(f.svg, `Line chart${span(labels)}. ${series.map((sr) => summary(sr.name, sr.values.map((v, i) => [labels[i], v]), (v) => fmt(v) + unit)).join('. ')}`);
  f.svg.append(cursor, hit);
  container.append(f.svg);
}

/** Stacked vertical bars. series: [{name, color, values}] */
export function barChart(container, width, { series, labels, height = 220, fmt = compact, unit = '' }) {
  const f = frame(width, height, { l: 46, r: 12, t: 12, b: 28 });
  const n = labels.length; const band = f.w / Math.max(n, 1);
  const totals = labels.map((_, i) => series.reduce((a, sr) => a + (sr.values[i] || 0), 0));
  const max = niceMax(Math.max(0, ...totals));
  f.svg.append(yAxis(f, max, fmt), xLabels(f, labels, band));
  const bw = Math.max(2, Math.min(34, band * 0.68));
  labels.forEach((lab, i) => {
    let y = f.y1;
    series.forEach((sr, si) => {
      const v = sr.values[i] || 0;
      if (!v) return;
      const hh = (v / max) * f.h;
      y -= hh;
      const top = si === series.length - 1 || !series.slice(si + 1).some((o) => o.values[i]);
      f.svg.append(s('rect', { x: f.x0 + band * (i + 0.5) - bw / 2, y, width: bw, height: Math.max(hh, 1), rx: top ? Math.min(4, bw / 3) : 0, fill: colorOf(sr, si) }));
    });
    const hit = s('rect', { x: f.x0 + band * i, y: f.y0, width: band, height: f.h, fill: 'transparent' });
    hover(hit, () => [lab, series.map((sr, si) => ({ name: sr.name, color: colorOf(sr, si), value: fmt(sr.values[i] || 0) + unit }))]);
    f.svg.append(hit);
  });
  label(f.svg, `Bar chart${span(labels)}. ${series.map((sr) => summary(sr.name, labels.map((lab, i) => [lab, sr.values[i] || 0]), (v) => fmt(v) + unit)).join('. ')}`);
  container.append(f.svg);
}

/** Histogram from bins [{x0, x1, n}] */
export function histogram(container, width, { bins, height = 180, color = COLORS[0], fmtX = (v) => compact(v), unit = '' }) {
  const f = frame(width, height, { l: 36, r: 8, t: 10, b: 28 });
  if (!bins.length) { container.append(h('div.chart-empty', 'No data in this range')); return; }
  const max = niceMax(Math.max(...bins.map((b) => b.n)));
  const range = (b) => `${fmtX(b.x0)} – ${fmtX(b.x1)}${unit}`;
  const top = bins.reduce((a, b) => (b.n > a.n ? b : a));
  label(f.svg, `Histogram. Most common: ${range(top)} (${top.n} of ${bins.reduce((a, b) => a + b.n, 0)})`);
  f.svg.append(yAxis(f, max, (v) => (Number.isInteger(v) ? String(v) : ''), 2));
  const band = f.w / bins.length;
  bins.forEach((b, i) => {
    const hh = (b.n / max) * f.h;
    const r = s('rect', { x: f.x0 + band * i + 1.5, y: f.y1 - hh, width: Math.max(1, band - 3), height: Math.max(hh, b.n ? 1 : 0), rx: 3, fill: color, opacity: b.n ? 1 : 0 });
    const hit = s('rect', { x: f.x0 + band * i, y: f.y0, width: band, height: f.h, fill: 'transparent' });
    hover(hit, () => [range(b), [`${b.n} repl${b.n === 1 ? 'y' : 'ies'}`]]);
    f.svg.append(r, hit);
  });
  const g = s('g', { class: 'axis' });
  const step = Math.max(1, Math.ceil(bins.length / Math.max(2, Math.floor(f.w / 70))));
  for (let i = 0; i <= bins.length; i += step) g.append(s('text', { x: f.x0 + band * i, y: f.y1 + 18, 'text-anchor': 'middle' }, fmtX(i === bins.length ? bins[i - 1].x1 : bins[i].x0)));
  f.svg.append(g);
  container.append(f.svg);
}

/** Horizontal bars. rows: [{label, value, sub, color, parts: [{value, color}]}] */
export function hbars(container, { rows, fmt = compact, unit = '', max: forcedMax }) {
  if (!rows.length) { container.append(h('div.chart-empty', 'No data in this range')); return; }
  const max = forcedMax || Math.max(...rows.map((r) => r.value)) || 1;
  container.append(h('div.hbars', rows.map((r, i) => h('div.hbar',
    h('div.hb-label', { title: r.title || r.label }, r.label),
    h('div.hb-track', r.parts ? r.parts.map((p) => h('i', { style: { width: `${(100 * p.value) / max}%`, background: p.color } }))
      : h('i', { style: { width: `${Math.max(1, (100 * r.value) / max)}%`, background: colorOf(r, i) } })),
    h('div.hb-value', `${fmt(r.value)}${unit}`, r.sub ? h('span', r.sub) : null)))));
}

export function donut(container, { parts, size = 150, centre, fmt = compact }) {
  const total = parts.reduce((a, p) => a + p.value, 0);
  if (!total) { container.append(h('div.chart-empty', 'No data in this range')); return; }
  const r = size / 2 - 12; const c = 2 * Math.PI * r;
  const svg = s('svg', { width: size, height: size, viewBox: `0 0 ${size} ${size}`, class: 'chart donut', role: 'img' });
  const share = (p) => `${fmt(p.value)} (${((100 * p.value) / total).toFixed(0)}%)`;
  label(svg, `Donut chart. ${parts.map((p) => `${p.name}: ${share(p)}`).join(', ')}`);
  let off = 0;
  parts.forEach((p, i) => {
    const len = (p.value / total) * c;
    const seg = s('circle', { cx: size / 2, cy: size / 2, r, fill: 'none', stroke: colorOf(p, i), 'stroke-width': 18,
      'stroke-dasharray': `${Math.max(len - 2, 0.5)} ${c}`, 'stroke-dashoffset': -off, transform: `rotate(-90 ${size / 2} ${size / 2})` });
    hover(seg, () => [p.name, [share(p)]]);
    svg.append(seg);
    off += len;
  });
  svg.append(s('text', { x: size / 2, y: size / 2 - 2, 'text-anchor': 'middle', class: 'donut-n' }, centre ? centre.value : fmt(total)),
    s('text', { x: size / 2, y: size / 2 + 16, 'text-anchor': 'middle', class: 'donut-l' }, centre ? centre.label : 'total'));
  container.append(h('div.donut-wrap', svg, legend(parts.map((p, i) => ({ name: `${p.name} · ${fmt(p.value)}`, color: colorOf(p, i) })))));
}

/** A tiny trend next to the number it belongs to: decoration, so hidden from assistive technology. */
export function sparkline(values, { width = 120, height = 32, color = COLORS[0] } = {}) {
  const svg = s('svg', { width, height, viewBox: `0 0 ${width} ${height}`, class: 'spark', preserveAspectRatio: 'none', 'aria-hidden': 'true' });
  const vals = values.map((v) => v || 0);
  const max = Math.max(...vals, 1e-9);
  if (vals.length < 2) return svg;
  const X = (i) => 2 + ((width - 4) * i) / (vals.length - 1); const Y = (v) => height - 3 - ((height - 6) * v) / max;
  const d = vals.map((v, i) => `${i ? 'L' : 'M'}${X(i).toFixed(1)},${Y(v).toFixed(1)}`).join('');
  svg.append(s('path', { d: `${d}L${X(vals.length - 1)},${height}L${X(0)},${height}Z`, fill: color, opacity: 0.14 }), s('path', { d, fill: 'none', stroke: color, 'stroke-width': 1.8, 'stroke-linejoin': 'round' }));
  return svg;
}

/** Weekday x hour grid. rows: [[n x cols]], rowLabels, colLabels; one sequential hue (opacity scales with the value). */
export function heatmapGrid(container, width, { rows, rowLabels, colLabels, color = 'var(--chart-1)', fmt = compact, unit = '', tipRow = (r) => r }) {
  const max = Math.max(0, ...rows.flat());
  const padL = 40; const padT = 4; const padB = 22;
  const cols = colLabels.length;
  const cw = Math.max(6, (width - padL - 4) / cols); const ch = Math.max(14, Math.min(26, cw));
  const height = padT + ch * rows.length + padB;
  const svg = s('svg', { width, height, viewBox: `0 0 ${width} ${height}`, class: 'chart heat', role: 'img' });
  const cellName = (ri, ci) => `${tipRow(rowLabels[ri])} ${colLabels[ci]}`;
  const topRow = Math.max(0, rows.findIndex((row) => row.includes(max)));
  label(svg, max ? `Heatmap. Highest: ${cellName(topRow, rows[topRow].indexOf(max))}, ${fmt(max)}${unit}` : 'Heatmap. No data');
  rows.forEach((row, ri) => {
    svg.append(s('text', { x: padL - 6, y: padT + ch * ri + ch / 2 + 4, 'text-anchor': 'end', class: 'heat-l' }, rowLabels[ri]));
    row.forEach((v, ci) => {
      const cell = s('rect', { x: padL + cw * ci + 1, y: padT + ch * ri + 1, width: Math.max(1, cw - 2), height: ch - 2, rx: 3,
        fill: v ? color : 'var(--outline-variant)', 'fill-opacity': v ? (0.15 + 0.85 * v / (max || 1)).toFixed(3) : 0.25 });
      hover(cell, () => [cellName(ri, ci), [`${fmt(v)}${unit}`]]);
      svg.append(cell);
    });
  });
  const every = Math.max(1, Math.ceil(cols / Math.max(2, Math.floor((width - padL) / 34))));
  colLabels.forEach((lab, ci) => { if (ci % every === 0) svg.append(s('text', { x: padL + cw * (ci + 0.5), y: height - 6, 'text-anchor': 'middle', class: 'heat-l' }, lab)); });
  container.append(svg);
}

/** Lines over a numeric time axis with optional vertical event markers.
 * series: [{name, color, points: [[t, v]]}], markers: [{t, color, label}], x0/x1: time range (seconds). */
export function timeChart(container, width, { series, markers = [], x0, x1, height = 220, fmt = compact, unit = '', fmtT = (t) => new Date(t * 1000).toLocaleString(undefined, { month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit' }), max: forcedMax }) {
  const f = frame(width, height, { l: 46, r: 12, t: 12, b: 28 });
  const all = series.flatMap((sr) => sr.points);
  if (!all.length && !markers.length) { container.append(h('div.chart-empty', 'No data in this range')); return; }
  const lo = x0 ?? Math.min(...all.map((p) => p[0]), ...markers.map((m) => m.t));
  const hi = Math.max(lo + 1, x1 ?? Math.max(...all.map((p) => p[0]), ...markers.map((m) => m.t)));
  const max = forcedMax || niceMax(Math.max(0, ...all.map((p) => p[1] || 0)));
  const X = (t) => f.x0 + ((t - lo) / (hi - lo)) * f.w; const Y = (v) => f.y1 - (v / max) * f.h;
  f.svg.append(yAxis(f, max, fmt));
  const g = s('g', { class: 'axis' });
  const nT = Math.max(2, Math.min(6, Math.floor(f.w / 110)));
  for (let i = 0; i <= nT; i++) { const t = lo + ((hi - lo) * i) / nT; g.append(s('text', { x: X(t), y: f.y1 + 18, 'text-anchor': i === 0 ? 'start' : i === nT ? 'end' : 'middle' }, fmtT(t))); }
  f.svg.append(g);
  const mhits = [];
  for (const m of markers) {
    const ln = s('line', { x1: X(m.t), x2: X(m.t), y1: f.y0, y2: f.y1, stroke: m.color || 'var(--outline)', 'stroke-width': 1.5, 'stroke-dasharray': '3 3', class: 'marker' });
    const hit = s('rect', { x: X(m.t) - 4, y: f.y0, width: 8, height: f.h, fill: 'transparent' });
    hover(hit, () => [fmtT(m.t), [String(m.label)]]);
    f.svg.append(ln); mhits.push(hit);
  }
  series.forEach((sr, si) => {
    const color = colorOf(sr, si);
    const d = sr.points.filter((p) => p[1] != null).map((p, i) => `${i ? 'L' : 'M'}${X(p[0]).toFixed(1)},${Y(p[1]).toFixed(1)}`).join('');
    if (d) f.svg.append(s('path', { d, fill: 'none', stroke: color, 'stroke-width': 2, 'stroke-linejoin': 'round' }));
    if (sr.points.length === 1) f.svg.append(s('circle', { cx: X(sr.points[0][0]), cy: Y(sr.points[0][1] || 0), r: 3.5, fill: color }));
  });
  const cursor = s('line', { y1: f.y0, y2: f.y1, class: 'cursor', visibility: 'hidden' });
  const hit = s('rect', { x: f.x0, y: f.y0, width: f.w, height: f.h, fill: 'transparent' });
  hover(hit, (e) => {
    const r = f.svg.getBoundingClientRect(); const t = lo + ((e.clientX - r.left - f.x0) / f.w) * (hi - lo);
    cursor.setAttribute('x1', X(t)); cursor.setAttribute('x2', X(t)); cursor.setAttribute('visibility', 'visible');
    const near = (pts) => pts.reduce((b, p) => (!b || Math.abs(p[0] - t) < Math.abs(b[0] - t) ? p : b), null);
    return [fmtT(t), series.map((sr, si) => { const p = near(sr.points); return { name: sr.name, color: colorOf(sr, si), value: p && p[1] != null ? fmt(p[1]) + unit : '–' }; })];
  }, () => cursor.setAttribute('visibility', 'hidden'));
  label(f.svg, `Line chart from ${fmtT(lo)} to ${fmtT(hi)}. ${series.map((sr) => summary(sr.name, sr.points.map((p) => [fmtT(p[0]), p[1]]), (v) => fmt(v) + unit)).join('. ')}`);
  f.svg.append(cursor, hit, ...mhits);
  container.append(f.svg);
}
