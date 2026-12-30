// Redrawing a part of a page replaces its elements, which would drop keyboard focus to the top of the document.

const FOCUSABLE = 'a[href], button, input, select, textarea, summary, [tabindex="0"]';
const nameOf = (el) => {
  const label = el.labels && el.labels[0];
  return el.id || el.getAttribute('aria-label') || el.title || (label ? (label.querySelector('.lab, .h') || label).textContent : /^(BUTTON|SUMMARY|A)$/.test(el.tagName) ? el.textContent : '');
};
const same = (el) => { const n = nameOf(el); return (x) => x.tagName === el.tagName && nameOf(x) === n; };

/** Run `draw` (which redraws parts of `root`), then focus the element that replaced the focused one: the one with the
 *  same class and data-id, or the same kind of control with the same name. `fallback()` gives the element to focus when
 *  there is none (it was removed or disabled). */
export function keepFocus(root, draw, fallback = null) {
  const was = document.activeElement;
  if (!was || was === document.body || !root.contains(was)) return draw();
  const byId = was.dataset.id && was.classList[0] ? `.${CSS.escape(was.classList[0])}[data-id="${CSS.escape(was.dataset.id)}"]` : null;
  const match = same(was);
  const nth = [...root.querySelectorAll(FOCUSABLE)].filter(match).indexOf(was);
  const out = draw();
  const now = document.activeElement;
  if (now && now !== document.body && now.isConnected) return out;
  const next = byId ? root.querySelector(byId) : [...root.querySelectorAll(FOCUSABLE)].filter(match)[nth];
  for (const el of [next, fallback && fallback()]) {
    if (!el) continue;
    el.focus({ preventScroll: true });
    if (document.activeElement === el) break;
  }
  return out;
}
