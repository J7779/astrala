// Navigation: the rail (a bottom bar at phone width), its order and pins, and the counts on its items.
//
// Simple mode gives a place in the rail to the pages most people use; the pages marked `advanced` are under More →
// “More tools” (nav-sheet.js) and stay reachable by address, `g` shortcut and command palette. One of them joins the
// rail while it is open, has something waiting (a count) or is pinned. Order and pins are stored per account for all
// pages, whatever is shown.

import { $, $$, S, api, on } from '../core.js';
import { t, onLanguage } from '../i18n.js';
import { P } from '../prefs.js';
import { isAdvanced } from '../mode.js';
import { PAGES, codeOk } from './router.js';

// The rail items themselves are in index.html; the `advanced` ones have the class nav-adv there (see appx.css).
export const NAV = {
  chat: { icon: 'code', key: 'c' }, agents: { icon: 'smart_toy', key: 'a' }, models: { icon: 'deployed_code', key: 'm' },
  projects: { icon: 'folder', key: 'p' }, create: { icon: 'auto_awesome', key: 'e' }, runs: { icon: 'schedule', key: 'r', advanced: true },
  analytics: { icon: 'monitoring', key: 'y', advanced: true }, sessions: { icon: 'history', key: 's' },
  compare: { icon: 'splitscreen', key: 'o', advanced: true }, workbench: { icon: 'terminal', key: 'w', advanced: true },
  api: { icon: 'key', key: 'i', advanced: true }, admin: { icon: 'verified_user', key: 'd' },
};
const DEFAULT_ORDER = Object.keys(NAV);
const BADGES = {};
const railItem = (page) => $(`.rail-items .rail-item[data-page="${page}"]`);

// ------------------------------------------------------------------ which pages, in which order
/** Pages this account can open now (role and optional modules decide; the rail's hidden attribute records it). */
export const navEligible = (page) => { const a = railItem(page); return !!a && !a.hidden; };
/** Every page in the account's order, pinned ones first, including those it cannot open now. */
export function storedOrder() {
  const order = [...P.nav_order.filter((p) => NAV[p]), ...DEFAULT_ORDER.filter((p) => !P.nav_order.includes(p))];
  return [...order.filter((p) => P.nav_pinned.includes(p)), ...order.filter((p) => !P.nav_pinned.includes(p))];
}
export const navOrder = () => storedOrder().filter(navEligible);
/** Has a lasting place in the rail in this mode (as opposed to under “More tools”). */
export const isMainPage = (page) => isAdvanced() || !NAV[page].advanced || P.nav_pinned.includes(page);
/** The pages that belong in the rail right now, in order (those that do not fit are still under More). */
export const railPages = () => navOrder().filter((p) => isMainPage(p) || p === S.page || badgeCount(p) > 0);

// ------------------------------------------------------------------ layout
const phone = matchMedia('(max-width: 700px)');
let overflow = [];   // belong in the rail, but there is no room
let tools = [];      // Simple mode: the other pages
/** What the More sheet lists: { overflow, tools }. */
export const moreGroups = () => ({ overflow, tools });

function capacity(box) {
  if (phone.matches) {
    const settingsW = 64;
    return Math.max(3, Math.floor((Math.min(innerWidth, document.documentElement.clientWidth) - settingsW) / 64));
  }
  const slot = P.density === 'compact' ? 58 : 66;
  return Math.max(3, Math.floor((box.clientHeight + 10) / slot));
}
export function layoutNav() {
  const box = $('.rail-items'); const more = $('#rail-more');
  if (!box || !more) return;
  const order = navOrder(); const main = railPages();
  tools = order.filter((p) => !main.includes(p));
  const items = order.map(railItem);
  const placed = [...box.children].filter((el) => items.includes(el));
  if (items.some((el, i) => el !== placed[i])) for (const el of items) box.insertBefore(el, more);   // moving an item drops its focus
  const cap = capacity(box);
  const shown = tools.length || main.length > cap ? main.slice(0, cap - 1) : main;
  overflow = main.filter((p) => !shown.includes(p));
  for (const p of DEFAULT_ORDER) {
    const a = railItem(p);
    if (!a) continue;
    a.classList.toggle('ovf', overflow.includes(p) || tools.includes(p));
    a.title = `${t('nav.' + p, null, p)} (g ${NAV[p].key})`;
  }
  more.hidden = !overflow.length && !tools.length;
  box.classList.add('ready');
  more.classList.toggle('on', overflow.includes(S.page));
  paintBadges();
}
function markCurrent(page) {
  for (const a of $$('.rail-item[data-page]')) {
    a.classList.toggle('on', a.dataset.page === page);
    if (a.dataset.page === page) a.setAttribute('aria-current', 'page'); else a.removeAttribute('aria-current');
  }
  layoutNav();
}
const layoutSoon = () => { cancelAnimationFrame(layoutSoon.raf); layoutSoon.raf = requestAnimationFrame(layoutNav); };
on('route', markCurrent);
on('mode', layoutNav);
on('appearance', layoutSoon);   // density and text size change what fits
onLanguage(layoutNav);
phone.addEventListener('change', layoutNav);
addEventListener('resize', layoutSoon);

// ------------------------------------------------------------------ counts
// Features may report counts (GET /api/appx/badges); pages can also emit('nav-badge', {page, count}).
export const badgeCount = (page) => BADGES[page] || 0;
export function setBadge(page, count) { BADGES[page] = Math.max(0, count | 0); layoutNav(); }
on('nav-badge', (d) => d && setBadge(d.page, d.count));
const badgeText = (n) => (n > 99 ? '99+' : String(n));
function paintBadges() {
  for (const p of DEFAULT_ORDER) {
    const a = railItem(p); if (!a) continue;
    let b = a.querySelector('.nav-count');
    const n = badgeCount(p);
    if (!n) { if (b) b.remove(); continue; }
    if (!b) { b = document.createElement('span'); b.className = 'badge nav-count'; a.querySelector('.ind').append(b); }
    b.textContent = badgeText(n);
  }
  const sum = overflow.reduce((acc, p) => acc + badgeCount(p), 0);
  const mb = $('#more-badge');
  if (mb) { mb.hidden = !sum; mb.textContent = badgeText(sum); }
}
export async function pollBadges() {
  try { const r = await api('/api/appx/badges'); for (const p of DEFAULT_ORDER) BADGES[p] = r.badges[p] || 0; layoutNav(); } catch {}
  setTimeout(pollBadges, 60000);
}

// ------------------------------------------------------------------ which pages exist
/** Code needs host access (admins in server mode); everyone else starts on Agents, which they can always open
 *  (GET /api/agents is "user": the agents shared with them, and their conversations with those agents). */
export function applyRoleToNav() {
  if (codeOk()) return;
  railItem('chat')?.setAttribute('hidden', '');
  railItem('agents')?.removeAttribute('hidden');
  $('.rail-logo')?.setAttribute('href', '#/agents');
}
/** Optional pages (Create, Workbench, Runs) appear only when their module exists for this account and loads. */
export async function detectPages() {
  let pages = {};
  try { pages = (await api('/api/appx/nav')).pages; } catch { return; }
  await Promise.all(Object.entries(pages).map(async ([name, exists]) => {
    const a = railItem(name);
    if (!a || !exists || !PAGES[name]) return;
    try {
      const mod = await PAGES[name]();
      if (typeof mod.mount === 'function') a.hidden = false;
    } catch { /* being written or broken: stays hidden */ }
  }));
  layoutNav();
}
