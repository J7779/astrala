// Entry point: wires the app shell (static/js/shell/*) together and starts it. Pages import what they need from here.
//
//   shell/router.js     addresses → lazily loaded pages        shell/status.js     server and model status
//   shell/nav.js        rail, order, pins, counts              shell/nav-sheet.js  the More sheet
//   shell/theme.js      theme, accent, appearance              shell/shortcuts.js  keyboard shortcuts
//   shell/overlays.js   Settings, palette, tour on demand      shell/commands.js   palette entries
//   shell/pwa.js        install + service worker               shell/lock.js       app lock
//
// Preferences are in prefs.js, Simple and Advanced mode in mode.js. init() runs as soon as this module is evaluated, so
// a page module can import from here, but the shell modules must not (they would see it half evaluated).

import { $, S, api, emit, refreshAgents, refreshModels } from './core.js';
import { toast } from './ui.js';
import { setLanguage } from './i18n.js';
import { P, cachePrefs } from './prefs.js';
import { applyMode } from './mode.js';
import { applyAppearance, applyTheme, setAccentHex, toggleTheme } from './shell/theme.js';
import { go, newTask, route } from './shell/router.js';
import { pollStatus } from './shell/status.js';
import { openPalette, openSettings, startTour } from './shell/overlays.js';
import { applyRoleToNav, detectPages, layoutNav, pollBadges } from './shell/nav.js';
import { toggleMoreSheet } from './shell/nav-sheet.js';
import { registerServiceWorker } from './shell/pwa.js';
import { initLock } from './shell/lock.js';
import './shell/shortcuts.js';

export { P, savePrefs, flushPrefs } from './prefs.js';
export { ACCENTS, applyTheme, toggleTheme, applyAppearance, setAccentHex } from './shell/theme.js';
export { codeOk, pageHref, homePath, go, newTask, pageModule, chatWith } from './shell/router.js';
export { pollStatus, watchModel, loadModel, unloadModel } from './shell/status.js';
export { openSettings, openPalette, openShortcuts, startTour } from './shell/overlays.js';
export { NAV, navEligible, navOrder, layoutNav, setBadge } from './shell/nav.js';
export { openMoreSheet, closeMoreSheet } from './shell/nav-sheet.js';
export { canInstall, promptInstall } from './shell/pwa.js';
export { lockNow, lockInfo, refreshLock } from './shell/lock.js';

$('#rail-new').addEventListener('click', () => newTask());
$('#rail-settings').addEventListener('click', () => openSettings());
$('#rail-theme').addEventListener('click', toggleTheme);
$('#rail-palette').addEventListener('click', openPalette);

/** The account's preferences: they replace the cached copy, then language, appearance and navigation follow them. */
async function initShell() {
  applyRoleToNav();
  $('#rail-more').addEventListener('click', toggleMoreSheet);
  let lang = P.lang;
  try {
    const prefs = await api('/api/appx/prefs');
    const wasAdvanced = P.advanced;
    const palette = prefs.accent_hex && prefs.accent_hex === P.accent_hex ? P.palette : null;
    Object.assign(P, prefs, { palette });
    lang = P.lang;
    if (P.accent_hex && !palette) await setAccentHex(P.accent_hex).catch(() => {});
    cachePrefs();
    if (P.advanced !== wasAdvanced) { applyMode(); emit('mode', P.advanced); }
  } catch { /* offline or locked: keep the cached copy */ }
  await setLanguage(lang).catch(() => {});
  applyAppearance();
  layoutNav();
  detectPages();
  pollBadges();
  registerServiceWorker();
  initLock();
}

/** What waits until the first page is there: the tour or what's new, and the update and licence notices. */
function afterRoute() {
  if (/[?&]tour\b/.test(location.search)) { startTour(true); return; }
  // First run: the tour, then (on later visits) what's new. Never under automation, never twice.
  if (navigator.webdriver) return;
  import('./settings/appupdate.js').then((m) => m.watch && m.watch()).catch(() => {});   // a dot on Settings when an update waits
  import('./settings/license.js').then((m) => m.watch && m.watch()).catch(() => {});     // licence notices for the administrator
  if (!P.tour_done) setTimeout(() => startTour(false), 1600);
  else import('./tour.js').then((m) => m.maybeWhatsNew()).catch(() => {});
}

(async function init() {
  applyTheme();
  pollStatus();
  const ready = initShell();
  try {
    const [settings] = await Promise.all([api('/api/settings'), refreshModels().catch(() => {}), refreshAgents().catch(() => {}),
      api('/api/tools').then((r) => { S.tools = r.tools; }).catch(() => {}),
      api('/api/subagents').then((r) => { S.subagents = r.subagents; }).catch(() => {})]);
    S.settings = settings;
    const localTheme = localStorage.getItem('astrala.theme');
    if (!localTheme && settings.theme) { await ready; applyTheme(settings.theme, P.accent_hex ? null : settings.accent); }   // a custom accent (appx) wins
    emit('settings');
  } catch (e) {
    toast(e.status === 401 ? 'This server needs its access link (with ?token=…). Open the link printed when Astrala started.' : `Could not reach the server: ${e.message}`, { error: true, duration: 15000 });
  }
  await ready;
  await route();
  afterRoute();
  import('./pages/runs.js').then((m) => m.watch && m.watch()).catch(() => {});   // toast when a background run finishes
  const mig = S.status.migration;
  if (mig && (mig.added || []).length && !sessionStorage.getItem('astrala.mig')) {
    sessionStorage.setItem('astrala.mig', '1');
    toast(`Imported ${mig.added.length} model preset(s) from the Llama app.`, { action: { label: 'Models', run: () => go('/models') } });
  }
})();
