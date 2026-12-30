// Menus: a popup list next to its anchor. A plain menu moves the real focus through its items; a menu with a search
// box keeps the focus in the box and points at the current item (the combobox pattern).

import { $, h, icon, clamp, put } from '../core.js';
import { arrowTarget, domId, refocus, tabbable } from './keys.js';

let openMenu = null;   // { el, anchor }
export function closeMenu() {
  if (!openMenu) return;
  const { el, anchor } = openMenu;
  openMenu = null;
  document.removeEventListener('mousedown', outside, true);
  const focused = el.contains(document.activeElement);
  el.remove();
  if (anchor.setAttribute) anchor.setAttribute('aria-expanded', 'false');
  if (focused) refocus(anchor);
}
function outside(e) { if (openMenu && !openMenu.el.contains(e.target)) closeMenu(); }

/** items: [{label, sub, icon, run, on, danger, disabled, trailing, extra} | {header} | 'divider' | Node]
 *  opts: { width, search, empty, alignRight, focus, label } */
export function menu(anchor, items, opts = {}) {
  closeMenu();
  const named = items.find((it) => it && it.header);
  const label = opts.label || (named && named.header) || (anchor.getAttribute && (anchor.getAttribute('aria-label') || anchor.title)) || 'Menu';
  const m = h('div.menu', { role: opts.search ? null : 'menu', 'aria-label': opts.search ? null : label, tabindex: opts.search ? null : '-1' });
  if (opts.width) m.style.width = opts.width + 'px';
  const list = opts.search ? h('div.mlist', { role: 'listbox', id: domId('menu'), 'aria-label': label }) : m;
  const role = opts.search ? 'option' : 'menuitem';
  let rows = []; let input = null; let current = null;
  const enabled = () => rows.filter((r) => !r.disabled);
  const point = (row) => {   // search menus: show and announce the current item while the focus stays in the box
    current = row || null;
    rows.forEach((r) => r.classList.toggle('sel', r === current));
    if (current) { input.setAttribute('aria-activedescendant', current.id); current.scrollIntoView({ block: 'nearest' }); }
    else input.removeAttribute('aria-activedescendant');
  };
  const render = (filter = '') => {
    [...list.querySelectorAll('.mi, .mh, hr')].forEach((n) => n.remove());
    rows = [];
    const f = filter.trim().toLowerCase();
    let lastHeader = null; let pendingDivider = false;
    for (const it of items) {
      if (it === 'divider') { pendingDivider = true; continue; }
      if (it instanceof Node) { put(list, it); continue; }
      if (it.header) { lastHeader = it; continue; }
      if (f && !(`${it.label} ${it.sub || ''} ${it.keywords || ''}`.toLowerCase().includes(f))) continue;
      if (pendingDivider && rows.length) put(list, h('hr'));
      pendingDivider = false;
      if (lastHeader) { put(list, h('div.mh', { role: 'presentation' }, lastHeader.icon ? icon(lastHeader.icon, 's16') : null, lastHeader.header, lastHeader.trailing || null)); lastHeader = null; }
      const row = h('button.mi' + (it.on ? '.on' : '') + (it.danger ? '.danger' : ''), { type: 'button', role, id: opts.search ? domId('mi') : null, tabindex: '-1', disabled: it.disabled, title: it.title || null,
        'aria-selected': opts.search ? String(!!it.on) : null, 'aria-current': !opts.search && it.on ? 'true' : null,
        onclick: () => { if (!it.keepOpen) closeMenu(); it.run && it.run(); } },
        it.avatar || (it.icon ? icon(it.icon) : null),
        h('span.tx', h('div.h', it.label), it.sub ? h('div.s', it.sub) : null, it.extra || null), it.trailing || null);
      put(list, row); rows.push(row);
    }
    if (!rows.length) put(list, h('div.mh', { role: 'presentation' }, opts.empty || 'Nothing matches'));
  };
  if (opts.search) {
    input = h('input', { type: 'search', placeholder: opts.search, 'aria-label': opts.search, role: 'combobox', 'aria-expanded': 'true', 'aria-controls': list.id, 'aria-autocomplete': 'list', autocomplete: 'off',
      oninput: () => { render(input.value); point(input.value.trim() ? enabled()[0] : null); } });
    put(m, h('div.msearch', h('div.search.dense', icon('search', 's20'), input)), list);
  }
  render();

  let typed = ''; let typedAt = 0;
  /** Jump to the next item whose label starts with what was typed in the last moment; one repeated letter cycles. */
  const typeahead = (ch) => {
    typed = Date.now() - typedAt < 600 ? typed + ch : ch; typedAt = Date.now();
    const same = [...typed].every((c) => c === typed[0]);
    const want = same ? typed[0] : typed;
    const all = enabled(); const from = all.indexOf(document.activeElement) + (same ? 1 : 0);
    const order = [...all.slice(Math.max(from, 0)), ...all.slice(0, Math.max(from, 0))];
    order.find((r) => r.querySelector('.h').textContent.trim().toLowerCase().startsWith(want))?.focus();
  };
  m.addEventListener('keydown', (e) => {
    // Handled keys stop here: Escape must not also close the dialog below, nor letters trigger page shortcuts.
    const handled = () => { e.preventDefault(); e.stopPropagation(); };
    if (e.isComposing) return;
    if (e.key === 'Escape') { handled(); closeMenu(); return; }
    if (e.key === 'Tab') {
      const stops = tabbable(m);   // the search box, and any controls a caller put in
      if (stops.length > (input ? 1 : 0)) {
        const i = stops.indexOf(document.activeElement);
        handled(); stops[(i + (e.shiftKey ? -1 : 1) + stops.length) % stops.length].focus();
      } else { e.stopPropagation(); closeMenu(); }   // the focus is back on the anchor: Tab goes on from there
      return;
    }
    if (input) {
      if (document.activeElement !== input || e.key === 'Home' || e.key === 'End') return;   // Home and End edit the text
      const next = arrowTarget(e, enabled(), current, 'y');
      if (next) { handled(); point(next); }
      else if (e.key === 'Enter' && current) { handled(); current.click(); }
      return;
    }
    if (e.target.closest('input, textarea, select')) return;
    const next = arrowTarget(e, enabled(), document.activeElement, 'y');
    if (next) { handled(); next.focus(); next.scrollIntoView({ block: 'nearest' }); }
    else if (e.key.length === 1 && e.key !== ' ' && !e.ctrlKey && !e.metaKey && !e.altKey) { handled(); typeahead(e.key.toLowerCase()); }
  });

  $('#overlays').append(m);
  const r = anchor.getBoundingClientRect ? anchor.getBoundingClientRect() : { left: anchor.x, right: anchor.x, top: anchor.y, bottom: anchor.y };
  const mw = m.offsetWidth; const mh = m.offsetHeight;
  let left = opts.alignRight ? r.right - mw : r.left;
  left = clamp(left, 8, innerWidth - mw - 8);
  let top = r.bottom + 4;
  if (top + mh > innerHeight - 8 && r.top - mh - 4 > 8) { top = r.top - mh - 4; m.classList.add('up'); }
  top = clamp(top, 8, Math.max(8, innerHeight - mh - 8));
  m.style.left = left + 'px'; m.style.top = top + 'px';
  openMenu = { el: m, anchor };
  if (anchor.setAttribute) { anchor.setAttribute('aria-haspopup', opts.search ? 'listbox' : 'menu'); anchor.setAttribute('aria-expanded', 'true'); }
  setTimeout(() => { if (openMenu && openMenu.el === m) document.addEventListener('mousedown', outside, true); }, 0);
  if (opts.focus !== false) (input || enabled()[0] || m).focus();
  return m;
}
