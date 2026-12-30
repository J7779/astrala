// A stored conversation with an agent (#/agents/<id>/chat[/<chat id>], seam 2): the chat page's own UI
// (chat.js embedAgentChat) with an Activity map beside it. It is all that accounts without edit rights get.

import { h, icon, on, put, loadCss } from '../../core.js';
import { avatar, emptyState, toast, toastError } from '../../ui.js';
import { canEdit, chatWith, go } from './access.js';

let chatMod = null; let hosted = false; let off = [];

/** Give the chat UI back to the Code page and stop listening. */
export function release() {
  for (const fn of off) fn();
  off = [];
  if (!hosted) return;
  hosted = false;
  try { if (chatMod && typeof chatMod.releaseAgentChat === 'function') chatMod.releaseAgentChat(); } catch (e) { console.error(e); }
}

/** Draw the conversation into `root`. openEditor() is the fallback for a build that cannot embed the chat. */
export async function openConversation(root, a, chatId, openEditor) {
  const id = a.id;
  if (!chatMod) { try { chatMod = await import('../chat.js'); } catch (e) { console.error(e); chatMod = null; } }
  if (!chatMod || typeof chatMod.embedAgentChat !== 'function') {
    // The chat page cannot be embedded in this build yet: editors get the docked test panel instead.
    if (canEdit(a)) { await openEditor(); toast('Stored conversations open here once the chat can be embedded; the test panel is open instead.'); return; }
    chatWith(id, () => {
      root.textContent = '';
      put(root, h('div.page-scroll', h('div.page-inner', emptyState('forum', 'Conversations are not available', 'This build cannot open a conversation with an agent here yet.'))));
    });
    return;
  }
  release();
  root.textContent = '';
  const host = h('div.ae-chat-host');
  // Activity (seam 3): the same map, drawn from the run events this conversation already streams to this account
  // (no trace-only details: no system prompt, no per-base searches).
  const mapHost = h('div.stp-maphost');
  const side = h('aside.ae-chat-act', { hidden: true, 'aria-label': 'Activity' },
    h('div.ae-ph', icon('account_tree'), h('h2', 'Activity'), h('button.icon-btn', { title: 'Close activity', 'aria-label': 'Close activity', onclick: () => { side.hidden = true; actBtn.setAttribute('aria-pressed', 'false'); actBtn.focus(); } }, icon('close'))), mapHost);
  let loading = null;
  // Listens from the click on: what arrives while the map's code still loads is drawn once it is there.
  const loadMap = async () => {
    let map = null;
    const early = [];
    const feed = (draw) => (d) => { if (String(d?.agentId || '') !== String(id)) return; if (map) draw(d); else early.push(() => draw(d)); };
    off.push(on('run-start', feed((d) => map.begin(d.text || null))),
      on('run-event', feed((d) => { if (d.ev) map.push(d.ev); })),
      on('run-end', feed(() => map.done())));
    loadCss('/static/css/activity.css');
    const Activity = (await import('../studio/activity.js')).default;
    map = Activity.create(mapHost, { emptyText: 'Send a message: the steps of each reply appear here as they happen. Details only the test panel records (system prompt, searches per knowledge base) are not shown here.' });
    for (const draw of early) draw();
  };
  const actBtn = h('button.btn.text.ae-toggle', { 'aria-pressed': 'false', title: 'What the agent did for each message, live', onclick: async () => {
    await (loading ??= loadMap());
    side.hidden = !side.hidden; actBtn.setAttribute('aria-pressed', String(!side.hidden));
  } }, icon('account_tree'), 'Activity');
  put(root, h('div.ae-chat',
    h('header.ae-chat-head', h('button.icon-btn', { title: 'All agents', 'aria-label': 'All agents', onclick: () => go('/agents') }, icon('arrow_back')),
      avatar(a), h('div.grow', h('div.title-m.ellipsis', a.name), h('div.body-s.muted', 'Conversation with this agent')),
      actBtn, canEdit(a) ? h('button.btn.tonal', { onclick: () => go(`/agents/${id}`) }, icon('edit'), 'Edit agent') : null),
    h('div.ae-chat-row', host, side)));
  try { await chatMod.embedAgentChat(host, { agentId: id, chatId }); hosted = true; } catch (e) { toastError(e); }
}
