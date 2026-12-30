// The chat page's shared state: what is open (C), its elements (els) and what follows from them. No drawing here.

import { S, BOOT, clamp, uid, modelOf, capsOf, defaultModel, reasoningFor } from '../../core.js';

export const C = {
  chats: [], chat: null, streaming: false, requestId: null, abort: null, attachments: [], queue: [], atBottom: true,
  query: '', agentId: 'default', live: null, showAll: false, views: new Map(), results: new Map(), lastContext: null,
  info: null, infoKey: '', ctxDraft: null, ctxError: '',
  files: [], extracting: 0, media: null, total: 0, facets: null, filter: { archived: false, folder: '', tag: '' }, retention: null, userStopped: false,
  embed: null, side: 'context', act: null, lastCwd: '',      // codetab: agent host (embedAgentChat), side-panel tab, activity map, last folder
  wsKey: null, lastEffort: 'high',      // the scope custom commands were read for; the effort "/reasoning on" goes back to
  moreOpen: null,                       // the side panel's "More options" (Simple mode): opened or closed by hand, null until then
};
/** The page's elements by name, filled in when it is mounted (els.root is the whole chat UI). */
export const els = {};
/** Calls to modules that import the caller, which a direct import would turn into a cycle. chat.js fills it in once:
 *  renderChat, renderList, renderFilters, renderChips, renderInspector, submit, openModelMenu, regenerate, continueReply,
 *  editMessage, editReply. Import directly wherever the direction allows it. */
export const hub = {};
export const notifyKey = 'astrala.chat.notifyDone';
/** Host tools (files, terminal, working directory) exist in local mode and for admins in server mode. */
export const hostOk = () => !(BOOT.config && BOOT.config.mode === 'server') || !!(BOOT.me && BOOT.me.is_admin);
export const hasTool = (...names) => names.some((n) => (S.tools || []).some((t) => t.name === n));
export const agentOf = (id) => S.agents.find((a) => a.id === id) || null;
// codetab: the Code page always runs the built-in agent; embedded in an agent entry it is fixed to that agent.
export const isCode = () => !C.embed;
export const pinnedAgent = () => (C.embed ? C.embed.agentId : 'default');
export const routeBase = () => (C.embed ? `#/agents/${encodeURIComponent(C.embed.agentId)}/chat` : '#/code');
const HOST_TOOLS = ['read_file', 'write_file', 'edit_file', 'list_directory', 'glob', 'grep', 'run_command'];
/** The folder chooser is shown on the Code page, and for an agent only when it has host tools and this account may use them. */
export const folderOk = () => {
  if (!hostOk()) return false;
  if (isCode()) return true;
  const a = (C.embed && C.embed.full) || currentAgent();     // the full agent (tools, cwd) when this account may read it
  if (!a || a.cwd) return false;          // an agent's own working directory wins
  return Array.isArray(a.tools) ? a.tools.some((t) => HOST_TOOLS.includes(t)) : hasTool(...HOST_TOOLS);
};
export const currentAgent = () => {
  const id = C.chat ? C.chat.agent_id : C.agentId;
  return agentOf(id) || (C.embed && C.embed.full && C.embed.full.id === id ? C.embed.full : null);
};
/** An agent with a fixed model always uses it (the server enforces this); the picker is locked in its chats. */
export const fixedModel = () => { const a = currentAgent(); return (a && a.model) || null; };
/** Every conversation has its own model. */
export const effectiveModel = () => fixedModel() || (C.chat && C.chat.model) || defaultModel();
export const reasoning = () => reasoningFor(capsOf(effectiveModel()));
export const canSee = () => (capsOf(effectiveModel()) || {}).vision !== false;
export const media = (k) => !!(C.media && C.media[k] && C.media[k].available);
export function describeState(st) {
  if (st.offline) return 'Server unreachable';
  const p = st.progress || {};
  const pct = p.total ? ` ${Math.floor((100 * p.done) / p.total)}%` : '…';
  return { downloading: `Downloading${pct}`, loading: `Loading${pct}`, ready: 'Ready', error: 'Error',
    idle: st.sleeping ? 'Asleep · loads on your next message' : 'Loads on your next message' }[st.state] || '';
}
export function lastStats() {
  if (!C.chat) return null;
  for (let i = C.chat.messages.length - 1; i >= 0; i--) if (C.chat.messages[i].stats) return C.chat.messages[i].stats;
  return null;
}
/** The context window in effect for this chat: its own override, else what the model really runs with
 *  (status while loaded, the last reply's stats), else the model's default. */
export function contextInfo() {
  const s = lastStats(); const st = S.status || {}; const model = effectiveModel();
  const mine = !!model && st.model === model;
  const info = C.info && C.info.model === model ? C.info.context : null;
  const fallback = (info && info.default) || (modelOf(model) || {}).context || null;
  const size = (C.chat && C.chat.context) || (C.chat && C.chat.context_changed ? fallback : null)
    || (mine && st.state === 'ready' && st.context_size) || (s && s.context_size) || (mine && st.context_size) || fallback;
  const used = s ? s.context_used || 0 : 0;
  return { size, used, frac: size ? clamp(used / size, 0, 1) : null };
}
export function ensureIds(list) { for (const m of list) if (!m.id) m.id = uid(); }
