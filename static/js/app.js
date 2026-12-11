// Entry point: shell, router with lazily loaded pages, status polling, theme, shortcuts.

import { $, $$, S, api, emit, on, patchSettings, refreshAgents, refreshModels, isMac, BOOT, h, put, icon } from './core.js';
import { toast, toastError, topDialog, closeMenu } from './ui.js';
import { t, setLanguage, applyI18n, onLanguage } from './i18n.js';

const PAGES = { chat: './pages/chat.js', agents: './pages/agents.js', models: './pages/models.js', analytics: './pages/analytics.js', sessions: './pages/sessions.js',
  compare: './pages/compare.js', api: './pages/api.js', admin: './pages/admin.js',
  create: './pages/create.js', projects: './pages/projects.js', workbench: './pages/workbench.js', runs: './pages/runs.js' };
const loaded = {};
let current = null;

// The startup animation is CSS (app.css, “splash”); boot.js handles skipping and removes it.

// ------------------------------------------------------------------ theme
export const ACCENTS = ['aurora', 'nebula', 'ember'];
export function applyTheme(theme, accent) {
  const root = document.documentElement;
  if (theme) {
    try { localStorage.setItem('astrala.theme', theme); } catch {}
    const dark = theme === 'dark' || (theme === 'auto' && matchMedia('(prefers-color-scheme: dark)').matches);
    root.dataset.theme = dark ? 'dark' : 'light';
  }
  if (accent) {
    if (!ACCENTS.includes(accent)) accent = 'aurora'; // includes “orbit”, the default accent's pre-3.0 name
    try { localStorage.setItem('astrala.accent', accent); } catch {}
    root.dataset.accent = accent;
    if (P.accent_hex) savePrefs({ accent_hex: '' });   // choosing a built-in accent replaces a custom one
  }
  // a preset can fix the mode (Midnight is always dark, Solar always light)
  if (P.preset === 'midnight') root.dataset.theme = 'dark';
  if (P.preset === 'solar') root.dataset.theme = 'light';
  paintAccent();
  const dark = root.dataset.theme === 'dark';
  const btn = $('#rail-theme .ms');
  if (btn) btn.textContent = dark ? 'light_mode' : 'dark_mode';
  const meta = $('meta[name=theme-color]');
  if (meta) meta.content = dark ? '#131318' : '#fcf8ff';
  emit('theme');
}
export function toggleTheme() {
  const next = document.documentElement.dataset.theme === 'dark' ? 'light' : 'dark';
  applyTheme(next);
  patchSettings({ theme: next });
}
matchMedia('(prefers-color-scheme: dark)').addEventListener('change', () => {
  if ((localStorage.getItem('astrala.theme') || 'auto') === 'auto') applyTheme('auto');
});

