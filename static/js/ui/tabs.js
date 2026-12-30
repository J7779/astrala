// Tab bars and segmented controls: one Tab stop each, arrow keys inside.

import { h, icon, put } from '../core.js';
import { arrowTarget, followFocus } from './keys.js';

/** options: [{value, label, icon, title}]. `onChange` may be async and return false to keep the old value.
 *  opts.label names the group for screen readers (field() does it for a labelled one). */
export function segmented(options, value, onChange, cls = '', opts = {}) {
  const el = h('div.seg' + (cls ? '.' + cls : ''), { role: 'radiogroup', 'aria-label': opts.label || null });
  const set = (v) => {
    el.value = v;
    const all = [...el.children]; const on = all.find((b) => b.dataset.v === String(v));
    for (const b of all) {
      b.classList.toggle('on', b === on); b.setAttribute('aria-checked', String(b === on));
      b.tabIndex = b === (on || all[0]) ? 0 : -1;
    }
  };
  let busy = false;
  const choose = async (o, button) => {
    if (el.value === o.value) return;
    const follow = followFocus(el);
    if (onChange) {
      busy = true;
      try { if ((await onChange(o.value)) === false) return; } finally { busy = false; follow(); }
    }
    set(o.value);
    if (el.contains(document.activeElement)) button.focus();
  };
  for (const o of options) {
    const b = h('button', { type: 'button', role: 'radio', dataset: { v: o.value }, title: o.title || null, onclick: () => choose(o, b) }, o.icon ? icon(o.icon) : null, o.label);
    put(el, b);
  }
  el.addEventListener('keydown', (e) => {
    const next = arrowTarget(e, [...el.children].filter((b) => !b.disabled), document.activeElement);
    if (!next) return;
    e.preventDefault();
    if (!busy) next.click();   // moving selects, as in a native radio group; a refused change leaves the focus where it was
  });
  set(value);
  el.set = set;
  return el;
}

/** items: [{id, label, icon, count}]. Arrow keys move along the bar; Enter or Space opens the tab, because opening one
 *  can load or save data. */
export function tabs(items, active, onChange) {
  const bar = h('div.tabs', { role: 'tablist' });
  const set = (id) => {
    bar.value = id;
    const all = [...bar.children]; const on = all.find((t) => t.dataset.id === id);
    for (const t of all) {
      t.classList.toggle('on', t === on); t.setAttribute('aria-selected', String(t === on));
      t.tabIndex = t === (on || all[0]) ? 0 : -1;
    }
  };
  const open = (id) => {
    const follow = followFocus(bar);
    set(id);
    const r = onChange(id);
    follow();
    if (r && typeof r.finally === 'function') r.finally(follow);
  };
  for (const it of items) {
    put(bar, h('button.tab', { type: 'button', role: 'tab', dataset: { id: it.id }, onclick: () => open(it.id) },
      it.icon ? icon(it.icon) : null, it.label, it.count != null ? h('span.count', String(it.count)) : null));
  }
  bar.addEventListener('keydown', (e) => {
    const next = arrowTarget(e, [...bar.children].filter((t) => !t.disabled && !t.hidden), document.activeElement, 'x');
    if (next) { e.preventDefault(); next.focus(); }
  });
  set(active);
  bar.set = set;
  return bar;
}
