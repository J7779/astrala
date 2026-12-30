// The approvals inbox: tools a background run may only use after someone allowed them.

import { h, icon, api } from '../../core.js';
import { toast, toastError } from '../../ui.js';
import { go } from '../../app.js';

export function approvalCard(a, after) {
  const answer = async (decision) => {
    try { await api(`/api/runs/${a.run_id}/approve`, 'POST', { call_id: a.id, decision }); toast(decision === 'deny' ? 'Refused' : 'Allowed'); } catch (e) { toastError(e); }
    after && after();
  };
  const left = a.expires ? Math.max(0, Math.round((a.expires - Date.now() / 1000) / 60)) : null;
  return h('div.card.outlined.approval', { dataset: { run: a.run_id } },
    h('div.row.gap8', icon('shield'), h('div.grow.min0', h('div.title-s', `${a.title || 'Run'} wants to use ${a.name}`),
      h('div.body-s.muted', left != null ? `Refused automatically in ${left} min if nobody answers.` : ''))),
    h('pre.approval-args', JSON.stringify(a.arguments, null, 2).slice(0, 4000)),
    h('div.row.gap8.wrap', h('button.btn.filled', { onclick: () => answer('allow') }, 'Allow once'),
      h('button.btn.tonal', { onclick: () => answer('always'), title: 'Allow this tool for the rest of this run' }, 'Allow for this run'),
      h('button.btn.text.danger', { onclick: () => answer('deny') }, 'Deny'), h('span.grow'),
      h('button.btn.text', { onclick: () => go(`/runs/${a.run_id}`) }, 'Open run')));
}
