// API page (#/api, or #/api/keys|usage|log|connect): point other tools at Astrala. Simple mode is one view: your keys
// and one snippet to connect a tool. Advanced mode (or "More options") has a tab each for keys with limits and
// aliases, usage per key and day, the request log, and every setup snippet. One module per view in ./api/.

import { h, icon, put, loadCss, on } from '../core.js';
import { toastError, tabs } from '../ui.js';
import { isAdvanced } from '../mode.js';
import { isServer, page } from './api/shared.js';
import { renderKeys, renderAliases } from './api/keys.js';
import { renderUsage, renderLog, stopTimer } from './api/activity.js';
import { renderConnect, renderConnectOne } from './api/connect.js';

const TABS = [{ id: 'keys', label: 'Keys', icon: 'key', render: renderKeys }, { id: 'usage', label: 'Usage', icon: 'bar_chart', render: renderUsage },
  { id: 'log', label: 'Request log', icon: 'article', render: renderLog }, { id: 'connect', label: 'Connect', icon: 'code', render: renderConnect }];
let body; let bar; let moreBtn; let tab = 'keys';
let more = false;   // Simple mode with the tabs opened, by "More options" or a link to one of them

export async function mount(root) {
  loadCss('/static/css/api.css');
  page.redraw = render;
  body = h('div.api-body');
  bar = tabs(TABS, tab, (id) => { tab = id; render(); });
  moreBtn = h('button.btn.text.simple-only', { onclick: () => { more = !more; render(); } }, icon('tune'), h('span'));
  put(root, h('div.page-scroll', h('div.page-inner.api-page',
    h('header.page-head', h('div.grow', h('div.row', h('h1.headline.grow', 'API'), moreBtn),
      h('p.body-m.muted', h('span.adv-only', 'Point other tools at Astrala: OpenAI-, Anthropic- and Ollama-compatible endpoints. '),
        h('span.simple-only', 'Use your models in other apps and scripts. '),
        isServer() ? 'Tools sign in with a personal API key.' : 'On this computer no key is needed; a key gives a tool its own limits and usage line.'))),
    bar, body)));
  on('mode', () => { if (!root.hidden) render(); });
}
export async function show(params = []) {
  if (TABS.some((x) => x.id === params[0])) { tab = params[0]; more = true; bar.set(tab); }
  await render();
}
export function hide() { stopTimer(); }

async function render() {
  stopTimer();
  // Every drawing gets its own element, so a slow answer for a view that was left lands nowhere.
  const pane = h('div.api-body'); body.replaceWith(pane); body = pane;
  const full = page.full = isAdvanced() || more;
  bar.hidden = !full;
  moreBtn.lastChild.textContent = more ? 'Fewer options' : 'More options';
  moreBtn.setAttribute('aria-expanded', String(more));
  try {
    if (full) await TABS.find((x) => x.id === tab).render(pane);
    else { await renderKeys(pane); await renderConnectOne(pane); renderAliases(pane); }
  } catch (e) { toastError(e); }
}
