// Installing Astrala as an app, and its service worker (static/sw.js). Emits 'installable' when that changes.

import { emit } from '../core.js';

let installEvt = null;
addEventListener('beforeinstallprompt', (e) => { e.preventDefault(); installEvt = e; emit('installable'); });
addEventListener('appinstalled', () => { installEvt = null; emit('installable'); });

export const canInstall = () => !!installEvt;
export async function promptInstall() {
  if (!installEvt) return false;
  const e = installEvt; installEvt = null;
  e.prompt();
  const r = await e.userChoice.catch(() => null);
  emit('installable');
  return r && r.outcome === 'accepted';
}
export function registerServiceWorker() {
  // Secure contexts only: https, or plain http on this machine (127.0.0.1 / localhost / [::1]).
  if (!('serviceWorker' in navigator) || !window.isSecureContext || /[?&]nosw/.test(location.search)) return;
  navigator.serviceWorker.register('/sw.js', { scope: '/' }).catch((e) => console.warn('service worker:', e.message));
}
