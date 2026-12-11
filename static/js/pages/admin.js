// Admin page (server mode, administrators only): accounts and invitations.
// Backend: astrala/auth/routes.py (/api/admin/users, /api/admin/invitations). The server refuses to demote,
// disable or delete the last enabled administrator; the page additionally keeps the signed-in admin from
// changing their own role, disabling or deleting themselves here.

import { h, icon, api, BOOT, put, debounce, ago, dateTime, num, copyText, loadCss } from '../core.js';
import { toast, toastError, dialog, confirmDialog, menu, select, switchEl, tabs, field, emptyState } from '../ui.js';

const ROLES = [{ value: 'user', label: 'User' }, { value: 'builder', label: 'Builder' }, { value: 'admin', label: 'Admin' }];
const TTLS = [{ value: '24', label: '1 day' }, { value: '72', label: '3 days' }, { value: '168', label: '7 days' }, { value: '720', label: '30 days' }];
const PAGE = 50;
const isServer = () => !!(BOOT.config && BOOT.config.mode === 'server');
const me = () => BOOT.me || {};
const fullUrl = (u) => (u && u.startsWith('/') ? location.origin + u : u);

let root; let els = {}; let tab = 'users';
let users = []; let total = 0; let offset = 0; let q = '';
let invites = []; let showUsed = false;

export async function mount(el) {
  root = el;
  loadCss('/static/css/admin.css');
  if (!isServer()) {
    put(root, h('div.page-scroll', h('div.page-inner',
      h('header.page-head', h('div.grow', h('h1.headline', 'Admin'))),
      emptyState('shield', 'Accounts are a server-mode feature',
        'Astrala is running in local mode for a single person, so there are no accounts to manage. To run it for several people with sign-in, roles, invitations and quotas, see docs/DEPLOYMENT.md in the Astrala folder.'))));
    return;
  }
  if (!me().is_admin) {
    put(root, h('div.page-scroll', h('div.page-inner', emptyState('lock', 'Administrators only', 'Ask an administrator if you need access.'))));
    return;
  }
  els.tabs = tabs([{ id: 'users', label: 'Users', icon: 'badge' }, { id: 'invites', label: 'Invitations', icon: 'alternate_email' }, { id: 'security', label: 'Security', icon: 'lock' }], tab, (id) => { tab = id; draw(); });
  els.body = h('div.admin-body');
  put(root, h('div.page-scroll', h('div.page-inner.admin-page',
    h('header.page-head', h('div.grow', h('h1.headline', 'Admin'), h('p.body-m.muted', 'Accounts, roles, quotas and invitations for this server.'))),
    els.tabs, els.body)));
  buildUsers(); buildInvites();
  draw(false);
}

export async function show() {
  if (!isServer() || !me().is_admin) return;
  if (tab === 'users') await loadUsers(); else await loadInvites();
}

function draw(load = true) {
  els.body.textContent = '';
  if (tab === 'security') { loadSecurity(); return; }
  put(els.body, tab === 'users' ? els.usersPane : els.invitesPane);
  if (!load) return;
  if (tab === 'users') loadUsers(); else loadInvites();
}

// ------------------------------------------------------------------ security self-check
const LEVEL_LABEL = { critical: 'Critical', warning: 'Warning', info: 'Note', ok: 'OK' };
async function loadSecurity() {
  const pane = h('div.col.gap12.admin-security');
  put(els.body, pane);
  let r;
  try { r = await api('/api/admin/security'); } catch (e) { toastError(e); return; }
  pane.append(h('p.body-m.muted', 'Checked now against the configuration and the data folder. Critical items stop the server from starting.'));
  for (const c of r.checks) {
    const card = h('div.card.outlined.col.gap4');
    card.dataset.level = c.level;
    card.append(h('div.row.gap8', h('span.label-m', LEVEL_LABEL[c.level] || c.level), h('strong.body-m', c.title)));
    if (c.detail) card.append(h('p.body-s.muted', c.detail));
    if (c.fix) card.append(h('p.body-s', 'What to do: ' + c.fix));
    pane.append(card);
  }
}

// ------------------------------------------------------------------ users
function buildUsers() {
  els.search = h('input', { type: 'search', placeholder: 'Search by name or email', 'aria-label': 'Search users',
    oninput: debounce((e) => { q = e.target.value.trim(); offset = 0; loadUsers(); }, 250) });
  els.count = h('span.body-s.muted');
  els.list = h('div.admin-list', { 'aria-live': 'polite' });
  els.pager = h('div.admin-pager');
  els.usersPane = h('div.col.gap16',
    h('div.filter-bar', h('div.search.grow', icon('search'), els.search), els.count,
      h('button.btn.tonal', { onclick: addUser }, icon('add'), 'Add user')),
    els.list, els.pager);
}

