// Analytics → Overview: the plain summary of Simple mode, and the full set of charts of Advanced mode. Both draw the
// same loaded /api/analytics answer.

import { h, S, num, compact, bytes, duration, shortModel, dateTime } from '../../core.js';
import { emptyState } from '../../ui.js';
import { lineChart, barChart, histogram, hbars, donut, sparkline, legend, COLORS } from '../../charts.js';
import { card, chart, filled, kpi, tLabel, keptFor } from './shared.js';

const nothing = () => emptyState('monitoring', 'Nothing recorded in this range', `Chat with a model and the charts fill in. ${keptFor()}`);

/** How much was used, which models, how fast. */
export function simpleOverview(d) {
  const t = d.totals; const hourly = d.range.bucket === 'hour'; const every = hourly ? 'per hour' : 'per day';
  const labels = d.series.map((p) => tLabel(p.t, hourly));
  const tiles = h('div.kpi-grid',
    kpi('Answers', num(t.replies), `in ${num(t.sessions)} chat${t.sessions === 1 ? '' : 's'}${t.errors ? ` · ${num(t.errors)} failed` : ''}`, null, 'chat_bubble'),
    kpi('Tokens written', compact(t.output_tokens), `about ${compact(t.output_tokens * 0.75)} words`, null, 'token'),
    kpi('Speed', t.median_tps ? `${t.median_tps.toFixed(0)} tok/s` : '–', t.median_tps ? 'tokens per second, typical answer' : 'no data yet', null, 'speed'),
    kpi('Wait for an answer', t.median_ttft != null ? duration(t.median_ttft) : '–', t.median_ttft != null ? 'typical time until the first word' : 'no data yet', null, 'timer'));
  if (!t.replies) return [tiles, nothing()];
  return [tiles, h('div.chart-grid',
    card('Models you used', 'Tokens written by each model', filled((c) => hbars(c, { rows: d.by_model.map((m) => ({ label: shortModel(m.key), title: m.key, value: m.output_tokens,
      sub: `${num(m.replies)} answer${m.replies === 1 ? '' : 's'}${m.tps ? ` · ${m.tps.toFixed(0)} tok/s` : ''}` })) }))),
    card('Answers', `Answers ${every}`, chart((c, w) => barChart(c, w, { labels, fmt: num, series: [{ name: 'Answers', color: COLORS[0], values: d.series.map((p) => p.replies) }] }))),
    card('Speed', 'Tokens per second, on average', chart((c, w) => lineChart(c, w, { labels, unit: ' tok/s', fmt: (v) => v.toFixed(v < 10 ? 1 : 0), series: [{ name: 'Speed', color: COLORS[2], values: d.series.map((p) => p.tps) }] }))))];
}

