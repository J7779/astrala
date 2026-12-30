// Settings: the dialog's shell (search, section list, Advanced mode switch, pane). Every section is its own file,
// static/js/settings/<id>.js, loaded the first time Settings opens. Each exports
//   export const section = { id, label, icon, render() -> Node, visible?() -> bool, onMode?(pane), group?, advanced? }
// SECTIONS below decides order, group and which sections Simple mode lists; a section's own group/advanced win.
// When the mode changes, onMode(pane) updates a section in place; a section without it is rendered again.
// A file that fails to load or to render shows its error in the dialog and leaves every other section working.

import { h, icon, S, api, on, put, loadCss } from './core.js';
import { dialog, switchRow } from './ui.js';
import { t, isRtl, currentLanguage } from './i18n.js';
import { isAdvanced, setAdvanced } from './mode.js';
import { changed } from './settings/shell-parts.js';

const GROUPS = [['general', 'General'], ['models', 'Models'], ['tools', 'Tools and agents'], ['system', 'Data and system']];

// advanced: listed in Simple mode only while open, while `inUse` (a value that differs from its default) or while
//   `probe` (asked once per opening) says it matters; `unsure`: also when the probe fails. related: offered at the foot of a section in Simple mode.
// words: extra search terms.
const SECTIONS = [
  { id: 'account', group: 'general', words: 'password two-factor authenticator sign out sessions profile email' },
  { id: 'appearance', group: 'general', related: ['appx'], words: 'theme dark light accent colour color text size language motion' },
  { id: 'appx', group: 'general', advanced: true, words: 'preset density font language motion splash startup navigation tour install app lock passphrase login' },
  { id: 'memory', group: 'general', words: 'remember facts skills slash commands hooks' },
  { id: 'generation', group: 'models', related: ['modelsx', 'media'], words: 'default model reasoning effort thinking system prompt instructions temperature top p top k sampling tokens steps memory budget unload' },
  { id: 'context', group: 'models', advanced: true, inUse: () => changed('auto_compact') || changed('compact_threshold'), words: 'compact summarise summarize window threshold' },
  { id: 'media', group: 'models', advanced: true, inUse: () => changed('media_stt_model') || changed('media_image_model'), words: 'speech dictation whisper transcription read aloud picture' },
  { id: 'modelsx', group: 'models', advanced: true, words: 'ram budget benchmark arena library disk updates templates routing fallback lora adapters battery preload schedule' },
  { id: 'downloads', group: 'models', advanced: true, inUse: () => changed('download_dir') || !!S.settings.has_hf_token, words: 'folder hugging face token cache' },
  { id: 'tools', group: 'tools', related: ['rules', 'mcp'], words: 'ask auto plan approval permission mode working folder directory project rules agents.md subagents' },
  { id: 'rules', group: 'tools', advanced: true, inUse: () => changed('offline'), probe: async () => (await api('/api/rules')).rules.length > 0, unsure: true, words: 'allow deny offline audit log permission' },
  { id: 'mcp', group: 'tools', advanced: true, inUse: () => S.tools.some((x) => x.source !== 'built-in'), words: 'server url bearer token connect' },
  { id: 'mcpx', group: 'tools', advanced: true, probe: async () => { const st = await api('/api/mcpx/state'); return !!((st.serve && st.serve.enabled) || (st.stdio && st.stdio.length) || (st.changed && st.changed.length)); }, words: 'stdio local server pinning limits browser code interpreter' },
  { id: 'connectors', group: 'tools', advanced: true, words: 'vault api key credentials actions' },
  { id: 'selftools', group: 'tools', advanced: true, words: 'astrala manage limits audit' },
  { id: 'devtools', group: 'tools', advanced: true, words: 'workbench git terminal commit files' },
  { id: 'data', group: 'system', related: ['dataops'], words: 'retention export delete clear history app lock passphrase' },
  { id: 'dataops', group: 'system', advanced: true, words: 'archive schedule restore export my data delete my data' },
  { id: 'lanserve', group: 'system', advanced: true, probe: async () => (await api('/api/lanserve')).enabled, words: 'lan wifi phone share published port' },
  { id: 'appupdate', group: 'system', words: 'version check new release' },
  { id: 'license', group: 'system', advanced: true, probe: async () => (await api('/api/license')).required, words: 'license licence seats trial key' },
  { id: 'engines', group: 'system', advanced: true, words: 'components credits attribution llama.cpp runtime' },
  { id: 'about', group: 'system', related: ['engines', 'license'], words: 'version shortcuts help tour what’s new' },
].map((s) => ({ ...s, section: null, error: null, loaded: false, relevant: false }));
const HOME = 'appearance';
const find = (id) => SECTIONS.find((s) => s.id === id);