let usersSeq = 0;
async function loadUsers() {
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

function renderUsers() {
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
      h('button.btn.text.small.admin-quota', { onclick: () => quotas(u), title: 'Change quotas' }, icon('speed'),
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

function linkBox(title, info, text) {
  const url = fullUrl(info.url);
  const inp = h('input.input.mono', { type: 'text', readonly: true, value: url, 'aria-label': 'One-time link', onfocus: (e) => e.target.select() });
  dialog({
    title, iconName: 'link',
    body: h('div.col.gap16', h('p.body-m', text),
      h('div.admin-copy', inp, h('button.btn.tonal', { onclick: async () => toast((await copyText(url)) ? 'Link copied' : 'Could not copy; select the link and copy it') }, icon('content_copy'), 'Copy')),
      h('p.body-s.muted', `This link is shown only now. It works once and expires ${dateTime(info.expires)}.`)),
    actions: [{ label: 'Done', kind: 'filled' }],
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

// ------------------------------------------------------------- invitations
function buildInvites() {
  els.invList = h('div.admin-list', { 'aria-live': 'polite' });
  const used = switchEl(showUsed, (v) => { showUsed = v; loadInvites(); }, { label: 'Show used and expired', small: true });
  const open = BOOT.config.registration !== 'closed';
  els.invitesPane = h('div.col.gap16',
    open ? inviteForm() : h('div.card.outlined.body-m', 'Invitations are turned off on this server (auth.registration = "closed" in astrala.toml).'),
    h('div.row.gap8.wrap', h('h2.title-m.grow', 'Invitations'), h('label.row.gap8', h('span.body-s.muted', 'Show used and expired'), used)),
    els.invList);
}

function inviteForm() {
  const email = h('input.input', { type: 'email', autocomplete: 'off', placeholder: 'Anyone with the link', 'aria-label': 'Invitation email' });
  let role = 'user'; let ttl = '72';
  const roleSel = select(ROLES, role, (v) => { role = v; }); roleSel.setAttribute('aria-label', 'Invitation role');
  const ttlSel = select(TTLS, ttl, (v) => { ttl = v; }); ttlSel.setAttribute('aria-label', 'Invitation expires after');
  const go = async (btn) => {
    btn.disabled = true;
    try {
      const r = await api('/api/admin/invitations', 'POST', { email: email.value.trim() || null, role, ttl_hours: Number(ttl) });
      email.value = '';
      linkBox('Invitation link', r, r.invitation.email ? `Send this link to ${r.invitation.email}. It creates a ${r.invitation.role} account for that address.` : `Anyone who opens this link can create a ${r.invitation.role} account.`);
      loadInvites();
    } catch (e) { toastError(e); }
    btn.disabled = false;
  };
  const btn = h('button.btn.filled', { onclick: () => go(btn) }, icon('link'), 'Create invitation');
  return h('div.card.outlined.col.gap16.admin-invite-form',
    h('div.title-s', 'New invitation'),
    h('div.admin-invite-fields', field('Email (optional)', email, 'Pins the invitation to this address.'), field('Role', roleSel), field('Expires after', ttlSel)),
    h('div.row', btn));
}

async function loadInvites() {
  try { invites = (await api('/api/admin/invitations' + (showUsed ? '?all=1' : ''))).invitations; } catch (e) { toastError(e); return; }
  const box = els.invList; box.textContent = '';
  if (!invites.length) { put(box, emptyState('alternate_email', 'No open invitations', 'Create one above; the link is shown once.')); return; }
  const now = Date.now() / 1000;
  for (const inv of invites) {
    const state = inv.used_at ? h('span.chip.small.static.ok', `Used ${ago(inv.used_at)}`)
      : inv.expires < now ? h('span.chip.small.static.err', 'Expired') : h('span.chip.small.static', `Expires ${dateTime(inv.expires)}`);
    put(box, h('div.card.outlined.admin-invite', { dataset: { invitationId: inv.id } },
      icon(inv.kind === 'reset' ? 'key' : 'alternate_email'),
      h('div.grow', h('div.title-s.ellipsis', inv.kind === 'reset' ? `Password reset${inv.email ? ` · ${inv.email}` : ''}` : (inv.email || 'Anyone with the link')),
        h('div.row.gap8.wrap.admin-chips', inv.kind === 'invite' ? h('span.chip.small.static', inv.role) : null, state, h('span.body-s.muted', `created ${ago(inv.created)}`))),
      inv.used_at ? null : h('button.btn.text.danger', { 'aria-label': 'Revoke invitation', onclick: () => revoke(inv) }, icon('block'), 'Revoke')));
  }
}

async function revoke(inv) {
  if (!(await confirmDialog({ title: 'Revoke this invitation?', danger: true, confirm: 'Revoke', message: 'The link stops working immediately.' }))) return;
  try { await api(`/api/admin/invitations/${encodeURIComponent(inv.id)}`, 'DELETE'); toast('Invitation revoked'); } catch (e) { toastError(e); }
  loadInvites();
}
