// What the Runs modules share: where the page is, the status chips and small helpers. runs.js owns the state and sets
// st.refresh; the other modules read it.

import { h, icon, S, BOOT } from '../../core.js';

export const noFilter = () => ({ status: '', agent: '', range: '', q: '', schedule: '' });
/** current: null on the list, a run id, or 'batch:<id>'. frame: which layout the body holds ('' = build it again).
 *  timer: the one poll of whatever is open. redraw(): repaint the open run after a mode switch. resume(): load an open
 *  batch again when the browser tab comes back. */
export const st = { els: {}, tab: 'runs', filt: noFilter(), limit: 50, current: null, visible: false, frame: '', timer: 0, redraw: null, resume: null, refresh: async () => {} };

export const STATUS = {
  queued: { label: 'Queued', icon: 'schedule', cls: 'tonal' }, running: { label: 'Running', icon: 'sync', cls: 'on' },
  waiting: { label: 'Needs approval', icon: 'shield', cls: 'warn' }, done: { label: 'Done', icon: 'check_circle', cls: 'ok' },
  failed: { label: 'Failed', icon: 'error', cls: 'err' }, cancelled: { label: 'Cancelled', icon: 'cancel', cls: 'tonal' },
};
export const ACTIVE = new Set(['queued', 'running', 'waiting']);

export const isAdmin = () => !BOOT.me || BOOT.me.role === 'admin' || (BOOT.config && BOOT.config.mode !== 'server');
export const chip = (status) => { const s = STATUS[status] || { label: status, icon: 'help', cls: 'tonal' }; return h(`span.chip.small.static.${s.cls}.run-st`, { dataset: { st: status } }, icon(s.icon), s.label); };
export const agentName = (id) => (!id || id === 'default' ? 'Astrala' : (S.agents.find((a) => a.id === id) || {}).name || id);

/** Poll again in three seconds, unless the page or the browser tab was left meanwhile. */
export function pollSoon(fn) {
  clearTimeout(st.timer);
  if (st.visible && !document.hidden) st.timer = setTimeout(fn, 3000);
}
const drawn = new WeakMap();
/** Redraw `box` only when `data` changed, keeping the keyboard focus on the same row. */
export function repaint(box, data, build) {
  const key = JSON.stringify(data);
  if (drawn.get(box) === key) return;
  drawn.set(box, key);
  const row = box.contains(document.activeElement) ? document.activeElement.closest('[data-id]')?.dataset.id : null;
  box.textContent = '';
  for (const node of build()) if (node) box.append(node);
  const same = row && box.querySelector(`[data-id="${CSS.escape(row)}"]`);
  if (same) (same.matches('a, button') ? same : same.querySelector('a, button'))?.focus();
}
