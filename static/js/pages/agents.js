// Agent Studio: list, create, edit, duplicate, import/export and delete purpose-built agents.
// Each agent has instructions, model and generation settings, a permission mode, tools (built-in, MCP, custom tools
// with a test runner), topics, knowledge bases and starters. The Subagents list configures the helpers any agent can
// delegate to. This module is the route; the parts live in ./agents/:
//   list.js, subagents.js     #/agents
//   editor.js, shell.js       #/agents/<id>[/<tab>]: settings on the left, a docked "Test your agent" panel on the right;
//                             one module per tab (overview, instructions, model, tools, topics, knowledge, starters)
//   draft.js                  the open agent and its unsaved changes
//   conversation.js           #/agents/<id>/chat[/<chat id>]: a stored conversation with the agent
// Accounts that may not edit an agent (role "user", or someone else's shared agent) get "Talk" only: no editor, no draft
// test, no trace.

import { S, api, on, refreshAgents, loadCss } from '../core.js';
import { toastError } from '../ui.js';
import { canEdit, go } from './agents/access.js';
import { openConversation, release } from './agents/conversation.js';
import { closeEditor, loadStudioExt, onMode, openEditor } from './agents/editor.js';
import { renderList } from './agents/list.js';
import { closeSheet } from './agents/shell.js';

let root; let view = 'list'; let turn = 0;

export async function mount(el) {
  root = el; loadCss('/static/css/studiotest.css'); loadCss('/static/css/agents.css');
  await loadStudioExt();
  on('agents', () => { if (S.page === 'agents' && view === 'list') renderList(root); });
  on('mode', () => { if (view === 'list') renderList(root); else if (view === 'edit') onMode(); });
}
export async function show(params) {
  const mine = ++turn;                      // a slower answer for a page that was left again must not draw over the new one
  const [id, part, chatId] = params;
  if (!id) {
    release(); view = 'list'; closeEditor();
    await refreshAgents().catch(() => {});
    if (mine === turn) renderList(root);
    return;
  }
  if (part !== 'chat') release();
  let a;
  try { a = await api(`/api/agents/${id}`); } catch (e) { toastError(e); if (mine === turn) go('/agents'); return; }
  if (mine !== turn) return;
  if (part === 'chat') { await talkTo(a, chatId || null); return; }
  if (!canEdit(a)) { history.replaceState(null, '', `#/agents/${id}/chat`); await talkTo(a, null); return; }   // users: Talk only
  await edit(a, part);
}
export function hide() { release(); closeSheet(); }

async function edit(a, part, openPanel) { view = 'edit'; closeEditor(); await openEditor(root, a, part, openPanel); }
async function talkTo(a, chatId) {
  view = 'chat'; closeEditor();
  await openConversation(root, a, chatId, async () => { history.replaceState(null, '', `#/agents/${a.id}`); await edit(a, null, true); });
}
