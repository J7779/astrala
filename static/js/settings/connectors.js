// Settings → Connections & secrets: the secrets vault (values are write-only: after saving only the name, times and
// last four characters come back) and connections (base URL + authentication by vault reference) that agent
// actions use. Backend: astrala/features/actions.py (/api/actions/secrets, /api/actions/connections).

import { h, icon, api, BOOT, put, loadCss, ago } from '../core.js';
import { toast, toastError, field, select, dialog, confirmDialog, switchRow, emptyState } from '../ui.js';

const isServer = () => BOOT.config && BOOT.config.mode === 'server';
const isAdmin = () => !isServer() || BOOT.me?.role === 'admin';
let box = null;

export const section = {
  id: 'connectors', label: 'Connections & secrets', icon: 'key',
  render() {
    loadCss('/static/css/actions.css');
    box = h('div.col.gap16.act-settings', h('div.muted', 'Loading…'));
    refresh();
    return box;
  },
};

async function refresh() {
  const el = box;
  let secrets, deploy = null, conns, audit;
  try {
    [secrets, conns, audit] = await Promise.all([api('/api/actions/secrets'), api('/api/actions/connections'), api('/api/actions/audit?limit=30')]);
    if (isServer() && isAdmin()) deploy = await api('/api/actions/deployment/secrets');
  } catch (e) { toastError(e); return; }
  if (el !== box || !el.isConnected) return;
  el.textContent = '';
  put(el,
    h('p.body-m.muted', 'Secrets are encrypted on this machine and never shown again after you save them. Connections use them by name — {{secret:NAME}} — so agents, prompts, logs and exports never see the values.'),
    secretCard('Your secrets', 'user', secrets.secrets),
    deploy ? secretCard('Deployment secrets (admin)', 'deployment', deploy.secrets) : null,
    connCard(conns.connections),
    auditCard(audit.entries));
}

function secretCard(title, scope, list) {
  const base = scope === 'deployment' ? '/api/actions/deployment/secrets' : '/api/actions/secrets';
  const rows = list.map((s) => h('div.list-item.static.dense',
    h('span.lead', icon('key')),
    h('span.tx', h('div.h.mono', s.name), h('div.s', `${s.last4 ? '••••' + s.last4 + ' · ' : ''}saved ${ago(s.updated)}${s.used ? ' · used ' + ago(s.used) : ' · never used'}${s.maskable === false ? ' · too short to mask in results' : ''}`)),
    h('button.icon-btn.small', { title: `Replace ${s.name}`, 'aria-label': `Replace ${s.name}`, onclick: () => secretDialog(base, s.name) }, icon('sync')),
    h('button.icon-btn.small.danger', { title: `Delete ${s.name}`, 'aria-label': `Delete ${s.name}`, onclick: async () => {
      if (!(await confirmDialog({ title: `Delete ${s.name}?`, message: 'Connections that use it will stop working.', confirm: 'Delete', danger: true }))) return;
      try { await api(`${base}/${encodeURIComponent(s.name)}`, 'DELETE'); toast('Deleted'); refresh(); } catch (e) { toastError(e); }
    } }, icon('delete'))));
  return h('section.card.outlined.col.gap8',
    h('div.row', h('h3.title-m.grow', title), h('button.btn.tonal', { onclick: () => secretDialog(base) }, icon('add'), 'Add secret')),
    rows.length ? h('div.col.gap4', rows) : h('div.muted.body-m', 'No secrets yet.'));
}

function secretDialog(base, name = '') {
  const nameIn = h('input', { type: 'text', value: name, placeholder: 'GITHUB_TOKEN', disabled: !!name, autocomplete: 'off', spellcheck: 'false' });
  const valIn = h('input', { type: 'password', placeholder: name ? 'New value' : 'Value', autocomplete: 'new-password' });
  dialog({
    title: name ? `Replace ${name}` : 'Add secret', iconName: 'key',
    body: h('div.col', field('Name', nameIn, 'Letters, digits and _, starting with a letter.'),
      field('Value', valIn, 'Stored encrypted. It cannot be shown again.')),
    actions: [{ label: 'Cancel' }, { label: 'Save', kind: 'filled', run: async (d) => {
      try {
        const saved = await api(`${base}/${encodeURIComponent(nameIn.value.trim())}`, 'PUT', { value: valIn.value });
        valIn.value = '';
        d.close(); refresh();
        // A value too short to be masked is stored, but never silently (round 5, NET5-07).
        if (saved && saved.warning) dialog({ title: 'Saved, but it cannot be masked', iconName: 'warning', body: h('p.body-m', saved.warning), actions: [{ label: 'OK', kind: 'filled' }] });
        else toast('Saved');
      } catch (e) { toastError(e); }
    } }],
  });
}

