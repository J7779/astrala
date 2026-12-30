// Analytics page (#/analytics, #/analytics/<tab>): the stored per-reply metrics, tool events, approvals and downloads.
// Simple mode shows a short overview with a time range; the detailed views stay one step away under “More options”.
// Advanced mode shows every tab, filter and export. The views live in ./analytics/ and load when they are opened.

import { h, icon, api, on, shortModel, put, loadCss } from '../core.js';
import { toastError, menu, select, segmented, emptyState, tabs } from '../ui.js';
import { isAdvanced } from '../mode.js';
import { F, RANGES, IS_ADMIN, IS_SERVER, state, bounds, query, iq, stopCharts, keptFor } from './analytics/shared.js';
import { simpleOverview, fullOverview } from './analytics/overview.js';
import { exportMenu, clearMenu } from './analytics/menus.js';

const TABS = [{ id: 'overview', label: 'Overview', icon: 'monitoring' }, { id: 'performance', label: 'Performance', icon: 'speed' },
  { id: 'usage', label: 'Usage', icon: 'schedule' }, { id: 'cost', label: 'Energy & cost', icon: 'bolt' },
  ...(IS_ADMIN ? [{ id: 'system', label: 'System', icon: 'memory' }] : []),
  ...(IS_SERVER && IS_ADMIN ? [{ id: 'admin', label: 'Admin', icon: 'shield' }] : []),
  { id: 'alerts', label: 'Alerts', icon: 'warning' }];
/** Each exports build(ctx); a view that polls also exports start() and stop(). */
const VIEWS = { performance: () => import('./analytics/performance.js'), usage: () => import('./analytics/usage.js'), cost: () => import('./analytics/cost.js'),
  system: () => import('./analytics/system.js'), admin: () => import('./analytics/admin.js'), alerts: () => import('./analytics/alerts.js') };

let els = {}; let shown = false;
let loadSeq = 0; let viewSeq = 0;   // only the newest answer is drawn
let view = null;                    // the module of the open tab while it is on screen
let filterKey = '';

export async function mount(el) {
  loadCss('/static/css/insights.css');
  els.head = h('header.page-head'); els.banner = h('div.ins-banners'); els.filters = h('div.filter-bar'); els.tabBox = h('div.ins-tabs'); els.body = h('div.analytics');
  put(el, h('div.page-scroll', h('div.page-inner.wide', els.head, els.banner, els.filters, els.tabBox, els.body)));
  drawHead(); drawTabs();
  // The cost and alert forms are left alone when only the look changes: they may hold figures that are not saved yet.
  on('theme', () => { if (shown && state.data && !['cost', 'alerts'].includes(state.tab)) render(); });
  on('mode', () => { drawHead(); drawTabs(); if (!state.data) return; drawFilters(); if (shown) { if (state.tab === 'overview') render(); banners(); } });
  on('data-cleared', () => { if (shown) load(); });
  document.addEventListener('visibilitychange', () => { if (document.hidden) view?.stop?.(); else if (shown) view?.start?.(); });
}
export async function show(params = []) {
  shown = true;
  if (TABS.some((x) => x.id === params[0])) state.tab = params[0];
  drawHead(); drawTabs();
  await load();
}
export function hide() { shown = false; loadSeq += 1; stopView(); }

async function load() {
  const mine = ++loadSeq;
  let data;
  try { data = await api('/api/analytics?' + query()); } catch (e) { if (mine === loadSeq) toastError(e); return; }
  if (mine !== loadSeq) return;
  state.data = data;
  drawFilters(); render(); banners();
}

// ------------------------------------------------------------------ frame
function openTab(id) { state.tab = id; drawTabs(); if (state.data) render(); }

function drawHead() {
  els.head.textContent = '';
  const adv = isAdvanced();
  els.head.classList.toggle('ins-head', !adv);
  put(els.head, h('div.grow', h('h1.headline', 'Analytics'),
    h('p.body-m.muted', adv ? `Every reply, tool call, approval and download is recorded on this server. ${keptFor()}` : `How much you use your models, which ones, and how fast they answer. ${keptFor()}`)),
  adv ? [h('button.btn.tonal', { onclick: (e) => exportMenu(e.currentTarget) }, icon('download'), 'Export'),
    h('button.btn.text.danger', { onclick: (e) => clearMenu(e.currentTarget) }, icon('delete'), 'Clear data')]
    : h('button.icon-btn', { title: 'More options', 'aria-label': 'More options', 'aria-haspopup': 'menu', onclick: (e) => moreMenu(e.currentTarget) }, icon('more_vert')));
}
function moreMenu(anchor) {
  menu(anchor, [{ header: 'Details' }, ...TABS.filter((x) => x.id !== 'overview').map((x) => ({ label: x.label, icon: x.icon, on: state.tab === x.id, run: () => openTab(x.id) })), 'divider',
    { header: 'Your data' }, { label: 'Export…', icon: 'download', run: () => exportMenu(anchor) }, { label: 'Clear data…', icon: 'delete', danger: true, run: () => clearMenu(anchor) }], { alignRight: true });
}
/** Simple mode has no tab bar until a detailed view is open; Overview then leads back. */
function drawTabs() {
  els.tabBox.hidden = !isAdvanced() && state.tab === 'overview';
  if (els.tabs) { els.tabs.set(state.tab); return; }
  put(els.tabBox, els.tabs = tabs(TABS, state.tab, openTab));
}

