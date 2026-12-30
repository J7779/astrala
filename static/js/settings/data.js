// Settings → Data and privacy: how long conversations are kept, exports, clearing data and the app lock.

import { h, icon, S, api, emit, patchSettings, downloadUrl, BOOT } from '../core.js';
import { toast, toastError, confirmDialog, select, topDialog } from '../ui.js';
import { t } from '../i18n.js';
import { go } from '../app.js';
import { lockCard } from './lock.js';
import { advancedPart, named, syncAdvanced } from './shell-parts.js';

const isServer = () => !!BOOT.config && BOOT.config.mode === 'server';

function retentionCard() {
  const st = S.status || {};
  const days = S.settings.retention_days ?? st.retention_days ?? 28;
  const label = (d) => (d === 0 ? 'Kept until you delete them' : `Kept for ${d} days`);
  const title = h('div.title-s', label(days));
  // the retention period is a server-wide setting: admins only in server mode
  const canSet = !isServer() || !!(BOOT.me && BOOT.me.is_admin);
  const pick = canSet ? select([{ value: 7, label: '7 days' }, { value: 28, label: '28 days' }, { value: 90, label: '90 days' }, { value: 0, label: 'Forever' }], days,
    async (v) => { try { await patchSettings({ retention_days: Number(v) }, true); title.textContent = label(Number(v)); toast(Number(v) ? `Conversations are now kept ${v} days.` : 'Conversations are now kept until you delete them.'); } catch (e) { toastError(e); } }, 'input dense') : null;
  if (pick) named(pick, 'Keep conversations for');
  return h('div.card.outlined.col', h('div.row', icon('schedule'), h('div.grow', title,
    h('div.body-s.muted', days === 0 ? 'Nothing is deleted automatically.' : 'Sessions, per-reply metrics, tool and approval records, download history and undo checkpoints older than that are deleted automatically when Astrala starts and once a day while it runs. Conversations marked “Keep past retention” stay.')), pick),
  st.purged ? h('div.body-s.muted', `Last clean-up: ${new Date(st.purged.at * 1000).toLocaleString()}${st.purged.sessions ? ` · ${st.purged.sessions} sessions removed` : ''}`) : null);
}

function exportCard() {
  const button = (url, ic, label) => h('button.btn.small.tonal', { onclick: () => downloadUrl(url) }, icon(ic), label);
  return h('div.card.outlined.col', h('div.title-s', 'Export'), h('div.row.wrap',
    button('/api/export/sessions?format=json', 'code', 'Sessions (JSON)'),
    button('/api/export/sessions?format=md', 'article', 'Sessions (Markdown)'),
    advancedPart(button('/api/export/metrics?format=csv', 'article', 'Metrics (CSV)')),
    advancedPart(button('/api/export/metrics?format=json', 'code', 'Metrics (JSON)'))),
  h('div.body-s.muted', 'Per-agent exports and date filters are on the Analytics page.'));
}

/** Folded, with the state in its heading. The same form is in App & appearance extras. */
function lockDetails() {
  const state = h('span.body-s.muted');
  return h('details.card.outlined.settings-more', h('summary', icon('lock'), h('span.title-s', t('appx.lock')), state, icon('expand_more')),
    lockCard((st) => { state.textContent = st.enabled ? 'On' : 'Off'; }));
}

async function clearAll() {
  if (!(await confirmDialog({ title: 'Clear everything?', danger: true, confirm: 'Delete all', iconName: 'delete', message: 'All sessions, metrics and download history for every agent are permanently deleted.' }))) return;
  try { const r = await api('/api/data/clear', 'POST', { scope: 'all', confirm: 'all' }); toast(`Deleted ${r.deleted.sessions} sessions`); emit('data-cleared'); } catch (e) { toastError(e); }
}

export const section = {
  id: 'data', label: 'Data and privacy', icon: 'database', onMode: syncAdvanced,
  render: () => h('div.col.gap16',
    retentionCard(),
    exportCard(),
    isServer() ? null : lockDetails(),
    h('div.card.outlined.col', h('div.title-s', 'Clear data'), h('div.body-s.muted', 'Deletes sessions and metrics. Agents, knowledge bases, models and settings stay.'),
      h('div.row.wrap', h('button.btn.small.outlined.danger', { onclick: clearAll }, icon('delete'), 'Clear everything'),
        h('button.btn.small.text', { onclick: () => { topDialog()?.close(); go('/analytics'); } }, 'Clear one agent in Analytics'))),
    h('div.card.outlined.col', h('div.title-s', 'Where it lives'), h('div.body-s.muted', 'Everything stays on this Mac: data/astrala.db (sessions and metrics), data/config.json (settings), data/agents (agents), data/models.ini (model presets). Nothing is sent anywhere except the requests you make to Hugging Face, web tools and your own MCP servers.'))),
};
