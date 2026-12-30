// Agent Studio → Actions: HTTP actions this agent can call, other agents it may hand questions to, and triggers that
// run it. The dialogs (editor, test runner, OpenAPI import) are in action-dialogs.js, triggers in triggers.js.
// Every row says which credentials an action uses and whether it asks first, in both modes.
// Backend: astrala/features/actions.py (/api/actions/agents/{id}, /api/actions/items/…, /api/actions/triggers/…).

import { h, icon, api, put, loadCss } from '../../core.js';
import { toast, toastError, confirmDialog, emptyState } from '../../ui.js';
import { connectionDialog } from '../../settings/connectors.js';
import { onMode, advPart, refreshParts } from './mode-view.js';
import { actionDialog, testDialog, importDialog, credentials } from './action-dialogs.js';
import { triggersCard } from './triggers.js';

export const tab = {
  id: 'actions', label: 'Actions', icon: 'bolt',
  async render(el, A, ctx) {
    loadCss('/static/css/actions.css');
    const st = { A, ctx, el };
    st.redraw = () => draw(st);
    await draw(st);
    onMode('actions', el, () => refreshParts(el));
  },
};

async function draw(st) {
  const { el, A } = st;
  let d;
  try { d = await api(`/api/actions/agents/${A.id}`); } catch (e) {
    el.textContent = '';
    put(el, emptyState('lock', 'Actions unavailable', e.message || 'You cannot edit this agent\'s actions.'));
    return;
  }
  st.d = d;
  el.textContent = '';
  const toolsList = Array.isArray(A.tools) ? A.tools : null;
  const missing = (name, has) => has && toolsList && !toolsList.includes(name);
  put(el, h('div.col.gap16.act-tab',
    h('p.body-m.muted', 'Let this agent call web APIs, ask your other agents, and run on its own. Credentials stay in Settings → Connections & secrets; the agent only ever sees results.'),
    missing('call_action', d.actions.length) || missing('ask_agent', d.handoffs.length) ? h('div.banner.warn', icon('warning'),
      h('div.grow', 'This agent has a fixed tool list without ', h('b', 'call_action'), ' / ', h('b', 'ask_agent'), '. Add them so it can use what is set up here.'),
      h('button.btn.text', { onclick: async () => {
        for (const n of ['call_action', 'ask_agent']) if (!A.tools.includes(n)) A.tools.push(n);
        if (await st.ctx.save(true)) st.ctx.reload();   // saving replaces the agent object
      } }, 'Add')) : null,
    actionsCard(st),
    advPart(handoffCard(st), () => d.candidates.length > 0),
    advPart(triggersCard(st), () => d.triggers.length > 0)));   // triggers run unattended: never out of sight once there is one
}

// ------------------------------------------------------------------ actions
/** Add a connection; with `then`, go straight on to the first action for it. */
function connect(st, then = false) {
  const before = new Set(st.d.connections.map((c) => c.id));
  connectionDialog(null, async () => {
    await st.redraw();
    const added = st.d.connections.find((c) => !before.has(c.id));
    if (then && added) actionDialog(st, null, added.id);
  });
}

function actionRow(st, a) {
  const conn = st.d.connections.find((c) => c.id === a.connection_id);
  return h('div.list-item.static.act-row',
    h('span.chip.small.static.act-method', { 'data-m': a.method }, a.method),
    h('span.tx', h('div.h.mono', a.name, a.enabled ? null : h('span.chip.small.static', 'off')),
      h('div.s.ellipsis.adv-only', a.path),
      a.description ? h('div.s.ellipsis.simple-only', a.description) : null,
      h('div.s.act-perm', `${conn ? `${conn.name}, ${credentials(conn)}` : 'missing connection'} · ${a.needs_approval ? 'asks first' : 'runs without asking'}`)),
    h('button.icon-btn.small', { title: `Test ${a.name}`, 'aria-label': `Test ${a.name}`, onclick: () => testDialog(a) }, icon('play_arrow')),
    h('button.icon-btn.small', { title: `Edit ${a.name}`, 'aria-label': `Edit ${a.name}`, onclick: () => actionDialog(st, a) }, icon('edit')),
    h('button.icon-btn.small.danger', { title: `Delete ${a.name}`, 'aria-label': `Delete ${a.name}`, onclick: async () => {
      if (!(await confirmDialog({ title: `Delete ${a.name}?`, message: 'The agent will no longer be able to call it.', confirm: 'Delete', danger: true }))) return;
      try { await api(`/api/actions/items/${a.id}`, 'DELETE'); draw(st); } catch (e) { toastError(e); }
    } }, icon('delete')));
}

function actionsCard(st) {
  const { d } = st;
  const noConn = !d.connections.length;
  return h('section.card.outlined.col.gap8',
    h('div.row.wrap', h('h3.title-m.grow', 'HTTP actions'),
      noConn && !d.actions.length ? null : h('button.btn.text', { title: 'Add a connection: a service\'s address and how to sign in', onclick: () => connect(st) }, icon('link'), 'Connection'),
      h('button.btn.text.adv-only', { disabled: noConn, onclick: () => importDialog(st) }, icon('file_upload'), 'Import OpenAPI'),
      noConn ? null : h('button.btn.tonal', { onclick: () => actionDialog(st, null) }, icon('add'), 'New action')),
    d.actions.length ? h('div.col.gap4', d.actions.map((a) => actionRow(st, a)))
      : noConn ? emptyState('link', 'Connect a service', 'Give the address of its API and how to sign in. Then say what the agent may do with it.', h('button.btn.filled', { onclick: () => connect(st, true) }, icon('add'), 'Connect a service'))
        : h('div.muted.body-m', 'No actions yet. An action is one thing the agent may do with a connected service, such as “search issues”.'));
}

// ------------------------------------------------------------------ handoff
function handoffCard(st) {
  const { d, A } = st;
  const chosen = new Set(d.handoffs);
  const chips = d.candidates.map((c) => {
    const b = h('button.chip' + (chosen.has(c.id) ? '.on' : ''), { type: 'button', 'aria-pressed': String(chosen.has(c.id)), title: c.description || c.name,
      onclick: () => { chosen.has(c.id) ? chosen.delete(c.id) : chosen.add(c.id); b.classList.toggle('on'); b.setAttribute('aria-pressed', String(chosen.has(c.id))); } },
    icon('smart_toy'), c.name);
    return b;
  });
  return h('section.card.outlined.col.gap8',
    h('div.row', h('h3.title-m.grow', 'Ask other agents'),
      d.candidates.length ? h('button.btn.tonal', { onclick: async () => {
        try { await api(`/api/actions/agents/${A.id}/handoffs`, 'PUT', { targets: [...chosen] }); toast('Saved'); draw(st); } catch (e) { toastError(e); }
      } }, 'Save') : null),
    h('p.body-s.muted', 'This agent can hand a question to these agents (yours, or shared with you). They answer with their own instructions and tools; you see their work nested in the chat.'),
    chips.length ? h('div.row.wrap.gap8', chips) : h('div.muted.body-m', 'You have no other agents yet.'));
}
