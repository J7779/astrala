// Settings → Licence (backend: astrala/features/license.py, format: astrala/license.py).
// Everything from a licence (customer name, note, features) is vendor-signed but still attacker-controllable text:
// it is only ever put into the page as text nodes, never as HTML.
// watch() shows a small banner for admins (trial days left, licence problems, updates not covered) once the lead
// adds the one-line hook in app.js.

import { h, icon, api, BOOT, put, loadCss } from '../core.js';
import { toast, toastError, confirmDialog } from '../ui.js';

const isServer = () => (BOOT.config || {}).mode === 'server';
const isAdmin = () => !isServer() || !!(BOOT.me && (BOOT.me.role === 'admin' || BOOT.me.is_admin));

let box = null;
let st = null;
let machine = null;
let busy = false;
let error = null;

const STATE_LABEL = {
  licensed: 'Licensed', trial: 'Trial', trial_expired: 'Trial ended', expired: 'Expired', invalid: 'Not valid', over_seats: 'Too many accounts',
};

export const section = {
  id: 'license', label: 'Licence', icon: 'verified_user',
  onMode() {},   // the same in both modes; what was typed stays
  render() {
    loadCss('/static/css/license.css');
    box = h('div.col.gap16.lic-sec', h('div.muted', 'Loading…'));
    load();
    return box;
  },
};

/** Optional, called once at startup: a small banner for admins when there is something to say. */
export async function watch() {
  if (!isAdmin()) return;
  loadCss('/static/css/license.css');
  let s;
  try { s = await api('/api/license'); } catch { return; }
  const banners = (s && s.banners) || [];
  if (!banners.length || document.getElementById('lic-global')) return;
  const b = banners[0];
  const bar = h('div.lic-global.' + b.kind, { id: 'lic-global', role: b.kind === 'error' ? 'alert' : 'status' },
    icon(b.kind === 'error' ? 'error' : b.kind === 'warn' ? 'warning' : 'info'), h('span.grow', b.text),
    h('button.btn.text', { onclick: () => import('../app.js').then((m) => m.openSettings && m.openSettings('license')) }, 'Licence'),
    h('button.icon-btn.small', { title: 'Dismiss', 'aria-label': 'Dismiss', onclick: () => bar.remove() }, icon('close')));
  document.body.append(bar);
}

const day = (ts) => (ts == null ? null : new Date(ts * 1000).toLocaleDateString(undefined, { year: 'numeric', month: 'long', day: 'numeric' }));

async function load() {
  try {
    st = await api('/api/license');
    if (st.admin && st.required) { try { machine = await api('/api/license/machine'); } catch { machine = null; } }
  } catch (e) { toastError(e); return; }
  draw();
}

async function install(text) {
  busy = true; error = null; draw();
  try {
    const r = await api('/api/license', 'POST', { text });
    st = r;
    toast(r.kind === 'revocations' ? 'Revocation list installed.' : 'Licence installed.');
  } catch (e) { error = e.message || String(e); }
  busy = false; draw();
}

async function remove() {
  const ok = await confirmDialog({
    title: 'Remove the licence?', danger: true, confirm: 'Remove',
    message: 'Astrala goes back to the trial, or stops doing work if the trial has ended. Keep a copy of the licence to install it again.',
  });
  if (!ok) return;
  busy = true; draw();
  try { st = await api('/api/license', 'DELETE'); toast('Licence removed.'); } catch (e) { toastError(e); }
  busy = false; draw();
}

function draw() {
  if (!box || !box.isConnected || !st) return;
  box.textContent = '';
  put(box, statusCard(), st.admin && st.required ? detailsCard() : null, st.admin && st.required ? installCard() : null,
    st.admin && st.required ? machineCard() : null);
}

function row(label, value) {
  if (value == null || value === '') return null;
  return h('div.lic-row', h('span.lic-k', label), h('span.lic-v', String(value)));
}

