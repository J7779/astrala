// The More sheet: the pages that are not in the rail, customizing the rail (pin, reorder) and installing the app.

import { $, S, h, put, icon, on } from '../core.js';
import { t } from '../i18n.js';
import { P, savePrefs } from '../prefs.js';
import { isAdvanced } from '../mode.js';
import { pageHref } from './router.js';
import { NAV, navOrder, storedOrder, isMainPage, moreGroups, badgeCount, layoutNav } from './nav.js';
import { canInstall, promptInstall } from './pwa.js';

let redraw = null;   // draws the open sheet again
let back = null;     // where the focus was before it opened

export function closeMoreSheet() {
  const scrim = $('.nav-scrim');
  if (!scrim) return;
  const focused = scrim.contains(document.activeElement);
  redraw = null;
  scrim.remove();
  $('#rail-more')?.setAttribute('aria-expanded', 'false');
  if (focused) back?.focus?.({ preventScroll: true });
}
export const toggleMoreSheet = () => ($('.nav-scrim') ? closeMoreSheet() : openMoreSheet());
on('mode', () => redraw && redraw());

export async function openMoreSheet(customize = false) {
  closeMoreSheet();
  back = document.activeElement;
  const scrim = h('div.nav-scrim', { onmousedown: (e) => { if (e.target === scrim) closeMoreSheet(); } });
  const sheet = h('div.nav-sheet', { role: 'dialog', 'aria-modal': 'true', 'aria-label': t('nav.sheet_title') });
  put(scrim, sheet);
  /** Draw the sheet; `focus` is a selector for the control that keeps the focus. */
  const draw = (focus) => {
    sheet.textContent = '';
    put(sheet, h('div.nav-sheet-head', h('div.title-m.grow', t(customize ? 'nav.customize' : 'nav.sheet_title')),
      h('button.btn.small.text', { type: 'button', 'data-act': 'customize', onclick: () => { customize = !customize; draw('[data-act="customize"]'); } }, icon(customize ? 'check' : 'tune'), t(customize ? 'nav.done' : 'nav.customize')),
      h('button.icon-btn.small', { type: 'button', 'aria-label': t('common.close'), onclick: closeMoreSheet }, icon('close'))),
    ...(customize ? customizeView(draw) : destinationsView()));
    const target = focus && sheet.querySelector(focus);
    if (target) (target.disabled ? target.closest('.nav-row').querySelector('button:not([disabled])') : target).focus();   // moved to an end
  };
  draw();
  redraw = () => draw();
  sheet.addEventListener('keydown', (e) => {
    if (e.key === 'Escape') { e.preventDefault(); e.stopPropagation(); closeMoreSheet(); }
    if (e.key === 'Tab') {   // keep focus inside the sheet
      const f = [...sheet.querySelectorAll('a, button:not([disabled])')]; if (!f.length) return;
      if (e.shiftKey && document.activeElement === f[0]) { e.preventDefault(); f[f.length - 1].focus(); }
      else if (!e.shiftKey && document.activeElement === f[f.length - 1]) { e.preventDefault(); f[0].focus(); }
    }
  });
  $('#overlays').append(scrim);
  $('#rail-more')?.setAttribute('aria-expanded', 'true');
  (sheet.querySelector('.nav-tile') || sheet.querySelector('button'))?.focus();
}

const groupTitle = (text) => h('h3.nav-group', text);

function destinationsView() {
  const { overflow, tools } = moreGroups();
  const tile = (p) => h('a.nav-tile' + (S.page === p ? '.on' : ''), { href: '#/' + pageHref(p), onclick: () => closeMoreSheet() },
    h('span.ind', icon(NAV[p].icon), badgeCount(p) ? h('span.badge', String(badgeCount(p))) : null),
    h('span.lbl', t('nav.' + p)), h('span.kbd', 'g ' + NAV[p].key));
  const first = overflow.length || tools.length ? overflow : navOrder();   // opened from Settings while everything fits
  return [
    first.length ? h('div.nav-grid', first.map(tile)) : null,
    tools.length ? groupTitle(t('nav.more_tools')) : null,
    tools.length ? h('div.nav-grid', tools.map(tile)) : null,
    canInstall() ? h('div.nav-install', icon('download'), h('div.grow', h('div.title-s', t('pwa.install')), h('div.body-s.muted', t('pwa.install_hint'))),
      h('button.btn.small.tonal', { type: 'button', onclick: () => { closeMoreSheet(); promptInstall(); } }, t('pwa.install_button'))) : null,
  ];
}

function customizeView(draw) {
  const pages = navOrder();
  const main = pages.filter(isMainPage); const tools = pages.filter((p) => !isMainPage(p));
  const change = (patch, focus) => { savePrefs(patch); layoutNav(); draw(focus); };
  const pinButton = (p) => {
    const pinned = P.nav_pinned.includes(p);
    return h('button.icon-btn.small' + (pinned ? '.on' : ''), { type: 'button', 'data-pin': p, 'aria-pressed': String(pinned), 'aria-label': t(pinned ? 'nav.unpin' : 'nav.pin') + ': ' + t('nav.' + p),
      title: t(pinned ? 'nav.unpin' : 'nav.pin'), onclick: () => change({ nav_pinned: pinned ? P.nav_pinned.filter((x) => x !== p) : [...P.nav_pinned, p] }, `[data-pin="${p}"]`) }, icon('push_pin'));
  };
  const moveButton = (p, i, d) => h('button.icon-btn.small', { type: 'button', 'data-move': `${p}:${d}`, disabled: !main[i + d], 'aria-label': t(d < 0 ? 'nav.move_up' : 'nav.move_down') + ': ' + t('nav.' + p),
    onclick: () => change(swapped(p, main[i + d]), `[data-move="${p}:${d}"]`) }, icon(d < 0 ? 'arrow_upward' : 'arrow_downward'));
  const row = (p, ...buttons) => h('li.nav-row', icon(NAV[p].icon), h('span.grow', t('nav.' + p)), buttons);
  return [
    h('p.body-s.muted.nav-hint', t('nav.customize_hint')),
    h('ul.nav-order', main.map((p, i) => row(p, pinButton(p), moveButton(p, i, -1), moveButton(p, i, 1)))),
    tools.length ? groupTitle(t('nav.more_tools')) : null,
    tools.length ? h('ul.nav-order', tools.map((p) => row(p, pinButton(p)))) : null,
    h('div.row.nav-foot', h('button.btn.small.text', { type: 'button', 'data-act': 'reset', onclick: () => change({ nav_order: [], nav_pinned: [] }, '[data-act="reset"]') }, icon('restart_alt'), t('nav.reset'))),
  ];
}

/** Preferences with two neighbours exchanged. Works on the full stored order, so pages that are not listed keep theirs. */
function swapped(p, q) {
  const order = storedOrder(); const pins = [...P.nav_pinned];
  const i = order.indexOf(p); const j = order.indexOf(q);
  [order[i], order[j]] = [order[j], order[i]];
  if (pins.includes(p) !== pins.includes(q)) {   // crossing the edge of the pinned group
    const [pinned, other] = pins.includes(p) ? [p, q] : [q, p];
    // the pin changes hands, except where the page is in the rail only because it is pinned: then both have one
    if (!isAdvanced() && NAV[pinned].advanced) pins.push(other); else pins[pins.indexOf(pinned)] = other;
  }
  return { nav_order: order, nav_pinned: pins };
}
