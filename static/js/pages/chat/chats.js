// Conversations: starting, opening, saving and changing them, and the list the sidebar shows.

import { S, api, uid, strip, shortModel, debounce, patchSettings, modelOf, defaultModel } from '../../core.js';
import { toast, toastError, confirmDialog } from '../../ui.js';
import { go, pollStatus } from '../../app.js';
import { pickFolder } from '../../code-env.js';
import { agentOf, C, canSee, currentAgent, effectiveModel, els, ensureIds, fixedModel, folderOk, hostOk, hub, isCode, pinnedAgent, reasoning, routeBase } from './state.js';
import { updateSend } from './input.js';
import { addFile, renderAttachments } from './attachments.js';

const PAGE = 100;                    // sidebar rows per page ("Show more" loads the next page)
export function applyDefaults(chat) {
  const a = agentOf(chat.agent_id);
  chat.mode = (a ? a.permission_mode : S.settings.permission_mode) || 'ask';
  chat.reasoning = (a && a.reasoning) || S.settings.reasoning || 'high';
  chat.tools_enabled = S.settings.tools_enabled !== false;
  startModel(chat);
}
/** A new chat starts from the default model (or its agent's fixed one) until the user picks another. */
export function startModel(chat) {
  const a = agentOf(chat.agent_id);
  if (!chat._picked) chat.model = (a && a.model) || defaultModel();
}
export function newChat(agentId, { temporary = false } = {}) {
  C.agentId = pinnedAgent();          // codetab: Code = the built-in agent; embedded = that agent
  const a = agentOf(C.agentId);
  C.chat = { id: uid(), title: '', messages: [], auto_allow: [], agent_id: C.agentId, agent_name: a ? a.name : 'Astrala', todos: [], created: Date.now() / 1000, model: null, context: null };
  if (temporary) C.chat._temporary = true;      // underscore: never part of anything sent or saved
  if (folderOk() && C.lastCwd && !(a && a.cwd)) C.chat.cwd = C.lastCwd;   // a new task starts in the last folder used
  applyDefaults(C.chat);
  C.showAll = false; C.live = null; C.lastContext = null; C.ctxDraft = null; C.ctxError = '';
  if (C.act) C.act.reset();
  const base = routeBase();
  if (location.hash.startsWith(base + '/') && els.root.isConnected) history.replaceState(null, '', base);
  hub.renderChat(); hub.renderList(); hub.renderChips(); hub.renderInspector();
  els.root.classList.remove('side-open-mobile');
  if (innerWidth > 700) els.input.focus();
}
export function toggleTemporary() {
  if (C.chat.messages.length && !C.chat._temporary) { toast('A temporary chat starts empty: start a new chat first.'); return; }
  if (C.streaming) return;
  newChat(C.agentId, { temporary: !C.chat._temporary });
  toast(C.chat._temporary ? 'Temporary chat: nothing is saved and it is gone when you reload.' : 'Back to a normal chat.');
}
const listQuery = (offset) => {
  const f = C.filter; const p = new URLSearchParams({ limit: PAGE, offset, archived: f.archived ? '1' : '0' });
  if (C.query) p.set('q', C.query);
  if (f.folder) p.set('folder', f.folder);
  if (f.tag) p.set('tag', f.tag);
  if (isCode()) return `/api/codeenv/tasks?${p}`;            // codetab: the built-in agent's tasks, each with its folder
  p.set('agent_id', pinnedAgent());
  return `/api/chatlist?${p}`;
};
export async function loadChats(more = false) {
  if (isCode() && !hostOk()) { C.chats = []; C.total = 0; hub.renderList(); return; }     // Code is admin-only in server mode
  try {
    const [r, facets] = await Promise.all([api(listQuery(more ? C.chats.length : 0)), more ? Promise.resolve(C.facets) : api('/api/chatlist/facets').catch(() => C.facets)]);
    C.chats = more ? C.chats.concat(r.chats) : r.chats; C.total = r.total; C.facets = facets;
  } catch { return; }
  hub.renderFilters(); hub.renderList();
}
export async function openChat(id) {
  if (C.chat && C.chat.id === id) return;
  if (C.streaming) { toast('Wait for the current reply to finish, or stop it first.'); return; }
  let chat;
  try { chat = await api(`/api/chats/${id}`); } catch { toast('That conversation no longer exists.'); loadChats(); return; }
  chat.messages = chat.messages || []; chat.auto_allow = chat.auto_allow || []; chat.todos = chat.todos || [];
  chat.agent_id = chat.agent_id || 'default';
  if (chat.agent_id !== pinnedAgent()) {     // codetab: a custom agent's conversation opens in its entry, a task on the Code page
    if (chat.agent_id !== 'default') go(`/agents/${encodeURIComponent(chat.agent_id)}/chat/${encodeURIComponent(id)}`);
    else if (hostOk()) go(`/code/${encodeURIComponent(id)}`);
    else toast('That conversation is not available here.');
    return;
  }
  ensureIds(chat.messages);      // older chats have none; they are added (and saved with the next change)
  chat._picked = true;      // it keeps its own model, whatever the default is now
  if (!chat.mode) applyDefaults(chat);
  const a = agentOf(chat.agent_id);
  chat.model = chat.model || (a && a.model) || defaultModel();
  C.chat = chat; C.agentId = chat.agent_id; C.showAll = false; C.live = null; C.ctxDraft = null; C.ctxError = '';
  if (C.act) C.act.reset();
  history.replaceState(null, '', `${routeBase()}/${encodeURIComponent(id)}`);
  hub.renderChat(); hub.renderList(); hub.renderChips(); hub.renderInspector();
  els.root.classList.remove('side-open-mobile');
  preload();
}
/** Opening a chat starts loading its model (Settings → Memory). `polite`: the server skips it while another model is in use. */
export const preload = debounce(() => {
  const model = effectiveModel();
  if (!model || C.streaming || S.settings.preload_on_open === false) return;
  api('/api/models/load', 'POST', { model, context: C.chat.context || undefined, polite: true }).then(() => pollStatus()).catch(() => {});
}, 600);
/** A new chat has nothing to load until the user shows intent: the first keystroke starts it. */
export function warm() {
  if (C.chat.messages.length || C.chat._warm || !els.input.value.trim() || els.input.value.startsWith('/')) return;
  C.chat._warm = true; preload();
}
/** Change the model of this conversation only. */
export function setModel(id) {
  const a = currentAgent();
  if (fixedModel()) { toast(`${a.name} always uses ${shortModel(fixedModel())}. Change it in Agent Studio.`); return; }
  if (!modelOf(id)) return;
  if (C.chat.model !== id) {
    C.chat.model = id; C.ctxDraft = null; C.ctxError = '';
    if (C.chat.context) { C.chat.context = null; toast('The context window is back to this model’s default.'); }
    if (C.chat.messages.length) C.chat.context_changed = true;
  }
  C.chat._picked = true;
  if (!canSee() && C.attachments.length) {   // pictures become their recognised text for a model that cannot see
    const pics = C.attachments.splice(0); renderAttachments(); updateSend();
    toast(`${shortModel(id)} cannot see pictures: the text in the attached images is read instead.`);
    pics.forEach((src, i) => fetch(src).then((r) => r.blob()).then((b) => addFile(new File([b], `image-${i + 1}.${(b.type.split('/')[1] || 'png').replace('jpeg', 'jpg')}`, { type: b.type }))).catch(() => {}));
  }
  hub.renderChips(); hub.renderList(); hub.renderInspector();
  if (!C.chat.messages.length) hub.renderChat();      // the empty state no longer asks for a model
  else if (!C.streaming) saveChat(C.chat);
  preload();
}
export async function deleteChat(id) {
  if (!(await confirmDialog({ title: 'Delete this conversation?', message: 'Its transcript is removed. Metrics already recorded stay in Analytics until they age out.', confirm: 'Delete', danger: true }))) return;
  await api(`/api/chats/${id}`, 'DELETE');
  if (C.chat && C.chat.id === id) newChat();
  loadChats();
}
export async function saveChat(chat) {
  if (!chat.messages.length || chat._temporary) return;       // a temporary chat is never stored
  ensureIds(chat.messages);
  try { await api(`/api/chats/${chat.id}`, 'PUT', strip(chat)); } catch (e) { console.error('save failed', e); }
  loadChats();
}
/** Sidebar metadata (pin, archive, folder, tags, keep, title) without re-sending the transcript. */
export async function setMeta(id, patch, note) {
  try { await api(`/api/chats/${id}/meta`, 'POST', patch); } catch (e) { toastError(e); return; }
  if (C.chat && C.chat.id === id) Object.assign(C.chat, patch);
  if (note) toast(note);
  loadChats();
}
export function setChat(patch, persistDefault) {
  Object.assign(C.chat, patch);
  if (persistDefault && C.chat.agent_id === 'default') {
    const p = {};
    if ('reasoning' in patch) p.reasoning = patch.reasoning;
    if ('tools_enabled' in patch) p.tools_enabled = patch.tools_enabled;
    if (Object.keys(p).length) patchSettings(p);
  }
  hub.renderChips();
  if (C.chat.messages.length && !C.streaming) saveChat(C.chat);
}
export async function setMode(mode) {
  if (mode === C.chat.mode) return;
  if (mode === 'auto' && !(await confirmDialog({ title: 'Switch to Auto?', iconName: 'bolt', confirm: 'Use Auto', danger: true,
    message: 'In Auto mode nothing needs your approval: the model can write and edit files, run terminal commands, fetch web pages and call MCP and custom tools on its own, in this chat.\n\nUse it only for work you are comfortable leaving unattended.' }))) return false;
  setChat({ mode });
  if (C.chat.agent_id === 'default' && mode !== 'auto') patchSettings({ permission_mode: mode });
}
export function setReasoning(v) {
  if (C.chat.reasoning && C.chat.reasoning !== 'off') C.lastEffort = C.chat.reasoning;
  setChat({ reasoning: v }, true);
}
/** codetab: choose this task's folder (chat.cwd). Mid-task it asks first and leaves a visible note in the conversation. */
export async function changeFolder() {
  if (!folderOk()) return;
  const chat = C.chat;
  if (C.streaming) { toast('Wait for the current reply to finish, or stop it first.'); return; }
  const path = await pickFolder({ current: chat.cwd || C.lastCwd || '' });
  if (!path || path === chat.cwd || C.chat !== chat) return;
  if (chat.messages.length) {
    const ok = await confirmDialog({ title: 'Change the folder of this task?', iconName: 'folder_open', confirm: 'Change folder',
      message: `From now on the agent works in ${path}${chat.cwd ? ` instead of ${chat.cwd}` : ''}. Earlier replies refer to the old folder.` });
    if (!ok) return;
    const m = { id: uid(), role: 'notice', content: `Working folder changed${chat.cwd ? ` from ${chat.cwd}` : ''} to ${path}.`, folder_change: { from: chat.cwd || null, to: path } };
    chat.messages.push(m);
  }
  chat.cwd = path; C.lastCwd = path;
  hub.renderChat(); hub.renderChips(); hub.renderInspector();
  if (chat.messages.length) { await saveChat(chat); }
  C.wsKey = null;
}
