// Small Material 3 component helpers: dialogs, menus, snackbars, fields, tabs.

import { $, h, icon, clamp, put, num, ctxShort } from './core.js';

const overlays = () => $('#overlays');

// ------------------------------------------------------------------ snackbar
export function toast(message, opts = {}) {
  const bar = h('div.snackbar' + (opts.error ? '.err' : ''), h('span.grow', message));
  let timer;
  const close = () => { clearTimeout(timer); bar.remove(); };
  if (opts.action) put(bar, h('button.btn.text', { onclick: () => { close(); opts.action.run(); } }, opts.action.label));
  put(bar, h('button.icon-btn.small', { onclick: close, title: 'Dismiss', style: { color: 'inherit' } }, icon('close')));
  $('#snackbars').append(bar);
  timer = setTimeout(close, opts.duration || (opts.error ? 8000 : 4500));
  return close;
}
export const toastError = (e) => toast(e?.message || String(e), { error: true });

// ------------------------------------------------------------------ dialog
const dialogStack = [];
export function dialog({ title, iconName, body, actions = [], size = '', onClose, dismissable = true, className = '' }) {
  const scrim = h('div.scrim', { role: 'presentation' });
  const box = h('div.dialog' + (size ? '.' + size : '') + (className ? '.' + className : ''), { role: 'dialog', 'aria-modal': 'true', 'aria-label': title || 'Dialog' });
  const prevFocus = document.activeElement;
  const api = {
    el: box, scrim,
    close(result) {
      if (!scrim.isConnected) return;
      scrim.remove();
      dialogStack.splice(dialogStack.indexOf(api), 1);
      if (prevFocus && prevFocus.focus) try { prevFocus.focus(); } catch {}
      if (onClose) onClose(result);
    },
    dismissable,
  };
  const head = h('header', iconName ? icon(iconName, 'hero') : null, h('h2', title || ''),
    dismissable ? h('button.icon-btn', { title: 'Close', onclick: () => api.close() }, icon('close')) : null);
  const content = h('div.body', body);
  const foot = actions.length ? h('footer', actions.map((a) => {
    if (a === 'spacer') return h('span.grow');
    if (a instanceof Node) return a;
    return h('button.btn.' + (a.kind || 'text') + (a.danger ? '.danger' : ''), { onclick: () => a.run ? a.run(api) : api.close(a.value), disabled: a.disabled }, a.icon ? icon(a.icon) : null, a.label);
  })) : null;
  put(box, head, content, foot || '');
  api.body = content; api.footer = foot; api.header = head;
  put(scrim, box);
  scrim.addEventListener('mousedown', (e) => { if (e.target === scrim && dismissable) api.close(); });
  overlays().append(scrim);
  dialogStack.push(api);
  requestAnimationFrame(() => { const f = box.querySelector('[autofocus], input:not([type=hidden]), textarea, select, .body button'); if (f) f.focus(); });
  return api;
}
export const topDialog = () => dialogStack[dialogStack.length - 1];

export function confirmDialog({ title, message, confirm = 'Confirm', danger = false, iconName, extra }) {
  return new Promise((resolve) => {
    let done = false;
    const d = dialog({
      title, iconName: iconName || (danger ? 'warning' : 'help'),
      body: h('div.col', typeof message === 'string' ? h('p.body-m', { style: { whiteSpace: 'pre-line' } }, message) : message, extra || null),
      actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: confirm, kind: 'filled', danger, run: (x) => { done = true; x.close(); resolve(true); } }],
      onClose: () => { if (!done) resolve(false); },
    });
    d.el.addEventListener('keydown', (e) => { if (e.key === 'Enter' && !e.shiftKey && e.target.tagName !== 'TEXTAREA') { e.preventDefault(); done = true; d.close(); resolve(true); } });
  });
}

export function promptDialog({ title, label, value = '', placeholder = '', confirm = 'Save', multiline = false, help, iconName }) {
  return new Promise((resolve) => {
    let done = false;
    const input = multiline ? h('textarea', { rows: 8, placeholder }, value) : h('input', { type: 'text', value, placeholder });
    if (multiline) input.value = value;
    const ok = (x) => { done = true; x.close(); resolve(input.value); };
    const d = dialog({
      title, iconName, body: h('label.field', label ? h('span.lab', label) : null, input, help ? h('span.help', help) : null),
      actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: confirm, kind: 'filled', run: ok }],
      onClose: () => { if (!done) resolve(null); },
    });
    if (!multiline) input.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); ok(d); } });
    setTimeout(() => { input.focus(); if (!multiline) input.select(); }, 30);
  });
}