let current = HOME; let dlg = null; let loading = null; let ready = false; let retries = 0;
const isOpen = () => !!dlg && dlg.el.isConnected;

// ------------------------------------------------------------------ registry
function load(s, query = '') {
  return import(`./settings/${s.id}.js${query}`).then((m) => {
    if (!m.section || typeof m.section.render !== 'function') throw new Error(`settings/${s.id}.js exports no section`);
    s.section = m.section; s.error = null;
  }).catch((e) => { s.error = e; console.error(`Settings section "${s.id}"`, e); }).then(() => { s.loaded = true; });
}
function loadAll() {
  if (!loading) {
    const first = find(current);
    loading = Promise.all([first, ...SECTIONS.filter((s) => s !== first)].map((s) => load(s).then(() => {
      if (!isOpen()) return;
      if (ready) drawNav();
      if (s.id === current) drawPane();
    })));
    // the list appears once and complete, so it does not move under the pointer; a file that hangs cannot hold it back
    Promise.race([loading, new Promise((r) => setTimeout(r, 1500))]).then(() => { ready = true; if (isOpen()) { drawNav(); focusCurrent(); } });
  }
  return loading;
}
/** Ask once per opening whether a hidden section matters now (rules exist, agents served on the network, a licence is needed). */
function probe() {
  for (const s of SECTIONS) {
    if (!s.probe || !available(s) || s.error) continue;
    s.probe().catch(() => !!s.unsure).then((yes) => { if (s.relevant !== !!yes) { s.relevant = !!yes; if (isOpen()) drawNav(); } });
  }
}
/** Loaded and meant for this account and mode of operation. A broken section counts, so that its failure is seen. */
function available(s) {
  if (!s.loaded) return false;
  if (s.error) return true;
  try { return !s.section.visible || !!s.section.visible(); } catch (e) { s.error = e; console.error(e); return true; }
}
const label = (s) => t('settings.' + s.id, null, (s.section && s.section.label) || s.id);
const advanced = (s) => !!((s.section && s.section.advanced) ?? s.advanced);
const groupOf = (s) => (s.section && s.section.group) || s.group;
const listed = (s) => isAdvanced() || !advanced(s) || s.id === current || !!s.error || s.relevant || !!(s.inUse && s.inUse());