// ------------------------------------------------------------------ router
// The Code page (the built-in coding agent) is #/code and keeps the internal name `chat` (PAGES.chat, #page-chat,
// data-page="chat"). #/chat… redirects to #/code…. Code works on the host's folders: in server mode only admins see it;
// everyone else starts on Agents, where conversations with an agent live (#/agents/<id>/chat).
export const codeOk = () => !(BOOT.config && BOOT.config.mode === 'server') || !!(BOOT.me && BOOT.me.is_admin);
/** The URL segment of a page (`chat` is shown as `code`). */
export const pageHref = (page) => (page === 'chat' ? 'code' : page);
export const homePath = () => (codeOk() ? '/code' : '/agents');
export function go(path) {
  if (/^\/chat(\/|$)/.test(path)) path = '/code' + path.slice(5);
  if (location.hash === '#' + path) route(); else location.hash = path;
}
/** Start a new task on the Code page, or (without access to Code) open Agents. */
export function newTask() {
  if (!codeOk()) { go('/agents'); return; }
  go('/code'); emit('new-chat');
}
async function route() {
  let parts = location.hash.replace(/^#\/?/, '').split('/');
  if (parts[0] === 'settings') {                              // #/settings/<section>: a link into Settings (the Mac app uses it)
    const section = /^[a-z0-9_-]{1,40}$/.test(parts[1] || '') ? parts[1] : undefined;
    history.replaceState(null, '', '#' + homePath());
    parts = [homePath().slice(1)];
    openSettings({ network: 'lanserve', updates: 'appupdate', about: 'engines' }[section] || section);
  }
  if (parts[0] === 'chat') { parts[0] = 'code'; history.replaceState(null, '', '#/' + parts.join('/')); }
  if (parts[0] === 'code' && parts[1] && !codeOk()) {      // a link to a stored conversation: open it in its agent's entry
    try {
      const c = await api(`/api/chats/${encodeURIComponent(decodeURIComponent(parts[1]))}`);
      if (c.agent_id && c.agent_id !== 'default') parts = ['agents', encodeURIComponent(c.agent_id), 'chat', parts[1]];
    } catch {}
    if (parts[0] === 'agents') history.replaceState(null, '', '#/' + parts.join('/'));
  }
  if (!parts[0] || (parts[0] === 'code' && !codeOk()) || (!PAGES[parts[0]] && parts[0] !== 'code')) {
    parts = [homePath().slice(1)];
    if (location.hash !== '#/' + parts[0]) history.replaceState(null, '', '#/' + parts[0]);
  }
  const page = parts[0] === 'code' ? 'chat' : parts[0];
  const params = parts.slice(1).map(decodeURIComponent);
  closeMenu();
  $$('.rail-item[data-page]').forEach((a) => { a.classList.toggle('on', a.dataset.page === page); if (a.dataset.page === page) a.setAttribute('aria-current', 'page'); else a.removeAttribute('aria-current'); });
  $$('#pages > .page').forEach((p) => { p.hidden = p.dataset.page !== page; });
  S.page = page;
  markMore();
  document.title = `${t('nav.' + page, null, page === 'chat' ? 'Code' : page[0].toUpperCase() + page.slice(1))} · Astrala`;
  const root = $(`#page-${page}`);
  try {
    await ensurePage(page);
    if (current && current !== page && loaded[current] && loaded[current].hide) loaded[current].hide();
    current = page;
    if (loaded[page].show) await loaded[page].show(params);
  } catch (e) {
    console.error(e);
    toastError(e);
  }
}
window.addEventListener('hashchange', route);
const mounting = {};
/** Load and mount a page module once, however many callers ask for it at the same time. */
function ensurePage(name) {
  if (!mounting[name]) {
    const root = $(`#page-${name}`);
    root.classList.add('page-loading');
    mounting[name] = (async () => {
      const mod = await import(PAGES[name]);
      await mod.mount(root);
      loaded[name] = mod;
      root.classList.remove('page-loading');
      return mod;
    })().catch((e) => { delete mounting[name]; root.classList.remove('page-loading'); throw e; });
  }
  return mounting[name];
}
export const pageModule = ensurePage;
/** Talk to an agent: a custom agent's conversation lives in its entry (#/agents/<id>/chat); 'default' is the Code page. */
export async function chatWith(agentId) {
  if (agentId && agentId !== 'default') { go(`/agents/${encodeURIComponent(agentId)}/chat`); return; }
  newTask();
}

// ------------------------------------------------------------------ status polling
// S.status describes one model: the open chat's (S.statusModel, set by the chat page through watchModel).
let statusTimer = 0; let statusSeq = 0;
export async function pollStatus() {
  clearTimeout(statusTimer);
  const my = ++statusSeq; const want = S.statusModel;
  let st;
  try { st = await api('/api/status' + (want ? `?model=${encodeURIComponent(want)}` : '')); } catch { st = { state: 'error', model: null, error: 'Server unreachable', offline: true }; }
  if (my !== statusSeq) return;      // a newer poll (perhaps for another chat's model) is already on its way
  const prev = S.status;
  S.status = st;
  if (!st.offline) S.loaded = st.loaded || [];
  emit('status', prev);
  const badge = $('#dl-badge');
  if (badge) badge.hidden = !st.downloads_active;
  const mem = (x) => (x.loaded || []).map((l) => `${l.model}:${l.state}`).join(',');
  if (prev && !st.offline && ((prev.model === st.model && prev.state !== st.state) || mem(prev) !== mem(st))) refreshModels().catch(() => {});
  const busy = st.state === 'loading' || st.state === 'downloading' || st.generating || st.downloads_active || st.queue
    || (st.loaded || []).some((l) => l.state !== 'ready' || l.generating || l.unload_in != null);
  statusTimer = setTimeout(pollStatus, busy ? 1000 : 4000);
}
/** Make status polling follow this model (the open chat's). */
export function watchModel(id) {
  if ((id || null) === S.statusModel) return;
  S.statusModel = id || null;
  pollStatus();
}

/** Start loading a model. `opts.polite` (a chat was merely opened): the server skips it when another model is in use. */
export async function loadModel(id, opts = {}) {
  try {
    await api('/api/models/load', 'POST', { model: id, ...opts });
    if (!opts.polite && id === S.status.model && S.status.state !== 'ready') { S.status = { ...S.status, state: 'loading', error: null }; emit('status'); }
    pollStatus();
    return true;
  } catch (e) { if (!opts.quiet) toastError(e); return false; }
}
/** Unload one model, or everything when no id is given. */
export async function unloadModel(id) {
  try { await api('/api/models/unload', 'POST', typeof id === 'string' && id ? { model: id } : {}); pollStatus(); refreshModels().catch(() => {}); } catch (e) { toastError(e); }
}

// ------------------------------------------------------------------ overlays opened from anywhere
export async function openSettings(section) { (await import('./settings.js')).openSettings(section); }
let paletteHooked = false;
export async function openPalette() {
  const m = await import('./palette.js');
  // palette.js grows sources through addPaletteSource (when present): every page, the More sheet, themes, tour…
  if (!paletteHooked && typeof m.addPaletteSource === 'function') { m.addPaletteSource(paletteItems); paletteHooked = true; }
  m.openPalette();
}
export async function openShortcuts() { (await import('./tour.js')).openShortcutSheet(); }

// ------------------------------------------------------------------ keyboard shortcuts
window.addEventListener('keydown', (e) => {
  const mod = isMac ? e.metaKey : e.ctrlKey;
  const typing = /^(INPUT|TEXTAREA|SELECT)$/.test(e.target.tagName) || e.target.isContentEditable;
  if (mod && e.key.toLowerCase() === 'k') { e.preventDefault(); openPalette(); return; }
  if (mod && e.key === ',') { e.preventDefault(); openSettings(); return; }
  if (mod && e.key === '/') { e.preventDefault(); openShortcuts(); return; }
  if (mod && e.shiftKey && e.key.toLowerCase() === 'o') { e.preventDefault(); newTask(); return; }
  if (mod && e.shiftKey && e.key.toLowerCase() === 'l') { e.preventDefault(); toggleTheme(); return; }
  if (mod && !e.shiftKey && /^[1-5]$/.test(e.key) && !typing) { e.preventDefault(); const p = navOrder()[+e.key - 1]; if (p) go('/' + pageHref(p)); return; }
  if (e.key === 'Escape') {
    if ($('.menu')) { closeMenu(); return; }
    const d = topDialog();
    if (d) { if (d.dismissable) d.close(); return; }
    emit('escape');
    return;
  }
  if (e.key === '/' && !typing && !mod && S.page === 'chat') { e.preventDefault(); emit('focus-composer'); }
  if (!typing && !mod && !e.altKey && !e.ctrlKey && !e.metaKey) {
    const k = e.key.toLowerCase();
    if (gPending && Date.now() - gPending < 1500) {
      gPending = 0;
      const page = Object.keys(NAV).find((p) => NAV[p].key === k);
      if (page && navEligible(page)) { e.preventDefault(); go('/' + pageHref(page)); }
      return;
    }
    if (k === 'g' && !e.shiftKey && !topDialog() && !$('.nav-sheet')) gPending = Date.now();
  }
});
let gPending = 0;

// ------------------------------------------------------------------ boot
$('#rail-new').addEventListener('click', () => newTask());
$('#rail-settings').addEventListener('click', () => openSettings());
$('#rail-theme').addEventListener('click', toggleTheme);
$('#rail-palette').addEventListener('click', openPalette);
on('status', () => {
  const st = S.status;
  document.body.classList.toggle('offline', !!st.offline);
});




// ------------------------------------------------------------------ app shell extras (appx)
// Per-account preferences (GET/PUT /api/appx/prefs): appearance, navigation order and pins, onboarding state.
// A copy is cached in localStorage ('astrala.appx') for appx-boot.js, which applies it before first paint.
export const P = { preset: 'default', accent_hex: '', density: 'comfortable', font_scale: 1, motion: 'system', splash: 'classic', lang: '',
  nav_order: [], nav_pinned: [], tour_done: false, whatsnew_seen: '', palette: null };
try { Object.assign(P, JSON.parse(localStorage.getItem('astrala.appx') || '{}')); } catch {}
let prefsTimer = 0; let prefsPatch = null;
function cachePrefs() { try { localStorage.setItem('astrala.appx', JSON.stringify(P)); } catch {} }
/** Change preferences: applied at once, saved to the account shortly after. */
export function savePrefs(patch) {
  Object.assign(P, patch);
  cachePrefs();
  const server = { ...patch }; delete server.palette;
  if (!Object.keys(server).length) return;
  prefsPatch = Object.assign(prefsPatch || {}, server);
  clearTimeout(prefsTimer);
  prefsTimer = setTimeout(async () => {
    const body = prefsPatch; prefsPatch = null;
    if (body) sendPrefs(body);
  }, 300);
}
// keepalive: a save that is under way when the page reloads or closes still reaches the server
function sendPrefs(body) {
  return fetch('/api/appx/prefs', { method: 'PUT', keepalive: true, headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) })
    .then(async (r) => { if (!r.ok && r.status !== 423) toastError(new Error((await r.json().catch(() => ({}))).detail || `HTTP ${r.status}`)); })
    .catch(() => {});
}
// A change made just before leaving or reloading is still saved.
export function flushPrefs() {
  if (!prefsPatch) return;
  const body = prefsPatch; prefsPatch = null; clearTimeout(prefsTimer);
  sendPrefs(body);
}
addEventListener('pagehide', flushPrefs);
document.addEventListener('visibilitychange', () => { if (document.visibilityState === 'hidden') flushPrefs(); });

