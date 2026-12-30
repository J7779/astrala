// App lock (local mode). The server enforces it: API calls answer 423 while locked, and /lock asks for the passphrase
// (applock.js). This module reports activity and leaves for the lock page when the server says so.

import { api, BOOT } from '../core.js';
import { toastError } from '../ui.js';

let lockState = { enabled: false };
let lastBeat = 0;

export async function initLock() {
  if (BOOT.config && BOOT.config.mode === 'server') return;
  try { lockState = await api('/api/appx/lock'); } catch { return; }
  if (!lockState.enabled) return;
  const beat = () => {
    if (Date.now() - lastBeat < 30000) return;
    lastBeat = Date.now();
    fetch('/api/appx/lock/activity', { method: 'POST' }).then((r) => r.json()).then((s) => { if (s.locked) location.assign('/lock'); }).catch(() => {});
  };
  for (const ev of ['pointerdown', 'keydown', 'wheel', 'touchstart']) addEventListener(ev, beat, { passive: true, capture: true });
  beat();
  setInterval(async () => { try { const s = await (await fetch('/api/appx/lock')).json(); if (s.locked) location.assign('/lock'); } catch {} }, 20000);
}
export async function lockNow() {
  try { await api('/api/appx/lock/lock', 'POST'); location.assign('/lock'); } catch (e) { toastError(e); }
}
export const lockInfo = () => lockState;
export async function refreshLock() { try { lockState = await api('/api/appx/lock'); } catch {} return lockState; }
