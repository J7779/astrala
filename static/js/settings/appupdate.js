// Settings → Updates: one update check for Astrala itself (backend: astrala/features/appupdate.py).
// Astrala never downloads or installs an update by itself: "Download" opens the signed feed's .dmg address in the
// browser. Everything from the feed is shown as text (textContent), never as HTML.
// watch() puts a small dot on the Settings button when an update is waiting (admins / the local owner only).

import { h, icon, api, BOOT, put, loadCss, dateTime, bytes } from '../core.js';
import { toast, toastError, switchRow } from '../ui.js';

const isServer = () => (BOOT.config || {}).mode === 'server';
const isAdmin = () => !isServer() || !!(BOOT.me && (BOOT.me.role === 'admin' || BOOT.me.is_admin));

let box = null;
let st = null;
let busy = false;

export const section = {
  id: 'appupdate', label: 'Updates', icon: 'sync',
  visible: isAdmin,
  onMode() {},   // the same in both modes; what was typed stays
  render() {
    loadCss('/static/css/appupdate.css');
    box = h('div.col.gap16.au-sec', h('div.muted', 'Loading…'));
    load();
    return box;
  },
};

/** Called once at startup: shows the dot on the Settings button when an update is waiting. */
export async function watch() {
  if (!isAdmin()) return;
  loadCss('/static/css/appupdate.css');
  try { setDot(await api('/api/appupdate')); } catch { /* the dot is optional */ }
}

function setDot(s) {
  const btn = document.getElementById('rail-settings');
  if (!btn) return;
  let dot = btn.querySelector('.au-dot');
  const on = !!(s && s.prompt);
  if (on && !dot) {
    dot = h('span.au-dot', { 'aria-hidden': 'true' });
    btn.append(dot);
  } else if (!on && dot) dot.remove();
  btn.classList.toggle('au-has-update', on);
  btn.setAttribute('aria-label', on ? `Settings (Astrala ${s.latest.version} is available)` : 'Settings');
}

async function load() {
  try { st = await api('/api/appupdate'); } catch (e) { toastError(e); return; }
  setDot(st);
  draw();
}

async function act(path, body) {
  busy = true; draw();
  try { st = await api(path, 'POST', body || {}); setDot(st); } catch (e) { toastError(e); }
  busy = false; draw();
}

function draw() {
  if (!box || !box.isConnected || !st) return;
  box.textContent = '';
  put(box, currentCard(), st.configured ? offerCard() : null, st.configured ? autoCard() : null, howCard());
}

function currentCard() {
  const check = st.configured && st.can_check
    ? h('button.btn.tonal', { onclick: () => act('/api/appupdate/check'), disabled: busy }, icon('refresh'), busy ? 'Checking…' : 'Check for updates')
    : null;
  return h('div.card.outlined.col.gap8.au-current',
    h('div.row.gap12.au-head',
      h('div.grow', h('div.title-m', `Astrala ${st.current}`),
        h('div.body-s.muted', st.checked_at ? `Last checked ${dateTime(st.checked_at)}` : st.configured ? 'Not checked yet.' : '')),
      check),
    st.not_set_up ? h('div.au-banner.info', icon('info'), h('span', st.not_set_up)) : null,
    st.error ? h('div.au-banner.error', { role: 'alert' }, icon('error'), h('span', st.error)) : null,
    st.configured && st.latest && !st.update_available && !st.error ? h('div.au-banner.ok', icon('check_circle'), h('span', 'Astrala is up to date.')) : null);
}

function offerCard() {
  if (!st.update_available || !st.latest) return null;
  const L = st.latest;
  const dl = st.download;
  const notes = h('div.au-notes');
  notes.textContent = L.notes || 'No release notes.';     // text only: nothing from the feed becomes HTML
  const sha = dl ? h('code.au-sha', dl.sha256) : null;
  const copy = dl ? h('button.icon-btn', { title: 'Copy the SHA-256', 'aria-label': 'Copy the SHA-256',
    onclick: async () => { try { await navigator.clipboard.writeText(dl.sha256); toast('SHA-256 copied.'); } catch { toast('Could not copy; select the text instead.', { error: true }); } } }, icon('content_copy')) : null;
  return h('section.card.outlined.col.gap12.au-offer', { 'aria-label': 'Available update' },
    h('div.row.gap8.au-title', icon('download'), h('div.title-m', `Astrala ${L.version} is available`),
      L.critical ? h('span.au-chip.crit', 'Important update') : null),
    h('div.body-s.muted', `Released ${L.released}${L.minimum_os ? ` · needs macOS ${L.minimum_os} or later` : ''}`),
    notes,
    st.blocked ? h('div.au-banner.info', icon('info'), h('span', st.blocked)) : null,
    dl ? h('div.col.gap8',
      h('div.row.gap8.au-actions',
        h('a.btn.filled', { href: dl.url, target: '_blank', rel: 'noopener noreferrer' }, icon('download'), `Download (${bytes(dl.size)})`),
        h('button.btn.text', { onclick: () => act('/api/appupdate/remind'), disabled: busy }, 'Remind me later'),
        L.critical ? null : h('button.btn.text', { onclick: () => act('/api/appupdate/skip', { version: L.version }), disabled: busy }, 'Skip this version')),
      h('div.body-s', 'Astrala does not download or install updates by itself: your browser downloads the file. ',
        'Quit Astrala, open the downloaded file and drag Astrala to Applications (replace the old copy). Your conversations and settings are kept.'),
      h('div.au-shabox', h('span.body-s.muted', 'Expected SHA-256 of the file'), h('div.row.gap4', sha, copy)),
      h('div.body-s.muted', 'To check it: shasum -a 256 ~/Downloads/<file>.dmg')) : null,
    st.skipped ? h('div.body-s.muted', 'You skipped this version. A newer one will be offered again.') : null,
    st.postponed_until ? h('div.body-s.muted', `Reminder postponed until ${dateTime(st.postponed_until)}.`) : null,
    L.critical ? h('div.body-s.muted', 'Important updates cannot be skipped; you can postpone them.') : null);
}

function autoCard() {
  const host = st.feed_host || 'the update address';
  return h('div.card.outlined.col',
    switchRow('Check for updates automatically',
      `At most once a day Astrala asks ${host} for the latest version. The request carries only the app version and platform `
      + `(User-Agent “Astrala/${st.current} (${st.platform})”): no account, no identifier, no usage data. Like any web request, the server sees your IP address.`,
      st.auto, (v) => act('/api/appupdate/settings', { auto: v }), { label: 'Check for updates automatically' }));
}

function howCard() {
  return h('div.body-s.muted.au-how',
    'Update information is signed by Astrala’s publisher; anything without a valid signature is ignored. ',
    'The open-source components Astrala uses ship with the app and are updated together with it (Settings → About & open source).');
}
