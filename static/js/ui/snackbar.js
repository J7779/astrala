// Snackbars: short messages at the bottom of the screen. Errors are announced at once, everything else politely
// (#snackbars is a polite live region).

import { $, h, icon, put } from '../core.js';
import { refocus } from './keys.js';

export function toast(message, opts = {}) {
  const bar = h('div.snackbar' + (opts.error ? '.err' : ''), { role: opts.error ? 'alert' : null }, h('span.grow', message));
  let timer; let left = opts.duration || (opts.error ? 8000 : 4500); let since = 0; let back = null;
  const pause = () => { if (!timer) return; clearTimeout(timer); timer = 0; left -= Date.now() - since; };
  const resume = () => { if (timer || bar.contains(document.activeElement)) return; since = Date.now(); timer = setTimeout(close, Math.max(left, 1500)); };
  function close() {
    clearTimeout(timer);
    const focused = bar.contains(document.activeElement);
    bar.remove();
    if (focused) refocus(back);
  }
  if (opts.action) put(bar, h('button.btn.text', { type: 'button', onclick: () => { close(); opts.action.run(); } }, opts.action.label));
  put(bar, h('button.icon-btn.small', { type: 'button', onclick: close, title: 'Dismiss', 'aria-label': 'Dismiss', style: { color: 'inherit' } }, icon('close')));
  // The time stops while someone reads or reaches for the bar. A real pointer movement counts, not a snackbar that
  // happens to appear under a resting pointer.
  bar.addEventListener('mousemove', (e) => { if (e.movementX || e.movementY) pause(); });
  bar.addEventListener('mouseleave', resume);
  bar.addEventListener('focusin', (e) => { pause(); if (e.relatedTarget && !bar.contains(e.relatedTarget)) back = e.relatedTarget; });
  bar.addEventListener('focusout', (e) => { if (!bar.contains(e.relatedTarget) && !bar.matches(':hover')) setTimeout(() => { if (bar.isConnected) resume(); }, 0); });
  $('#snackbars').append(bar);
  since = Date.now(); timer = setTimeout(close, left);
  return close;
}
export const toastError = (e) => toast(e?.message || String(e), { error: true });