// ---- appearance
const ACCENT_VARS = ['--primary', '--on-primary', '--primary-container', '--on-primary-container', '--secondary', '--on-secondary',
  '--secondary-container', '--on-secondary-container', '--inverse-primary', '--chart-1'];
function paintAccent() {
  const root = document.documentElement;
  for (const v of ACCENT_VARS) root.style.removeProperty(v);
  const pal = P.accent_hex && P.palette && P.palette[root.dataset.theme === 'dark' ? 'dark' : 'light'];
  if (pal) { root.dataset.accent = 'custom'; for (const v of ACCENT_VARS) if (pal[v]) root.style.setProperty(v, pal[v]); }
  else if (root.dataset.accent === 'custom') root.dataset.accent = localStorage.getItem('astrala.accent') || 'aurora';
}
/** Apply appearance preferences to <html> (presets and accents are pure token overrides: static/css/appx.css). */
export function applyAppearance() {
  const root = document.documentElement;
  if (P.preset && P.preset !== 'default') root.dataset.preset = P.preset; else delete root.dataset.preset;
  if (P.density === 'compact') root.dataset.density = 'compact'; else delete root.dataset.density;
  if (P.font_scale && +P.font_scale !== 1) root.style.setProperty('--font-scale', String(P.font_scale)); else root.style.removeProperty('--font-scale');
  if (P.motion === 'reduce') root.dataset.motion = 'reduce'; else delete root.dataset.motion;
  if (P.splash && P.splash !== 'classic') root.dataset.splash = P.splash; else delete root.dataset.splash;
  applyTheme(localStorage.getItem('astrala.theme') || 'auto');
  requestAnimationFrame(layoutNav);
}
/** Set a custom accent colour ('' to go back to the preset's): the server builds a contrast-checked palette. */
export async function setAccentHex(hex) {
  if (!hex) { savePrefs({ accent_hex: '', palette: null }); applyTheme(); return; }
  const r = await api('/api/appx/palette?hex=' + encodeURIComponent(hex));
  savePrefs({ accent_hex: hex, palette: r.palette });
  applyTheme();
  return r;
}

