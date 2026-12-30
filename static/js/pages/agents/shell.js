// The agent entry's frame: settings on the left, a resizer, and the docked "Test your agent" panel (conversation and
// activity map, studio/testing.js mountTestPanel). On narrow screens the panel is a full-screen sheet.

import { $, h, icon, put } from '../../core.js';

let shell = null;          // { id, root, el, main, panel, resizer, body, api }
const NARROW = matchMedia('(max-width: 900px)');
const PANEL_MIN = 320;
const panelWidth = () => Math.max(PANEL_MIN, +(localStorage.getItem('astrala.ae.width') || 440) || 440);
const panelPref = () => localStorage.getItem('astrala.ae.open') !== '0';

export function panelShown() { return !!shell && (NARROW.matches ? shell.el.classList.contains('sheet-open') : !shell.panel.hidden); }
function syncToggle() { const b = $('#ae-toggle', shell.root); if (b) b.setAttribute('aria-pressed', String(panelShown())); }
export function setPanel(open) {
  if (!shell) return;
  if (NARROW.matches) { shell.el.classList.toggle('sheet-open', open); shell.panel.hidden = false; }
  else { localStorage.setItem('astrala.ae.open', open ? '1' : '0'); shell.panel.hidden = !open; shell.resizer.hidden = !open; }
  syncToggle();
  if (open && shell.api) setTimeout(() => shell.api.focusInput(), 0);
}
export function closeSheet() { if (shell) shell.el.classList.remove('sheet-open'); }
export function refreshDirty() { if (shell && shell.api) shell.api.refreshDirty(); }

function applyWidth(w) {
  const max = Math.max(PANEL_MIN, Math.floor(shell.el.getBoundingClientRect().width - 400) || 1200);   // settings keep ≥ 400 px
  w = Math.min(Math.max(PANEL_MIN, Math.round(w)), max);
  shell.panel.style.setProperty('--ae-w', `${w}px`);
  shell.resizer.setAttribute('aria-valuenow', String(w)); shell.resizer.setAttribute('aria-valuemax', String(max));
  localStorage.setItem('astrala.ae.width', String(w));
}

/** The settings column for agent `id`, building the frame when another agent (or page) was there before.
 *  ctx: { agent(), isDirty(), save(quiet) }, handed to the test panel. */
export function mountShell(root, id, ctx) {
  if (shell && shell.id === id && shell.el.isConnected) return shell.main;
  const main = h('div.ae-main');
  const body = h('div.ae-pb');
  const panel = h('aside.ae-panel#ae-panel', { 'aria-label': 'Test your agent' },
    h('div.ae-ph', icon('science'), h('h2', 'Test your agent'), h('button.icon-btn', { title: 'Close the test panel', 'aria-label': 'Close the test panel', onclick: () => setPanel(false) }, icon('close'))), body);
  const resizer = h('div.ae-resizer', { role: 'separator', tabindex: 0, 'aria-orientation': 'vertical', 'aria-label': 'Resize the test panel', 'aria-controls': 'ae-panel', 'aria-valuemin': String(PANEL_MIN) });
  const el = h('div.ae', main, resizer, panel);
  shell = { id, root, el, main, panel, resizer, body, api: null };
  resizer.addEventListener('pointerdown', (e) => {
    e.preventDefault(); resizer.setPointerCapture(e.pointerId); resizer.classList.add('drag');
    const move = (ev) => applyWidth(el.getBoundingClientRect().right - ev.clientX);
    const up = () => { resizer.classList.remove('drag'); resizer.removeEventListener('pointermove', move); resizer.removeEventListener('pointerup', up); resizer.removeEventListener('pointercancel', up); };
    resizer.addEventListener('pointermove', move); resizer.addEventListener('pointerup', up); resizer.addEventListener('pointercancel', up);
  });
  resizer.addEventListener('keydown', (e) => {
    const w = panel.getBoundingClientRect().width;
    const step = e.shiftKey ? 64 : 16;
    if (e.key === 'ArrowLeft') applyWidth(w + step); else if (e.key === 'ArrowRight') applyWidth(w - step);
    else if (e.key === 'Home') applyWidth(PANEL_MIN); else if (e.key === 'End') applyWidth(99999); else return;
    e.preventDefault();
  });
  el.addEventListener('keydown', (e) => { if (e.key === 'Escape' && NARROW.matches && el.classList.contains('sheet-open') && !e.defaultPrevented && panel.contains(e.target)) setPanel(false); });
  root.textContent = '';
  put(root, el);
  applyWidth(panelWidth());
  panel.hidden = NARROW.matches ? false : !panelPref(); resizer.hidden = panel.hidden;
  import('../studio/testing.js').then((m) => {
    if (shell && shell.el === el && typeof m.mountTestPanel === 'function') shell.api = m.mountTestPanel(body, ctx);
  }).catch((e) => { put(body, h('div.banner.warn', icon('error'), `The test panel could not load: ${e.message}`)); });
  return main;
}
NARROW.addEventListener('change', () => { if (!shell) return; closeSheet(); shell.panel.hidden = NARROW.matches ? false : !panelPref(); shell.resizer.hidden = shell.panel.hidden; syncToggle(); });
