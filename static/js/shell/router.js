// Hash router with lazily loaded pages. A page module exports mount(root), and optionally show(params) and hide().
// Emits 'route' (the page's internal name) as soon as a page is chosen, before its module has loaded.

import { $, $$, S, api, emit, BOOT } from '../core.js';
import { toastError, closeMenu } from '../ui.js';
import { t } from '../i18n.js';
import { openSettings } from './overlays.js';

export const PAGES = {
  chat: () => import('../pages/chat.js'), agents: () => import('../pages/agents.js'), models: () => import('../pages/models.js'),
  analytics: () => import('../pages/analytics.js'), sessions: () => import('../pages/sessions.js'), compare: () => import('../pages/compare.js'),
  api: () => import('../pages/api.js'), admin: () => import('../pages/admin.js'), create: () => import('../pages/create.js'),
  projects: () => import('../pages/projects.js'), workbench: () => import('../pages/workbench.js'), runs: () => import('../pages/runs.js'),
};
const loaded = {};
let current = null;

// The Code page (the built-in coding agent) is #/code and keeps the internal name `chat` (PAGES.chat, #page-chat,
// data-page="chat"). #/chat… redirects to #/code…. Code works on the host's folders: in server mode only admins see it;
// everyone else starts on Agents, where conversations with an agent live (#/agents/<id>/chat).
export const codeOk = () => !(BOOT.config && BOOT.config.mode === 'server') || !!(BOOT.me && BOOT.me.is_admin);
/** The URL segment of a page (`chat` is shown as `code`). */
export const pageHref = (page) => (page === 'chat' ? 'code' : page);
export const homePath = () => (codeOk() ? '/code' : '/agents');
export function go(path) {
  if (/^\/chat(\/|$)/.test(path)) path = '/code' + path.slice(5);
  if (location.hash === '#' + path) route(); else location.hash = path;
}
/** Start a new task on the Code page, or (without access to Code) open Agents. */
export function newTask() {
  if (!codeOk()) { go('/agents'); return; }
  go('/code'); emit('new-chat');
}
/** Talk to an agent: a custom agent's conversation lives in its entry (#/agents/<id>/chat); 'default' is the Code page. */
export async function chatWith(agentId) {
  if (agentId && agentId !== 'default') { go(`/agents/${encodeURIComponent(agentId)}/chat`); return; }
  newTask();
}

/** Show the page the address asks for. */
export async function route() {
  let parts = location.hash.replace(/^#\/?/, '').split('/');
  if (parts[0] === 'settings') {                              // #/settings/<section>: a link into Settings (the Mac app uses it)
    const section = /^[a-z0-9_-]{1,40}$/.test(parts[1] || '') ? parts[1] : undefined;
    history.replaceState(null, '', '#' + homePath());
    parts = [homePath().slice(1)];
    openSettings({ network: 'lanserve', updates: 'appupdate', about: 'engines' }[section] || section);
  }
  if (parts[0] === 'chat') { parts[0] = 'code'; history.replaceState(null, '', '#/' + parts.join('/')); }
  if (parts[0] === 'code' && parts[1] && !codeOk()) {      // a link to a stored conversation: open it in its agent's entry
    try {
      const c = await api(`/api/chats/${encodeURIComponent(decodeURIComponent(parts[1]))}`);
      if (c.agent_id && c.agent_id !== 'default') parts = ['agents', encodeURIComponent(c.agent_id), 'chat', parts[1]];
    } catch {}
    if (parts[0] === 'agents') history.replaceState(null, '', '#/' + parts.join('/'));
  }
  if (!parts[0] || (parts[0] === 'code' && !codeOk()) || (!PAGES[parts[0]] && parts[0] !== 'code')) {
    parts = [homePath().slice(1)];
    if (location.hash !== '#/' + parts[0]) history.replaceState(null, '', '#/' + parts[0]);
  }
  const page = parts[0] === 'code' ? 'chat' : parts[0];
  const params = parts.slice(1).map(decodeURIComponent);
  closeMenu();
  $$('#pages > .page').forEach((p) => { p.hidden = p.dataset.page !== page; });
  S.page = page;
  emit('route', page);
  document.title = `${t('nav.' + page, null, page === 'chat' ? 'Code' : page[0].toUpperCase() + page.slice(1))} · Astrala`;
  try {
    await pageModule(page);
    if (current && current !== page && loaded[current] && loaded[current].hide) loaded[current].hide();
    current = page;
    if (loaded[page].show) await loaded[page].show(params);
  } catch (e) {
    console.error(e);
    toastError(e);
  }
}
window.addEventListener('hashchange', route);

const mounting = {};
/** Load and mount a page module once, however many callers ask for it at the same time. */
export function pageModule(name) {
  if (!mounting[name]) {
    const root = $(`#page-${name}`);
    root.classList.add('page-loading');
    mounting[name] = (async () => {
      const mod = await PAGES[name]();
      await mod.mount(root);
      loaded[name] = mod;
      root.classList.remove('page-loading');
      return mod;
    })().catch((e) => { delete mounting[name]; root.classList.remove('page-loading'); throw e; });
  }
  return mounting[name];
}