// ---- navigation: rail + More sheet (bottom bar at phone width)
export const NAV = {
  chat: { icon: 'code', key: 'c' }, agents: { icon: 'smart_toy', key: 'a' }, models: { icon: 'deployed_code', key: 'm' },
  projects: { icon: 'folder', key: 'p' }, create: { icon: 'auto_awesome', key: 'e' }, runs: { icon: 'schedule', key: 'r' },
  analytics: { icon: 'monitoring', key: 'y' }, sessions: { icon: 'history', key: 's' }, compare: { icon: 'splitscreen', key: 'o' },
  workbench: { icon: 'terminal', key: 'w' }, api: { icon: 'key', key: 'i' }, admin: { icon: 'verified_user', key: 'd' },
};
const DEFAULT_ORDER = Object.keys(NAV);
const railItem = (page) => $(`.rail-items .rail-item[data-page="${page}"]`);
/** Pages this account can open now (role and optional modules decide; the rail's hidden attribute records it). */
export const navEligible = (page) => { const a = railItem(page); return !!a && !a.hidden; };
export function navOrder() {
  const order = [...P.nav_order.filter((p) => NAV[p]), ...DEFAULT_ORDER.filter((p) => !P.nav_order.includes(p))];
  const pinned = P.nav_pinned.filter((p) => NAV[p]);
  return [...order.filter((p) => pinned.includes(p)), ...order.filter((p) => !pinned.includes(p))].filter(navEligible);
}
const phone = matchMedia('(max-width: 700px)');
let overflow = [];
export function layoutNav() {
  const box = $('.rail-items'); const more = $('#rail-more');
  if (!box || !more) return;
  const order = navOrder();
  for (const p of order) box.insertBefore(railItem(p), more);
  let cap;
  if (phone.matches) {
    const settingsW = 64;
    cap = Math.max(3, Math.floor((Math.min(innerWidth, document.documentElement.clientWidth) - settingsW) / 64));
  } else {
    const slot = P.density === 'compact' ? 58 : 66;
    cap = Math.max(3, Math.floor((box.clientHeight + 10) / slot));
  }
  const shown = order.length > cap ? order.slice(0, cap - 1) : order;
  overflow = order.filter((p) => !shown.includes(p));
  for (const p of DEFAULT_ORDER) {
    const a = railItem(p);
    if (!a) continue;
    a.classList.toggle('ovf', overflow.includes(p));
    a.title = `${t('nav.' + p, null, p)} (g ${NAV[p].key})`;
  }
  more.hidden = !overflow.length;
  markMore();
  paintBadges();
}
function markMore() {
  const more = $('#rail-more');
  if (more) more.classList.toggle('on', overflow.includes(S.page));
}
addEventListener('resize', () => { cancelAnimationFrame(layoutNav.raf); layoutNav.raf = requestAnimationFrame(layoutNav); });

