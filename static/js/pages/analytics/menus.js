// Analytics: the Export and Clear data menus.

import { api, emit, downloadUrl } from '../../core.js';
import { toast, toastError, confirmDialog, menu } from '../../ui.js';
import { F, query, state } from './shared.js';

export function exportMenu(anchor) {
  const q = query(); const agent = F.agent ? `&agent=${encodeURIComponent(F.agent)}` : '';
  const scope = F.agent ? 'this agent' : 'all agents';
  menu(anchor, [{ header: `Metrics (${scope}, current filters)` },
    { label: 'Replies as CSV', sub: 'One row per model reply with tokens, speed and timings', icon: 'table_chart', run: () => downloadUrl(`/api/export/metrics?format=csv&table=replies&${q}`) },
    { label: 'Tool calls as CSV', icon: 'build', run: () => downloadUrl(`/api/export/metrics?format=csv&table=tool_events&${q}`) },
    { label: 'Approvals as CSV', icon: 'shield', run: () => downloadUrl(`/api/export/metrics?format=csv&table=approvals&${q}`) },
    { label: 'Everything as JSON', sub: 'Replies, tool calls, approvals and downloads', icon: 'code', run: () => downloadUrl(`/api/export/metrics?format=json&${q}`) },
    { header: `Sessions (${scope})` },
    { label: 'Transcripts as JSON', icon: 'forum', run: () => downloadUrl(`/api/export/sessions?format=json${agent}`) },
    { label: 'Transcripts as Markdown', icon: 'article', run: () => downloadUrl(`/api/export/sessions?format=md${agent}`) }], { alignRight: true, width: 360 });
}
export function clearMenu(anchor) {
  const items = [{ header: 'Delete sessions and metrics' }];
  for (const a of (state.data?.filters || { agents: [] }).agents) items.push({ label: `Clear ${a.name || a.id}`, sub: 'Only this agent’s sessions and metrics', icon: 'smart_toy', run: () => clearData('agent', a) });
  items.push('divider', { label: 'Clear everything', sub: 'All sessions, metrics and download history', icon: 'delete', danger: true, run: () => clearData('all') });
  menu(anchor, items, { alignRight: true, width: 340 });
}
async function clearData(scope, a) {
  const what = scope === 'all' ? 'all sessions, metrics and download history for every agent' : `the sessions and metrics of ${a.name || a.id}`;
  if (!(await confirmDialog({ title: scope === 'all' ? 'Clear everything?' : `Clear ${a.name || a.id}?`, danger: true, confirm: 'Delete', iconName: 'delete',
    message: `This permanently deletes ${what}. Agents, knowledge bases, models and settings are not touched. Export first if you want a copy.` }))) return;
  try {
    const r = await api('/api/data/clear', 'POST', scope === 'all' ? { scope: 'all', confirm: 'all' } : { scope: 'agent', agent: a.id });
    toast(`Deleted ${r.deleted.sessions || 0} sessions and ${r.deleted.replies || 0} reply records`);
    if (scope === 'agent' && F.agent === a.id) F.agent = '';
    emit('data-cleared');   // Analytics and Sessions reload on it
  } catch (e) { toastError(e); }
}
