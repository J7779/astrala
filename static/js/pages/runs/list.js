// The list of runs: search, filters and rows.

import { h, icon, S, put, ago, shortModel, compact, debounce } from '../../core.js';
import { select } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { go } from '../../app.js';
import { st, STATUS, chip, agentName } from './state.js';

const DAY = 86400;

/** The query of the list, from the filters. */
export function runsQuery() {
  const f = st.filt; const p = new URLSearchParams({ limit: String(st.limit) });
  if (f.status) p.set('status', f.status);
  if (f.agent) p.set('agent_id', f.agent);
  if (f.range) p.set('since', String(Date.now() / 1000 - Number(f.range) * DAY));
  if (f.q) p.set('q', f.q);
  if (f.schedule) p.set('schedule_id', f.schedule);
  return p;
}
export const filtered = () => Object.values(st.filt).some(Boolean);

/** Search and filters. The bar stays while the list reloads, so typing and an open menu are not interrupted; update()
 *  brings the counts up to date. In Simple mode it is the search box and whatever filter is set. */
export function filterBar() {
  const bar = h('div.filter-bar.wrap');
  const later = debounce(() => st.refresh(), 300);
  const search = h('div.search.grow', icon('search'), h('input', { type: 'search', placeholder: 'Search titles and results', 'aria-label': 'Search runs', value: st.filt.q,
    oninput: (e) => { st.filt.q = e.target.value.trim(); later(); } }));
  const rest = h('div.run-filters');
  const pick = (key, label, options) => { const el = select(options, st.filt[key], (v) => { st.filt[key] = v; st.refresh(); }, 'input.dense'); el.setAttribute('aria-label', label); return el; };
  put(bar, search, rest);
  let made = ''; let status = null;
  bar.update = (counts) => {
    const adv = isAdvanced(); const f = st.filt;
    const text = (v) => `${STATUS[v].label} (${counts[v] || 0})`;
    const key = JSON.stringify([adv, !!f.status, !!f.agent, !!f.range, f.schedule, S.agents.map((a) => a.name)]);
    if (key === made) { if (status) for (const o of status.options) if (o.value) o.textContent = text(o.value); return; }
    made = key; rest.textContent = '';
    status = adv || f.status ? pick('status', 'Status', [{ value: '', label: 'Any status' }, ...Object.keys(STATUS).map((v) => ({ value: v, label: text(v) }))]) : null;
    put(rest, status,
      adv || f.agent ? pick('agent', 'Agent', [{ value: '', label: 'All agents' }, { value: 'default', label: 'Astrala (default)' }, ...S.agents.map((a) => ({ value: a.id, label: a.name }))]) : null,
      adv || f.range ? pick('range', 'Time', [{ value: '', label: 'Any time' }, { value: '1', label: 'Last 24 hours' }, { value: '7', label: 'Last 7 days' }, { value: '30', label: 'Last 30 days' }]) : null,
      f.schedule ? h('button.chip.small.on', { onclick: () => { st.filt.schedule = ''; st.refresh(); }, title: 'Clear the schedule filter' }, icon('close'), 'One schedule') : null);
    rest.hidden = !rest.childNodes.length;
  };
  return bar;
}

export function runRow(x) {
  return h('div.card.outlined.run-row.state', { role: 'listitem', dataset: { id: x.id }, onclick: (e) => { if (!e.target.closest('a')) go(`/runs/${x.id}`); } },
    chip(x.status),
    h('div.grow.min0', h('a.run-open.title-s.ellipsis', { href: `#/runs/${x.id}` }, x.title || 'Run'),
      x.error ? h('div.body-s.err-text.ellipsis', x.error) : x.summary ? h('div.body-s.muted.ellipsis', x.summary) : null,
      h('div.row.gap8.wrap.run-meta', h('span', agentName(x.agent_id)), x.model ? h('span', shortModel(x.model)) : null,
        x.batch_id ? h('span', h('a', { href: `#/runs/batch/${x.batch_id}` }, 'batch')) : x.kind !== 'run' ? h('span', x.kind) : null,
        x.output_tokens && isAdvanced() ? h('span', `${compact(x.output_tokens)} tokens out`) : null,
        x.pending ? h('span.warn-text', `waits for ${x.pending.name}`) : null)),
    h('div.run-when.body-s.muted', h('div', ago(x.created)), x.finished && x.started ? h('div', `${Math.max(0, Math.round(x.finished - x.started))} s`) : null));
}
/** Rows, and a button for older runs when there are more. */
export function runRows(runs, more) {
  return [...runs.map(runRow), more > 0 ? h('div.row.center', h('button.btn.tonal', { onclick: () => { st.limit += 50; st.refresh(); } }, `Show more (${more})`)) : null];
}