const AUTH_LABEL = { none: 'No authentication', api_key: 'API key', bearer: 'Bearer token', basic: 'Basic (user + password)', oauth2_cc: 'OAuth2 client credentials' };

function connCard(list) {
  const rows = list.map((c) => h('div.list-item.static.dense',
    h('span.lead', icon(c.scope === 'deployment' ? 'domain' : 'link')),
    h('span.tx', h('div.h', c.name, c.scope === 'deployment' ? h('span.chip.small.static', 'everyone') : null),
      h('div.s.mono.ellipsis', `${c.base_url} · ${AUTH_LABEL[c.auth?.type] || c.auth?.type}${c.allow_local ? ' · local address allowed' : ''}`)),
    c.mine || (c.scope === 'deployment' && isAdmin()) ? [
      h('button.icon-btn.small', { title: `Edit ${c.name}`, 'aria-label': `Edit ${c.name}`, onclick: () => connectionDialog(c, refresh) }, icon('edit')),
      h('button.icon-btn.small.danger', { title: `Delete ${c.name}`, 'aria-label': `Delete ${c.name}`, onclick: async () => {
        if (!(await confirmDialog({ title: `Delete ${c.name}?`, message: 'Actions that use it will stop working.', confirm: 'Delete', danger: true }))) return;
        try { await api(`/api/actions/connections/${c.id}`, 'DELETE'); toast('Deleted'); refresh(); } catch (e) { toastError(e); }
      } }, icon('delete'))] : null));
  return h('section.card.outlined.col.gap8',
    h('div.row', h('h3.title-m.grow', 'Connections'), h('button.btn.tonal', { onclick: () => connectionDialog(null, refresh) }, icon('add'), 'New connection')),
    rows.length ? h('div.col.gap4', rows) : emptyState('link', 'No connections', 'A connection is an API base URL plus how to sign in to it. Agent actions call it.'));
}

function auditCard(entries) {
  if (!entries.length) return null;
  return h('details.card.outlined.act-audit', h('summary.title-s', 'Recent activity'),
    h('div.col.gap4', entries.map((e) => h('div.row.gap8.body-s', h('span.muted.nowrap', ago(e.ts)), h('span.mono', e.kind),
      h('span.grow.ellipsis', `${e.target}${e.detail ? ' — ' + e.detail : ''}`)))));
}

