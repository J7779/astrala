// Admin → Users: accounts with search and paging, role, enabled, quotas, password reset, sign-out and deletion. The
// server refuses to demote, disable or delete the last enabled administrator; the page additionally keeps the
// signed-in admin from changing their own role, disabling or deleting themselves here.

import { h, icon, api, BOOT, put, debounce, ago, dateTime, num } from '../../core.js';
import { toast, toastError, dialog, confirmDialog, menu, select, switchEl, field, emptyState } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { ROLES, linkBox } from './shared.js';

const PAGE = 50;
const me = () => BOOT.me || {};
const els = {};
let users = []; let total = 0; let offset = 0; let q = '';

export function buildUsers() {
  els.search = h('input', { type: 'search', placeholder: 'Search by name or email', 'aria-label': 'Search users',
    oninput: debounce((e) => { q = e.target.value.trim(); offset = 0; loadUsers(); }, 250) });
  els.count = h('span.body-s.muted');
  els.list = h('div.admin-list', { 'aria-live': 'polite' });
  els.pager = h('div.admin-pager');
  return h('div.col.gap16',
    h('div.filter-bar', h('div.search.grow', icon('search'), els.search), els.count,
      h('button.btn.tonal', { onclick: addUser }, icon('add'), 'Add user')),
    els.list, els.pager);
}

let usersSeq = 0;
export async function loadUsers() {
  const seq = ++usersSeq;
  try {
    const p = new URLSearchParams({ limit: String(PAGE), offset: String(offset) });
    if (q) p.set('q', q);
    const r = await api('/api/admin/users?' + p);
    if (seq !== usersSeq) return; // a newer search or page is on its way
    users = r.users; total = r.total;
  } catch (e) { toastError(e); return; }
  renderUsers();
}

export function renderUsers() {
  els.count.textContent = `${num(total)} account${total === 1 ? '' : 's'}`;
  const box = els.list; box.textContent = '';
  if (!users.length) put(box, emptyState('badge', q ? 'No accounts match' : 'No accounts yet', q ? 'Try different words.' : 'Invite someone or add an account.'));
  for (const u of users) put(box, userCard(u));
  els.pager.textContent = '';
  if (total > PAGE) {
    put(els.pager,
      h('button.btn.text', { disabled: offset === 0, onclick: () => { offset = Math.max(0, offset - PAGE); loadUsers(); } }, icon('chevron_left'), 'Previous'),
      h('span.body-s.muted', `${offset + 1}–${Math.min(offset + PAGE, total)} of ${num(total)}`),
      h('button.btn.text', { disabled: offset + PAGE >= total, onclick: () => { offset += PAGE; loadUsers(); } }, 'Next', icon('chevron_right')));
  }
}

function userCard(u) {
  const self = u.id === me().id;
  const chips = [
    self ? h('span.chip.small.static', 'You') : null,
    u.disabled ? h('span.chip.small.static.err', 'Disabled') : null,
    u.locked_until ? h('span.chip.small.static.warn', 'Locked') : null,
    u.totp_enabled ? h('span.chip.small.static', icon('verified_user'), '2FA') : null,
    ...u.providers.map((p) => h('span.chip.small.static', p)),
  ];
  const hasQuota = u.quota_requests_min != null || u.quota_tokens_day != null;
  const quota = (v, unit) => (v == null ? 'default' : `${num(v)} ${unit}`);
  const role = select(ROLES, u.role, (v) => update(u, { role: v }, role), 'input.dense');
  role.setAttribute('aria-label', `Role of ${u.email}`);
  role.disabled = self;
  if (self) role.title = 'You cannot change your own role here.';
  const enabled = switchEl(!u.disabled, (on) => update(u, { disabled: !on }, enabled.input), { label: `Account ${u.email} enabled`, disabled: self });
  return h('div.card.outlined.admin-user', { dataset: { userId: u.id, email: u.email } },
    h('div.admin-user-head',
      h('div.grow.admin-user-id',
        h('div.title-s.ellipsis', u.name || u.email),
        u.name ? h('div.body-s.muted.ellipsis', u.email) : null,
        h('div.row.gap8.wrap.admin-chips', chips)),
      h('button.icon-btn', { title: 'More actions', 'aria-label': `More actions for ${u.email}`, onclick: (e) => userMenu(e.currentTarget, u, self) }, icon('more_vert'))),
    h('div.admin-user-controls',
      h('label.admin-ctl', h('span.body-s.muted', 'Role'), role),
      h('label.admin-ctl', h('span.body-s.muted', 'Enabled'), enabled),
      !isAdvanced() && !hasQuota ? null : h('button.btn.text.small.admin-quota', { onclick: () => quotas(u), title: 'Change quotas' }, icon('speed'),
        `${quota(u.quota_requests_min, 'req/min')} · ${quota(u.quota_tokens_day, 'tokens/day')}`)),
    h('div.body-s.muted.admin-user-meta', `Created ${dateTime(u.created)}`, ' · ', u.last_login ? `last sign-in ${ago(u.last_login)}` : 'never signed in'));
}