// badges: features may report counts (GET /api/appx/badges); pages can also emit('nav-badge', {page, count})
const BADGES = {};
export function setBadge(page, count) { BADGES[page] = Math.max(0, count | 0); paintBadges(); }
on('nav-badge', (d) => d && setBadge(d.page, d.count));
function paintBadges() {
  for (const p of Object.keys(NAV)) {
    const a = railItem(p); if (!a) continue;
    let b = a.querySelector('.nav-count');
    const n = BADGES[p] || 0;
    if (!n) { if (b) b.remove(); continue; }
    if (!b) { b = document.createElement('span'); b.className = 'badge nav-count'; a.querySelector('.ind').append(b); }
    b.textContent = n > 99 ? '99+' : String(n);
  }
  const sum = overflow.reduce((acc, p) => acc + (BADGES[p] || 0), 0);
  const mb = $('#more-badge');
  if (mb) { mb.hidden = !sum; mb.textContent = sum > 99 ? '99+' : String(sum); }
}
async function pollBadges() {
  try { const r = await api('/api/appx/badges'); for (const p of Object.keys(NAV)) BADGES[p] = r.badges[p] || 0; paintBadges(); } catch {}
  setTimeout(pollBadges, 60000);
}

/** Optional pages (Create, Workbench, Runs) appear only when their module exists for this account and loads. */
async function detectPages() {
  let pages = {};
  try { pages = (await api('/api/appx/nav')).pages; } catch { return; }
  await Promise.all(Object.entries(pages).map(async ([name, exists]) => {
    const a = railItem(name);
    if (!a || !exists || !PAGES[name]) return;
    try {
      const mod = await import(PAGES[name]);
      if (typeof mod.mount === 'function') a.hidden = false;
    } catch { /* being written or broken: stays hidden */ }
  }));
  layoutNav();
}

