// Analytics → Alerts: thresholds that are checked in the background, and scheduled usage reports.

import { h, icon, bytes, shortModel, downloadUrl, api, put } from '../../core.js';
import { toast, toastError, select, field } from '../../ui.js';
import { card, state, IS_ADMIN } from './shared.js';

export async function build(ctx) {
  const a = await api('/api/insights/alerts');
  const kinds = Object.entries(a.kinds).filter(([k]) => k !== 'disk_free_below' || a.host_kinds.includes(k));
  const nf = { kind: kinds[0][0], model: state.data.filters.models[0] || '', threshold: '', window_hours: 24 };
  const modelSel = h('div.filter-sel', select(state.data.filters.models.map((m) => ({ value: m, label: shortModel(m) })), nf.model, (v) => { nf.model = v; }, 'input.dense'));
  const sync = () => { modelSel.hidden = nf.kind !== 'tps_below'; };
  sync();
  const add = async () => {
    try { await api('/api/insights/alerts', 'POST', { ...nf, threshold: Number(nf.threshold), window_hours: Number(nf.window_hours) }); await api('/api/insights/alerts/check', 'POST', {}); ctx.redraw(); ctx.banners(); } catch (e) { toastError(e); }
  };
  const rows = a.alerts.map((x) => h('div.list-item.static.alert-row',
    h('span.chip.small.static.' + (!x.state ? 'tonal' : x.state.firing ? 'err' : 'ok'), !x.state ? 'not checked' : x.state.firing ? 'firing' : x.state.value == null ? 'no data' : 'ok'),
    h('span.tx', h('div.h', `${x.label}: ${x.threshold}${x.model ? ` · ${shortModel(x.model)}` : ''}`), h('div.s', `${x.state ? x.state.message : 'Waiting for the next check'} · window ${x.window_hours} h`)),
    h('button.btn.text.small', { onclick: async () => { try { await api(`/api/insights/alerts/${encodeURIComponent(x.id)}`, 'PUT', { enabled: !x.enabled }); ctx.redraw(); } catch (e) { toastError(e); } } }, x.enabled ? 'Pause' : 'Resume'),
    h('button.icon-btn', { title: 'Delete alert', 'aria-label': 'Delete alert', onclick: async () => { try { await api(`/api/insights/alerts/${encodeURIComponent(x.id)}`, 'DELETE'); ctx.redraw(); ctx.banners(); } catch (e) { toastError(e); } } }, icon('delete'))));
  const out = h('div.col.gap16',
    card('Alerts', 'Checked every ten minutes, in the daily maintenance, and when you press Check now. Firing alerts show as a banner here.', h('div.col.gap12',
      rows.length ? h('div.col', rows) : h('div.chart-empty', 'No alerts yet'),
      h('div.alert-form',
        h('div.filter-sel', select(kinds.map(([value, label]) => ({ value, label })), nf.kind, (v) => { nf.kind = v; sync(); }, 'input.dense')), modelSel,
        h('input.input.dense', { type: 'number', min: 0, step: 'any', placeholder: 'Threshold', 'aria-label': 'Threshold', oninput: (e) => { nf.threshold = e.target.value; } }),
        h('input.input.dense', { type: 'number', min: 0.25, step: 'any', value: 24, 'aria-label': 'Window in hours', title: 'Window in hours', oninput: (e) => { nf.window_hours = e.target.value; } }),
        h('button.btn.tonal', { onclick: add }, icon('add'), 'Add'),
        h('button.btn.text', { onclick: async () => { try { await api('/api/insights/alerts/check', 'POST', {}); ctx.redraw(); ctx.banners(); } catch (e) { toastError(e); } } }, icon('refresh'), 'Check now')),
      a.queue_measured ? null : h('div.body-s.muted', 'Queue wait is not recorded yet: a queue-wait alert reports “no data” until it is.'))));
  if (IS_ADMIN) put(out, await reportsCard(ctx));
  return out;
}

async function reportsCard(ctx) {
  const [sch, list] = await Promise.all([api('/api/insights/reports/schedule'), api('/api/insights/reports')]);
  const st = { frequency: sch.frequency, format: sch.format, keep: sch.keep };
  const save = async () => { try { await api('/api/insights/reports/schedule', 'PUT', { ...st, keep: Number(st.keep) }); toast('Saved'); ctx.redraw(); } catch (e) { toastError(e); } };
  return card('Scheduled reports', 'A usage summary written to the data folder’s reports/ folder; the newest are kept', h('div.col.gap12',
    h('div.alert-form',
      h('div.filter-sel', select([{ value: 'off', label: 'Off' }, { value: 'daily', label: 'Daily' }, { value: 'weekly', label: 'Weekly' }], st.frequency, (v) => { st.frequency = v; }, 'input.dense')),
      h('div.filter-sel', select([{ value: 'md', label: 'Markdown' }, { value: 'csv', label: 'CSV' }, { value: 'json', label: 'JSON' }], st.format, (v) => { st.format = v; }, 'input.dense')),
      field('Keep', h('input.input.dense', { type: 'number', min: 1, max: 365, value: st.keep, 'aria-label': 'Reports to keep', oninput: (e) => { st.keep = e.target.value; } })),
      h('button.btn.tonal', { onclick: save }, 'Save'),
      h('button.btn.text', { onclick: async () => { try { await api('/api/insights/reports', 'POST', { format: st.format }); ctx.redraw(); } catch (e) { toastError(e); } } }, icon('description'), 'Generate now')),
    list.reports.length ? h('div.table-wrap', h('table.table', h('thead', h('tr', h('th', 'Report'), h('th.num', 'Size'), h('th', ''))),
      h('tbody', list.reports.map((r) => h('tr', h('td.ellipsis', r.name), h('td.num', bytes(r.size)), h('td.num',
        h('button.icon-btn', { title: 'Download', 'aria-label': `Download ${r.name}`, onclick: () => downloadUrl(`/api/insights/reports/${encodeURIComponent(r.name)}`) }, icon('download')),
        h('button.icon-btn', { title: 'Delete', 'aria-label': `Delete ${r.name}`, onclick: async () => { try { await api(`/api/insights/reports/${encodeURIComponent(r.name)}`, 'DELETE'); ctx.redraw(); } catch (e) { toastError(e); } } }, icon('delete'))))))))
      : h('div.chart-empty', 'No reports yet')));
}
