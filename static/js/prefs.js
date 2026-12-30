// Per-account preferences (GET/PUT /api/appx/prefs): appearance, navigation order and pins, onboarding state and
// Advanced mode. A copy is cached in localStorage ('astrala.appx') for appx-boot.js, which applies it before first
// paint. This module is state only (no page or shell imports), so any module can use it without an import cycle.

import { toastError } from './ui.js';

export const P = { preset: 'default', accent_hex: '', density: 'comfortable', font_scale: 1, motion: 'system', splash: 'classic', lang: '',
  nav_order: [], nav_pinned: [], tour_done: false, whatsnew_seen: '', advanced: false, palette: null };
try { Object.assign(P, JSON.parse(localStorage.getItem('astrala.appx') || '{}')); } catch {}

let timer = 0; let pending = null;
export function cachePrefs() { try { localStorage.setItem('astrala.appx', JSON.stringify(P)); } catch {} }

/** Change preferences: applied at once, saved to the account shortly after. */
export function savePrefs(patch) {
  Object.assign(P, patch);
  cachePrefs();
  const server = { ...patch }; delete server.palette;   // derived by the server, never stored there
  if (!Object.keys(server).length) return;
  pending = Object.assign(pending || {}, server);
  clearTimeout(timer);
  timer = setTimeout(flushPrefs, 300);
}
/** Send a waiting change now. A change made just before leaving or reloading is still saved (see the listeners below). */
export function flushPrefs() {
  clearTimeout(timer);
  const body = pending; pending = null;
  if (body) send(body);
}
// keepalive: a save that is under way when the page reloads or closes still reaches the server
function send(body) {
  return fetch('/api/appx/prefs', { method: 'PUT', keepalive: true, headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) })
    .then(async (r) => { if (!r.ok && r.status !== 423) toastError(new Error((await r.json().catch(() => ({}))).detail || `HTTP ${r.status}`)); })
    .catch(() => {});
}
addEventListener('pagehide', flushPrefs);
document.addEventListener('visibilitychange', () => { if (document.visibilityState === 'hidden') flushPrefs(); });
