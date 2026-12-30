// The connection editor: an API base URL plus how to sign in to it, by reference to a stored secret. Used by
// Settings → Connections & secrets and by the Agent Studio Actions tab. Also the dialog that stores a secret.
// Backend: astrala/features/actions.py (/api/actions/connections, /api/actions/secrets).

import { h, icon, api, put } from '../core.js';
import { toast, toastError, field, select, dialog, switchRow } from '../ui.js';
import { isAdmin, isServer, rest } from './parts.js';

const TIMEOUT = 20;   // seconds; the server's default

export const secretsPath = (scope) => (scope === 'deployment' ? '/api/actions/deployment/secrets' : '/api/actions/secrets');
export const AUTH_LABEL = { none: 'No authentication', api_key: 'API key', bearer: 'Bearer token', basic: 'Basic (user + password)', oauth2_cc: 'OAuth2 client credentials' };

/** Store or replace a secret. The value only ever travels to the server: nothing reads it back. onSaved(name) follows. */
export function secretDialog(base, name, onSaved) {
  const nameIn = h('input', { type: 'text', value: name || '', placeholder: 'GITHUB_TOKEN', disabled: !!name, autocomplete: 'off', spellcheck: 'false' });
  const valIn = h('input', { type: 'password', placeholder: name ? 'New value' : 'Value', autocomplete: 'new-password' });
  dialog({
    title: name ? `Replace ${name}` : 'Add secret', iconName: 'key',
    body: h('div.col', field('Name', nameIn, 'Letters, digits and _, starting with a letter.'),
      field('Value', valIn, 'Stored encrypted. It cannot be shown again.')),
    actions: [{ label: 'Cancel' }, { label: 'Save', kind: 'filled', run: async (d) => {
      try {
        const saved = await api(`${base}/${encodeURIComponent(nameIn.value.trim())}`, 'PUT', { value: valIn.value });
        valIn.value = '';
        d.close();
        // A value too short to be masked is stored, but never silently (round 5, NET5-07).
        if (saved && saved.warning) dialog({ title: 'Saved, but it cannot be masked', iconName: 'warning', body: h('p.body-m', saved.warning), actions: [{ label: 'OK', kind: 'filled' }] });
        else toast('Saved');
        onSaved((saved && saved.name) || nameIn.value.trim());
      } catch (e) { toastError(e); }
    } }],
  });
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
  let picks = [];   // the secret choices on show
  const secretPick = (v) => {
    const sel = select([{ value: '', label: names.length ? 'Choose a secret…' : 'No secrets yet: add one first' }, ...names.map((n) => ({ value: n, label: n }))], refName(v));
    picks.push(sel);
    return sel;
  };
  // a secret can be stored without leaving this dialog; it is chosen where none is chosen yet
  const newSecret = () => secretDialog(secretsPath(scope), '', (name) => {
    if (!names.includes(name)) { names.push(name); for (const sel of picks) put(sel, h('option', { value: name }, name)); }
    const empty = picks.find((sel) => !sel.value);
    if (empty) empty.value = name;
  });
  const nameIn = h('input', { type: 'text', value: conn?.name || '', placeholder: 'GitHub' });
  const urlIn = h('input', { type: 'url', value: conn?.base_url || '', placeholder: 'https://api.example.com/v1', spellcheck: 'false' });
  let allowLocal = !!conn?.allow_local;
  let scope = conn?.scope || 'user';
  const authSel = select(Object.entries(AUTH_LABEL).map(([value, label]) => ({ value, label })), a.type, () => drawAuth());
  const authBox = h('div.col.gap8');
  const f = {};
  const drawAuth = () => {
    authBox.textContent = ''; picks = [];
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
    if (picks.length) put(authBox, h('div', h('button.btn.small.text', { type: 'button', onclick: newSecret }, icon('add'), 'New secret')));
  };
  drawAuth();
  const headersIn = h('textarea.mono', { rows: 3, placeholder: 'Accept: application/vnd.github+json' });
  headersIn.value = Object.entries(conn?.headers || {}).map(([k, v]) => `${k}: ${v}`).join('\n');
  const timeoutIn = h('input', { type: 'number', min: 1, max: 60, value: conn?.timeout || TIMEOUT });
  const ref = (sel) => (sel.value ? `{{secret:${sel.value}}}` : '');
  dialog({
    title: conn ? `Edit ${conn.name}` : 'New connection', iconName: 'link', size: 'wide',
    body: h('div.col',
      field('Name', nameIn), field('Base URL', urlIn, 'Every action of this connection goes to this host only.'),
      isServer() ? null : switchRow('Allow this local address', 'For an API on this computer or your network. Use the IP address in the base URL (e.g. http://127.0.0.1:8000).', allowLocal, (v) => { allowLocal = v; }),
      isServer() && isAdmin() && !conn ? switchRow('For everyone', 'A deployment connection: every account can use it in actions, with the deployment secrets.', false, (v) => { scope = v ? 'deployment' : 'user'; }) : null,
      field('Authentication', authSel), authBox,
      rest('connection', [field('Extra headers', headersIn, 'One "Name: value" per line. Credentials must be a reference: {{secret:NAME}}.'), headersIn.value !== ''],
        [field('Timeout (seconds)', timeoutIn), Number(timeoutIn.value) !== TIMEOUT])),
    actions: [{ label: 'Cancel' }, { label: 'Save', kind: 'filled', run: async (d) => {
      const t = authSel.value;
      const auth = { type: t };
      if (t === 'api_key') Object.assign(auth, { in: f.in.value, name: f.name.value.trim(), value: ref(f.value) });
      if (t === 'bearer') auth.value = ref(f.value);
      if (t === 'basic') Object.assign(auth, { username: f.username.value, password: ref(f.password) });
      if (t === 'oauth2_cc') Object.assign(auth, { token_url: f.token_url.value.trim(), client_id: f.client_id.value.trim(), client_secret: ref(f.client_secret), scope: f.scope.value.trim() });
      const headers = {};
      for (const line of headersIn.value.split('\n')) { const i = line.indexOf(':'); if (i > 0) headers[line.slice(0, i).trim()] = line.slice(i + 1).trim(); }
      const body = { name: nameIn.value.trim(), base_url: urlIn.value.trim(), allow_local: allowLocal, auth, headers, timeout: Number(timeoutIn.value) || TIMEOUT, scope };
      try {
        const saved = await api(conn ? `/api/actions/connections/${conn.id}` : '/api/actions/connections', conn ? 'PUT' : 'POST', body);
        d.close(); toast('Saved');
        if (onDone) onDone(saved);
      } catch (e) { toastError(e); }
    } }],
  });
}
