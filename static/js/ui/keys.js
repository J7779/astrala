// Keyboard and focus helpers shared by the component modules.

let ids = 0;
/** A document-unique id for wiring aria-labelledby / aria-describedby / aria-controls. */
export const domId = (prefix = 'ui') => `${prefix}-${++ids}`;

const FOCUSABLE = 'a[href], button, input:not([type=hidden]), select, textarea, summary, iframe, audio[controls], video[controls], [contenteditable=true], [tabindex]';
/** What Tab can reach inside `root`, in document order. */
export const tabbable = (root) => [...root.querySelectorAll(FOCUSABLE)]
  .filter((n) => n.tabIndex >= 0 && !n.disabled && n.getClientRects().length && !n.closest('[inert]'));

/** Focus `node` if it is still in the page. */
export function refocus(node) {
  if (node && node.isConnected && node.focus) node.focus({ preventScroll: true });
}

const plain = (e) => !e.ctrlKey && !e.metaKey && !e.altKey && !e.shiftKey;
/** Where an arrow, Home or End key moves to in a composite control; null when the key is not one of them.
 *  axis: 'x' (tabs), 'y' (menus) or 'both' (radio groups). Movement wraps, and left / right follow the text direction. */
export function arrowTarget(e, items, current, axis = 'both') {
  if (!items.length || !plain(e)) return null;
  const rtl = axis !== 'y' && getComputedStyle(items[0]).direction === 'rtl';
  const steps = {};
  if (axis !== 'x') { steps.ArrowDown = 1; steps.ArrowUp = -1; }
  if (axis !== 'y') { steps.ArrowRight = rtl ? -1 : 1; steps.ArrowLeft = rtl ? 1 : -1; }
  if (e.key === 'Home') return items[0];
  if (e.key === 'End') return items[items.length - 1];
  const step = steps[e.key];
  if (!step) return null;
  const i = items.indexOf(current);
  if (i < 0) return items[step > 0 ? 0 : items.length - 1];
  return items[(i + step + items.length) % items.length];
}

const signature = (el) => [...el.children].map((c) => c.dataset.id ?? c.dataset.v).join('\n');
/** Pages often rebuild a tab bar or segmented control from its own onChange, which drops the keyboard focus.
 *  Call this before onChange and the returned function after it: focus moves to the control's replacement. */
export function followFocus(el) {
  if (!el.contains(document.activeElement)) return () => {};
  const role = el.getAttribute('role'); const want = signature(el);
  const trail = [];
  for (let p = el.parentElement; p; p = p.parentElement) trail.push(p);
  return () => {
    if (el.isConnected || (document.activeElement && document.activeElement !== document.body)) return;
    const root = trail.find((p) => p.isConnected);
    const twin = root && [...root.querySelectorAll(`[role="${role}"]`)].find((x) => signature(x) === want);
    refocus(twin && twin.querySelector('[tabindex="0"]'));
  };
}