// ------------------------------------------------------------------ dialog
export function openSettings(section) {
  if (isOpen()) { if (section) show(section); return; }
  loadCss('/static/css/settings.css');
  if (section) current = section;
  else if (find(current) && !listed({ ...find(current), id: '' })) current = HOME;   // Simple mode starts at a section it lists
  if (!find(current)) current = HOME;

  const search = h('input', { type: 'search', autocomplete: 'off', spellcheck: 'false', oninput: () => { const n = drawNav(); announce(search.value.trim() ? t('settings.matches', { n }, 'Matching sections: {n}') : ''); }, onkeydown: searchKeys });
  const nav = h('nav.settings-nav', { onkeydown: navKeys });
  const mode = h('div.settings-mode', switchRow('Advanced mode', 'Show every setting and page', isAdvanced(), setAdvanced));
  const pane = h('section.settings-pane', { 'aria-labelledby': 'settings-title' });
  const live = h('div.settings-live', { role: 'status', 'aria-live': 'polite' });
  const offMode = on('mode', modeChanged);
  dlg = dialog({ title: 'Settings', iconName: 'settings', size: 'xwide', className: 'settings-dialog', onClose: () => { offMode(); dlg = null; },
    body: h('div.settings', h('div.settings-side', h('label.search.dense.settings-search', icon('search', 's20'), search), nav, mode), pane, live) });
  Object.assign(dlg, { search, nav, pane, live, toggle: mode.querySelector('input'), touched: false });
  dlg.toggle.id = 'settings-advanced';
  dlg.toggle.setAttribute('role', 'switch');
  for (const ev of ['pointerdown', 'keydown']) dlg.el.addEventListener(ev, () => { if (dlg) dlg.touched = true; }, { capture: true, once: true });
  redraw();
  requestAnimationFrame(focusCurrent);
  loadAll().then(() => { if (isOpen()) { drawRelated(); probe(); } });
}
/** Redraw the open Settings dialog (for sections after they change something, and after a language change). */
export const redrawSettings = () => { if (isOpen()) redraw(); };

function redraw() {
  const { search, nav, toggle, pane } = dlg;
  const focused = pane.contains(document.activeElement) ? document.activeElement.id : '';
  search.placeholder = t('settings.search', null, 'Search settings');
  search.setAttribute('aria-label', search.placeholder);
  nav.setAttribute('aria-label', t('settings.sections', null, 'Settings sections'));
  const row = toggle.closest('label');
  row.querySelector('.h').textContent = t('settings.advanced_mode', null, 'Advanced mode');
  row.querySelector('.s').textContent = t('settings.advanced_mode_hint', null, 'Show every setting and page');
  drawNav();
  drawPane();
  if (focused) document.getElementById(focused)?.focus();
}
function show(id) {
  current = find(id) ? id : HOME;
  drawNav();
  drawPane();
}
function modeChanged(value) {
  if (!isOpen()) return;
  dlg.toggle.checked = value;
  const n = drawNav();
  const { pane } = dlg; const top = pane.scrollTop;
  const s = find(current);
  try {
    if (!s.error && s.section && s.section.onMode) s.section.onMode(pane); else drawPane();
  } catch (e) { console.error(e); drawPane(); }
  pane.scrollTop = top;
  announce(value ? t('settings.mode_advanced', { n }, 'Advanced mode is on. Sections listed: {n}') : t('settings.mode_simple', { n }, 'Advanced mode is off. Sections listed: {n}'));
}
function announce(text) { if (dlg) dlg.live.textContent = text; }
/** Start on the open section (not in the search box) until the person does something. */
function focusCurrent() {
  if (!isOpen() || dlg.touched || dlg.pane.contains(document.activeElement)) return;
  dlg.nav.querySelector('[aria-current]')?.focus({ preventScroll: true });
}