// The More sheet: overflow destinations, plus customizing (pin, reorder) and installing the app.
export async function openMoreSheet(customize = false) {
  closeMoreSheet();
  const more = $('#rail-more');
  const scrim = h('div.nav-scrim', { onmousedown: (e) => { if (e.target === scrim) closeMoreSheet(); } });
  const sheet = h('div.nav-sheet', { role: 'dialog', 'aria-modal': 'true', 'aria-label': t('nav.sheet_title') });
  put(scrim, sheet);
  const draw = () => {
    sheet.textContent = '';
    const head = h('div.nav-sheet-head', h('div.title-m.grow', t(customize ? 'nav.customize' : 'nav.sheet_title')),
      h('button.btn.small.text', { type: 'button', onclick: () => { customize = !customize; draw(); } }, icon(customize ? 'check' : 'tune'), t(customize ? 'nav.done' : 'nav.customize')),
      h('button.icon-btn.small', { type: 'button', 'aria-label': t('common.close'), onclick: closeMoreSheet }, icon('close')));
    put(sheet, head);
    if (!customize) {
      const grid = h('div.nav-grid');
      const list = overflow.length ? overflow : navOrder();
      for (const p of list) {
        put(grid, h('a.nav-tile' + (S.page === p ? '.on' : ''), { href: '#/' + pageHref(p), onclick: () => closeMoreSheet() },
          h('span.ind', icon(NAV[p].icon), BADGES[p] ? h('span.badge', String(BADGES[p])) : null),
          h('span.lbl', t('nav.' + p)), h('span.kbd', 'g ' + NAV[p].key)));
      }
      put(sheet, grid);
      if (installEvt) put(sheet, h('div.nav-install', icon('download'), h('div.grow', h('div.title-s', t('pwa.install')), h('div.body-s.muted', t('pwa.install_hint'))),
        h('button.btn.small.tonal', { type: 'button', onclick: () => { closeMoreSheet(); promptInstall(); } }, t('pwa.install_button'))));
    } else {
      put(sheet, h('p.body-s.muted.nav-hint', t('nav.customize_hint')));
      const order = navOrder();
      const ul = h('ul.nav-order');
      order.forEach((p, i) => {
        const pinned = P.nav_pinned.includes(p);
        const move = (d) => {
          const o = navOrder(); const j = i + d; if (j < 0 || j >= o.length) return;
          const q = o[j]; let pins = [...P.nav_pinned];
          const pp = pins.includes(p); const qp = pins.includes(q);
          if (pp !== qp) pins = pins.map((x) => (x === p ? q : x === q ? p : x));   // crossing the pinned group swaps the pin
          [o[i], o[j]] = [o[j], o[i]];
          savePrefs({ nav_order: o, nav_pinned: pins });
          layoutNav(); draw(); sheet.querySelector(`[data-move="${p}:${d}"]`)?.focus();
        };
        put(ul, h('li.nav-row', icon(NAV[p].icon), h('span.grow', t('nav.' + p)),
          h('button.icon-btn.small' + (pinned ? '.on' : ''), { type: 'button', 'aria-pressed': String(pinned), 'aria-label': t(pinned ? 'nav.unpin' : 'nav.pin') + ': ' + t('nav.' + p),
            title: t(pinned ? 'nav.unpin' : 'nav.pin'), onclick: () => { savePrefs({ nav_pinned: pinned ? P.nav_pinned.filter((x) => x !== p) : [...P.nav_pinned, p] }); layoutNav(); draw(); } }, icon('push_pin')),
          h('button.icon-btn.small', { type: 'button', 'data-move': `${p}:-1`, disabled: i === 0, 'aria-label': t('nav.move_up') + ': ' + t('nav.' + p), onclick: () => move(-1) }, icon('arrow_upward')),
          h('button.icon-btn.small', { type: 'button', 'data-move': `${p}:1`, disabled: i === order.length - 1, 'aria-label': t('nav.move_down') + ': ' + t('nav.' + p), onclick: () => move(1) }, icon('arrow_downward'))));
      });
      put(sheet, ul, h('div.row.nav-foot', h('button.btn.small.text', { type: 'button', onclick: () => { savePrefs({ nav_order: [], nav_pinned: [] }); layoutNav(); draw(); } }, icon('restart_alt'), t('nav.reset'))));
    }
  };
  draw();
  sheet.addEventListener('keydown', (e) => {
    if (e.key === 'Escape') { e.preventDefault(); e.stopPropagation(); closeMoreSheet(); more?.focus(); }
    if (e.key === 'Tab') {   // keep focus inside the sheet
      const f = [...sheet.querySelectorAll('a, button:not([disabled])')]; if (!f.length) return;
      if (e.shiftKey && document.activeElement === f[0]) { e.preventDefault(); f[f.length - 1].focus(); }
      else if (!e.shiftKey && document.activeElement === f[f.length - 1]) { e.preventDefault(); f[0].focus(); }
    }
  });
  $('#overlays').append(scrim);
  more?.setAttribute('aria-expanded', 'true');
  (sheet.querySelector('.nav-tile') || sheet.querySelector('button'))?.focus();
}
export function closeMoreSheet() {
  $('.nav-scrim')?.remove();
  $('#rail-more')?.setAttribute('aria-expanded', 'false');
}

