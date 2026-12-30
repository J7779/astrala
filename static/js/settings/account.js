// Settings → Account (server mode): who you are, password, two-factor authenticator, sign-out.
// Backend: astrala/auth/routes.py (/api/me, /api/me/password, /api/me/totp, /auth/logout, /auth/logout-all).
// Personal API keys live on the API page.

import { h, icon, api, BOOT, put, copyText, loadCss } from '../core.js';
import { toast, toastError, confirmDialog, field } from '../ui.js';

const cfg = () => BOOT.config || {};
let box = null; let enrol = null; // enrol = {secret, uri} while setting up an authenticator

export const section = {
  id: 'account', label: 'Account', icon: 'badge',
  visible: () => !!(BOOT.config && BOOT.config.mode === 'server'),
  onMode() {},   // the same in both modes; what was typed stays
  render() {
    loadCss('/static/css/admin.css');
    box = h('div.col.gap16.acct', h('div.muted', 'Loading…'));
    refresh();
    return box;
  },
};

async function refresh() {
  const el = box;
  let me;
  try { me = await api('/api/me'); } catch (e) { toastError(e); return; }
  if (el !== box || !el.isConnected) return;
  el.textContent = '';
  put(el, profile(me), password(me), twoFactor(me), sessions(me));
}

const copyBtn = (text, what) => h('button.btn.small.tonal', { onclick: async () => toast((await copyText(text)) ? `${what} copied` : 'Could not copy') }, icon('content_copy'), 'Copy');
const pwInput = (label, auto = 'current-password') => h('input', { type: 'password', autocomplete: auto, 'aria-label': label });

function profile(me) {
  const role = { admin: 'Administrator', builder: 'Builder', user: 'User' }[me.role] || me.role;
  return h('div.card.outlined.col', h('div.title-s', 'Profile'),
    h('div.kv', h('span', 'Name'), h('b', me.name || '–'), h('span', 'Email'), h('b', me.email || '–'), h('span', 'Role'), h('b', role)),
    h('div.body-s.muted', 'An administrator can change your name and role.'));
}

function password(me) {
  if (!cfg().local_accounts || !me.has_password) return null;
  const cur = pwInput('Current password'); const nw = pwInput('New password', 'new-password'); const again = pwInput('Repeat new password', 'new-password');
  const min = cfg().password_min_length || 0;
  const btn = h('button.btn.filled', { onclick: async () => {
    if (nw.value !== again.value) { toastError(new Error('The two new passwords do not match.')); return; }
    btn.disabled = true;
    try {
      const r = await api('/api/me/password', 'PUT', { current_password: cur.value, new_password: nw.value });
      cur.value = nw.value = again.value = '';
      toast(r.revoked ? `Password changed; ${r.revoked} other session${r.revoked === 1 ? '' : 's'} signed out` : 'Password changed');
    } catch (e) { toastError(e); }
    btn.disabled = false;
  } }, 'Change password');
  return h('div.card.outlined.col.gap16.acct-password', h('div.title-s', 'Password'),
    field('Current password', cur), field('New password', nw, min ? `At least ${min} characters.` : null), field('Repeat new password', again),
    h('div.row', btn), h('div.body-s.muted', 'Changing your password signs you out on every other device.'));
}

function twoFactor(me) {
  if (!me.totp_available) return null;
  const card = h('div.card.outlined.col.gap16.acct-totp', h('div.title-s', 'Two-factor authentication'));
  if (me.totp_enabled) {
    const proof = me.has_password ? pwInput('Password') : h('input.input.acct-code', { type: 'text', inputmode: 'numeric', autocomplete: 'one-time-code', maxlength: 8, 'aria-label': 'Current code' });
    const btn = h('button.btn.tonal.danger', { onclick: async () => {
      if (!(await confirmDialog({ title: 'Remove the authenticator?', danger: true, confirm: 'Remove', message: 'Signing in will need only your password again.' }))) return;
      btn.disabled = true;
      try { await api('/api/me/totp', 'DELETE', me.has_password ? { password: proof.value } : { code: proof.value.trim() }); toast('Authenticator removed'); refresh(); } catch (e) { toastError(e); btn.disabled = false; }
    } }, icon('delete'), 'Remove authenticator');
    put(card, h('div.row.gap8', icon('verified_user'), h('span.body-m', 'An authenticator app is set up. Signing in asks for a code from it.')),
      field(me.has_password ? 'Password' : 'Current code', proof), h('div.row', btn));
    return card;
  }
  if (!enrol) {
    const btn = h('button.btn.filled', { onclick: async () => {
      btn.disabled = true;
      try { enrol = await api('/api/me/totp', 'POST', {}); refresh(); } catch (e) { toastError(e); btn.disabled = false; }
    } }, icon('verified_user'), 'Set up authenticator');
    put(card, h('div.body-m', 'Add a second step to signing in: a six-digit code from an authenticator app (for example 1Password, Google Authenticator or Authy).'), h('div.row', btn));
    return card;
  }
  const { secret, uri } = enrol;
  const code = h('input.input.acct-code', { type: 'text', inputmode: 'numeric', autocomplete: 'one-time-code', maxlength: 8, 'aria-label': 'Code from the app' });
  const proof = me.has_password ? pwInput('Password') : null;
  const btn = h('button.btn.filled', { onclick: async () => {
    btn.disabled = true;
    try {
      const body = { secret, code: code.value.trim() };
      if (proof) body.password = proof.value;
      await api('/api/me/totp', 'POST', body);
      enrol = null; toast('Authenticator set up'); refresh();
    } catch (e) { toastError(e); btn.disabled = false; }
  } }, 'Verify and turn on');
  put(card,
    h('div.body-m', 'In your authenticator app, add an account and enter this key (or paste the setup link if the app accepts one). Then type the code it shows.'),
    h('div.col.gap8', h('span.body-s.muted', 'Key'), h('div.row.gap8.wrap', h('code.acct-secret', secret.replace(/(.{4})/g, '$1 ').trim()), copyBtn(secret, 'Key'))),
    h('div.col.gap8', h('span.body-s.muted', 'Setup link'), h('div.admin-copy', h('input.input.mono', { type: 'text', readonly: true, value: uri, 'aria-label': 'Setup link', onfocus: (e) => e.target.select() }), copyBtn(uri, 'Link'))),
    field('Code from the app', code), proof ? field('Your password', proof) : null,
    h('div.row.gap8', btn, h('button.btn.text', { onclick: () => { enrol = null; refresh(); } }, 'Cancel')));
  return card;
}

function sessions() {
  return h('div.card.outlined.col.gap16', h('div.title-s', 'Sessions'),
    h('div.body-s.muted', 'Sign out on every other browser and device where you are signed in, or sign out here.'),
    h('div.row.gap8.wrap',
      h('button.btn.tonal', { onclick: async () => {
        try { const r = await api('/auth/logout-all', 'POST', { keep_current: true }); toast(`${r.revoked} other session${r.revoked === 1 ? '' : 's'} signed out`); } catch (e) { toastError(e); }
      } }, icon('logout'), 'Sign out other sessions'),
      h('button.btn.tonal.danger', { onclick: async () => { try { await fetch('/auth/logout', { method: 'POST' }); } finally { location.href = '/login'; } } }, icon('logout'), 'Sign out')));
}