/** Every chart. */
export function fullOverview(d) {
  const t = d.totals; const hourly = d.range.bucket === 'hour'; const unitTime = hourly ? 'per hour' : 'per day';
  const labels = d.series.map((p) => tLabel(p.t, hourly));
  const tiles = h('div.kpi-grid',
    kpi('Tokens generated', compact(t.output_tokens), `${compact(t.prompt_tokens)} prompt · ${compact(t.cached_tokens)} cached`, sparkline(d.series.map((p) => p.output_tokens), { width: 160 }), 'token'),
    kpi('Replies', num(t.replies), `${num(t.sessions)} sessions · ${t.errors} errors`, sparkline(d.series.map((p) => p.replies), { color: COLORS[1], width: 160 }), 'chat_bubble'),
    kpi('Speed', t.median_tps ? `${t.median_tps.toFixed(0)} tok/s` : '–', t.avg_tps ? `median · mean ${t.avg_tps.toFixed(0)} · p95 ${t.p95_tps.toFixed(0)}` : 'no data yet', sparkline(d.series.map((p) => p.tps), { color: COLORS[2], width: 160 }), 'speed'),
    kpi('First token', t.median_ttft != null ? duration(t.median_ttft) : '–', t.avg_ttft != null ? `median · p95 ${duration(t.p95_ttft)}` : 'no data yet', sparkline(d.series.map((p) => p.ttft), { color: COLORS[3], width: 160 }), 'timer'),
    kpi('Tool calls', num(t.tool_calls), t.tool_calls ? `${((100 * t.tool_failures) / t.tool_calls).toFixed(0)}% failed · ${t.approvals} approvals` : 'none yet', sparkline(d.series.map((p) => p.tool_calls), { color: COLORS[4], width: 160 }), 'build'),
    kpi('Generation time', duration(t.gen_seconds), t.max_memory_gb ? `peak model memory ${t.max_memory_gb} GB` : `${num(t.subagent_replies)} subagent replies`, null, 'schedule'));
  if (!t.replies && !t.tool_calls && !d.downloads.length) return [tiles, nothing()];
  return [tiles, h('div.chart-grid',
    card('Tokens over time', `Prompt vs output tokens ${unitTime}`, chart((c, w) => barChart(c, w, { labels, series: [{ name: 'Prompt', color: 'var(--chart-8)', values: d.series.map((p) => p.prompt_tokens) }, { name: 'Output', color: 'var(--chart-1)', values: d.series.map((p) => p.output_tokens) }] }),
      legend([{ name: 'Prompt', color: 'var(--chart-8)' }, { name: 'Output', color: 'var(--chart-1)' }])), 'span2'),
    card('Output tokens', `Generated ${unitTime}`, chart((c, w) => lineChart(c, w, { labels, area: true, series: [{ name: 'Output tokens', values: d.series.map((p) => p.output_tokens) }] }))),
    card('Speed trend', 'Mean tokens per second', chart((c, w) => lineChart(c, w, { labels, unit: ' tok/s', fmt: (v) => v.toFixed(v < 10 ? 1 : 0), series: [{ name: 'tok/s', color: COLORS[2], values: d.series.map((p) => p.tps) }] }))),
    card('Time to first token', 'Mean seconds until the first token', chart((c, w) => lineChart(c, w, { labels, unit: ' s', fmt: (v) => v.toFixed(v < 10 ? 2 : 0), series: [{ name: 'First token', color: COLORS[3], values: d.series.map((p) => p.ttft) }] }))),
    card('Speed distribution', 'Replies by tokens per second', chart((c, w) => histogram(c, w, { bins: d.tps_hist, color: COLORS[2], fmtX: (v) => v.toFixed(0), unit: ' tok/s' }))),
    card('First-token distribution', 'Replies by seconds to first token', chart((c, w) => histogram(c, w, { bins: d.ttft_hist, color: COLORS[3], fmtX: (v) => (v < 10 ? v.toFixed(1) : v.toFixed(0)), unit: ' s' }))),
    card('Sessions and replies', `Active sessions and replies ${unitTime}`, chart((c, w) => lineChart(c, w, { labels, series: [{ name: 'Replies', color: COLORS[1], values: d.series.map((p) => p.replies) }, { name: 'Sessions', color: COLORS[4], values: d.series.map((p) => p.sessions) }] }),
      legend([{ name: 'Replies', color: COLORS[1] }, { name: 'Sessions', color: COLORS[4] }]))),
    card('By model', 'Output tokens, with mean speed', filled((c) => hbars(c, { rows: d.by_model.map((m) => ({ label: shortModel(m.key), title: m.key, value: m.output_tokens, sub: `${m.replies} replies${m.tps ? ` · ${m.tps.toFixed(0)} tok/s` : ''}${m.ttft != null ? ` · ${duration(m.ttft)} first token` : ''}` })) }))),
    card('By provider', 'Share of generated tokens', filled((c) => donut(c, { parts: d.by_provider.map((p) => ({ name: (S.providers.find((x) => x.id === p.key) || {}).label || p.key, value: p.output_tokens })) }))),
    card('By agent', 'Output tokens per agent', filled((c) => hbars(c, { rows: d.by_agent.map((a) => ({ label: a.label || a.key, value: a.output_tokens, sub: `${a.replies} replies · ${duration(a.seconds)}` })) }))),
    card('Tool usage', 'Calls per tool; failures in red', filled((c) => hbars(c, { rows: d.tools.slice(0, 12).map((x) => ({ label: x.name, value: x.calls, parts: [{ value: x.calls - x.failures, color: 'var(--chart-2)' }, { value: x.failures, color: 'var(--error)' }],
      sub: `${(x.fail_rate * 100).toFixed(0)}% failed${x.avg_duration != null ? ` · ${duration(x.avg_duration)} avg` : ''}` })), fmt: num }))),
    card('Approvals', 'How tool approvals were decided', filled((c) => { const names = { allow: 'Allowed', always: 'Always in chat', deny: 'Denied', auto: 'Auto mode', preapproved: 'Pre-approved' };
      const colors = { allow: 'var(--chart-2)', always: 'var(--chart-5)', deny: 'var(--error)', auto: 'var(--chart-3)', preapproved: 'var(--chart-7)' };
      donut(c, { parts: d.approvals.map((a) => ({ name: names[a.decision] || a.decision, value: a.n, color: colors[a.decision] })), fmt: num, centre: { value: num(t.approvals), label: 'decisions' } }); })),
    card('Session length', 'Sessions by number of messages', chart((c, w) => histogram(c, w, { bins: d.session_lengths, color: COLORS[4], fmtX: (v) => v.toFixed(0), unit: ' messages' }))),
    card('Context used', 'Replies by share of the context window filled', chart((c, w) => histogram(c, w, { bins: d.context_hist, color: COLORS[6], fmtX: (v) => `${v.toFixed(0)}%` }),
      d.context_by_model.length ? h('div.body-s.muted', d.context_by_model.map((m) => `${shortModel(m.model)}: peak ${compact(m.max_used)}${m.size ? ` of ${compact(m.size)}` : ''}`).join(' · ')) : null)),
    card('Activity by hour', 'Replies by hour of day', chart((c, w) => barChart(c, w, { labels: d.hours.map((_, i) => String(i).padStart(2, '0')), series: [{ name: 'Replies', color: COLORS[5], values: d.hours }], height: 180, fmt: num }))),
    card('Downloads', `${bytes(t.download_bytes)} in ${t.downloads} download${t.downloads === 1 ? '' : 's'}`, d.downloads.length ? h('div.table-wrap', h('table.table', h('thead', h('tr', h('th', 'Model'), h('th.num', 'Size'), h('th.num', 'Time'), h('th', 'Result'), h('th', 'When'))),
      h('tbody', d.downloads.slice().reverse().slice(0, 8).map((x) => h('tr', h('td.ellipsis', x.repo), h('td.num', bytes(x.bytes)), h('td.num', duration(x.seconds)), h('td', h('span.chip.small.static.' + (x.status === 'done' ? 'ok' : x.status === 'error' ? 'err' : 'tonal'), x.status)), h('td.muted', dateTime(x.ts))))))) : h('div.chart-empty', 'No downloads in this range')),
    d.by_subagent.length ? card('Subagents', 'Replies generated inside delegated tasks', filled((c) => hbars(c, { rows: d.by_subagent.map((x) => ({ label: x.key, value: x.output_tokens, sub: `${x.replies} replies` })) }))) : null,
    card('Finish reasons', 'Why replies ended', filled((c) => hbars(c, { rows: d.finish_reasons.map((x) => ({ label: x.reason, value: x.n })), fmt: num }))))];
}
