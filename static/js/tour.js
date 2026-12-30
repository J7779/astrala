// Onboarding: the first-run tour (skippable, keyboard accessible, never shown again once dismissed; stored per
// account), the "What's new" dialog (fed from static/whatsnew.json) and the searchable keyboard-shortcut sheet.

import { $, h, put, icon, BOOT, modKey } from './core.js';
import { dialog } from './ui.js';
import { t } from './i18n.js';
import { P, savePrefs } from './prefs.js';
import { isAdvanced } from './mode.js';
import { pageModule, go, codeOk } from './shell/router.js';
import { NAV, navEligible } from './shell/nav.js';

// ------------------------------------------------------------------ tour
const STEPS = [
  { id: 'welcome' },
  { id: 'model', target: '.model-chip' },
  { id: 'context', target: '.ctx-meter' },
  { id: 'modes', target: '.mode-seg' },
  { id: 'agents', target: () => (navEligible('agents') && !$('.rail-item[data-page="agents"]').classList.contains('ovf') ? '.rail-item[data-page="agents"]' : '#rail-more') },
  { id: 'settings', target: '#rail-settings' },
];
let active = null;
const onCodePage = () => /^(#\/?((chat|code)(\/.*)?)?)?$/.test(location.hash);   // also when there is no page in the address
const targetOf = (step) => { const sel = typeof step.target === 'function' ? step.target() : step.target; return sel ? $(sel) : null; };
/** Simple mode may leave out a control on the Code page: the tour then leaves out its step instead of pointing nowhere. */
const stepsNow = () => STEPS.filter((s) => isAdvanced() || !codeOk() || !s.target || visible(targetOf(s)));

function visible(el) {
  if (!el) return false;
  const r = el.getBoundingClientRect();
  return r.width > 0 && r.height > 0 && getComputedStyle(el).visibility !== 'hidden';
}

/** Automatic openers wait until nothing else is in front (an open dialog such as Settings) so they never cover it. */
function busy() { return !!document.querySelector('[role="dialog"][aria-modal="true"], dialog[open], .tour-scrim'); }
async function whenFree(tries = 150) {
  for (let i = 0; i < tries && busy(); i++) await new Promise((r) => setTimeout(r, 2000));
  return !busy();
}

/** Start the tour. Without force it only runs when this account has not finished or skipped it. */
export async function startTour({ force = false } = {}) {
  if (active || (!force && P.tour_done)) return;
  if (!force) {
    // Opened by itself: never over a dialog, and never by pulling someone away from the page they opened.
    if (!(await whenFree()) || active || P.tour_done) return;
    if (!onCodePage() && codeOk()) return;
  }
  // The tour points at the Code page's controls; an account without Code (server mode, not admin) sees it on Agents.
  if (codeOk()) {
    if (!onCodePage()) go('/code');
    try { await pageModule('chat'); } catch {}
    for (let n = 0; n < 40 && $('#page-chat').hidden; n++) await new Promise((r) => setTimeout(r, 25));   // the address change is on its way
  }
  if (active) return;
  const steps = stepsNow();
  let i = 0;
  const back = document.activeElement;
  const scrim = h('div.tour-scrim', { 'aria-hidden': 'true' });
  const hole = h('div.tour-hole');
  put(scrim, hole);
  const pop = h('div.tour-pop', { role: 'dialog', 'aria-modal': 'true', 'aria-labelledby': 'tour-title', 'aria-describedby': 'tour-body' });
  const finish = (skipped) => {
    scrim.remove(); pop.remove(); removeEventListener('resize', place); document.removeEventListener('keydown', onKey, true); active = null;
    savePrefs({ tour_done: true, ...(skipped ? {} : { whatsnew_seen: (BOOT.app && BOOT.app.version) || '' }) });
    if (back && back.focus) back.focus();
  };
  const place = () => {
    const el = targetOf(steps[i]);
    const W = innerWidth; const H = innerHeight; const pw = pop.offsetWidth || 340; const ph = pop.offsetHeight || 180;
    if (visible(el)) {
      const r = el.getBoundingClientRect();
      Object.assign(hole.style, { display: 'block', left: `${r.left - 6}px`, top: `${r.top - 6}px`, width: `${r.width + 12}px`, height: `${r.height + 12}px` });
      let top = r.bottom + 14; let left = r.left;
      if (top + ph > H - 8) top = r.top - ph - 14;                  // above when there is no room below
      if (top < 8) { top = Math.max(8, r.top); left = r.right + 14; } // beside (rail items)
      if (left + pw > W - 8) left = W - pw - 8;
      pop.style.left = `${Math.max(8, left)}px`; pop.style.top = `${Math.max(8, Math.min(top, H - ph - 8))}px`;
    } else {
      hole.style.display = 'none';
      pop.style.left = `${Math.max(8, (W - pw) / 2)}px`; pop.style.top = `${Math.max(8, (H - ph) / 3)}px`;
    }
  };
  const draw = () => {
    const s = steps[i]; const last = i === steps.length - 1;
    pop.textContent = '';
    put(pop, h('div.label-m.muted', t('tour.step_of', { n: i + 1, total: steps.length })),
      h('h2.title-m#tour-title', t(`tour.${s.id}.title`)), h('p.body-m#tour-body', t(`tour.${s.id}.body`)),
      h('div.tour-actions',
        h('button.btn.small.text', { type: 'button', 'data-act': 'skip', onclick: () => finish(true) }, t('tour.skip')),
        h('span.grow'),
        i > 0 ? h('button.btn.small.text', { type: 'button', 'data-act': 'back', onclick: () => { i--; draw(); } }, t('tour.back')) : null,
        h('button.btn.small.filled', { type: 'button', 'data-act': 'next', onclick: () => { if (last) finish(false); else { i++; draw(); } } }, t(last ? 'tour.done' : 'tour.next'))));
    place();
    pop.querySelector('[data-act="next"]').focus();
  };
  // keys work wherever focus is while the tour is open (a page may move focus as it mounts)
  const onKey = (e) => {
    if (e.key === 'Escape') { e.preventDefault(); e.stopPropagation(); finish(true); }
    else if (e.key === 'ArrowRight' && i < steps.length - 1) { e.preventDefault(); e.stopPropagation(); i++; draw(); }
    else if (e.key === 'ArrowLeft' && i > 0) { e.preventDefault(); e.stopPropagation(); i--; draw(); }
    else if (e.key === 'Tab') {
      const f = [...pop.querySelectorAll('button')];
      if (!pop.contains(document.activeElement)) { e.preventDefault(); f[0].focus(); }
      else if (e.shiftKey && document.activeElement === f[0]) { e.preventDefault(); f[f.length - 1].focus(); }
      else if (!e.shiftKey && document.activeElement === f[f.length - 1]) { e.preventDefault(); f[0].focus(); }
    }
  };
  document.addEventListener('keydown', onKey, true);
  addEventListener('resize', place);
  document.body.append(scrim, pop);
  active = { finish };
  draw();
  // the page that just mounted may move focus (the composer); the tour keeps it
  setTimeout(() => { if (pop.isConnected && !pop.contains(document.activeElement)) pop.querySelector('[data-act="next"]')?.focus(); }, 300);
}

// ------------------------------------------------------------------ what's new
async function loadNews() {
  const r = await fetch('/static/whatsnew.json');
  if (!r.ok) throw new Error('whatsnew.json missing');
  return r.json();
}
export async function openWhatsNew() {
  const news = await loadNews();
  const list = h('div.whatsnew-list', (news.items || []).slice(0, 20).map((it) => h('div.whatsnew-item', icon(it.icon || 'star'),
    h('div', h('div.title-s', it.title), h('div.body-m.muted', it.text)))));
  dialog({ title: t('whatsnew.title', { version: news.version }), iconName: 'auto_awesome', body: list,
    actions: [{ label: t('common.close') }], onClose: () => savePrefs({ whatsnew_seen: news.version }) });
}
/** Show "What's new" once per version, to accounts that already know the app (tour done). */
export async function maybeWhatsNew() {
  if (!P.tour_done) return;
  try {
    const news = await loadNews();
    if (news.version && P.whatsnew_seen !== news.version && (await whenFree())) openWhatsNew();
  } catch {}
}

// ------------------------------------------------------------------ shortcut sheet (searchable)
export async function openShortcutSheet() {
  const keys = [
    [`${modKey} K`, t('shortcuts.palette')], [`${modKey} ⇧ O`, t('shortcuts.new_chat')], [`${modKey} ,`, t('shortcuts.settings')], [`${modKey} /`, t('shortcuts.this')],
    [`${modKey} 1 – 5`, t('shortcuts.first_five')], [`${modKey} ⇧ L`, t('shortcuts.theme')], ['/', t('shortcuts.focus')],
    ['Enter', t('shortcuts.send')], ['⇧ Enter', t('shortcuts.newline')], ['Esc', t('shortcuts.esc')], ['↑', t('shortcuts.recall')],
    ['@', t('shortcuts.attach')],
    ...Object.keys(NAV).filter(navEligible).map((p) => [`g ${NAV[p].key}`, t('nav.go_to', { page: t('nav.' + p) })]),
  ];
  let cmds = [];
  try { cmds = (await pageModule('chat')).chatCommands(); } catch {}
  const input = h('input.input.sc-search', { type: 'search', placeholder: t('shortcuts.search'), 'aria-label': t('shortcuts.search') });
  const out = h('div.sc-list', { 'aria-live': 'polite' });
  const render = () => {
    const q = input.value.trim().toLowerCase();
    const match = ([k, d]) => !q || `${k} ${d}`.toLowerCase().includes(q);
    const a = keys.filter(match); const b = cmds.map((c) => ['/' + c.name, c.help]).filter(match);
    out.textContent = '';
    if (a.length) put(out, h('div.section-title', t('shortcuts.keyboard')), h('div.kv.keys', a.map(([k, d]) => [h('span', h('span.kbd', k)), h('b', d)])));
    if (b.length) put(out, h('div.section-title', t('shortcuts.slash')), h('div.kv.keys', b.map(([k, d]) => [h('span', h('span.kbd', k)), h('b', d)])));
    if (!a.length && !b.length) put(out, h('div.palette-empty', t('shortcuts.none')));
  };
  input.addEventListener('input', render);
  render();
  dialog({ title: t('shortcuts.title'), iconName: 'keyboard', size: 'wide', body: h('div', input, out), actions: [{ label: t('common.close') }] });
  setTimeout(() => input.focus(), 30);
}
