// Batches: one prompt after another, or a template over CSV / JSON-lines rows or files (#/runs/batch/<batch id>).

import { h, icon, api, put, downloadUrl } from '../../core.js';
import { toast, toastError, dialog, field, segmented } from '../../ui.js';
import { go } from '../../app.js';
import { st, ACTIVE, isAdmin, chip, pollSoon, repaint } from './state.js';
import { runFields } from './form.js';

export function newBatch() {
  let kind = 'prompts'; let fmt = 'csv';
  const text = h('textarea.input', { rows: 6, 'aria-label': 'Batch input' });
  const template = h('textarea.input', { rows: 3, placeholder: 'Summarise the feedback from {{name}}: {{comment}}', 'aria-label': 'Prompt template' });
  const file = h('input', { type: 'file', accept: '.csv,.jsonl,.json,.txt', 'aria-label': 'Load inputs from a file',
    onchange: async (e) => { const fl = e.target.files[0]; if (!fl) return; if (fl.size > 2e6) { toast('That file is larger than 2 MB.'); return; } text.value = await fl.text(); if (/\.jsonl?$/i.test(fl.name)) { fmt = 'jsonl'; fmtSeg.set('jsonl'); } } });
  const fmtSeg = segmented([{ value: 'csv', label: 'CSV' }, { value: 'jsonl', label: 'JSON lines' }], fmt, (x) => { fmt = x; });
  const title = h('input.input', { placeholder: 'Optional name' });
  const extra = h('div.col.gap12');
  const help = h('div.body-s.muted');
  const paint = () => {
    extra.textContent = '';
    if (kind === 'prompts') { text.placeholder = 'One prompt per line'; help.textContent = 'Each line becomes one run; they run one after another.'; put(extra, field('Prompts', text)); }
    if (kind === 'inputs') { text.placeholder = 'name,comment\nAda,Loved it'; help.textContent = 'Each row becomes one run. Use {{column}} in the template; without placeholders the row is appended as JSON.'; put(extra, field('Template', template), h('div.row.gap8.wrap', fmtSeg, file), field('Inputs', text)); }
    if (kind === 'files') { text.placeholder = '~/notes/a.md\n~/notes/b.md'; help.textContent = 'One server path per line; the file is attached to the prompt (or use {{file}}).'; put(extra, field('Template', template), field('Files', text)); }
  };
  const f = runFields();
  paint();
  const kinds = [{ value: 'prompts', label: 'Prompts' }, { value: 'inputs', label: 'Template × inputs' }];
  if (isAdmin()) kinds.push({ value: 'files', label: 'Template × files' });
  dialog({ title: 'New batch', iconName: 'playlist_add', size: 'wide',
    body: h('div.col.gap12', segmented(kinds, kind, (x) => { kind = x; paint(); }), help, extra, field('Name', title), f.node),
    actions: ['spacer', { label: 'Cancel' }, { label: 'Start batch', kind: 'filled', run: async (d) => {
      const body = { ...f.value(), title: title.value.trim() || undefined };
      const lines = text.value.split('\n').map((s) => s.trim()).filter(Boolean);
      if (kind === 'prompts') body.prompts = lines;
      else { body.template = template.value; if (kind === 'inputs') body.inputs = { text: text.value, format: fmt }; else body.files = lines; }
      try { const r = await api('/api/runs/batch', 'POST', body); d.close(); toast(`${r.runs.length} runs queued`); go(`/runs/batch/${r.batch_id}`); } catch (e) { toastError(e); }
    } }] });
}

export async function showBatch(id) {
  st.current = 'batch:' + id; st.frame = ''; st.redraw = null;
  clearTimeout(st.timer);
  st.els.tabs.textContent = '';
  const box = h('div.col.gap8');
  let first = true;
  const load = async () => {
    const open = () => st.visible && st.current === 'batch:' + id;
    let b;
    try { b = await api(`/api/runs/batches/${id}`); } catch (e) { if (open()) { toastError(e); go('/runs'); } return; }
    if (!open()) return;
    if (first) { first = false; st.els.body.textContent = ''; put(st.els.body, h('button.btn.text', { onclick: () => go('/runs') }, icon('arrow_back'), 'All runs'), box); }
    const done = b.rows.filter((r) => !ACTIVE.has(r.status)).length;
    repaint(box, b, () => [
      h('div.row.gap8.wrap', h('h2.title-l.grow', b.title), h('span.body-m.muted', `${done} of ${b.total} finished`),
        h('button.btn.tonal', { onclick: () => downloadUrl(`/api/runs/batches/${id}/export?format=csv`) }, icon('download'), 'CSV'),
        h('button.btn.tonal', { onclick: () => downloadUrl(`/api/runs/batches/${id}/export?format=json`) }, icon('download'), 'JSON')),
      h('div.table-wrap', h('table.run-table', h('thead', h('tr', h('th', '#'), b.columns.map((c) => h('th', c)), h('th', 'Status'), h('th', 'Result'))),
        h('tbody', b.rows.map((r) => h('tr', h('td', String(r.index)), b.columns.map((c) => h('td.ellipsis', String(r[c] ?? ''))),
          h('td', r.status ? chip(r.status) : '–'),
          h('td', h('a', { href: r.run_id ? `#/runs/${r.run_id}` : null }, (r.error || r.result || '').slice(0, 200))))))))]);
    if (done < b.total) pollSoon(load);
  };
  st.resume = load;
  await load();
}
