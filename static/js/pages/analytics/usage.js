// Analytics → Usage: when it is used, tokens by model, provider, agent or key, and ratings.

import { h, num, compact, api, put } from '../../core.js';
import { toastError, segmented } from '../../ui.js';
import { barChart, legend, heatmapGrid } from '../../charts.js';
import { card, chart, sortTable, iq, tLabel, fx } from './shared.js';

let tokDim = 'model'; let heatMode = 'replies';

export async function build() {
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
