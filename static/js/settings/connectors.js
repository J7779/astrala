// Settings → Connections & secrets: the secrets vault (values are write-only: after saving only the name, times and
// last four characters come back) and connections (base URL + authentication by vault reference) that agent
// actions use. Backend: astrala/features/actions.py (/api/actions/secrets, /api/actions/connections).

import { h, icon, api, ago } from '../core.js';
import { toast, emptyState } from '../ui.js';
import { AUTH_LABEL, connectionDialog, secretDialog, secretsPath } from './connection-dialog.js';
import { card, iconBtn, intro, isAdmin, isServer, itemRow, more, removeBtn, sectionView } from './parts.js';

export { connectionDialog };

const view = sectionView({ cls: 'act-settings', css: ['actions'], build });
export const section = { id: 'connectors', label: 'Connections & secrets', icon: 'key', render: view.render, onMode: view.onMode };
const refresh = () => view.refresh();

async function build() {
  const [secrets, conns, audit, deploy] = await Promise.all([api(secretsPath('user')), api('/api/actions/connections'), api('/api/actions/audit?limit=30'),
    isServer() && isAdmin() ? api(secretsPath('deployment')) : null]);
  return [
    intro('Connect agents to other services. A secret holds an API key or password; a connection says where it is used.'),
    secretCard('Your secrets', 'user', secrets.secrets),
    deploy ? secretCard('Deployment secrets (admin)', 'deployment', deploy.secrets) : null,
    connCard(conns.connections),
    audit.entries.length ? h('div.card.outlined', more('connectors.audit', 'Recent activity', h('div.col.gap4', audit.entries.map((e) => h('div.row.gap8.body-s', h('span.muted.nowrap', ago(e.ts)), h('span.mono', e.kind),
      h('span.grow.ellipsis', `${e.target}${e.detail ? ' — ' + e.detail : ''}`)))))) : null];
}

const small = (title) => ({ title, cls: '.small' });
const remove = (name, message, path) => removeBtn(`Delete ${name}`, { title: `Delete ${name}?`, message },
  async () => { await api(path, 'DELETE'); toast('Deleted'); refresh(); }, { cls: '.small.danger' });

function secretCard(title, scope, list) {
  const base = secretsPath(scope);
  const facts = (s) => [s.last4 ? '••••' + s.last4 : null, `saved ${ago(s.updated)}`, s.used ? 'used ' + ago(s.used) : 'never used', s.maskable === false ? 'too short to mask in results' : null].filter(Boolean).join(' · ');
  return card({ title, sub: 'Encrypted on this machine and never shown again after you save them. Agents, prompts, logs and exports see only the name, as {{secret:NAME}}.',
    action: h('button.btn.tonal', { onclick: () => secretDialog(base, '', refresh) }, icon('add'), 'Add secret') },
  list.length ? h('div.col.gap4', list.map((s) => itemRow('key', h('span.mono', s.name), facts(s),
    iconBtn('sync', `Replace ${s.name}`, () => secretDialog(base, s.name, refresh), small(`Replace ${s.name}`)),
    remove(s.name, 'Connections that use it will stop working.', `${base}/${encodeURIComponent(s.name)}`))))
    : h('div.muted.body-m', 'No secrets yet. Add the API key or password of a service you want agents to use.'));
}

function connCard(list) {
  const row = (c) => itemRow(c.scope === 'deployment' ? 'dns' : 'link',
    [c.name, c.scope === 'deployment' ? [' ', h('span.chip.small.static', 'everyone')] : null],
    h('span.mono', `${c.base_url} · ${AUTH_LABEL[c.auth?.type] || c.auth?.type}${c.allow_local ? ' · local address allowed' : ''}`),
    c.mine || (c.scope === 'deployment' && isAdmin()) ? [iconBtn('edit', `Edit ${c.name}`, () => connectionDialog(c, refresh), small(`Edit ${c.name}`)),
      remove(c.name, 'Actions that use it will stop working.', `/api/actions/connections/${c.id}`)] : null);
  return card({ title: 'Connections', sub: list.length ? 'Choose one in an agent’s Actions tab.' : null,
    action: h('button.btn.tonal', { onclick: () => connectionDialog(null, refresh) }, icon('add'), 'New connection') },
  list.length ? h('div.col.gap4', list.map(row))
    : emptyState('link', 'No connections', 'A connection is a service’s address plus how to sign in to it. Add one, then choose it in an agent’s Actions tab.'));
}
