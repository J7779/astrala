// Small pieces shared by the Settings sections in this folder: a section that loads, fails visibly and redraws without
// losing what was typed; cards, rows and disclosures; and the audit table. Styles: css/settings-parts.css.

import { h, icon, api, BOOT, put, loadCss } from '../core.js';
import { toast, toastError, confirmDialog, emptyState } from '../ui.js';
import { isAdvanced } from '../mode.js';

export const isServer = () => (BOOT.config || {}).mode === 'server';
export const isAdmin = () => !isServer() || !!(BOOT.me && (BOOT.me.role === 'admin' || BOOT.me.is_admin));

export const loading = () => h('div.muted', { role: 'status' }, 'Loading…');
/** Shown in place of content that could not be loaded. */
export const failed = (error, retry) => h('div.banner.err', { role: 'alert' }, icon('error'), h('div.grow', error?.message || String(error)),
  retry ? h('button.btn.small.text', { onclick: retry }, icon('refresh'), 'Try again') : null);

/** Run an action, say what happened, and return whether it worked. */
export async function attempt(fn, done) {
  try { await fn(); if (done) toast(done); return true; } catch (e) { toastError(e); return false; }
}

// ------------------------------------------------------------------ a section, and what is typed in it
const first = new WeakMap();   // field → the value it was drawn with
const valueOf = (n) => (n.tagName === 'DETAILS' ? n.open : n.type === 'checkbox' ? n.checked : n.value);
const setValue = (n, v) => { if (n.tagName === 'DETAILS') n.open = v; else if (n.type === 'checkbox') n.checked = v; else n.value = v; };
const kept = (root) => [...root.querySelectorAll('[data-keep]')];

/** Mark a field or <details> so that a redraw of its section keeps what the person changed in it. */
export function keep(key, node) { node.dataset.keep = key; first.set(node, valueOf(node)); return node; }
/** What is in these fields has been saved: the next redraw shows the server's values again. */
export function settle(root, prefix) { for (const n of kept(root)) if (n.dataset.keep.startsWith(prefix)) first.set(n, valueOf(n)); }

/**
 * A section whose content is `await build(view)` (nodes). It shows loading and errors (with "Try again"), ignores late
 * answers, and redraws in place when the mode changes (onMode); fields marked with keep() survive a redraw.
 */
export function sectionView({ cls, css = [], build }) {
  let root = null; let drawn = null; let turn = 0;
  const typed = new Map();
  const collect = (el) => { for (const n of kept(el)) if (valueOf(n) !== first.get(n)) typed.set(n.dataset.keep, valueOf(n)); };
  const view = {
    get root() { return root; },
    render() {
      for (const name of ['settings-parts', ...css]) loadCss(`/static/css/${name}.css`);
      typed.clear();
      root = h(`div.col.gap16.${cls}`, loading());
      view.refresh();
      return root;
    },
    /** Called by the Settings shell (settings.js) when Simple/Advanced mode changes. */
    onMode() { if (drawn !== isAdvanced()) view.refresh(); },
    /** Load and draw again. keepInput: false after a form was saved, so it comes back empty. */
    async refresh({ keepInput = true } = {}) {
      const el = root; const mine = ++turn;
      drawn = isAdvanced();
      let nodes; let ok = true;
      try { nodes = await build(view); } catch (e) { ok = false; nodes = failed(e, () => view.refresh()); }
      if (el !== root || mine !== turn) return;
      if (keepInput) collect(el); else typed.clear();
      const active = el.contains(document.activeElement) ? document.activeElement : null;
      const name = active && (active.dataset.keep || active.getAttribute('aria-label'));
      el.replaceChildren(); put(el, nodes);
      if (ok) { for (const n of kept(el)) if (typed.has(n.dataset.keep)) setValue(n, typed.get(n.dataset.keep)); typed.clear(); }
      if (name) [...el.querySelectorAll('[data-keep], [aria-label]')].find((n) => (n.dataset.keep || n.getAttribute('aria-label')) === name)?.focus({ preventScroll: true });
    },
  };
  return view;
}

// ------------------------------------------------------------------ layout
/** The one plain line a section opens with. */
export const intro = (...text) => h('p.body-m.muted.sp-intro', ...text);

/** A titled card: { title, sub, action (a button in the heading row), part (data-part), cls }. */
export function card({ title, sub, action, part, cls = '' }, ...kids) {
  return h('section.card.outlined.col.gap8' + (cls ? '.' + cls : ''), part ? { 'data-part': part } : null,
    h('div.row.gap8.sp-head', h('h4.title-s.grow', title), action || null), sub ? h('p.body-s.muted.sp-sub', sub) : null, ...kids);
}

