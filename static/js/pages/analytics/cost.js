// Analytics → Energy & cost: estimates from the watts and prices the user enters.

import { h, icon, shortModel, duration, api, put } from '../../core.js';
import { toast, toastError, field } from '../../ui.js';
import { card, kpi, sortTable, iq, fx } from './shared.js';

export async function build(ctx) {
  const e = await api('/api/insights/energy?' + iq());
  const p = e.prefs; const cur = p.currency || '';
  const money = (v) => (v == null ? '–' : `${cur}${Math.abs(v) < 1 ? Number(v).toFixed(4) : Number(v).toFixed(2)}`);
  const t = e.totals;
  const form = prefsForm(p, ctx);
  return h('div.col.gap16',
    h('div.ins-note' + (p.examples ? '.warn' : ''), icon('info'), h('div', h('b', 'Estimates, not measurements. '),
      'Energy is generation time × the watts you set per model size; the cloud comparison uses your price table. ',
      p.examples ? h('b', 'The figures below are examples, not current prices or measured power: edit them for your machine and the API you compare against.') : 'Using your own figures.')),
    h('div.kpi-grid',
      kpi('Energy (estimate)', `${fx(t.wh, t.wh < 10 ? 2 : 0)} Wh`, `${duration(t.seconds)} of generation`, null, 'bolt'),
      kpi('Electricity (estimate)', money(t.electricity), `at ${cur}${p.electricity_per_kwh}/kWh`, null, 'bolt'),
      kpi('Same tokens via API', money(t.cloud), e.compare.name, null, 'table_chart'),
      kpi('Saved (estimate)', money(t.saved), 'API price minus electricity', null, 'insights')),
    h('div.chart-grid',
      card('By model', 'Estimated energy and API-equivalent cost', sortTable([{ key: 'model', label: 'Model', fmt: (v) => shortModel(v) }, { key: 'class', label: 'Size class' },
        { key: 'seconds', label: 'Generation', num: true, fmt: duration }, { key: 'wh', label: 'Wh', num: true, fmt: (v) => fx(v, 2) },
        { key: 'cloud', label: 'API cost', num: true, fmt: money }, { key: 'saved', label: 'Saved', num: true, fmt: money }], e.by_model), 'span2'),
      card('Your figures', 'Watts per model size class, electricity price and the API price table (per million tokens)', form, 'span2')));
}

function prefsForm(p, ctx) {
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
      toast('Saved'); ctx.redraw();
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