// ---- command palette entries (through palette.js addPaletteSource)
function paletteItems() {
  const items = [];
  for (const p of navOrder()) items.push({ label: t('nav.go_to', { page: t('nav.' + p) }), icon: NAV[p].icon, hint: 'g ' + NAV[p].key, run: () => go('/' + pageHref(p)) });
  items.push({ label: t('nav.customize'), icon: 'tune', run: () => openMoreSheet(true) });
  for (const id of ['default', 'midnight', 'aurora', 'solar', 'contrast']) items.push({ label: `${t('appx.preset')}: ${t('preset.' + id)}`, icon: 'palette', run: () => { savePrefs({ preset: id }); applyAppearance(); } });
  items.push({ label: t('appx.tour'), icon: 'flag', run: () => startTour(true) });
  items.push({ label: t('appx.whatsnew'), icon: 'auto_awesome', run: () => import('./tour.js').then((m) => m.openWhatsNew()) });
  items.push({ label: t('appx.language'), icon: 'translate', run: () => openSettings('appx') });
  if (installEvt) items.push({ label: t('pwa.install'), icon: 'download', run: promptInstall });
  if (lockState.enabled) items.push({ label: t('lock.lock_now'), icon: 'lock', run: lockNow });
  return items;
}

// ---- PWA: service worker + install prompt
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
function registerServiceWorker() {
  // Secure contexts only: https, or plain http on this machine (127.0.0.1 / localhost / [::1]).
  if (!('serviceWorker' in navigator) || !window.isSecureContext || /[?&]nosw/.test(location.search)) return;
  navigator.serviceWorker.register('/sw.js', { scope: '/' }).catch((e) => console.warn('service worker:', e.message));
}

// ---- app lock (local mode; enforced by the server: API calls answer 423 while locked)
let lockState = { enabled: false };
let lastBeat = 0;
async function initLock() {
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

// ---- onboarding
function startTour(force) { import('./tour.js').then((m) => m.startTour({ force })).catch((e) => console.error(e)); }
export { startTour };

// ---- boot of the extras
async function initShell() {
  // Code needs host access (admins in server mode); everyone else starts on Agents, which they can always open
  // (GET /api/agents is "user": the agents shared with them, and their conversations with those agents).
  if (!codeOk()) { railItem('chat')?.setAttribute('hidden', ''); railItem('agents')?.removeAttribute('hidden'); $('.rail-logo')?.setAttribute('href', '#/agents'); }
  $('#rail-more').addEventListener('click', () => ($('.nav-scrim') ? closeMoreSheet() : openMoreSheet()));
  phone.addEventListener('change', layoutNav);
  let lang = P.lang;
  try {
    const prefs = await api('/api/appx/prefs');
    const palette = prefs.accent_hex && prefs.accent_hex === P.accent_hex ? P.palette : null;
    Object.assign(P, prefs, { palette });
    lang = P.lang;
    if (P.accent_hex && !palette) await setAccentHex(P.accent_hex).catch(() => {});
    cachePrefs();
  } catch { /* offline or locked: keep the cached copy */ }
  await setLanguage(lang).catch(() => {});
  applyAppearance();
  layoutNav();
  detectPages();
  pollBadges();
  registerServiceWorker();
  initLock();
}
onLanguage(() => { applyI18n(document); layoutNav(); });
function afterRoute() {
  const q = location.search;
  if (/[?&]tour\b/.test(q)) { startTour(true); return; }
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