async function update(u, patch, control) {
  if (control) control.disabled = true;
  try {
    const r = await api(`/api/admin/users/${encodeURIComponent(u.id)}`, 'PUT', patch);
    Object.assign(u, r.user);
    // the list may have been reloaded meanwhile: update the row that is shown now
    const i = users.findIndex((x) => x.id === u.id);
    if (i >= 0) users[i] = { ...users[i], ...r.user };
    toast('Saved');
  } catch (e) { toastError(e); }
  renderUsers();
}

function userMenu(anchor, u, self) {
  menu(anchor, [
    { header: u.email },
    { label: 'Quotas…', icon: 'speed', run: () => quotas(u) },
    u.locked_until ? { label: 'Unlock sign-in', icon: 'lock_open', run: () => update(u, { unlock: true }) } : null,
    BOOT.config.local_accounts ? { label: 'Reset password…', icon: 'key', run: () => resetPassword(u) } : null,
    { label: self ? 'Sign out my other sessions' : 'Sign out everywhere', icon: 'logout', run: () => logoutUser(u, self) },
    self ? null : 'divider',
    self ? null : { label: 'Delete account…', icon: 'delete', danger: true, run: () => removeUser(u) },
  ].filter(Boolean), { alignRight: true });
}

function quotaInput(value, label) {
  return h('input', { type: 'number', min: 0, step: 1, inputmode: 'numeric', value: value ?? '', placeholder: 'Default', 'aria-label': label });
}
function quotas(u) {
  const rpm = quotaInput(u.quota_requests_min, 'Requests per minute');
  const tpd = quotaInput(u.quota_tokens_day, 'Tokens per day');
  const read = (el) => {
    const s = el.value.trim();
    if (s === '') return null;
    const n = Number(s);
    if (!Number.isInteger(n) || n < 0) throw new Error('Quotas must be whole numbers of 0 or more, or empty for the default.');
    return n;
  };
  dialog({
    title: `Quotas for ${u.email}`, iconName: 'speed',
    body: h('div.col.gap16', h('p.body-s.muted', 'Leave a field empty to use the server default. 0 blocks the account.'),
      field('Requests per minute', rpm), field('Tokens per day', tpd)),
    actions: [{ label: 'Cancel' }, { label: 'Save', kind: 'filled', run: async (d) => {
      let patch;
      try { patch = { quota_requests_min: read(rpm), quota_tokens_day: read(tpd) }; } catch (e) { toastError(e); return; }
      d.close(); await update(u, patch);
    } }],
  });
}

async function resetPassword(u) {
  const clear = h('input', { type: 'checkbox' });
  const ok = await confirmDialog({ title: 'Reset password?', iconName: 'key', confirm: 'Reset',
    message: `${u.email} is signed out everywhere and can no longer use the current password. You get a one-time link to send them so they can choose a new one.`,
    extra: u.totp_enabled ? h('label.row.gap8', clear, h('span.body-m', 'Also remove their authenticator (two-factor)')) : null });
  if (!ok) return;
  try {
    const r = await api(`/api/admin/users/${encodeURIComponent(u.id)}/reset-password`, 'POST', { clear_totp: clear.checked });
    linkBox('Password reset link', r, `Send this link to ${u.email}.`);
  } catch (e) { toastError(e); }
  loadUsers();
}

async function logoutUser(u, self) {
  try {
    const r = await api(`/api/admin/users/${encodeURIComponent(u.id)}/logout`, 'POST', {});
    toast(`${r.revoked} session${r.revoked === 1 ? '' : 's'} ended${self ? ' (this one stays signed in)' : ''}`);
  } catch (e) { toastError(e); }
}

async function removeUser(u) {
  if (!(await confirmDialog({ title: 'Delete this account?', danger: true, confirm: 'Delete',
    message: `${u.email}\n\nThe account, its sessions and API keys are removed. This cannot be undone. To keep their data, disable the account instead.` }))) return;
  try { await api(`/api/admin/users/${encodeURIComponent(u.id)}`, 'DELETE'); toast('Account deleted'); } catch (e) { toastError(e); }
  loadUsers();
}

function addUser() {
  const email = h('input.input', { type: 'email', autocomplete: 'off', required: true });
  const name = h('input', { type: 'text', autocomplete: 'off' });
  let role = 'user';
  const roleSel = select(ROLES, role, (v) => { role = v; });
  const pw = h('input', { type: 'password', autocomplete: 'new-password', minlength: BOOT.config.password_min_length || null });
  const local = !!BOOT.config.local_accounts;
  dialog({
    title: 'Add user', iconName: 'add',
    body: h('div.col.gap16', field('Email', email), field('Name (optional)', name), field('Role', roleSel),
      local ? field('Password (optional)', pw, 'Leave empty to get a one-time link with which they choose their own.') : h('p.body-s.muted', 'They sign in with single sign-on using this email address.')),
    actions: [{ label: 'Cancel' }, { label: 'Add', kind: 'filled', run: async (d) => {
      const body = { email: email.value.trim(), name: name.value.trim(), role };
      if (local && pw.value) body.password = pw.value;
      try {
        const r = await api('/api/admin/users', 'POST', body);
        d.close(); toast('Account added');
        if (r.setup) linkBox('Account set-up link', r.setup, `Send this link to ${r.user.email} so they can choose a password.`);
        loadUsers();
      } catch (e) { toastError(e); }
    } }],
  });
}