/** A disclosure. `open` is how it starts; a redraw keeps what the person chose. */
export const more = (key, label, kids, { open = false, cls = '' } = {}) => keep(`more.${key}`,
  h('details.sp-more' + (cls ? '.' + cls : ''), { open }, h('summary', icon('chevron_right', 's20'), h('span', label)), h('div.col.gap12.sp-more-body', kids)));

/**
 * The parts few people need. Advanced mode shows them all; Simple mode puts them behind one "More options", apart from
 * those whose `show` is true (a value that differs from its default). parts: node | [node, show]
 */
export function rest(key, ...parts) {
  const all = parts.filter(Boolean).map((p) => (Array.isArray(p) ? p : [p, false])).filter(([node]) => node);
  if (isAdvanced()) return all.map(([node]) => node);
  const hidden = all.filter(([, show]) => !show).map(([node]) => node);
  return [...all.filter(([, show]) => show).map(([node]) => node), hidden.length ? more(key, 'More options', hidden) : null];
}

// ------------------------------------------------------------------ rows and buttons
export const iconBtn = (name, label, run, { title = label, cls = '' } = {}) => h('button.icon-btn' + cls, { title, 'aria-label': label, onclick: run }, icon(name));

/** A delete button that asks first. `ask`: { title, message, confirm }. */
export const removeBtn = (label, ask, run, opts) => iconBtn('delete', label, async () => {
  if (await confirmDialog({ confirm: 'Delete', danger: true, ...ask })) attempt(run);
}, opts);

/** One entry of a list: icon, name, a line of details, buttons. */
export const itemRow = (iconName, title, sub, ...actions) => h('div.list-item.static.dense', h('span.lead', icon(iconName)),
  h('span.tx', h('div.h', title), h('div.s', sub)), ...actions);

/** A small switch that goes back when the change is refused. */
export function toggle(value, change, label) {
  const input = h('input', { type: 'checkbox', checked: value, 'aria-label': label,
    onchange: async (e) => { const v = e.target.checked; if (!(await attempt(() => change(v)))) input.checked = !v; } });
  return h('span.switch.small', input, h('span.track'), h('span.thumb'));
}

export const pill = (text, good, title) => h('span.sp-pill' + (good ? '.ok' : '.bad'), { title: title || null }, text);

// ------------------------------------------------------------------ audit table
export const fmtTime = (ts) => new Date(ts * 1000).toLocaleString();

/**
 * A paged log. `filters` is an object kept by the caller (empty values are not sent); columns(res) gives the headings,
 * row(r, res) the cells, hasMore(res) says whether there is another page. Returns { nodes, load(reset) }.
 */
export function auditLog({ cls, url, page = 50, filters, columns, row, hasMore, empty }) {
  let rows = []; let turn = 0;
  const wrap = h(`div.sp-table-wrap.${cls}-audit`, loading());
  const next = h(`button.btn.text.${cls}-more`, { hidden: true, onclick: () => load(false) }, 'Load more');
  async function load(reset) {
    const mine = ++turn;
    if (reset) rows = [];
    const params = new URLSearchParams({ limit: page, offset: rows.length });
    for (const [k, v] of Object.entries(filters)) if (v) params.set(k, v);
    let res;
    try { res = await api(`${url}?${params}`); } catch (e) {
      if (mine !== turn) return;
      if (rows.length) toastError(e); else { wrap.replaceChildren(failed(e, () => load(true))); next.hidden = true; }
      return;
    }
    if (mine !== turn) return;
    rows.push(...res.rows);
    wrap.replaceChildren(!rows.length
      ? (Object.values(filters).some(Boolean) ? emptyState('filter_list', 'Nothing matches', 'Change or clear the filters above.') : emptyState('history', ...empty))
      : h('table.sp-table', h('thead', h('tr', columns(res).map((c) => h('th', { scope: 'col' }, c)))), h('tbody', rows.map((r) => h('tr', row(r, res))))));
    next.hidden = !hasMore(res);
  }
  return { nodes: [wrap, next], load };
}
/** The filter row above an audit table: always there in Advanced mode, and whenever a filter is set. */
export const filterRow = (filters, ...controls) => (isAdvanced() || Object.values(filters).some(Boolean)
  ? h('div.sp-line', icon('filter_list'), ...controls) : null);