/** The connection editor (also used by the Agent Studio Actions tab). onDone(conn) runs after a save. */
export async function connectionDialog(conn, onDone) {
  let names = [];
  try {
    names = (await api('/api/actions/secrets')).secrets.map((s) => s.name);
    if (isServer() && isAdmin()) names = [...new Set([...names, ...(await api('/api/actions/deployment/secrets')).secrets.map((s) => s.name)])];
  } catch (e) { toastError(e); }
  const a = { type: 'none', ...(conn?.auth || {}) };
  const refName = (v) => (/^\{\{\s*secret:([A-Za-z0-9_]+)\s*\}\}$/.exec(v || '') || [])[1] || '';
  const secretPick = (v) => select([{ value: '', label: names.length ? 'Choose a secret…' : 'No secrets yet: add one first' }, ...names.map((n) => ({ value: n, label: n }))], refName(v));
  const nameIn = h('input', { type: 'text', value: conn?.name || '', placeholder: 'GitHub' });
  const urlIn = h('input', { type: 'url', value: conn?.base_url || '', placeholder: 'https://api.example.com/v1', spellcheck: 'false' });
  let allowLocal = !!conn?.allow_local;
  let scope = conn?.scope || 'user';
  const authSel = select(Object.entries(AUTH_LABEL).map(([value, label]) => ({ value, label })), a.type, () => drawAuth());
  const authBox = h('div.col.gap8');
  const f = {};
  const drawAuth = () => {
    authBox.textContent = '';
    const t = authSel.value;
    if (t === 'api_key') {
      f.in = select([{ value: 'header', label: 'In a header' }, { value: 'query', label: 'In the query string' }], a.in || 'header');
      f.name = h('input', { type: 'text', value: a.name || 'X-API-Key' });
      f.value = secretPick(a.value);
      put(authBox, h('div.grid2', field('Sent', f.in), field('Header or parameter name', f.name)), field('Key', f.value));
    } else if (t === 'bearer') {
      f.value = secretPick(a.value);
      put(authBox, field('Token', f.value));
    } else if (t === 'basic') {
      f.username = h('input', { type: 'text', value: a.username || '', autocomplete: 'off' });
      f.password = secretPick(a.password);
      put(authBox, h('div.grid2', field('User name', f.username), field('Password', f.password)));
    } else if (t === 'oauth2_cc') {
      f.token_url = h('input', { type: 'url', value: a.token_url || '', placeholder: 'https://auth.example.com/oauth/token' });
      f.client_id = h('input', { type: 'text', value: a.client_id || '', autocomplete: 'off' });
      f.client_secret = secretPick(a.client_secret);
      f.scope = h('input', { type: 'text', value: a.scope || '' });
      put(authBox, field('Token URL', f.token_url), h('div.grid2', field('Client id', f.client_id), field('Client secret', f.client_secret)), field('Scope', f.scope));
    }
  };
  drawAuth();
  const headersIn = h('textarea.mono', { rows: 3, placeholder: 'Accept: application/vnd.github+json' });
  headersIn.value = Object.entries(conn?.headers || {}).map(([k, v]) => `${k}: ${v}`).join('\n');
  const timeoutIn = h('input', { type: 'number', min: 1, max: 60, value: conn?.timeout || 20 });
  const ref = (sel) => (sel.value ? `{{secret:${sel.value}}}` : '');
  dialog({
    title: conn ? `Edit ${conn.name}` : 'New connection', iconName: 'link', size: 'wide',
    body: h('div.col',
      field('Name', nameIn), field('Base URL', urlIn, 'Every action of this connection goes to this host only.'),
      isServer() ? null : switchRow('Allow this local address', 'For an API on this computer or your network. Use the IP address in the base URL (e.g. http://127.0.0.1:8000).', allowLocal, (v) => { allowLocal = v; }),
      isServer() && isAdmin() && !conn ? switchRow('For everyone', 'A deployment connection: every account can use it in actions, with the deployment secrets.', false, (v) => { scope = v ? 'deployment' : 'user'; }) : null,
      field('Authentication', authSel), authBox,
      field('Extra headers', headersIn, 'One "Name: value" per line. Credentials must be a reference: {{secret:NAME}}.'),
      field('Timeout (seconds)', timeoutIn)),
    actions: [{ label: 'Cancel' }, { label: 'Save', kind: 'filled', run: async (d) => {
      const t = authSel.value;
      const auth = { type: t };
      if (t === 'api_key') Object.assign(auth, { in: f.in.value, name: f.name.value.trim(), value: ref(f.value) });
      if (t === 'bearer') auth.value = ref(f.value);
      if (t === 'basic') Object.assign(auth, { username: f.username.value, password: ref(f.password) });
      if (t === 'oauth2_cc') Object.assign(auth, { token_url: f.token_url.value.trim(), client_id: f.client_id.value.trim(), client_secret: ref(f.client_secret), scope: f.scope.value.trim() });
      const headers = {};
      for (const line of headersIn.value.split('\n')) { const i = line.indexOf(':'); if (i > 0) headers[line.slice(0, i).trim()] = line.slice(i + 1).trim(); }
      const body = { name: nameIn.value.trim(), base_url: urlIn.value.trim(), allow_local: allowLocal, auth, headers, timeout: Number(timeoutIn.value) || 20, scope };
      try {
        const saved = await api(conn ? `/api/actions/connections/${conn.id}` : '/api/actions/connections', conn ? 'PUT' : 'POST', body);
        d.close(); toast('Saved');
        if (onDone) onDone(saved);
      } catch (e) { toastError(e); }
    } }],
  });
}