/** The filters, rebuilt only when what they offer changes, so that a control keeps the focus while the data reloads. */
function drawFilters() {
  const adv = isAdvanced(); const { agents, models } = state.data.filters;
  const key = JSON.stringify([adv, F.range, !!F.agent, !!F.model, agents, models]);
  if (key === filterKey) return;
  filterKey = key;
  const [from, to] = bounds();
  const iso = (ts) => new Date(ts * 1000 - new Date().getTimezoneOffset() * 60000).toISOString().slice(0, 10);
  const ranges = RANGES.map(([value, label]) => ({ value, label, title: `Last ${label}` }));
  if (adv || F.range === 'custom') ranges.push({ value: 'custom', label: 'Custom' });
  const pick = (label, options, value, set) => { const el = select(options, value, (v) => { set(v); load(); }, 'input.dense'); el.setAttribute('aria-label', label); return h('div.filter-sel', el); };
  els.filters.textContent = '';
  put(els.filters,
    segmented(ranges, F.range, (v) => { F.range = v; if (v === 'custom') { F.from = iso(from); F.to = iso(to); } load(); }),
    F.range === 'custom' ? h('div.row.gap8', h('input.input.dense', { type: 'date', value: F.from, 'aria-label': 'From', onchange: (e) => { F.from = e.target.value; load(); } }), h('span.muted', 'to'),
      h('input.input.dense', { type: 'date', value: F.to, 'aria-label': 'To', onchange: (e) => { F.to = e.target.value; load(); } })) : null,
    // a filter that is set keeps showing in Simple mode: it changes every number on the page
    adv || F.agent ? pick('Agent', [{ value: '', label: 'All agents' }, ...agents.map((a) => ({ value: a.id, label: a.name || a.id }))], F.agent, (v) => { F.agent = v; }) : null,
    adv || F.model ? pick('Model', [{ value: '', label: 'All models' }, ...models.map((m) => ({ value: m, label: shortModel(m) }))], F.model, (v) => { F.model = v; }) : null,
    h('span.grow'), h('button.icon-btn', { title: 'Refresh', 'aria-label': 'Refresh', onclick: load }, icon('refresh')));
}

// ------------------------------------------------------------------ the open view
function stopView() { viewSeq += 1; view?.stop?.(); view = null; stopCharts(); }

async function render() {
  stopView();
  const mine = viewSeq; const id = state.tab; const box = els.body;
  box.textContent = '';
  if (id === 'overview') { put(box, isAdvanced() ? fullOverview(state.data) : [simpleOverview(state.data), automation()]); return; }
  put(box, h('div.ins-loading.body-m.muted', 'Loading…'));
  try {
    const mod = await VIEWS[id]();
    const node = await mod.build({ redraw: () => { if (shown && state.tab === id) render(); }, banners });
    if (mine !== viewSeq) return;
    box.textContent = ''; put(box, node);
    view = mod;
    if (!document.hidden) mod.start?.();
  } catch (e) { if (mine === viewSeq) { box.textContent = ''; put(box, emptyState('error', 'Could not load this view', e.message)); } }
}

/** Simple mode: one line about the alerts and reports that run on their own, leading to where they are set. */
function automation() {
  const box = h('div.ins-auto', { hidden: true });
  Promise.all([api('/api/insights/alerts'), IS_ADMIN ? api('/api/insights/reports/schedule') : null]).then(([a, sch]) => {
    const n = a.alerts.filter((x) => x.enabled).length;
    const parts = [n ? `${n} alert${n === 1 ? '' : 's'} on` : '', sch && sch.frequency !== 'off' ? `${sch.frequency} usage report` : ''].filter(Boolean);
    if (!parts.length) return;
    box.hidden = false;
    put(box, h('button.btn.text', { onclick: () => openTab('alerts') }, icon('schedule'), `Running on its own: ${parts.join(', ')}`));
  }).catch(() => {});
  return box;
}

/** Firing alerts, and in Simple mode the accounts close to their daily limit (Advanced mode has them in Admin). */
let bannerSeq = 0;
async function banners() {
  const mine = ++bannerSeq;
  const [act, quotas] = await Promise.all([api('/api/insights/alerts/active').then((r) => r.active).catch(() => null),
    IS_SERVER && IS_ADMIN && !isAdvanced() ? api('/api/insights/admin/usage?' + iq()).then((r) => r.quotas).catch(() => []) : []]);
  if (mine !== bannerSeq || !act) return;
  const near = quotas.filter((x) => x.share >= 0.9);
  const banner = (title, text, id) => h('div.ins-banner', { role: 'status' }, icon('warning'), h('div.grow', h('b', title), h('div.body-s', text)),
    h('button.btn.text.small', { onclick: () => openTab(id) }, 'Open'));
  els.banner.textContent = '';
  put(els.banner,
    act.length ? banner(`${act.length} alert${act.length === 1 ? '' : 's'} firing`, act.slice(0, 3).map((x) => x.message).join(' · '), 'alerts') : null,
    near.length ? banner(`${near.length} account${near.length === 1 ? ' is' : 's are'} close to the daily limit`, near.slice(0, 3).map((x) => `${x.label}: ${Math.round(x.share * 100)}%`).join(' · '), 'admin') : null);
}