// ------------------------------------------------------------------ menu
let openMenu = null;
export function closeMenu() { if (openMenu) { openMenu.remove(); openMenu = null; document.removeEventListener('mousedown', outside, true); } }
function outside(e) { if (openMenu && !openMenu.contains(e.target)) closeMenu(); }

/** items: [{label, sub, icon, run, on, danger, disabled, trailing, extra} | {header} | 'divider' | Node] */
export function menu(anchor, items, opts = {}) {
  closeMenu();
  const m = h('div.menu', { role: 'menu' });
  if (opts.width) m.style.width = opts.width + 'px';
  let rows = [];
  const render = (filter = '') => {
    [...m.querySelectorAll('.mi, .mh, hr')].forEach((n) => n.remove());
    rows = [];
    const f = filter.trim().toLowerCase();
    let lastHeader = null; let pendingDivider = false;
    for (const it of items) {
      if (it === 'divider') { pendingDivider = true; continue; }
      if (it instanceof Node) { put(m, it); continue; }
      if (it.header) { lastHeader = it; continue; }
      if (f && !(`${it.label} ${it.sub || ''} ${it.keywords || ''}`.toLowerCase().includes(f))) continue;
      if (pendingDivider && rows.length) put(m, h('hr'));
      pendingDivider = false;
      if (lastHeader) { put(m, h('div.mh', lastHeader.icon ? icon(lastHeader.icon, 's16') : null, lastHeader.header, lastHeader.trailing || null)); lastHeader = null; }
      const row = h('button.mi' + (it.on ? '.on' : '') + (it.danger ? '.danger' : ''), { role: 'menuitem', disabled: it.disabled, title: it.title || null,
        onclick: () => { if (!it.keepOpen) closeMenu(); it.run && it.run(); } },
        it.avatar || (it.icon ? icon(it.icon) : null),
        h('span.tx', h('div.h', it.label), it.sub ? h('div.s', it.sub) : null, it.extra || null), it.trailing || null);
      put(m, row); rows.push(row);
    }
    if (!rows.length) put(m, h('div.mh', opts.empty || 'Nothing matches'));
  };
  if (opts.search) {
    const box = h('div.msearch', h('div.search.dense', icon('search', 's20'), h('input', { type: 'search', placeholder: opts.search, oninput: (e) => { render(e.target.value); sel = -1; } })));
    put(m, box);
  }
  render();
  let sel = -1;
  m.addEventListener('keydown', (e) => {
    if (e.key === 'Escape') { closeMenu(); anchor && anchor.focus && anchor.focus(); }
    else if (e.key === 'ArrowDown' || e.key === 'ArrowUp') {
      e.preventDefault();
      sel = clamp(sel + (e.key === 'ArrowDown' ? 1 : -1), 0, rows.length - 1);
      rows.forEach((r, i) => r.classList.toggle('sel', i === sel));
      rows[sel] && rows[sel].scrollIntoView({ block: 'nearest' });
    } else if (e.key === 'Enter' && sel >= 0) { e.preventDefault(); rows[sel].click(); }
  });
  overlays().append(m);
  const r = anchor.getBoundingClientRect ? anchor.getBoundingClientRect() : { left: anchor.x, right: anchor.x, top: anchor.y, bottom: anchor.y };
  const mw = m.offsetWidth; const mh = m.offsetHeight;
  let left = opts.alignRight ? r.right - mw : r.left;
  left = clamp(left, 8, innerWidth - mw - 8);
  let top = r.bottom + 4;
  if (top + mh > innerHeight - 8 && r.top - mh - 4 > 8) { top = r.top - mh - 4; m.classList.add('up'); }
  top = clamp(top, 8, Math.max(8, innerHeight - mh - 8));
  m.style.left = left + 'px'; m.style.top = top + 'px';
  openMenu = m;
  setTimeout(() => document.addEventListener('mousedown', outside, true), 0);
  const first = m.querySelector('input') || rows[0];
  if (first && opts.focus !== false) first.focus();
  return m;
}

