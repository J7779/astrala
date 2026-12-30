// Analytics → Performance: where the time of a reply goes, quantizations compared, and context growth.

import { h, num, compact, shortModel, api } from '../../core.js';
import { lineChart, barChart, hbars, legend, COLORS } from '../../charts.js';
import { card, chart, sortTable, iq, tLabel, fx, secs } from './shared.js';

const PARTS = [['queue', 'Queue wait', 'var(--chart-8)'], ['load', 'Model load', 'var(--chart-3)'], ['prompt', 'Prompt processing', 'var(--chart-5)'],
  ['first_token', 'First token (rest)', 'var(--chart-7)'], ['generation', 'Generation', 'var(--chart-1)'], ['tools', 'Tool time', 'var(--chart-2)']];

export async function build() {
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
