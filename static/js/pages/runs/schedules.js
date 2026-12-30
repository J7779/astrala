// Schedules: saved prompts that start runs on their own.

import { h, icon, api, ago, dateTime, debounce } from '../../core.js';
import { toastError, confirmDialog, dialog, field, switchEl } from '../../ui.js';
import { go } from '../../app.js';
import { st, noFilter, chip, isAdmin } from './state.js';
import { runFields } from './form.js';

export function scheduleRow(s) {
  return h('div.card.outlined.sched-row', { dataset: { id: s.id } },
    switchEl(s.enabled, async (on) => { try { await api(`/api/runs/schedules/${s.id}`, 'PUT', { enabled: on }); st.refresh(); } catch (e) { toastError(e); } }, { label: `Enable ${s.name}` }),
    h('div.grow.min0', h('div.title-s.ellipsis', s.name), h('div.body-s.muted', `${s.describe} (${s.tz})`),
      h('div.row.gap8.wrap.run-meta.body-s', s.enabled && s.next_run ? h('span', `next ${dateTime(s.next_run)}`) : h('span', 'paused'),
        s.last_run ? h('span', `last ${ago(s.last_run)}`) : null, s.last_status ? chip(s.last_status) : null,
        s.missed ? h('span.warn-text', `${s.missed} skipped`) : null, s.preapproved.length ? h('span', `pre-approved: ${s.preapproved.join(', ')}`) : null)),
    h('div.row.gap4', h('button.icon-btn', { title: 'Run now', 'aria-label': `Run ${s.name} now`, onclick: async () => { try { const x = await api(`/api/runs/schedules/${s.id}/run`, 'POST', {}); go(`/runs/${x.id}`); } catch (e) { toastError(e); } } }, icon('play_arrow')),
      h('button.icon-btn', { title: 'History', 'aria-label': `Runs of ${s.name}`, onclick: () => { st.filt = { ...noFilter(), schedule: s.id }; st.tab = 'runs'; st.frame = ''; st.refresh(); } }, icon('history')),
      h('button.icon-btn', { title: 'Edit', 'aria-label': `Edit ${s.name}`, onclick: () => editSchedule(s) }, icon('edit')),
      h('button.icon-btn', { title: 'Delete', 'aria-label': `Delete ${s.name}`, onclick: async () => {
        if (!(await confirmDialog({ title: `Delete “${s.name}”?`, message: 'Runs it already made stay in the list.', confirm: 'Delete', danger: true }))) return;
        try { await api(`/api/runs/schedules/${s.id}`, 'DELETE'); st.refresh(); } catch (e) { toastError(e); }
      } }, icon('delete'))));
}

export function editSchedule(s) {
  const name = h('input.input', { value: s?.name || '', placeholder: 'Morning digest', 'aria-label': 'Name' });
  const prompt = h('textarea.input', { rows: 5, value: s?.prompt || '', 'aria-label': 'Prompt' });
  const when = h('input.input', { value: s?.schedule || 'weekdays 08:00', 'aria-label': 'Schedule' });
  const tz = h('input.input', { value: s?.tz || Intl.DateTimeFormat().resolvedOptions().timeZone || '', 'aria-label': 'Time zone' });
  const pre = h('input.input', { value: (s?.preapproved || []).join(', '), placeholder: 'web_search, web_fetch', 'aria-label': 'Pre-approved tools' });
  const preview = h('div.body-s.muted.sched-preview');
  const check = debounce(async () => {
    try {
      const r = await api('/api/runs/schedules/preview', 'POST', { schedule: when.value, tz: tz.value });
      preview.textContent = `${r.describe}. Next: ${r.next.slice(0, 3).map(dateTime).join(' · ')}${r.too_frequent ? ' — too frequent for this server' : ''}`;
      preview.classList.toggle('err-text', r.too_frequent);
    } catch (e) { preview.textContent = e.message; preview.classList.add('err-text'); }
  }, 300);
  when.addEventListener('input', check); tz.addEventListener('input', check); check();
  const f = runFields({ ...(s || {}), schedule: true });
  dialog({ title: s ? 'Edit schedule' : 'New schedule', iconName: 'timer', size: 'wide',
    body: h('div.col.gap12', field('Name', name), field('Prompt', prompt),
      h('div.grid2', field('When', when, 'every 30m · daily 09:00 · weekdays 08:30 · mon,fri 18:00 · */15 * * * *'), field('Time zone', tz)), preview, f.node,
      field('Pre-approved tools', pre, isAdmin() ? 'Comma-separated tool names that may run without asking.' : 'Tools that act on the server can only be pre-approved by an administrator.')),
    actions: ['spacer', { label: 'Cancel' }, { label: 'Save', kind: 'filled', run: async (d) => {
      const body = { name: name.value, prompt: prompt.value, schedule: when.value, tz: tz.value, ...f.value(),
        preapproved: pre.value.split(',').map((x) => x.trim()).filter(Boolean) };
      try { await api(s ? `/api/runs/schedules/${s.id}` : '/api/runs/schedules', s ? 'PUT' : 'POST', body); d.close(); st.tab = 'schedules'; go('/runs'); } catch (e) { toastError(e); }
    } }] });
}