// ------------------------------------------------------------------ section list
/** Draws the list and returns how many sections it shows. */
function drawNav() {
  const { nav, search } = dlg;
  if (!ready) { nav.textContent = ''; return 0; }
  const words = search.value.trim().toLowerCase().split(/\s+/).filter(Boolean);
  const matches = (s) => { const text = `${label(s)} ${s.words || ''}`.toLowerCase(); return words.every((w) => text.includes(w)); };
  const items = SECTIONS.filter((s) => available(s) && (words.length ? matches(s) : listed(s)));
  const focused = nav.contains(document.activeElement) ? document.activeElement.dataset.id : null;
  nav.textContent = '';
  for (const [id, name] of GROUPS) {
    const rows = items.filter((s) => groupOf(s) === id);
    if (!rows.length) continue;
    const title = t('settings.group_' + id, null, name);
    put(nav, h('div.settings-group', { role: 'group', 'aria-label': title }, isAdvanced() ? h('div.settings-group-h', { 'aria-hidden': 'true' }, title) : null, rows.map(navItem)));
  }
  if (!items.length && words.length) put(nav, h('div.body-s.muted.settings-none', t('settings.no_match', null, 'Nothing matches')));
  if (focused) nav.querySelector(`[data-id="${focused}"]`)?.focus({ preventScroll: true });
  nav.querySelector('[aria-current]')?.scrollIntoView({ block: 'nearest', inline: 'nearest' });
  return items.length;
}
function navItem(s) {
  const here = s.id === current;
  const note = s.error ? t('settings.unavailable', null, 'Not available') : !isAdvanced() && advanced(s) ? t('settings.advanced_tag', null, 'Advanced') : null;
  return h('button.list-item.dense' + (here ? '.on' : '') + (s.error ? '.err' : ''), { type: 'button', dataset: { id: s.id }, 'aria-current': here ? 'page' : null, onclick: () => show(s.id) },
    icon(s.error ? 'error' : s.section.icon, 's20'), h('span.tx', h('div.h', label(s)), note ? h('div.s', note) : null));
}
const navButtons = () => [...dlg.nav.querySelectorAll('button')];
function navKeys(e) {
  const list = navButtons(); const at = list.indexOf(document.activeElement);
  const side = isRtl(currentLanguage()) ? -1 : 1;
  const step = { ArrowDown: 1, ArrowUp: -1, ArrowRight: side, ArrowLeft: -side }[e.key];
  const to = e.key === 'Home' ? 0 : e.key === 'End' ? list.length - 1 : step && at >= 0 ? (at + step + list.length) % list.length : -1;
  if (to < 0 || !list[to]) return;
  e.preventDefault();
  list[to].focus();
}
function searchKeys(e) {
  const first = navButtons()[0];
  if (e.key === 'Escape' && dlg.search.value) { e.stopPropagation(); e.preventDefault(); dlg.search.value = ''; drawNav(); announce(''); }
  else if (e.key === 'ArrowDown' && first) { e.preventDefault(); first.focus(); }
  else if (e.key === 'Enter' && first && dlg.search.value.trim()) { e.preventDefault(); show(first.dataset.id); }
}

// ------------------------------------------------------------------ pane
function drawPane() {
  const { pane } = dlg;
  let s = find(current);
  if (s.loaded && !available(s)) { current = HOME; s = find(HOME); drawNav(); }   // a link to a section this account does not have
  pane.textContent = '';
  dlg.related = null;
  if (!s.loaded) { put(pane, h('div.muted', t('settings.loading', null, 'Loading…'))); return; }
  let body = null; let error = s.error;
  if (!error) { try { body = s.section.render(); } catch (e) { error = e; console.error(`Settings section "${s.id}"`, e); } }
  dlg.related = h('div.settings-related.simple-only');
  put(pane, h('h3.title-l#settings-title', label(s)), error ? failure(s, error) : body, dlg.related);
  drawRelated();
  pane.scrollTop = 0;
}
function failure(s, error) {
  return h('div.card.outlined.col.gap8.settings-failed', { role: 'alert' },
    h('div.row.gap8', icon('error'), h('div.title-s', t('settings.failed', null, 'This section could not be opened'))),
    h('div.body-s.muted', error.message || String(error)),
    h('div.row', h('button.btn.small.tonal', { type: 'button', onclick: async (e) => {
      e.currentTarget.disabled = true;
      if (s.error) await load(s, `?retry=${++retries}`);   // a new address: browsers remember a module that failed
      if (isOpen()) show(current);
    } }, icon('refresh'), t('settings.retry', null, 'Try again'))));
}
/** Simple mode: a quiet way from a section to the advanced ones that belong to it. */
function drawRelated() {
  const box = dlg.related;
  if (!box) return;
  box.textContent = '';
  const more = (find(current).related || []).map(find).filter((s) => available(s) && !s.error);
  if (more.length) put(box, h('span.body-s.muted', t('settings.related', null, 'More options:')), more.map((s) => h('button.btn.small.text', { type: 'button', onclick: () => { show(s.id); navButtons().find((b) => b.dataset.id === s.id)?.focus(); } }, icon(s.section.icon), label(s))));
}