function statusCard() {
  const s = st;
  const chip = h('span.lic-chip.' + (s.blocked ? 'bad' : s.state === 'licensed' ? 'ok' : 'warn'), STATE_LABEL[s.state] || s.state);
  return h('section.card.outlined.col.gap8.lic-status', { 'aria-label': 'Licence status' },
    h('div.row.gap8.lic-head', icon('verified_user'), h('div.title-m.grow', 'Licence'), s.required ? chip : null),
    h('p.body-m.lic-msg', s.message),
    (s.banners || []).filter((b) => b.text !== s.message).map((b) =>
      h('div.lic-banner.' + b.kind, { role: b.kind === 'error' ? 'alert' : null }, icon(b.kind === 'error' ? 'error' : b.kind === 'warn' ? 'warning' : 'info'), h('span', b.text))),
    s.required && s.edition ? row('Edition', s.edition.charAt(0).toUpperCase() + s.edition.slice(1)) : null);
}

function detailsCard() {
  const L = st.license;
  if (!L && st.state === 'trial') return h('div.body-s.muted', `The trial ends on ${day(st.trial_ends)}.`);
  if (!L) return st.reason_message && st.reason_message !== st.message ? h('div.lic-banner.error', icon('error'), h('span', st.reason_message)) : null;
  const c = L.customer || {};
  const seats = st.server_mode ? `${st.seats_used} of ${L.seats} in use` : `${L.seats}`;
  return h('section.card.outlined.col.gap4.lic-details', { 'aria-label': 'Licence details' },
    row('Licensed to', c.name), row('Company', c.company), row('Email', c.email),
    row('Accounts (seats)', seats),
    row('Valid until', L.expires == null ? 'No end date' : day(L.expires)),
    row('Updates until', L.updates_until == null ? 'All versions' : `${day(L.updates_until)}${L.updates_covered ? '' : ' (this version is not covered)'}`),
    row('Tied to this Mac', L.machine_bound ? (L.machine_ok ? 'Yes' : 'No — tied to another Mac') : null),
    L.trial ? row('Kind', 'Trial licence') : null,
    L.features && L.features.length ? row('Features', L.features.join(', ')) : null,
    row('Note', L.note),
    row('Licence ID', L.id));
}

function installCard() {
  const ta = h('textarea.input.lic-paste', { rows: 3, placeholder: 'ASTRALA-LICENSE-1.…', 'aria-label': 'Licence text', spellcheck: 'false', autocomplete: 'off' });
  const file = h('input', { type: 'file', accept: '.lic,.txt,text/plain', hidden: true, 'aria-label': 'Licence file',
    onchange: async () => {
      const f = file.files && file.files[0];
      if (!f) return;
      if (f.size > 16384) { error = 'This file is too large to be an Astrala licence.'; draw(); return; }
      install(await f.text());
    } });
  return h('section.card.outlined.col.gap8.lic-install', { 'aria-label': 'Install a licence' },
    h('div.title-s', st.license ? 'Replace the licence' : 'Install a licence'),
    h('div.body-s.muted', 'Paste the licence you received, or choose the astrala.lic file. It is checked before it is saved; a licence that does not check out never replaces the one you have.'),
    ta,
    error ? h('div.lic-banner.error', { role: 'alert' }, icon('error'), h('span', error)) : null,
    h('div.row.gap8.lic-actions',
      h('button.btn.filled', { disabled: busy, onclick: () => { if (ta.value.trim()) install(ta.value); else { error = 'Paste a licence first.'; draw(); } } }, icon('key'), busy ? 'Checking…' : 'Install'),
      h('button.btn.tonal', { disabled: busy, onclick: () => file.click() }, icon('upload'), 'Choose file…'), file,
      st.installed ? h('button.btn.text.danger', { disabled: busy, onclick: remove }, icon('delete'), 'Remove licence') : null));
}

function machineCard() {
  if (!machine) return null;
  if (!machine.available) return h('div.body-s.muted', 'This Mac’s machine code could not be read.');
  const code = h('code.lic-code', machine.machine_code);
  return h('section.card.outlined.col.gap8.lic-machine', { 'aria-label': 'Machine code' },
    h('div.title-s', 'Machine code'),
    h('div.body-s.muted', 'Send this code to the vendor if you need a licence tied to this Mac. It is derived from the Mac’s hardware ID and does not reveal it.'),
    h('div.row.gap4.lic-coderow', code,
      h('button.icon-btn', { title: 'Copy the machine code', 'aria-label': 'Copy the machine code',
        onclick: async () => { try { await navigator.clipboard.writeText(machine.machine_code); toast('Machine code copied.'); } catch { toast('Could not copy; select the text instead.', { error: true }); } } }, icon('content_copy'))));
}