// ------------------------------------------------------------------ form bits
export function field(label, control, help) {
  return h('label.field', label ? h('span.lab', label) : null, control, help ? h('span.help', help) : null);
}
export function switchEl(checked, onChange, opts = {}) {
  const input = h('input', { type: 'checkbox', checked: !!checked, disabled: opts.disabled, 'aria-label': opts.label || null, onchange: (e) => onChange && onChange(e.target.checked, e) });
  const el = h('span.switch' + (opts.small ? '.small' : ''), input, h('span.track'), h('span.thumb'));
  el.input = input;
  return el;
}
export function switchRow(label, sub, checked, onChange, opts) {
  return h('label.list-item.static', { style: { cursor: 'pointer', paddingLeft: '4px', paddingRight: '4px' } },
    h('span.tx', h('div.h', { style: { whiteSpace: 'normal' } }, label), sub ? h('div.s', { style: { whiteSpace: 'normal' } }, sub) : null), switchEl(checked, onChange, opts));
}
export function segmented(options, value, onChange, cls = '') {
  const el = h('div.seg' + (cls ? '.' + cls : ''), { role: 'radiogroup' });
  const set = (v) => { el.value = v; [...el.children].forEach((b) => { b.classList.toggle('on', b.dataset.v === String(v)); b.setAttribute('aria-checked', b.dataset.v === String(v)); }); };
  for (const o of options) {
    put(el, h('button', { type: 'button', role: 'radio', dataset: { v: o.value }, title: o.title || null,
      onclick: async () => { if (el.value === o.value) return; if (onChange && (await onChange(o.value)) === false) return; set(o.value); } },
    o.icon ? icon(o.icon) : null, o.label));
  }
  set(value);
  el.set = set;
  return el;
}
export function tabs(items, active, onChange) {
  const bar = h('div.tabs', { role: 'tablist' });
  const set = (id) => { bar.value = id; [...bar.children].forEach((t) => t.classList.toggle('on', t.dataset.id === id)); };
  for (const it of items) {
    put(bar, h('button.tab', { role: 'tab', dataset: { id: it.id }, onclick: () => { set(it.id); onChange(it.id); } },
      it.icon ? icon(it.icon) : null, it.label, it.count != null ? h('span.count', String(it.count)) : null));
  }
  set(active);
  bar.set = set;
  return bar;
}
export function select(options, value, onChange, cls = '') {
  const el = h('select' + (cls ? '.' + cls : ''), { onchange: (e) => onChange && onChange(e.target.value) });
  for (const o of options) {
    const opt = typeof o === 'string' ? { value: o, label: o || '(default)' } : o;
    put(el, h('option', { value: opt.value, selected: String(opt.value) === String(value ?? '') }, opt.label));
  }
  return el;
}
export function progress(fraction, cls = '') {
  const bar = h('div.linear' + (cls ? '.' + cls : '') + (fraction == null ? '.indeterminate' : ''), h('i'));
  bar.set = (f) => { bar.classList.toggle('indeterminate', f == null); bar.firstChild.style.width = f == null ? '' : `${clamp(f, 0, 1) * 100}%`; };
  bar.set(fraction);
  return bar;
}
export function avatar(agent, size = '') {
  const a = agent || {};
  return h('span.avatar' + (size ? '.' + size : ''), { style: { background: a.color || 'var(--primary)' } }, icon(a.icon || 'smart_toy', 'fill'));
}
/** Small chips for what a model can do, from its `capabilities`. Unknown (null) and missing abilities get no chip. */
export function capChips(caps) {
  if (!caps) return [];
  const r = caps.reasoning || {};
  const chip = (ic, label, title) => h('span.chip.small.static.cap', { title }, ic ? icon(ic) : null, label);
  const levels = (r.levels || []).map((lv) => (lv === 'none' ? 'off' : lv)).join(', ');
  const think = !r.supported ? null : r.mode === 'always' ? 'Thinking: always on, it cannot be switched off' : r.mode === 'effort' ? `Thinking: levels ${levels || 'low, medium, high'}` : 'Thinking: can be switched on or off';
  return [think ? chip('psychology', 'Thinking', think) : null,
    caps.tools === true ? chip('build', 'Tools', 'Can call tools') : null,
    caps.vision === true ? chip('visibility', 'Vision', 'Can read images') : null,
    caps.audio === true ? chip('mic', 'Audio', 'Can listen to audio') : null,
    caps.context_max ? chip('', ctxShort(caps.context_max), `Context window: up to ${num(caps.context_max)} tokens${caps.context_default && caps.context_default !== caps.context_max ? ` (${num(caps.context_default)} by default)` : ''}`) : null,
  ].filter(Boolean);
}
export function emptyState(iconName, title, text, action) {
  return h('div.empty', icon(iconName), h('div.title-m', { style: { color: 'var(--on-surface)' } }, title), text ? h('div.body-m', { style: { maxWidth: '46ch' } }, text) : null, action || null);
}
