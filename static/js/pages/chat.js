// Chat page: session list, conversation, composer (slash commands, @file mentions, queued
// messages, permission modes), live metrics and the inspector panel.

import { $, h, icon, S, api, stream, on, emit, uid, strip, num, compact, bytes, duration, ago, shortModel,
  debounce, patchSettings, downloadUrl, copyText, refreshModels, clamp, modKey, put, modelOf, capsOf, defaultModel, reasoningFor, BOOT, loadCss } from '../core.js';
import { toast, toastError, menu, confirmDialog, promptDialog, dialog, segmented, avatar, progress, capChips, field } from '../ui.js';
import { AssistantView, userBubble, noticeEl, summaryEl, fileChip } from './chat-view.js';
import { audioComposer, isAudio, applyAudioEvent } from '../audio-input.js';   // audioin
import { go, unloadModel, openSettings, openShortcuts, pollStatus, watchModel, pageModule } from '../app.js';
import { envBar, pickFolder, loadEnv, useFolder, renderChanges, tilde, baseName } from '../code-env.js';   // codetab

const MAX_RENDERED = 80;
const DEFAULT_STARTERS = [
  'List the files in my working directory and tell me what is there.',
  'Search the web for the latest llama.cpp release and summarize what changed.',
  'Write a Python script that prints the 20 largest files in my home folder, save it, and run it.',
];
// Code page (codetab): starters for work in the chosen folder; shown only when the file tools exist.
const CODE_STARTERS = [
  'Explain how this project is organised and how to run it.',
  'Run the tests, find what fails and fix it.',
  'Review the uncommitted changes and point out bugs or risky edits.',
  'Add a short section to the README describing how to set the project up.',
];
const MODES = [
  { value: 'ask', label: 'Ask', icon: 'shield', title: 'Ask before writing files, running commands, fetching pages or calling MCP tools' },
  { value: 'auto', label: 'Auto', icon: 'bolt', title: 'Auto: nothing needs approval. The model can change files and run commands on its own.' },
  { value: 'plan', label: 'Plan', icon: 'route', title: 'Plan: read-only tools only. The model investigates and proposes a plan.' },
];
const C = {
  chats: [], chat: null, streaming: false, requestId: null, abort: null, attachments: [], queue: [], atBottom: true,
  query: '', agentId: 'default', live: null, showAll: false, views: new Map(), results: new Map(), lastContext: null,
  info: null, infoKey: '', ctxDraft: null, ctxError: '',
  files: [], extracting: 0, media: null, total: 0, facets: null, filter: { archived: false, folder: '', tag: '' }, retention: null, userStopped: false,
  embed: null, side: 'context', act: null, lastCwd: '',      // codetab: agent host (embedAgentChat), side-panel tab, activity map, last folder
};
const PAGE = 100;                    // sidebar rows per page ("Show more" loads the next page)
const MAX_BRANCHES = 24;             // stored inactive branches per chat; the oldest are dropped beyond this
const notifyKey = 'astrala.chat.notifyDone';
/** Host tools (files, terminal, working directory) exist in local mode and for admins in server mode. */
const hostOk = () => !(BOOT.config && BOOT.config.mode === 'server') || !!(BOOT.me && BOOT.me.is_admin);
const hasTool = (...names) => names.some((n) => (S.tools || []).some((t) => t.name === n));
let root; let els = {};
const agentOf = (id) => S.agents.find((a) => a.id === id) || null;
// codetab: the Code page always runs the built-in agent; embedded in an agent entry it is fixed to that agent.
const isCode = () => !C.embed;
const pinnedAgent = () => (C.embed ? C.embed.agentId : 'default');
const routeBase = () => (C.embed ? `#/agents/${encodeURIComponent(C.embed.agentId)}/chat` : '#/code');
const HOST_TOOLS = ['read_file', 'write_file', 'edit_file', 'list_directory', 'glob', 'grep', 'run_command'];
/** The folder chooser is shown on the Code page, and for an agent only when it has host tools and this account may use them. */
const folderOk = () => {
  if (!hostOk()) return false;
  if (isCode()) return true;
  const a = (C.embed && C.embed.full) || currentAgent();     // the full agent (tools, cwd) when this account may read it
  if (!a || a.cwd) return false;          // an agent's own working directory wins
  return Array.isArray(a.tools) ? a.tools.some((t) => HOST_TOOLS.includes(t)) : hasTool(...HOST_TOOLS);
};
const currentAgent = () => {
  const id = C.chat ? C.chat.agent_id : C.agentId;
  return agentOf(id) || (C.embed && C.embed.full && C.embed.full.id === id ? C.embed.full : null);
};
/** An agent with a fixed model always uses it (the server enforces this); the picker is locked in its chats. */
const fixedModel = () => { const a = currentAgent(); return (a && a.model) || null; };
/** Every conversation has its own model. */
const effectiveModel = () => fixedModel() || (C.chat && C.chat.model) || defaultModel();
const reasoning = () => reasoningFor(capsOf(effectiveModel()));
const canSee = () => (capsOf(effectiveModel()) || {}).vision !== false;
const sideOpenKey = 'astrala.side'; const inspKey = 'astrala.inspector';

// ------------------------------------------------------------------ mount
export async function mount(el) {
  // codetab: everything lives in one element (display: contents) that embedAgentChat moves between hosts
  els.page = el;
  root = h('div.chat-root');
  put(el, root);
  els.list = h('div.side-list');
  els.sideTitle = h('div.label-l.code-side-title');
  els.search = h('input', { type: 'search', placeholder: 'Search tasks', 'aria-label': 'Search tasks',
    oninput: debounce((e) => { C.query = e.target.value.trim(); loadChats(); }, 220) });
  els.filters = h('div.cx-side-filters');
  els.retention = h('span', 'Conversations are deleted after the retention period');
  const side = h('aside.chat-side',
    h('div.side-head', h('div.search.dense', icon('search', 's20'), els.search), els.newBtn = h('button.icon-btn#code-new', { title: 'New task', 'aria-label': 'New task', onclick: () => newChat() }, icon('add'))),
    els.sideTitle, els.filters, els.list,
    h('div.side-foot.body-s.muted', icon('schedule', 's16'), els.retention));
  loadCss('/static/css/chat-extra.css'); loadCss('/static/css/code-env.css');
  els.modelChip = h('button.model-chip.state', { title: 'Choose a model for this chat', onclick: openModelMenu }, h('span.dot'), h('span.mc-name', 'Connecting…'), h('span.mc-state'), icon('expand_more', 's20'));
  els.agentChip = h('button.agent-chip.state', { title: 'Open this agent', onclick: () => { const a = currentAgent(); if (a) go(`/agents/${a.id}`); } });
  els.title = h('div.code-title', { role: 'heading', 'aria-level': '1' });
  els.wb = h('a.icon-btn#code-workbench', { href: '#/workbench', title: 'Open the Workbench (files, Git, review of this task’s changes)', 'aria-label': 'Open the Workbench' }, icon('terminal'));
  els.liveStats = h('div.live-stats');
  els.messages = h('div.messages');
  els.scroll = h('div.chat-scroll', els.messages, h('button.to-bottom', { title: 'Jump to latest', hidden: true, onclick: () => stick(true) }, icon('arrow_downward')));
  els.scroll.addEventListener('scroll', () => {
    C.atBottom = els.scroll.scrollHeight - els.scroll.scrollTop - els.scroll.clientHeight < 90;
    els.scroll.lastChild.hidden = C.atBottom;
  }, { passive: true });
  els.input = h('textarea#composer-input', { rows: 1, placeholder: 'Message Astrala…   /  commands   @  files', 'aria-label': 'Message' });
  els.attachments = h('div.attachments');
  els.queue = h('div.queue');
  els.suggest = h('div.suggest', { hidden: true });
  els.file = h('input', { type: 'file', multiple: true, hidden: true,
    onchange: (e) => { [...e.target.files].forEach(addFile); e.target.value = ''; } });
  els.mode = segmented(MODES, 'ask', setMode, 'mode-seg');
  els.env = envBar({ modeEl: els.mode, getCwd: () => (C.chat && folderOk() ? C.chat.cwd || '' : ''), defaultCwd: () => S.settings.cwd || '',
    pick: () => changeFolder(), getModel: () => effectiveModel(), onModel: () => openModelMenu(), showFolder: () => folderOk() });
  els.reason = h('button.chip.state', { title: 'Reasoning effort', onclick: openReasonMenu });
  els.attach = h('button.icon-btn', { title: 'Attach any file: pictures, video, audio, PDF, Office (old and new), Pages, Numbers, Keynote, OpenDocument, email, archives, databases, code or text', onclick: () => els.file.click() }, icon('attach_file'));
  els.more = h('button.icon-btn#composer-more', { title: 'More: prompts, image generation, notifications', 'aria-label': 'More composer actions', onclick: openComposerMenu }, icon('add'));
  els.prompts = h('button.icon-btn#composer-prompts', { title: 'Prompt library (/prompts)', onclick: () => openPrompts() }, icon('library_books'));
  els.mic = h('span.cx-mic', { hidden: true });
  els.audioIn = audioComposer({ onChange: () => updateSend() });   // audioin: attached audio + voice messages
  els.adv = h('button.chip.state#composer-adv', { title: 'Advanced: prefill, seed, stop sequences, structured output', onclick: openAdvanced }, icon('tune'), h('span.t', 'Advanced'));
  els.temp = h('button.chip.state#temp-toggle', { title: 'A temporary chat is never saved, is not in the sidebar and is gone when you reload', onclick: toggleTemporary }, icon('visibility_off'), h('span.t', 'Temporary'));
  els.banner = h('div.cx-banner', { hidden: true });
  els.toolsChip = h('button.chip.state', { title: 'Let the model use tools', onclick: () => setChat({ tools_enabled: !C.chat.tools_enabled }, true) });
  els.ctx = h('button.ctx-meter.state', { title: 'Context used', onclick: openContextMenu }, h('span.ring'), h('span.ctx-text', '–'));
  els.send = h('button.send-btn', { title: 'Send (Enter)', onclick: () => (C.streaming && !els.input.value.trim() && !C.attachments.length && !els.audioIn.count() ? stop() : submit()) }, icon('arrow_upward'));
  const composer = h('div.composer', els.suggest, els.queue, els.attachments, els.audioIn.box, els.input,
    h('div.composer-row',
      els.attach, els.file, els.more, els.prompts, els.mic, els.audioIn.button,
      els.reason, els.toolsChip, els.adv, els.temp, h('span.grow'), els.ctx, els.send),
    els.env.el);
  els.insp = h('aside.inspector', { hidden: true });
  const main = h('section.chat-main',
    h('header.topbar',
      h('button.icon-btn#toggle-side', { title: 'Conversations', onclick: toggleSide }, icon('left_panel_open')),
      els.agentChip, els.title, els.modelChip, els.liveStats, h('span.grow'), els.wb,
      h('button.icon-btn', { title: 'Export this task', onclick: openExportMenu }, icon('download')),
      h('button.icon-btn#toggle-insp', { title: 'Changes, todos, activity and context', onclick: toggleInspector }, icon('view_sidebar'))),
    els.banner, els.scroll, h('footer.composer-wrap', composer, h('div.composer-hint.body-s.muted')));
  put(root, h('div.chat-layout', side, h('div.side-scrim', { onclick: toggleSide }), main, els.insp));
  root.classList.toggle('side-open', localStorage.getItem(sideOpenKey) !== '0' && innerWidth > 900);
  if (localStorage.getItem(inspKey) === '1' && innerWidth > 1280) toggleInspector();

  els.input.addEventListener('input', () => { autosize(); updateSuggest(); updateSend(); warm(); });
  els.input.addEventListener('keydown', onKey);
  els.input.addEventListener('paste', (e) => {
    const files = [...e.clipboardData.items].filter((i) => i.kind === 'file').map((i) => i.getAsFile()).filter(Boolean);
    if (files.length) { e.preventDefault(); files.forEach(addFile); }
  });
  els.input.addEventListener('blur', () => setTimeout(() => { if (document.activeElement !== els.input) els.suggest.hidden = true; }, 150));
  els.messages.addEventListener('click', onMessagesClick);
  root.addEventListener('dragover', (e) => { if ([...e.dataTransfer.items].some((i) => i.kind === 'file')) e.preventDefault(); });
  root.addEventListener('drop', (e) => { const files = [...e.dataTransfer.files]; if (files.length) { e.preventDefault(); files.forEach(addFile); } });

  on('status', renderStatus); on('agents', () => { renderChips(); renderList(); });
  on('models', () => { if (C.chat && !C.chat.messages.length) startModel(C.chat); renderChips(); });
  on('settings', () => { if (C.chat && !C.chat.messages.length) applyDefaults(C.chat); renderChips(); });
  on('chat-model', (id) => setModel(id));
  on('new-chat', () => { if (C.embed) releaseAgentChat(); newChat(); });
  on('attach-image', ({ dataUrl, taken }) => { if (!dataUrl) return; C.attachments.push(dataUrl); if (taken) taken.done = true; renderAttachments(); updateSend(); });   // Create → "Use in chat"
  on('data-cleared', () => { if (!C.streaming) newChat(); loadChats(); });
  on('focus-composer', () => els.input.focus());
  on('escape', () => { if (!els.suggest.hidden) els.suggest.hidden = true; else if (C.streaming) stop(); });
  on('open-chat', (id) => openChat(id));
  on('chat-agent', (id) => { if (!id || id === 'default') newChat(); else go(`/agents/${encodeURIComponent(id)}/chat`); });
  // optional activity map (package agententry): shown in the side panel when the module exists
  import('./studio/activity.js').then((m) => {
    const A = m && m.default; if (!A || typeof A.create !== 'function') return;
    loadCss('/static/css/activity.css');
    els.actHost = h('div.code-activity'); C.act = A.create(els.actHost, { emptyText: 'Send a message: what the agent does for it (files, tools, model calls) appears here as it happens.' }); renderInspector();
  }).catch(() => {});
  if (hostOk()) loadEnv().then((e) => { C.lastCwd = (e && e.last) || ''; if (C.chat && isCode() && !C.chat.messages.length && !C.chat.cwd && C.lastCwd) { C.chat.cwd = C.lastCwd; renderChat(); renderChips(); } }).catch(() => {});
  on('chat-command', (cmd) => runCommand(cmd.name, cmd.arg || ''));
  newChat();
  loadChats();
  renderStatus();
  api('/api/retention').then((r) => { C.retention = r.days; els.retention.textContent = r.days ? `Conversations are kept ${r.days} days` : 'Conversations are kept until you delete them'; }).catch(() => {});
  // after first paint: code-block previews (canvas) and what the media models can do
  setTimeout(() => {
    import('../canvas.js').then((m) => m.enhance(els.messages)).catch((e) => console.warn('canvas unavailable', e));
    import('../media.js').then(async (mod) => { C.mediaMod = mod; C.media = await mod.mediaStatus(); applyMedia(); }).catch(() => {});
  }, 0);
}
/** Voice input, read aloud and image generation appear only when a model for them is available. */
function applyMedia() {
  const M = C.media || {};
  els.mic.textContent = '';
  els.mic.hidden = !(M.stt && M.stt.available);
  if (!els.mic.hidden) put(els.mic, C.mediaMod.micButton({ onText: (t) => insertText(t), onError: (e) => toastError(e) }));
  if (C.chat && C.chat.messages.length) renderChat();
}
const media = (k) => !!(C.media && C.media[k] && C.media[k].available);
function insertText(text) {
  const t = els.input; const s = t.selectionStart ?? t.value.length; const e = t.selectionEnd ?? s;
  const pre = t.value.slice(0, s); const sep = pre && !/\s$/.test(pre) ? ' ' : '';
  t.value = pre + sep + text + t.value.slice(e);
  const p = (pre + sep + text).length;
  t.focus(); t.setSelectionRange(p, p); autosize(); updateSend();
}
function openPrompts() {
  import('../prompts.js').then((m) => m.openPromptLibrary({ onInsert: (text) => insertText(text) })).catch(toastError);
}
function openComposerMenu() {
  const on = localStorage.getItem(notifyKey) === '1';
  menu(els.more, [
    { label: 'Attach files', sub: 'Any file: pictures, video, audio, documents, archives, databases, code', icon: 'attach_file', run: () => els.file.click() },
    { label: 'Prompt library', sub: 'Insert a saved prompt (/prompts)', icon: 'library_books', run: () => openPrompts() },
    media('image') ? { label: 'Generate image', sub: 'Describe a picture (/image)', icon: 'image', run: async () => {
      const p = await promptDialog({ title: 'Generate image', iconName: 'image', label: 'Prompt', multiline: true, confirm: 'Generate' });
      if (p && p.trim()) generatePicture(p.trim());
    } } : null,
    { label: 'Advanced options', sub: advancedSummary() || 'Prefill, seed, stop sequences, structured output', icon: 'tune', on: !!advancedSummary(), run: () => openAdvanced() },
    { label: C.chat._temporary ? 'Leave temporary chat' : 'Temporary chat', sub: 'Never saved, not in the sidebar, gone on reload', icon: 'visibility_off', on: !!C.chat._temporary,
      run: () => (C.chat._temporary || !C.chat.messages.length ? toggleTemporary() : newChat(C.agentId, { temporary: true })) },
    'divider',
    { label: on ? 'Notify when long replies finish: on' : 'Notify when long replies finish: off', sub: 'A sound and a desktop notification when a reply over 15 s finishes in a background tab', icon: 'schedule', on,
      run: () => {
        localStorage.setItem(notifyKey, on ? '0' : '1');
        if (!on && 'Notification' in window && Notification.permission === 'default') Notification.requestPermission().catch(() => {});
        toast(on ? 'Finish notifications off' : 'Finish notifications on');
      } },
  ].filter(Boolean), { width: 360 });
}
function beep() {
  try {
    const Ctx = window.AudioContext || window.webkitAudioContext; const ac = new Ctx();
    const o = ac.createOscillator(); const g = ac.createGain();
    o.frequency.value = 880; g.gain.setValueAtTime(0.0001, ac.currentTime);
    g.gain.exponentialRampToValueAtTime(0.2, ac.currentTime + 0.02); g.gain.exponentialRampToValueAtTime(0.0001, ac.currentTime + 0.25);
    o.connect(g).connect(ac.destination); o.start(); o.stop(ac.currentTime + 0.3);
    o.onended = () => ac.close();
  } catch {}
}
async function generatePicture(prompt) {
  if (!media('image')) { toast('No image model is available. Set one up in Settings → Media.'); return false; }
  if (C.streaming) { toast('Wait for the current reply to finish first.'); return false; }
  const chat = C.chat;
  const user = { id: uid(), role: 'user', content: `Generate an image: ${prompt}` };
  const reply = { id: uid(), role: 'assistant', content: '', _live: true, _wait: 'Generating the image…' };
  chat.messages.push(user, reply);
  if (!chat.title) chat.title = prompt.slice(0, 60);
  setStreaming(true); renderChat();
  try {
    const r = await C.mediaMod.generateImage(prompt);
    reply.content = `Generated an image for: ${prompt}`;
    reply.pictures = [{ url: r.url, prompt }];
  } catch (e) {
    chat.messages.pop();
    chat.messages.push({ id: uid(), role: 'notice', content: `Image generation failed: ${e.message}`, error: true });
  }
  delete reply._live; delete reply._wait;
  setStreaming(false);
  if (C.chat === chat) renderChat();
  await saveChat(chat);
}

export async function show(params) {
  if (C.embed) releaseAgentChat();         // the Code page takes the chat UI back from an agent entry
  if (params[0] && (!C.chat || C.chat.id !== params[0])) await openChat(params[0]);
  if (innerWidth > 700) setTimeout(() => els.input.focus(), 30);
}

// ------------------------------------------------------------------ embedding in an agent entry (seam 2)
/** Mount the chat UI into `hostEl`, fixed to one agent (its own conversation list, no agent picker). One instance:
 *  it is moved here from the Code page and back by releaseAgentChat(). */
export async function embedAgentChat(hostEl, { agentId, chatId } = {}) {
  if (!root) await pageModule('chat');
  if (!agentId) throw new Error('embedAgentChat needs an agentId');
  const same = C.embed && C.embed.agentId === agentId;
  const full = same && C.embed.full ? C.embed.full : await api(`/api/agents/${encodeURIComponent(agentId)}`).catch(() => null);
  C.embed = { agentId, host: hostEl, full };
  if (root.parentNode !== hostEl) hostEl.append(root);
  root.classList.add('embedded');
  if (!same) { C.filter = { archived: false, folder: '', tag: '' }; C.query = ''; els.search.value = ''; C.chats = []; }
  if (chatId) {
    if (!C.chat || C.chat.id !== chatId) { const prev = C.chat; await openChat(chatId); if (C.chat === prev && !same) newChat(agentId); }
  } else if (!same || !C.chat || C.chat.agent_id !== agentId) newChat(agentId);
  renderChat(); renderChips(); renderInspector();
  loadChats();
  return { element: root };
}
/** Put the chat UI back on the Code page (a reply that is still streaming keeps going and is saved). */
export function releaseAgentChat() {
  if (!root) return;
  const was = C.embed;
  C.embed = null;
  root.classList.remove('embedded');
  if (root.parentNode !== els.page) els.page.append(root);
  if (was) { C.filter = { archived: false, folder: '', tag: '' }; C.query = ''; els.search.value = ''; newChat(); loadChats(); }
}

// ------------------------------------------------------------------ chats
function applyDefaults(chat) {
  const a = agentOf(chat.agent_id);
  chat.mode = (a ? a.permission_mode : S.settings.permission_mode) || 'ask';
  chat.reasoning = (a && a.reasoning) || S.settings.reasoning || 'high';
  chat.tools_enabled = S.settings.tools_enabled !== false;
  startModel(chat);
}
/** A new chat starts from the default model (or its agent's fixed one) until the user picks another. */
function startModel(chat) {
  const a = agentOf(chat.agent_id);
  if (!chat._picked) chat.model = (a && a.model) || defaultModel();
}
function newChat(agentId, { temporary = false } = {}) {
  C.agentId = pinnedAgent();          // codetab: Code = the built-in agent; embedded = that agent
  const a = agentOf(C.agentId);
  C.chat = { id: uid(), title: '', messages: [], auto_allow: [], agent_id: C.agentId, agent_name: a ? a.name : 'Astrala', todos: [], created: Date.now() / 1000, model: null, context: null };
  if (temporary) C.chat._temporary = true;      // underscore: never part of anything sent or saved
  if (folderOk() && C.lastCwd && !(a && a.cwd)) C.chat.cwd = C.lastCwd;   // a new task starts in the last folder used
  applyDefaults(C.chat);
  C.showAll = false; C.live = null; C.lastContext = null; C.ctxDraft = null; C.ctxError = '';
  if (C.act) C.act.reset();
  const base = routeBase();
  if (location.hash.startsWith(base + '/') && root.isConnected) history.replaceState(null, '', base);
  renderChat(); renderList(); renderChips(); renderInspector();
  root.classList.remove('side-open-mobile');
  if (innerWidth > 700) els.input.focus();
}
function toggleTemporary() {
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
async function loadChats(more = false) {
  if (isCode() && !hostOk()) { C.chats = []; C.total = 0; renderList(); return; }     // Code is admin-only in server mode
  try {
    const [r, facets] = await Promise.all([api(listQuery(more ? C.chats.length : 0)), more ? Promise.resolve(C.facets) : api('/api/chatlist/facets').catch(() => C.facets)]);
    C.chats = more ? C.chats.concat(r.chats) : r.chats; C.total = r.total; C.facets = facets;
  } catch { return; }
  renderFilters(); renderList();
}
async function openChat(id) {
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
  renderChat(); renderList(); renderChips(); renderInspector();
  root.classList.remove('side-open-mobile');
  preload();
}
/** Opening a chat starts loading its model (Settings → Memory). `polite`: the server skips it while another model is in use. */
const preload = debounce(() => {
  const model = effectiveModel();
  if (!model || C.streaming || S.settings.preload_on_open === false) return;
  api('/api/models/load', 'POST', { model, context: C.chat.context || undefined, polite: true }).then(() => pollStatus()).catch(() => {});
}, 600);
/** A new chat has nothing to load until the user shows intent: the first keystroke starts it. */
function warm() {
  if (C.chat.messages.length || C.chat._warm || !els.input.value.trim() || els.input.value.startsWith('/')) return;
  C.chat._warm = true; preload();
}
/** Change the model of this conversation only. */
function setModel(id) {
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
  renderChips(); renderList(); renderInspector();
  if (C.chat.messages.length && !C.streaming) saveChat(C.chat);
  preload();
}
async function deleteChat(id) {
  if (!(await confirmDialog({ title: 'Delete this conversation?', message: 'Its transcript is removed. Metrics already recorded stay in Analytics until they age out.', confirm: 'Delete', danger: true }))) return;
  await api(`/api/chats/${id}`, 'DELETE');
  if (C.chat && C.chat.id === id) newChat();
  loadChats();
}
async function saveChat(chat) {
  if (!chat.messages.length || chat._temporary) return;       // a temporary chat is never stored
  ensureIds(chat.messages);
  try { await api(`/api/chats/${chat.id}`, 'PUT', strip(chat)); } catch (e) { console.error('save failed', e); }
  loadChats();
}
/** Sidebar metadata (pin, archive, folder, tags, keep, title) without re-sending the transcript. */
async function setMeta(id, patch, note) {
  try { await api(`/api/chats/${id}/meta`, 'POST', patch); } catch (e) { toastError(e); return; }
  if (C.chat && C.chat.id === id) Object.assign(C.chat, patch);
  if (note) toast(note);
  loadChats();
}
async function editTags(c) {
  const v = await promptDialog({ title: 'Tags', iconName: 'sticky_note_2', label: 'Tags, separated by commas', value: (c.tags || []).join(', '), confirm: 'Save' });
  if (v === null) return;
  const tags = [...new Set(v.split(',').map((t) => t.trim()).filter(Boolean))].slice(0, 20);
  setMeta(c.id, { tags });
}
function moveToFolder(anchor, c) {
  const folders = (C.facets && C.facets.folders) || [];
  menu(anchor, [{ header: 'Move to folder' },
    ...folders.map((f) => ({ label: f.name, icon: 'folder', on: c.folder === f.name, run: () => setMeta(c.id, { folder: f.name }, `Moved to ${f.name}`) })),
    { label: 'New folder…', icon: 'add', run: async () => {
      const name = await promptDialog({ title: 'New folder', iconName: 'folder', label: 'Folder name', confirm: 'Move' });
      if (name && name.trim()) setMeta(c.id, { folder: name.trim().slice(0, 80) }, `Moved to ${name.trim()}`);
    } },
    c.folder ? { label: 'Remove from folder', icon: 'close', run: () => setMeta(c.id, { folder: '' }) } : null].filter(Boolean), { width: 280 });
}
function chatMenu(anchor, c) {
  menu(anchor, [
    { label: c.pinned ? 'Unpin' : 'Pin', icon: 'push_pin', run: () => setMeta(c.id, { pinned: !c.pinned }) },
    { label: 'Move to folder…', sub: c.folder || 'Not in a folder', icon: 'folder', run: () => setTimeout(() => moveToFolder(anchor, c), 0) },
    { label: 'Edit tags…', sub: (c.tags || []).join(', ') || 'No tags', icon: 'sticky_note_2', run: () => editTags(c) },
    { label: c.archived ? 'Unarchive' : 'Archive', icon: 'inventory_2', run: () => setMeta(c.id, { archived: !c.archived }, c.archived ? 'Back in the conversation list' : 'Archived') },
    { label: c.keep ? 'Keep past retention: on' : 'Keep past retention: off', sub: 'Kept conversations are not deleted by the retention period', icon: 'lock', on: !!c.keep,
      run: () => setMeta(c.id, { keep: !c.keep }, c.keep ? 'This conversation follows the retention period again' : 'Kept past the retention period') },
    { label: 'Rename…', icon: 'edit', run: async () => {
      const t = await promptDialog({ title: 'Rename conversation', iconName: 'edit', label: 'Title', value: c.title || '', confirm: 'Rename' });
      if (t !== null && t.trim()) setMeta(c.id, { title: t.trim().slice(0, 200) });
    } },
    'divider',
    { label: 'Delete…', icon: 'delete', danger: true, run: () => deleteChat(c.id) },
  ], { width: 300 });
}
function renderFilters() {
  const box = els.filters; const f = C.filter; const fc = C.facets || {};
  box.textContent = '';
  const chip = (label, iconName, on, run, title) => h('button.chip.small' + (on ? '.on' : ''), { onclick: run, title: title || label, 'aria-pressed': String(!!on) }, icon(iconName, 's16'), h('span.t', label));
  const folders = fc.folders || []; const tags = fc.tags || [];
  put(box,
    folders.length || f.folder ? chip(f.folder || 'Folder', 'folder', !!f.folder, (e) => menu(e.currentTarget, [{ header: 'Folder' },
      { label: 'All folders', on: !f.folder, run: () => { f.folder = ''; loadChats(); } },
      ...folders.map((x) => ({ label: x.name, sub: `${x.count}`, icon: 'folder', on: f.folder === x.name, run: () => { f.folder = x.name; loadChats(); } }))], { width: 240 })) : null,
    tags.length || f.tag ? chip(f.tag || 'Tag', 'sticky_note_2', !!f.tag, (e) => menu(e.currentTarget, [{ header: 'Tag' },
      { label: 'All tags', on: !f.tag, run: () => { f.tag = ''; loadChats(); } },
      ...tags.map((x) => ({ label: x.name, sub: `${x.count}`, icon: 'sticky_note_2', on: f.tag === x.name, run: () => { f.tag = x.name; loadChats(); } }))], { width: 240 })) : null,
    fc.archived || f.archived ? chip(f.archived ? 'Archived' : `Archived${fc.archived ? ` (${fc.archived})` : ''}`, 'inventory_2', f.archived, () => { f.archived = !f.archived; loadChats(); }, 'Show archived conversations') : null);
  box.hidden = !box.children.length;
}
function setChat(patch, persistDefault) {
  Object.assign(C.chat, patch);
  if (persistDefault && C.chat.agent_id === 'default') {
    const p = {};
    if ('reasoning' in patch) p.reasoning = patch.reasoning;
    if ('tools_enabled' in patch) p.tools_enabled = patch.tools_enabled;
    if (Object.keys(p).length) patchSettings(p);
  }
  renderChips();
  if (C.chat.messages.length && !C.streaming) saveChat(C.chat);
}
async function setMode(mode) {
  if (mode === C.chat.mode) return;
  if (mode === 'auto' && !(await confirmDialog({ title: 'Switch to Auto?', iconName: 'bolt', confirm: 'Use Auto', danger: true,
    message: 'In Auto mode nothing needs your approval: the model can write and edit files, run terminal commands, fetch web pages and call MCP and custom tools on its own, in this chat.\n\nUse it only for work you are comfortable leaving unattended.' }))) return false;
  setChat({ mode });
  if (C.chat.agent_id === 'default' && mode !== 'auto') patchSettings({ permission_mode: mode });
}

function renderList() {
  const box = els.list;
  box.textContent = '';
  const filtered = C.query || C.filter.folder || C.filter.tag || C.filter.archived;
  if (C.chat && C.chat._temporary) put(box, h('div.side-item.on.cx-temp-item', icon('visibility_off', 's20'), h('div.tx', h('div.h', 'Temporary chat'), h('div.s', 'Not saved'))));
  const a0 = currentAgent();
  els.sideTitle.textContent = isCode() ? 'Tasks' : `Conversations with ${a0 ? a0.name : 'this agent'}`;
  if (!C.chats.length) { put(box, h('div.empty', { style: { padding: '32px 12px' } }, icon(isCode() ? 'code' : 'forum'), h('div.body-m', filtered ? (isCode() ? 'No tasks match.' : 'No conversations match.') : isCode() ? 'No tasks yet.' : 'No conversations yet.'))); return; }
  let lastGroup = '';
  const now = Date.now() / 1000;
  // codetab: tasks are grouped by folder (most recently used folder first); an agent's conversations by time
  let rows = C.chats;
  if (isCode()) {
    const order = []; const by = new Map();
    for (const c of C.chats) { const k = c.pinned ? '\u0000pinned' : c.cwd || ''; if (!by.has(k)) { by.set(k, []); order.push(k); } by.get(k).push(c); }
    order.sort((x, y) => (x === '\u0000pinned' ? -1 : y === '\u0000pinned' ? 1 : 0));
    rows = order.flatMap((k) => by.get(k));
  }
  for (const c of rows) {
    const age = now - c.updated;
    if (isCode()) {
      const key = c.pinned ? '\u0000pinned' : c.cwd || '';
      if (key !== lastGroup) {
        put(box, h('div.side-group.code-folder', { title: c.pinned ? '' : c.cwd || 'Tasks without a chosen folder use the default from Settings' },
          icon(c.pinned ? 'push_pin' : c.cwd ? 'folder' : 'folder_open', 's16'), c.pinned ? 'Pinned' : c.cwd ? baseName(c.cwd) : 'Default folder'));
        lastGroup = key;
      }
    } else {
      const group = c.pinned ? 'Pinned' : age < 86400 ? 'Today' : age < 7 * 86400 ? 'This week' : 'Earlier';
      if (group !== lastGroup && (!C.query || c.pinned)) { put(box, h('div.side-group', group)); lastGroup = group; }
    }
    const a = agentOf(c.agent_id);
    const open = C.chat && C.chat.id === c.id;
    const model = open ? effectiveModel() : c.model;
    put(box, h('div.side-item.state' + (open ? '.on' : ''), { role: 'button', tabindex: 0, onclick: () => openChat(c.id),
      onkeydown: (e) => { if (e.key === 'Enter') openChat(c.id); } },
      h('div.tx', h('div.h', c.pinned ? icon('push_pin', 's16 cx-pin') : null, c.title || (isCode() ? 'New task' : 'New conversation')), c.snippet ? h('div.s', c.snippet) : null,
        h('div.s.side-meta', model ? h('span.side-model', { title: model }, shortModel(model)) : null, h('span.ellipsis', `${ago(c.updated)}${c.folder ? ' · ' + c.folder : ''}`)),
        (c.tags || []).length ? h('div.s.cx-tags', c.tags.slice(0, 4).map((t) => h('span.cx-tag', t))) : null),
      h('button.icon-btn.small.del.cx-chat-menu', { title: 'Conversation options', 'aria-label': `Options for ${c.title || 'conversation'}`,
        onclick: (e) => { e.stopPropagation(); chatMenu(e.currentTarget, c); }, onkeydown: (e) => e.stopPropagation() }, icon('more_vert'))));
  }
  if (C.chats.length < C.total) put(box, h('button.btn.text.small.cx-more', { onclick: () => loadChats(true) }, icon('expand_more'), `Show more (${C.total - C.chats.length})`));
}

// ------------------------------------------------------------------ chips, status
function renderChips() {
  if (!C.chat) return;
  const a = currentAgent();
  els.agentChip.textContent = '';
  els.agentChip.hidden = isCode();       // codetab: no agent picker; an embedded chat shows its agent
  if (a) put(els.agentChip, avatar(a, 'small'), h('span.ac-name', a.name), icon('open_in_new', 's18'));
  const title = C.chat.title || (C.chat.messages.length ? 'Untitled' : isCode() ? 'New task' : 'New conversation');
  els.title.textContent = title; els.title.title = title;
  els.wb.hidden = !hostOk();
  els.wb.href = C.chat.messages.length && !C.chat._temporary ? `#/workbench/review/${encodeURIComponent(C.chat.id)}` : '#/workbench';
  els.newBtn.title = isCode() ? 'New task' : 'New conversation'; els.newBtn.setAttribute('aria-label', els.newBtn.title);
  els.search.placeholder = isCode() ? 'Search tasks' : 'Search conversations'; els.search.setAttribute('aria-label', els.search.placeholder);
  els.env.refresh();
  els.mode.set(C.chat.mode);
  els.mode.classList.toggle('is-auto', C.chat.mode === 'auto');
  els.mode.classList.toggle('is-plan', C.chat.mode === 'plan');
  // reasoning: only what this chat's model can do
  const R = reasoning(); const fixed = R.kind === 'none' || R.kind === 'always';
  els.reason.textContent = ''; put(els.reason, icon('psychology'), h('span.t', R.kind === 'none' ? 'No reasoning' : `Reasoning: ${R.label(C.chat.reasoning)}`));
  els.reason.classList.toggle('on', R.on(C.chat.reasoning));
  els.reason.classList.toggle('fixed', fixed); els.reason.classList.toggle('unsupported', R.kind === 'none');
  els.reason.setAttribute('aria-disabled', String(fixed));
  els.reason.title = R.kind === 'free' ? 'Reasoning effort' : R.kind === 'toggle' ? `Reasoning on or off. ${R.why}` : R.kind === 'effort' ? `Reasoning effort. ${R.why}` : R.why;
  els.toolsChip.textContent = ''; put(els.toolsChip, icon(C.chat.tools_enabled ? 'build' : 'block'), h('span.t', C.chat.tools_enabled ? 'Tools on' : 'Tools off'));
  els.toolsChip.classList.toggle('on', !!C.chat.tools_enabled);
  const temp = !!C.chat._temporary;
  els.temp.classList.toggle('on', temp); els.temp.setAttribute('aria-pressed', String(temp));
  els.temp.hidden = !!C.chat.messages.length && !temp;
  const adv = advancedSummary();
  els.adv.classList.toggle('on', !!adv); els.adv.lastChild.textContent = adv ? `Advanced: ${adv}` : 'Advanced';
  els.more.classList.toggle('cx-dot', !!adv);
  els.banner.textContent = ''; els.banner.hidden = !temp;
  if (temp) put(els.banner, icon('visibility_off', 's18'), h('span', 'Temporary chat: nothing is saved, it does not appear in the sidebar and it is gone when you reload.'));
  els.prompts.hidden = innerWidth < 600;
  els.input.placeholder = hostOk() && hasTool('read_file') ? 'Message Astrala…   /  commands   @  files' : 'Message Astrala…   /  commands';
  const hint = root.querySelector('.composer-hint');
  hint.textContent = '';
  if (C.chat.mode === 'auto') put(hint, h('span.auto-warn', icon('bolt', 's16'), 'Auto mode: tools run without asking for approval.'));
  else if (C.chat.mode === 'plan') put(hint, h('span', icon('route', 's16'), 'Plan mode: read-only tools; the model proposes a plan instead of acting.'));
  renderStatus();
}
function describeState(st) {
  if (st.offline) return 'Server unreachable';
  const p = st.progress || {};
  const pct = p.total ? ` ${Math.floor((100 * p.done) / p.total)}%` : '…';
  return { downloading: `Downloading${pct}`, loading: `Loading${pct}`, ready: 'Ready', error: 'Error',
    idle: st.sleeping ? 'Asleep · loads on your next message' : 'Loads on your next message' }[st.state] || '';
}
function renderStatus() {
  if (!els.modelChip || !C.chat) return;
  const st = S.status || {};
  const model = effectiveModel(); const lock = fixedModel(); const a = currentAgent();
  watchModel(model);
  const mine = !!model && model === st.model;
  const L = C.streaming ? C.live : null;
  const state = st.offline ? 'Offline' : !mine || (L && (L.queued || L.loading)) ? '' : describeState(st);
  els.modelChip.querySelector('.dot').className = `dot ${!mine ? '' : st.state === 'idle' && st.sleeping ? 'asleep' : st.state || ''}`;
  els.modelChip.querySelector('.mc-name').textContent = model ? shortModel(model) : (st.offline ? 'Offline' : 'Choose a model');
  els.modelChip.querySelector('.mc-state').textContent = state;
  els.modelChip.lastChild.textContent = lock ? 'lock' : 'expand_more';
  els.modelChip.classList.toggle('locked', !!lock);
  els.modelChip.title = !model ? 'Choose a model for this chat'
    : `${lock ? `${a.name} always uses this model. Change it in Agent Studio.\n` : ''}${model}${mine && describeState(st) ? '\n' + describeState(st) : ''}${st.error && mine ? '\n' + st.error : ''}`;
  renderLive();
  renderCtx();
}
function lastStats() {
  if (!C.chat) return null;
  for (let i = C.chat.messages.length - 1; i >= 0; i--) if (C.chat.messages[i].stats) return C.chat.messages[i].stats;
  return null;
}
function renderLive() {
  const box = els.liveStats; const st = S.status || {};
  box.textContent = '';
  const L = C.live;
  if (C.streaming && L) {
    box.classList.add('live');
    put(box, h('span.pulse'));
    if (L.queued) { put(box, h('span.stat.strong', { title: L.queued.reason || '' }, `Queued · position ${L.queued.position}`)); return; }
    if (L.loading) { put(box, h('span.stat.strong', `Loading ${shortModel(L.loading)}…`)); return; }
    put(box, h('span.stat.strong', L.tps ? `${L.tps} tok/s` : 'Starting…'));
    if (L.tokens) put(box, h('span.stat', `${num(L.tokens)} tok`));
    if (L.ttft != null) put(box, h('span.stat', { title: 'Time to first token' }, `first token ${duration(L.ttft)}`));
    put(box, h('span.stat', duration((performance.now() - L.t0) / 1000)));
    return;
  }
  box.classList.remove('live');
  const s = lastStats();
  if (s) {
    if (s.tps) put(box, h('span.stat.strong', { title: 'Speed of the last reply' }, `${s.tps} tok/s`));
    if (s.ttft != null) put(box, h('span.stat', { title: 'Time to first token' }, `first token ${duration(s.ttft)}`));
    if (s.output_tokens != null) put(box, h('span.stat', { title: 'Prompt / cached / output tokens' }, `${compact(s.prompt_tokens)} in${s.cached_tokens ? ` (${compact(s.cached_tokens)} cached)` : ''} · ${compact(s.output_tokens)} out`));
  }
  if (st.memory_gb && st.model === effectiveModel()) put(box, h('span.stat', { title: 'Memory used by this chat’s model' }, `${st.memory_gb} GB`));
  else if (st.system_memory && !s) put(box, h('span.stat', { title: 'System memory in use' }, `${st.system_memory.used_gb} / ${st.system_memory.total_gb} GB RAM`));
}
/** The context window in effect for this chat: its own override, else what the model really runs with
 *  (status while loaded, the last reply's stats), else the model's default. */
function contextInfo() {
  const s = lastStats(); const st = S.status || {}; const model = effectiveModel();
  const mine = !!model && st.model === model;
  const info = C.info && C.info.model === model ? C.info.context : null;
  const fallback = (info && info.default) || (modelOf(model) || {}).context || null;
  const size = (C.chat && C.chat.context) || (C.chat && C.chat.context_changed ? fallback : null)
    || (mine && st.state === 'ready' && st.context_size) || (s && s.context_size) || (mine && st.context_size) || fallback;
  const used = s ? s.context_used || 0 : 0;
  return { size, used, frac: size ? clamp(used / size, 0, 1) : null };
}
function renderCtx() {
  const { size, used, frac } = contextInfo();
  els.ctx.querySelector('.ctx-text').textContent = size ? `${frac && frac < 0.1 ? (frac * 100).toFixed(1) : Math.round(frac * 100)}%` : used ? compact(used) : '–';
  els.ctx.style.setProperty('--p', frac == null ? 0 : frac);
  els.ctx.classList.toggle('warn', frac != null && frac > 0.7);
  els.ctx.classList.toggle('full', frac != null && frac > 0.9);
  els.ctx.title = size ? `Context: ${num(used)} of ${num(size)} tokens. Click for options.` : 'Context size is unknown for this model. Click for options.';
}

// ------------------------------------------------------------------ menus
async function openModelMenu() {
  try { await refreshModels(); } catch {}
  const st = S.status || {}; const cur = effectiveModel(); const lock = fixedModel(); const a = currentAgent(); const def = defaultModel();
  const mine = !!cur && st.model === cur;
  const inMemory = (id) => (S.loaded.find((l) => l.model === id) || {}).state;
  const items = [h('div.menu-status', h('span.dot.' + (!mine ? 'none' : st.state === 'idle' && st.sleeping ? 'asleep' : st.state || 'none')),
    h('div.tx', h('div.h', cur ? shortModel(cur) : 'No model chosen'),
      h('div.s', !cur ? 'Pick a model for this conversation.' : `${mine ? describeState(st) : 'Checking…'}${mine && st.error ? ` · ${st.error}` : ''}`)),
    lock ? icon('lock', 's20') : null)];
  if (lock) items.push({ label: `Fixed by ${a.name}`, sub: 'This agent always uses this model. Change it in Agent Studio.', icon: 'lock', disabled: true });
  const groups = new Map();
  for (const m of S.models.filter((x) => !x.embedding)) (groups.get(m.provider) || groups.set(m.provider, []).get(m.provider)).push(m);
  for (const p of lock ? [] : S.providers) {
    const list = groups.get(p.id) || [];
    if (!list.length && !p.available) continue;
    items.push({ header: p.label, trailing: h('span.chip.small.static' + (p.available ? '.ok' : ''), p.available ? 'available' : 'not running') });
    if (!list.length) items.push({ label: 'No models yet', sub: p.managed ? 'Download one from the Models page.' : 'This server reports no models.', icon: 'info', disabled: true });
    for (const m of list) {
      const sub = [m.label.includes('/') ? m.label.split('/')[0] : null, m.size ? bytes(m.size) : null, m.quant, m.missing ? 'file missing' : null].filter(Boolean).join(' · ');
      const mem = inMemory(m.id);
      items.push({ label: m.label.split('/').pop(), sub, icon: 'deployed_code', on: m.id === cur, keywords: m.id, disabled: m.missing, run: () => setModel(m.id),
        extra: h('div.caps', m.id === def ? h('span.chip.small.static.cap.mark', { title: 'New chats start with this model' }, icon('star'), 'Default') : null,
          mem === 'ready' ? h('span.chip.small.static.cap.ok', 'In memory') : mem ? h('span.chip.small.static.cap', mem === 'unloading' ? 'Unloading…' : 'Loading…') : null,
          capChips(m.capabilities)) });
    }
  }
  items.push('divider');
  if (cur && !lock) {
    items.push(cur === S.settings.default_model ? { label: 'New chats start with this model', icon: 'check', disabled: true }
      : { label: 'Use for new chats', sub: `Make ${shortModel(cur)} the default model${def && def !== cur ? ` (now ${shortModel(def)})` : ''}`, icon: 'star',
        run: async () => { await patchSettings({ default_model: cur }, true); toast(`New chats will start with ${shortModel(cur)}.`); } });
  }
  if (lock) items.push({ label: 'Edit agent', sub: 'Change or release its model', icon: 'smart_toy', run: () => go(`/agents/${a.id}`) });
  if (cur && inMemory(cur)) items.push({ label: 'Unload this model', sub: 'Free its memory now; it loads again on your next message', icon: 'eject', run: () => unloadModel(cur) });
  items.push({ label: 'Model library', sub: 'Download, configure and unload models', icon: 'cloud_download', run: () => go('/models') });
  menu(els.modelChip, items, { search: !lock && S.models.length > 7 ? 'Filter models' : null, width: 420 });
}
/** codetab: talking to a custom agent happens in its entry on the Agents page; the Code page is the built-in agent. */
function openAgentMenu() {
  const items = [{ header: 'Talk to' }];
  if (hostOk()) items.push({ label: 'Code', sub: 'The built-in coding agent, in a folder you choose', icon: 'code', on: isCode(), run: () => go('/code') });
  for (const a of S.agents) items.push({ label: a.name, sub: a.description || 'Studio agent', avatar: avatar(a, 'small'), on: C.chat.agent_id === a.id, run: () => go(`/agents/${encodeURIComponent(a.id)}/chat`) });
  items.push('divider', { label: 'Agents', sub: 'Create, edit and test agents', icon: 'smart_toy', run: () => go('/agents') });
  menu(isCode() ? els.title : els.agentChip, items, { width: 340 });
}
let lastEffort = 'high';
function setReasoning(v) {
  if (C.chat.reasoning && C.chat.reasoning !== 'off') lastEffort = C.chat.reasoning;
  setChat({ reasoning: v }, true);
}
function openReasonMenu() {
  const R = reasoning();
  if (R.kind === 'none' || R.kind === 'always') { toast(R.why); return; }
  if (R.kind === 'toggle') { setReasoning(R.on(C.chat.reasoning) ? 'off' : lastEffort); return; }     // a plain on / off switch
  menu(els.reason, [{ header: 'Reasoning effort' },
    ...R.options.map((o) => ({ label: o.label, sub: o.sub, disabled: o.disabled, on: !o.disabled && R.label(C.chat.reasoning) === o.label, run: () => setReasoning(o.value) }))]);
}
function openContextMenu() {
  const { size, used } = contextInfo();
  menu(els.ctx, [{ header: size ? `${num(used)} of ${num(size)} tokens used` : 'Context' },
    { label: 'Compact conversation', sub: 'Replace earlier messages with a summary to free context', icon: 'compress', disabled: C.streaming || C.chat.messages.length < 3, run: () => compactChat() },
    { label: S.settings.auto_compact ? 'Auto-compact is on' : 'Auto-compact is off', sub: `Compacts automatically above ${Math.round((S.settings.compact_threshold || 0.85) * 100)}% context`, icon: 'auto_awesome',
      run: () => { patchSettings({ auto_compact: !S.settings.auto_compact }); toast(`Auto-compact ${!S.settings.auto_compact ? 'off' : 'on'}`); } },
    { label: 'Context window…', sub: `${size ? `${num(size)} tokens for this chat. ` : ''}Change it in the inspector, with metrics, todos and the system prompt`, icon: 'tune', run: () => { if (els.insp.hidden) toggleInspector(); } }], { alignRight: true, width: 340 });
}
function openExportMenu(e) {
  const anchor = e && e.currentTarget ? e.currentTarget : els.modelChip;
  const ready = async () => {
    if (!C.chat.messages.length) { toast('Nothing to export yet.'); return false; }
    if (C.chat._temporary) { toast('A temporary chat is not stored, so it cannot be exported.'); return false; }
    await saveChat(C.chat); return true;
  };
  const run = async (fmt) => { if (await ready()) downloadUrl(`/api/sessions/${C.chat.id}/export?format=${fmt}`); };
  const share = async (full) => { if (await ready()) downloadUrl(`/api/chats/${C.chat.id}/share?reasoning=${full ? 1 : 0}&tools=${full ? 1 : 0}`); };
  menu(anchor, [{ header: 'Export this chat' }, { label: 'Markdown', sub: 'Readable transcript with reasoning and tool calls', icon: 'article', run: () => run('md') },
    { label: 'JSON', sub: 'Full transcript with per-reply metrics', icon: 'code', run: () => run('json') },
    { label: 'Share as HTML', sub: 'A standalone page with reasoning and tool calls', icon: 'share', run: () => share(true) },
    { label: 'Share as HTML (replies only)', sub: 'Without reasoning and tool calls', icon: 'share', run: () => share(false) },
    'divider', { label: 'Copy as Markdown', icon: 'content_copy', run: async () => {
      if (!C.chat.messages.length) return;
      await saveChat(C.chat);
      const r = await fetch(`/api/sessions/${C.chat.id}/export?format=md`);
      if (await copyText(await r.text())) toast('Transcript copied');
    } }], { alignRight: true });
}
function toggleSide() {
  if (innerWidth <= 900) root.classList.toggle('side-open-mobile');
  else { const open = !root.classList.contains('side-open'); root.classList.toggle('side-open', open); localStorage.setItem(sideOpenKey, open ? '1' : '0'); }
}
function toggleInspector() {
  els.insp.hidden = !els.insp.hidden;
  root.classList.toggle('insp-open', !els.insp.hidden);
  localStorage.setItem(inspKey, els.insp.hidden ? '0' : '1');
  $('#toggle-insp', root).classList.toggle('on', !els.insp.hidden);
  C.infoKey = '';     // read the model's limits again each time the panel opens
  renderInspector();
}

// ------------------------------------------------------------------ context window (inspector)
/** Read the model's context limits and memory cost (once per chat and model; `force` after a change). */
async function loadInfo(force) {
  const chat = C.chat; const model = effectiveModel();
  if (!chat || !model || els.insp.hidden) return;
  const key = `${model}|${chat.id}`;
  if (!force && C.infoKey === key) return;
  C.infoKey = key;
  if (!C.info || C.info.model !== model) C.info = null;
  try {
    const r = await api(`/api/models/info?model=${encodeURIComponent(model)}`);
    if (C.chat !== chat || effectiveModel() !== model) return;
    C.info = r;
  } catch { C.infoKey = ''; return; }
  renderCtx(); renderInspector();
}
/** Log-ish slider stops between the model's minimum and maximum, plus the values that matter now. */
function ctxSteps(c, cur) {
  const max = c.max || 262144; const set = new Set([cur, c.default, max].filter((v) => v && v <= max));
  for (let v = 1024; v < max; v *= 2) for (const x of [v, v * 1.5]) if (x >= c.min && x < max) set.add(x);
  return [...set].sort((a, b) => a - b);
}
function ctxControl() {
  const model = effectiveModel();
  if (!model) return null;
  const c = C.info && C.info.model === model ? C.info.context : null;
  if (!c) return h('div.ctx-ctl.body-s.muted', 'Reading this model’s context window…');
  const cur = C.chat.context || c.default || c.current;       // in effect for this chat
  const steps = ctxSteps(c, cur);
  let v = C.ctxDraft != null ? C.ctxDraft : cur;
  const slider = h('input', { type: 'range', min: 0, max: steps.length - 1, step: 1, 'aria-label': 'Context window' });
  const input = h('input.input.dense.ctx-num', { type: 'number', min: c.min, max: c.max || null, step: 1024, 'aria-label': 'Context window in tokens' });
  const est = h('div.body-s.muted.ctx-est');
  const err = h('div.body-s.ctx-err', { role: 'alert' });
  const apply = h('button.btn.small.filled', { onclick: () => applyContext(v) }, 'Apply');
  const save = h('button.btn.small.text', { title: `Every chat with ${shortModel(model)} starts with this size unless it sets its own`, onclick: () => saveContextDefault(v) }, icon('save'), 'Save as this model’s default');
  const sync = (from) => {
    const bad = !Number.isFinite(v) || v < c.min ? `The context window must be at least ${num(c.min)} tokens.`
      : c.max && v > c.max ? `${num(v)} tokens is more than this model’s maximum of ${num(c.max)}.` : '';
    if (from !== 'slider') slider.value = steps.reduce((best, x, i) => (Math.abs(x - v) < Math.abs(steps[best] - v) ? i : best), 0);
    if (from !== 'input') input.value = Number.isFinite(v) ? v : '';
    err.textContent = bad || C.ctxError; err.hidden = !err.textContent;
    input.classList.toggle('err', !!bad);
    est.hidden = c.bytes_per_1k == null || !!bad;
    if (!est.hidden) {
      const d = ((v - cur) * c.bytes_per_1k) / 1000;
      est.textContent = `≈ ${bytes((v * c.bytes_per_1k) / 1000)} of memory${d ? ` · ${d > 0 ? '+' : '−'}${bytes(Math.abs(d))} vs now` : ''}`;
    }
    apply.disabled = !!bad || v === cur || C.streaming;
    save.disabled = !!bad || v === c.default;
    C.ctxDraft = v === cur ? null : v;
  };
  slider.addEventListener('input', () => { v = steps[+slider.value]; C.ctxError = ''; sync('slider'); });
  input.addEventListener('input', () => { v = input.value === '' ? NaN : Math.round(+input.value); C.ctxError = ''; sync('input'); });
  input.addEventListener('keydown', (e) => { if (e.key === 'Enter' && !apply.disabled) applyContext(v); });
  sync();
  return h('div.ctx-ctl',
    h('div.row.gap8.body-s', h('span.grow', 'Context window'), C.chat.context ? h('span.chip.small.static.tonal', { title: 'Set for this chat only' }, 'this chat') : null,
      h('b.ctx-now', { title: 'In effect for this chat' }, num(cur)), h('span.muted', c.max ? `of ${num(c.max)} max` : 'tokens')),
    slider,
    h('div.row.gap8', input, h('span.body-s.muted', 'tokens'), h('span.grow'), est),
    err,
    h('div.body-s.muted', c.note),
    h('div.row.wrap.gap8', apply,
      h('button.btn.small.text', { disabled: !C.chat.context || C.streaming, title: `Back to the model’s default (${num(c.default)} tokens)`, onclick: () => applyContext(null) }, icon('restart_alt'), 'Reset to default'), save));
}
/** Set (or with null, clear) this chat's context window. A chat that is not saved yet keeps it for its first message. */
async function applyContext(v) {
  const chat = C.chat; const model = effectiveModel();
  const c = C.info && C.info.model === model ? C.info.context : null;
  if (v != null && c && c.max && v > c.max) { C.ctxError = `${num(v)} tokens is more than this model’s maximum of ${num(c.max)}.`; renderInspector(); return; }
  try {
    let r = null;
    if (chat.messages.length) { try { r = await api(`/api/chats/${chat.id}/context`, 'PUT', { context: v, model }); } catch (e) { if (e.status !== 404) throw e; } }
    if (r) { C.info = r; chat.context = r.context.override; } else chat.context = v || null;
  } catch (e) { C.ctxError = e.message; toastError(e); renderInspector(); return; }      // e.g. HTTP 400: above the model's maximum
  chat.context_changed = true; C.ctxDraft = null; C.ctxError = '';
  renderCtx(); renderInspector();
  if (chat.messages.length && !C.streaming) saveChat(chat);
  toast(v ? `This chat now has a context window of ${num(v)} tokens${chat.messages.length ? '' : ' from its first message'}.` : 'This chat is back to the model’s default context window.');
  preload();
}
async function saveContextDefault(v) {
  const model = effectiveModel();
  try {
    C.info = await api('/api/models/context', 'PUT', { model, context: v });
    if (!C.chat.context) C.chat.context_changed = true;
    C.ctxDraft = null; C.ctxError = '';
    toast(`${shortModel(model)} now starts with ${num(v)} tokens of context.`);
    refreshModels().catch(() => {});
  } catch (e) { C.ctxError = e.message; toastError(e); }
  renderCtx(); renderInspector();
}

// ------------------------------------------------------------------ inspector
function renderInspector() {
  const box = els.insp;
  if (!box || box.hidden || !C.chat) return;
  loadInfo();
  const s = lastStats(); const st = S.status || {}; const { size, used, frac } = contextInfo();
  const a = currentAgent();
  const totals = C.chat.messages.reduce((t, m) => { if (m.stats) { t.replies++; t.out += m.stats.output_tokens || 0; t.secs += m.stats.elapsed || 0; } if (m.role === 'tool') t.tools++; return t; }, { replies: 0, out: 0, secs: 0, tools: 0 });
  const metric = (label, value, sub) => h('div.metric', h('div.label-s.muted', label), h('div.mv', value), sub ? h('div.body-s.muted', sub) : null);
  const sysSource = C.chat.system_prompt ? 'This chat' : a && a.instructions ? `Agent: ${a.name}` : (C.lastContext && C.lastContext.system === 'model') ? 'Model preset' : 'Global default';
  const sys = h('textarea.input.dense', { rows: 5, placeholder: a && a.instructions ? a.instructions.slice(0, 400) : (S.settings.system_prompt || '').slice(0, 400),
    oninput: debounce((e) => { C.chat.system_prompt = e.target.value; if (C.chat.messages.length) saveChat(C.chat); srcEl.textContent = e.target.value.trim() ? 'This chat' : (a && a.instructions ? `Agent: ${a.name}` : 'Global default'); }, 300) });
  sys.value = C.chat.system_prompt || '';
  const srcEl = h('span.chip.small.static.tonal', sysSource);
  box.textContent = '';
  // codetab: the side panel has tabs: Changes (this task's edits), Todos, Activity (when the map module exists), Context
  const tabs = [hostOk() ? { id: 'changes', label: 'Changes', icon: 'edit' } : null, { id: 'todos', label: 'Todos', icon: 'checklist' },
    C.act && !C.embed /* an agent's entry has its own Activity button */ ? { id: 'activity', label: 'Activity', icon: 'hub' } : null, { id: 'context', label: 'Context', icon: 'data_usage' }].filter(Boolean);
  if (!tabs.some((t) => t.id === C.side)) C.side = 'context';
  put(box, h('div.insp-head', h('div.title-s.grow', 'Side panel'), h('button.icon-btn.small', { title: 'Close', onclick: toggleInspector }, icon('close'))),
    h('div.insp-tabs', { role: 'tablist', 'aria-label': 'Side panel' }, tabs.map((t) => h('button.insp-tab' + (t.id === C.side ? '.on' : ''), { type: 'button', role: 'tab', 'aria-selected': String(t.id === C.side), 'data-tab': t.id,
      onclick: () => { C.side = t.id; renderInspector(); box.querySelector(`.insp-tab[data-tab="${t.id}"]`)?.focus(); } }, icon(t.icon, 's16'), t.label))));
  if (C.side === 'changes') {
    const host = h('div.insp-body.code-changes', { role: 'tabpanel' });
    put(box, host);
    if (C.chat.messages.length && !C.chat._temporary && !C.streaming) renderChanges(host, C.chat.id);
    else put(host, h('div.body-s.muted', C.streaming ? 'Changes are listed when this reply finishes.' : 'Files this task writes or edits appear here, to accept or reject.'),
      h('a.btn.text.small.ce-wb-link', { href: '#/workbench' }, icon('terminal', 's18'), 'Open the Workbench'));
    return;
  }
  if (C.side === 'todos') {
    const todos = C.chat.todos || [];
    put(box, h('div.insp-body', { role: 'tabpanel' }, todos.length ? h('ul.todos', todos.map((t) => h('li.' + t.status, icon(t.status === 'completed' ? 'task_alt' : t.status === 'in_progress' ? 'pending' : 'radio_button_unchecked', 's18'), t.content)))
      : h('div.body-s.muted', 'No todos yet. The agent keeps a todo list here while it works on a longer task.')));
    return;
  }
  if (C.side === 'activity' && els.actHost) { put(box, h('div.insp-body', { role: 'tabpanel' }, els.actHost)); return; }
  put(box,
    h('div.insp-body', { role: 'tabpanel' },
      h('div.section-title', icon('speed', 's16'), 'Last reply'),
      s ? h('div.metric-grid',
        metric('Speed', s.tps ? `${s.tps}` : '–', 'tokens / s'), metric('First token', s.ttft != null ? duration(s.ttft) : '–', 'time to first token'),
        metric('Prompt', num(s.prompt_tokens), s.cached_tokens ? `${num(s.cached_tokens)} cached` : 'tokens'), metric('Output', num(s.output_tokens), 'tokens'),
        metric('Wall time', duration(s.elapsed), s.prompt_tps ? `prompt ${compact(s.prompt_tps)} tok/s` : ''), metric('Memory', s.memory_gb ? `${s.memory_gb} GB` : st.memory_gb ? `${st.memory_gb} GB` : '–', 'model'))
        : h('div.body-s.muted', 'Metrics appear after the first reply.'),
      h('div.section-title', icon('data_usage', 's16'), 'Context'),
      h('div.col.gap8', progress(frac == null ? 0 : frac, 'thick' + (frac > 0.9 ? '.err' : frac > 0.7 ? '.warn' : '')),
        h('div.row.body-s', h('span.grow', size ? `${num(used)} of ${num(size)} tokens` : used ? `${num(used)} tokens (window size unknown)` : 'No tokens used yet'),
          h('button.btn.small.tonal', { disabled: C.streaming || C.chat.messages.length < 3, onclick: () => compactChat() }, icon('compress'), 'Compact')),
        ctxControl()),
      h('div.section-title', icon('tune', 's16'), 'System prompt', h('span.grow'), srcEl),
      h('div.col.gap8', sys, h('div.body-s.muted', 'Write here to override the prompt for this chat only. Leave empty to use the agent’s or the global default.'),
        h('div.row.wrap', h('button.btn.small.text', { onclick: () => { C.chat.system_prompt = ''; sys.value = ''; srcEl.textContent = a && a.instructions ? `Agent: ${a.name}` : 'Global default'; if (C.chat.messages.length) saveChat(C.chat); } }, icon('restart_alt'), 'Use default'),
          a ? h('button.btn.small.text', { onclick: () => go(`/agents/${a.id}`) }, icon('smart_toy'), 'Edit agent') : h('button.btn.small.text', { onclick: () => openSettings('generation') }, icon('settings'), 'Edit global default'))),
      folderOk() ? [h('div.section-title', icon('folder_open', 's16'), 'Working folder'), h('div.row.gap8', h('span.mono.ellipsis.grow', { title: C.chat.cwd || '' }, C.chat.cwd ? tilde(C.chat.cwd) : `Default: ${tilde(S.settings.cwd) || '~'}`),
        h('button.btn.small.text', { onclick: () => changeFolder() }, icon('folder'), 'Change'))] : null,
      h('div.section-title', icon('history', 's16'), 'This session'),
      h('div.kv',
        h('span', 'Replies'), h('b', num(totals.replies)), h('span', 'Tokens generated'), h('b', num(totals.out)),
        h('span', 'Tool calls'), h('b', num(totals.tools)), h('span', 'Generation time'), h('b', duration(totals.secs)),
        h('span', 'Model'), h('b.ellipsis', { title: effectiveModel() || '' }, shortModel(effectiveModel())),
        hostOk() && !(a && a.cwd) ? null : [h('span', 'Working directory'), h('b.ellipsis.mono', { title: (a && a.cwd) || S.settings.cwd }, ((a && a.cwd) || S.settings.cwd || '').replace(/^\/Users\/[^/]+/, '~'))],
        C.lastContext && C.lastContext.rules ? [h('span', 'Project rules'), h('b', C.lastContext.rules)] : null,
        (C.chat.auto_allow || []).length ? [h('span', 'Always allowed'), h('b', C.chat.auto_allow.join(', '))] : null)));
}

// ------------------------------------------------------------------ messages
const stick = (force) => { if (force || C.atBottom) els.scroll.scrollTop = els.scroll.scrollHeight; };

function emptyState() {
  const a = currentAgent();
  // say only what this account can do (S.tools lists the tools its role has)
  const files = hasTool('read_file', 'list_directory'); const term = hasTool('run_command'); const web = hasTool('web_search', 'web_fetch');
  const kinds = [files ? 'files' : null, term ? 'the terminal' : null, web ? 'the web' : null].filter(Boolean);
  const need = [hasTool('list_directory'), web, hasTool('write_file') && term];
  const st = S.status || {};
  const temp = C.chat && C.chat._temporary;
  if (isCode() && !temp) {       // codetab: the Code page's empty state: the folder, then starters for code work
    const cwd = C.chat && C.chat.cwd;
    const starters = files ? CODE_STARTERS : DEFAULT_STARTERS.filter((_, i) => need[i]);
    return h('div.welcome.code-welcome',
      h('img.welcome-mark', { src: '/static/brand/mark.svg', alt: '', width: 72, height: 72 }),
      h('h1.display', 'What shall we build?'),
      h('div.code-empty-folder',
        cwd ? [h('div.row.gap8', icon('folder_open', 's20'), h('span.mono', { title: cwd }, tilde(cwd))),
          h('button.btn.text.small#code-change-folder', { onclick: () => changeFolder() }, icon('folder'), 'Change folder')]
          : [h('p.body-l.muted', 'A task works in one folder: the agent reads, edits and runs commands there.'),
            h('button.btn.filled#code-pick-folder', { onclick: () => changeFolder() }, icon('folder_open'), 'Choose a folder')]),
      !effectiveModel() && !st.offline ? h('button.btn.tonal', { onclick: openModelMenu }, icon('deployed_code'), 'Choose a model') : null,
      starters.length ? h('div.starters', starters.map((t) => h('button.card.outlined.action', { onclick: () => submit(t) }, h('span.body-m', t), icon('arrow_forward', 's18')))) : null,
      h('div.welcome-tips.body-s.muted', h('span', h('span.kbd', '/'), ' commands'), files ? h('span', h('span.kbd', '@'), ' mention a file') : null, h('span', h('span.kbd', `${modKey} K`), ' command palette')));
  }
  const starters = a ? (a.starters || []) : DEFAULT_STARTERS.filter((_, i) => need[i]);
  return h('div.welcome',
    a ? avatar(a, 'large') : h('img.welcome-mark', { src: '/static/brand/mark.svg', alt: '', width: 88, height: 88 }),
    h('h1.display', temp ? 'Temporary chat' : a ? a.name : 'What shall we explore?'),
    h('p.body-l.muted', temp ? 'Nothing in this conversation is saved. It is gone when you reload or start another chat.'
      : a ? (a.description || 'A studio agent.') : kinds.length ? `Local models, with tools for ${kinds.length > 1 ? kinds.slice(0, -1).join(', ') + ' and ' + kinds.at(-1) : kinds[0]}.` : 'Chat with local models.'),
    !effectiveModel() && !st.offline ? h('button.btn.tonal', { onclick: openModelMenu }, icon('deployed_code'), 'Choose a model') : null,
    starters.length ? h('div.starters', starters.map((t) => h('button.card.outlined.action', { onclick: () => submit(t) }, h('span.body-m', t), icon('arrow_forward', 's18')))) : null,
    h('div.welcome-tips.body-s.muted', h('span', h('span.kbd', '/'), ' commands'), files && hostOk() ? h('span', h('span.kbd', '@'), ' mention a file') : null, h('span', h('span.kbd', `${modKey} K`), ' command palette')));
}

function viewCtx() {
  return {
    results: () => C.results,
    isLast: (m) => { const msgs = C.chat.messages; for (let i = msgs.length - 1; i >= 0; i--) if (msgs[i].role === 'assistant') return msgs[i] === m; return false; },
    regenerate: () => regenerate(),
    busy: () => C.streaming,
    decide: async (callId, decision, m, rule) => {
      const owner = findOwner(callId) || m;
      if (owner && owner._perm) delete owner._perm[callId];
      touch(C.chat.messages.find((x) => x.role === 'assistant' && findCall(callId, [x])) || owner);
      try { await api('/api/permission', 'POST', rule !== undefined ? { id: callId, decision, rule } : { id: callId, decision }); } catch (e) { toastError(e); }
    },
    changed: () => { if (!C.streaming) saveChat(C.chat); },
    metaKey: (m) => `${media('tts')}|${!!m.stopped}|${m.stats ? m.stats.finish_reason : ''}|${!!m.edited}|${branchKey(m)}`,
    extraActions: (m) => {
      const busy = C.streaming; const out = [];
      if (!busy && viewCtx().isLast(m) && m.content && (m.stopped || (m.stats && m.stats.finish_reason === 'length')))
        out.push(h('button.btn.small.tonal.cx-continue', { title: 'Continue this reply where it stopped', onclick: () => continueReply(m) }, icon('play_arrow'), 'Continue'));
      if (m.content && media('tts')) { const b = h('button.icon-btn.small.cx-speak', { title: 'Read aloud', onclick: () => C.mediaMod.speak(m.content, { button: b }) }, icon('play_arrow')); out.push(b); }
      if (!busy && m.content) out.push(h('button.icon-btn.small', { title: 'Edit this reply', onclick: () => editReply(m) }, icon('edit')));
      if (!busy) out.push(h('button.icon-btn.small', { title: 'Branch from here', onclick: () => branchHere(m) }, icon('account_tree')));
      return out;
    },
    after: (m) => branchNav(m),
  };
}
function rebuildResults() {
  C.results = new Map(C.chat.messages.filter((m) => m.role === 'tool').map((m) => [m.tool_call_id, m]));
}
function elFor(m, index) {
  if (m.role === 'user') return userBubble(m, { onEdit: C.streaming ? null : () => editMessage(index), onBranch: C.streaming ? null : () => branchHere(m),
    onCopy: async () => { if (await copyText(m.content || '')) toast('Copied'); }, extra: branchNav(m) });
  if (m.role === 'notice') return noticeEl(m);
  if (m.role === 'summary') return summaryEl(m);
  if (m.role === 'assistant') {
    let v = C.views.get(m);
    if (!v) { v = new AssistantView(m, viewCtx()); C.views.set(m, v); } else v.update();
    return v.root;
  }
  return null;
}
function renderChat() {
  const box = els.messages;
  box.textContent = '';
  C.views = new Map();
  rebuildResults();
  const msgs = C.chat ? C.chat.messages : [];
  if (!msgs.length) { put(box, emptyState()); stick(true); return; }
  let start = 0;
  if (!C.showAll && msgs.length > MAX_RENDERED) {
    start = msgs.length - MAX_RENDERED;
    put(box, h('button.btn.tonal.show-earlier', { onclick: () => { C.showAll = true; renderChat(); } }, icon('expand_less'), `Show ${start} earlier messages`));
  }
  const lastSummary = msgs.map((m) => m.role).lastIndexOf('summary');
  for (let i = start; i < msgs.length; i++) {
    const node = elFor(msgs[i], i);
    if (node) { if (i < lastSummary) node.classList.add('compacted'); msgs[i]._el = node; put(box, node); }
  }
  if (!C.streaming && C.chat.mode === 'plan' && msgs.length && msgs[msgs.length - 1].role === 'assistant' && msgs[msgs.length - 1].content) {
    put(box, h('div.plan-next', icon('route', 's20'), h('span.grow', 'Plan mode: nothing was changed.'),
      h('button.btn.small.tonal', { onclick: async () => { C.chat.mode = 'ask'; renderChips(); submit('Proceed with the plan.'); } }, icon('play_arrow'), 'Carry it out (Ask mode)')));
  }
  stick(true);
}
let raf = 0; const dirty = new Set();
function touch(m) {
  if (!m) return;
  dirty.add(m);
  if (raf) return;
  raf = requestAnimationFrame(() => {
    raf = 0;
    for (const x of dirty) {
      const v = C.views.get(x);
      if (v) v.update();
      else if (x._root) {       // a root-level message not yet in the DOM
        const idx = C.chat.messages.indexOf(x);
        if (idx >= 0) { const node = elFor(x, idx); if (node && !node.isConnected) { els.messages.querySelector('.welcome')?.remove(); put(els.messages, node); x._el = node; } }
      }
    }
    dirty.clear();
    stick();
  });
}
function findOwner(callId, list = C.chat.messages) {
  for (const m of list) {
    if (m.role !== 'assistant') continue;
    for (const c of m.tool_calls || []) {
      if (c.id === callId) return m;
      if (c.sub) { const o = findOwner(callId, c.sub); if (o) return o; }
    }
  }
  return null;
}
function findCall(callId, list = C.chat.messages) {
  for (const m of list) for (const c of (m.role === 'assistant' && m.tool_calls) || []) {
    if (c.id === callId) return { call: c, owner: m };
    if (c.sub) { const r = findCall(callId, c.sub); if (r) return r; }
  }
  return null;
}
function onMessagesClick(e) {
  const btn = e.target.closest('[data-copy]');
  if (btn) {
    const code = btn.closest('pre').querySelector('code').textContent;
    copyText(code).then((ok) => { if (ok) { btn.lastChild.textContent = 'Copied'; setTimeout(() => (btn.lastChild.textContent = 'Copy'), 1200); } });
    return;
  }
  const cite = e.target.closest('[data-cite]');
  if (cite) {
    const msg = cite.closest('.msg.assistant');
    const chip = msg && [...msg.querySelectorAll('.sources .chip')].find((c) => c.querySelector('b').textContent === cite.dataset.cite);
    if (chip) chip.click();
  }
}

// ------------------------------------------------------------------ generation
function setStreaming(v) {
  C.streaming = v;
  root.classList.toggle('streaming', v);
  els.page.classList.toggle('streaming', v);     // tests and styles look for #page-chat.streaming
  updateSend();
}
function updateSend() {
  const hasText = !!els.input.value.trim() || C.attachments.length > 0 || C.files.length > 0 || els.audioIn.count() > 0;
  const stopMode = C.streaming && !hasText;
  els.send.classList.toggle('stop', stopMode);
  els.send.classList.toggle('queueing', C.streaming && hasText);
  els.send.firstChild.textContent = stopMode ? 'stop' : C.streaming ? 'playlist_add' : 'arrow_upward';
  els.send.title = stopMode ? 'Stop (Esc)' : C.streaming ? 'Queue this message' : 'Send (Enter)';
  els.send.disabled = !C.streaming && !hasText;
}
async function submit(text) {
  text = (text ?? els.input.value).trim();
  if (!text && !C.attachments.length && !C.files.length && !els.audioIn.count()) return;
  if (C.extracting) { toast('Wait until the attached files are read.'); return; }
  if (els.audioIn.busy()) { toast('Wait until the audio is recorded and ready.'); return; }   // audioin
  if (text.startsWith('/') && !C.attachments.length && !C.files.length && !els.audioIn.count()) {
    const [name, ...rest] = text.slice(1).split(/\s+/);
    if (COMMANDS.some((c) => c.name === name)) { els.input.value = ''; autosize(); els.suggest.hidden = true; updateSend(); return runCommand(name, rest.join(' ')); }
    if (wsCommands.some((c) => c.name === name)) { els.input.value = ''; autosize(); els.suggest.hidden = true; updateSend(); return runWsCommand(name, rest.join(' ')); }
  }
  const msg = { id: uid(), role: 'user', content: text };
  if (C.attachments.length) msg.images = C.attachments.splice(0);
  if (C.files.length) msg.files = C.files.splice(0).map((f) => ({ name: f.name, text: f.text, size: f.size, chars: f.chars, kind: f.kind }));
  if (els.audioIn.count()) msg.audio = els.audioIn.take();   // audioin: [{ id, name, seconds, transcript }]
  els.input.value = ''; autosize(); renderAttachments(); els.suggest.hidden = true;
  if (C.streaming) { C.queue.push(msg); renderQueue(); updateSend(); return; }
  await sendMessage(msg);
}
async function sendMessage(msg) {
  const chat = C.chat;
  chat.messages.push(msg);
  if (!chat.title) chat.title = (msg.content || '').replace(/\s+/g, ' ').slice(0, 60) || (msg.files ? msg.files[0].name : msg.audio ? 'Voice message' : 'Image');
  await runTurn();
}
function renderQueue() {
  els.queue.textContent = '';
  if (!C.queue.length) return;
  put(els.queue, h('span.label-s.muted', 'QUEUED'), C.queue.map((m, i) => h('span.chip.small.tonal', { title: m.content }, icon('schedule'), h('span.t', m.content.slice(0, 48) || (m.files ? m.files[0].name : 'Image')),
    h('button.icon-btn.small', { style: { width: '20px', height: '20px', marginRight: '-6px' }, title: 'Remove from queue', onclick: () => { C.queue.splice(i, 1); renderQueue(); } }, icon('close', 's16')))));
}
async function regenerate() {
  if (C.streaming || !C.chat) return;
  const msgs = C.chat.messages;
  let i = msgs.length - 1;
  while (i >= 0 && msgs[i].role !== 'user') i--;
  if (i < 0) return;
  fork(i + 1);           // the old reply stays as a branch
  C.chat.topic_state = null;
  await runTurn();
}
function editMessage(index) {
  const m = C.chat.messages[index];
  if (!m || C.streaming) return;
  const ta = h('textarea.input', { rows: Math.min(12, (m.content || '').split('\n').length + 1) });
  ta.value = m.content || '';
  const d = dialog({ title: 'Edit and resend', iconName: 'edit',
    body: h('div.col', ta, h('div.body-s.muted', 'The original message and its replies stay available as a branch.')),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Resend', kind: 'filled', icon: 'send', run: async (x) => {
      x.close();
      const edited = { ...strip(m), id: uid(), content: ta.value.trim() };
      fork(index);
      C.chat.messages.push(edited);
      C.chat.topic_state = null;
      await runTurn();
    } }] });
  ta.addEventListener('keydown', (e) => { if (e.key === 'Enter' && (e.metaKey || e.ctrlKey)) { e.preventDefault(); d.footer.lastChild.click(); } });
}
function editReply(m) {
  if (C.streaming) return;
  const ta = h('textarea.input.mono', { rows: Math.min(18, (m.content || '').split('\n').length + 2) });
  ta.value = m.content || '';
  dialog({ title: 'Edit reply', iconName: 'edit', size: 'large',
    body: h('div.col', ta, h('div.body-s.muted', 'The edited text is what the model sees from now on. The reply is marked as edited.')),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Save', kind: 'filled', icon: 'check', run: (x) => {
      x.close();
      if (ta.value === m.content) return;
      m.content = ta.value; m.edited = true;
      renderChat(); saveChat(C.chat);
    } }] });
}
async function continueReply(m) {
  if (C.streaming || C.chat.messages[C.chat.messages.length - 1] !== m) return;
  await runTurn('/api/chat', { continue: true });
}

// ------------------------------------------------------------------ branches
// chat.messages is always the active path. chat.tree = { forks: { [anchor]: [slot, …] } }, where `anchor` is the
// id of the message a fork follows ('^' = the start) and each slot is a stored alternative continuation
// `{at, m: [messages…]}` or null for the one that is active (the rest of chat.messages after the anchor; inside a
// stored continuation, null means the continuation stored with it). Forks inside inactive branches stay keyed by
// their own (unique) anchor ids. At most MAX_BRANCHES alternatives are stored: the oldest go first, then any
// forks whose anchor no longer exists anywhere are pruned.
function ensureIds(list) { for (const m of list) if (!m.id) m.id = uid(); }
const forks = () => ((C.chat.tree = C.chat.tree || {}).forks = C.chat.tree.forks || {});
const anchorAt = (i) => (i > 0 ? C.chat.messages[i - 1].id : '^');
/** Store messages[i..] as an inactive branch and cut the active path there (a new sibling follows). */
function fork(i) {
  const msgs = C.chat.messages; ensureIds(msgs);
  if (i >= msgs.length) return;
  const A = anchorAt(i); const F = forks();
  const slots = F[A] || [null];
  let cur = slots.indexOf(null); if (cur < 0) { slots.push(null); cur = slots.length - 1; }
  slots[cur] = { at: Date.now(), m: strip(msgs.slice(i)) };
  slots.push(null);
  F[A] = slots;
  msgs.length = i;
  capBranches();
}
function branchHere(m) {
  const i = C.chat.messages.indexOf(m);
  if (i < 0 || C.streaming) return;
  if (i === C.chat.messages.length - 1) { toast('This is already the latest message: just write the next one.'); els.input.focus(); return; }
  fork(i + 1);
  renderChat(); saveChat(C.chat); els.input.focus();
  toast('New branch: write the next message. The previous continuation is kept as a branch.');
}
/** Make alternative `j` of the fork at `anchor` active. */
function switchBranch(anchor, j) {
  const F = forks(); const slots = F[anchor]; const msgs = C.chat.messages;
  const i = anchor === '^' ? 0 : msgs.findIndex((x) => x.id === anchor) + 1;
  if (!slots || (anchor !== '^' && i === 0) || !slots[j]) return false;
  let cur = slots.indexOf(null);
  const rest = msgs.slice(i);
  if (cur < 0) { slots.push(null); cur = slots.length - 1; }
  const next = slots[j].m;
  if (rest.length) slots[cur] = { at: Date.now(), m: strip(rest) };
  slots[j] = null;
  if (!rest.length) { slots.splice(cur, 1); }
  C.chat.messages = msgs.slice(0, i).concat(next);
  if (slots.length <= 1) delete F[anchor];
  return true;
}
function goBranch(chain) {
  if (C.streaming) return;
  for (const [a, j] of chain) switchBranch(a, j);
  C.chat.topic_state = null; C.showAll = false;
  renderChat(); renderInspector(); renderStatus(); saveChat(C.chat);
}
function capBranches() {
  const F = forks();
  const count = () => Object.values(F).reduce((n, s) => n + s.filter(Boolean).length, 0);
  while (count() > MAX_BRANCHES) {
    let best = null;
    for (const [a, s] of Object.entries(F)) s.forEach((x, k) => { if (x && (!best || x.at < best.x.at)) best = { a, k, x }; });
    F[best.a].splice(best.k, 1);
    if (F[best.a].length <= 1) delete F[best.a];
  }
  // prune forks whose anchor message no longer exists in the active path or any stored branch
  const ids = new Set(['^']);
  const walk = (list) => { for (const m of list) if (m.id) ids.add(m.id); };
  walk(C.chat.messages); for (const s of Object.values(F)) for (const x of s) if (x) walk(x.m);
  for (const a of Object.keys(F)) if (!ids.has(a)) delete F[a];
}
/** The fork whose alternatives start with message m (on the active path), if any. */
function forkOf(m) {
  if (!C.chat.tree || !C.chat.tree.forks) return null;
  const i = C.chat.messages.indexOf(m);
  if (i < 0) return null;
  const A = anchorAt(i); const slots = C.chat.tree.forks[A];
  return slots && slots.length > 1 ? { A, slots, cur: slots.indexOf(null) } : null;
}
const branchKey = (m) => { const f = forkOf(m); return f ? `${f.cur}/${f.slots.length}` : ''; };
function branchNav(m) {
  const f = forkOf(m);
  if (!f) return null;
  const go2 = (d) => { const j = f.cur + d; if (j >= 0 && j < f.slots.length) goBranch([[f.A, j]]); };
  return h('div.cx-branch-nav', { role: 'group', 'aria-label': 'Branches' },
    h('button.icon-btn.small', { title: 'Previous branch', disabled: f.cur <= 0 || C.streaming, onclick: () => go2(-1) }, icon('chevron_left')),
    h('span.cx-branch-pos', `${f.cur + 1}/${f.slots.length}`),
    h('button.icon-btn.small', { title: 'Next branch', disabled: f.cur >= f.slots.length - 1 || C.streaming, onclick: () => go2(1) }, icon('chevron_right')),
    h('button.icon-btn.small', { title: 'All branches', onclick: openBranches }, icon('account_tree')));
}
const preview = (list) => {
  const m = list.find((x) => (x.role === 'user' || x.role === 'assistant') && x.content) || list[0];
  return m ? `${m.role === 'user' ? 'You' : 'Reply'}: ${(m.content || '').replace(/\s+/g, ' ').slice(0, 90) || '(no text)'}` : '(empty)';
};
function openBranches() {
  const F = (C.chat.tree && C.chat.tree.forks) || {};
  const rows = [];
  // walk a path; at every fork list its alternatives (indented), descending into stored ones
  const walk = (msgs, chain, depth, isRoot, active) => {
    for (let i = 0; i < msgs.length; i++) {
      const A = i > 0 ? msgs[i - 1].id : isRoot ? '^' : null;
      const slots = A && F[A];
      if (!slots || slots.length < 2) continue;
      slots.forEach((x, j) => {
        const list = x ? x.m : msgs.slice(i);
        const on = active && !x;
        rows.push(h('button.cx-branch-row' + (on ? '.on' : ''), { style: { marginLeft: `${depth * 16}px` }, disabled: on || C.streaming,
          onclick: () => { d.close(); goBranch(chain.concat([[A, j]])); } },
          icon(on ? 'check' : 'account_tree', 's18'), h('span.cx-branch-label', `${j + 1}/${slots.length}`), h('span.cx-branch-text', preview(list))));
        if (x) walk(x.m, chain.concat([[A, j]]), depth + 1, false, false);
      });
    }
  };
  walk(C.chat.messages, [], 0, true, true);
  const d = dialog({ title: 'Branches', iconName: 'account_tree',
    body: rows.length ? h('div.cx-branches', rows) : h('div.body-m.muted', 'This conversation has no branches yet. Edit a message, regenerate a reply or use “Branch from here”.'),
    actions: [{ label: 'Close' }] });
}

function makeReducer(chat, shown, { continuing = false } = {}) {
  const scopes = new Map([[undefined, { list: chat.messages, current: null }]]);
  let resume = continuing ? chat.messages[chat.messages.length - 1] : null;   // `continue`: the first reply appends here
  let pendingSources = null;
  const scope = (parent) => {
    const key = parent || undefined;
    if (!scopes.has(key)) {
      const found = findCall(parent, chat.messages);
      const sub = found ? (found.call.sub = found.call.sub || []) : [];
      scopes.set(key, { list: sub, current: null, ownerCall: found });
    }
    return scopes.get(key);
  };
  const rootOf = (callId) => chat.messages.find((m) => m.role === 'assistant' && findCall(callId, [m]));
  const upd = (m, parent) => { if (shown()) touch(parent ? rootOf(parent) : m); };
  return (ev) => {
    const sc = scope(ev.parent);
    const cur = sc.current;
    const live = C.live;
    switch (ev.type) {
      case 'context': C.lastContext = ev; if (ev.model && live) live.model = ev.model; break;
      case 'queued': case 'loading': {      // waiting for a turn, or for the model to load
        const queued = ev.type === 'queued';
        if (live) { live.queued = queued ? ev : null; live.loading = queued ? null : ev.model; }
        if (cur) { cur._wait = queued ? `Queued · position ${ev.position}${ev.reason ? ` · ${ev.reason}` : ''}` : `Loading ${shortModel(ev.model)}…`; upd(cur, ev.parent); }
        if (shown()) renderStatus();
        if (!queued) pollStatus();
        break;
      }
      case 'ready':                         // now generating
        if (live) { if (live.queued || live.loading) live.t0 = performance.now(); live.queued = live.loading = null; }
        if (cur) { cur._wait = null; upd(cur, ev.parent); }
        if (shown()) renderStatus();
        pollStatus();
        break;
      case 'assistant_start': {
        if (cur) { cur._live = false; upd(cur, ev.parent); }
        if (resume && !ev.parent) {
          const m = resume; resume = null;
          Object.assign(m, { _live: true, _perm: {}, _running: {}, reasoning_content: m.reasoning_content || '', tool_calls: m.tool_calls || [] });
          delete m.stopped;
          sc.current = m; upd(m); break;
        }
        const m = { id: ev.parent ? undefined : uid(), role: 'assistant', content: '', reasoning_content: '', tool_calls: [], _live: true, _perm: {}, _running: {}, _root: !ev.parent };
        if (ev.parent) delete m.id;
        if (ev.topic) m.topic = ev.topic;
        if (pendingSources && !ev.parent) { m.sources = pendingSources; pendingSources = null; }
        sc.list.push(m); sc.current = m;
        if (live) { live.loading = live.queued = null; if (!ev.parent) { live.tokens = 0; live.tps = 0; } }
        if (!ev.parent && shown()) { const node = elFor(m, chat.messages.length - 1); m._el = node; els.messages.querySelector('.welcome')?.remove(); els.messages.querySelector('.plan-next')?.remove(); put(els.messages, node); stick(); }
        else upd(m, ev.parent);
        if (!ev.parent && cur) saveChat(chat);   // keep progress if the tab closes
        break;
      }
      case 'thinking': if (cur) { if (!cur._thinkStart) cur._thinkStart = performance.now(); cur.reasoning_content += ev.text; upd(cur, ev.parent); } break;
      case 'text': if (cur) { if (cur._thinkStart && cur.think_seconds == null) cur.think_seconds = +((performance.now() - cur._thinkStart) / 1000).toFixed(1); cur.content += ev.text; upd(cur, ev.parent); } break;
      case 'tool_call': if (cur) { if (cur._thinkStart && cur.think_seconds == null) cur.think_seconds = +((performance.now() - cur._thinkStart) / 1000).toFixed(1);
        cur.tool_calls.push({ id: ev.id, name: ev.name, arguments: ev.arguments }); upd(cur, ev.parent); } break;
      case 'permission': { const m = findOwner(ev.id, chat.messages); if (m) { m._perm = m._perm || {}; m._perm[ev.id] = Array.isArray(ev.suggest) && ev.suggest.length ? ev.suggest : true; if (ev.every_time) { m._permOnce = m._permOnce || {}; m._permOnce[ev.id] = true; } upd(m, ev.parent); if (shown()) stick(); if (document.hidden) notify('Approval needed', `Allow ${ev.name}?`); } break; }
      case 'tool_running': { const m = findOwner(ev.id, chat.messages); if (m) { m._running = m._running || {}; m._running[ev.id] = true; upd(m, ev.parent); } break; }
      case 'tool_result': {
        const msg = { role: 'tool', tool_call_id: ev.id, name: ev.name, content: ev.content, is_error: ev.is_error };
        if (!ev.parent) msg.id = uid();
        if (ev.meta) msg.meta = ev.meta;
        sc.list.push(msg);
        if (!ev.parent) C.results.set(ev.id, msg);
        const m = findOwner(ev.id, chat.messages);
        upd(m, ev.parent);
        break;
      }
      case 'subagent_start': case 'subagent_end': upd(null, ev.parent); break;
      case 'auto_allow': if (!chat.auto_allow.includes(ev.name)) chat.auto_allow.push(ev.name); break;
      case 'progress': if (live && !ev.parent) { live.tokens = ev.tokens; live.tps = ev.tps; if (ev.ttft != null) live.ttft = ev.ttft; if (shown()) renderLive(); } else if (live && shown()) renderLive(); break;
      case 'stats': if (cur) { const { type, parent, ...s } = ev; cur.stats = s; cur._live = false; upd(cur, ev.parent); }
        if (!ev.parent) { delete chat.context_changed; if (shown()) { renderStatus(); renderInspector(); } }
        break;
      case 'sources': if (cur && !ev.parent) { cur.sources = (cur.sources || []).concat(ev.sources); upd(cur); } else pendingSources = (pendingSources || []).concat(ev.sources); break;
      case 'todos': chat.todos = ev.todos; if (shown()) renderInspector(); break;
      case 'topic': chat._topic = ev; break;
      case 'topic_state': chat.topic_state = ev.state; break;
      case 'audio_input': if (!ev.parent) applyAudioEvent(chat, ev); break;   // audioin: heard or read as a transcript
      case 'notice': case 'error': {
        if (ev.parent) break;
        const m = { id: uid(), role: 'notice', content: ev.message || ev.content || '', error: ev.type === 'error', _root: true };
        chat.messages.push(m);
        if (shown()) { const node = noticeEl(m); m._el = node; put(els.messages, node); stick(); }
        break;
      }
    }
  };
}
function notify(title, body) {
  try { if ('Notification' in window && Notification.permission === 'granted') new Notification(title, { body, icon: '/static/brand/icon-192.png' }); } catch {}
}

async function runTurn(path = '/api/chat', extra = {}) {
  const chat = C.chat;
  const shown = () => C.chat === chat;
  const continuing = !!extra.continue;
  ensureIds(chat.messages);
  setStreaming(true);
  renderChat();
  C.requestId = uid(); C.userStopped = false;
  C.abort = new AbortController();
  C.live = { t0: performance.now(), tokens: 0, tps: 0, ttft: null };
  const t0 = performance.now();
  renderLive();
  const ticker = setInterval(() => { if (shown()) renderLive(); }, 500);
  const reduce0 = makeReducer(chat, shown, { continuing });
  // seam 3: every event of a run goes on the core bus (agententry's activity map listens), and to our own map
  const tag = { chatId: chat.id, agentId: chat.agent_id || 'default' };
  const lastUser = [...chat.messages].reverse().find((m) => m.role === 'user');
  const text = lastUser ? lastUser.content || null : null;
  if (C.act && shown()) { if (typeof C.act.begin === 'function') C.act.begin(text); else C.act.reset(); }
  emit('run-start', { ...tag, text });
  let unfinished = null;   // the "done" event says when the turn stopped before the model finished
  const reduce = (ev) => { if (ev.type === 'done' && !ev.parent) unfinished = ev.unfinished || null; reduce0(ev); if (C.act && shown()) { try { C.act.push(ev); } catch (e) { console.warn(e); } } emit('run-event', { ...tag, ev }); };
  const options = chatOptions(chat);
  const body = {
    request_id: C.requestId, session_id: chat.id, agent_id: chat.agent_id === 'default' ? undefined : chat.agent_id,
    model: effectiveModel() || undefined, context: chat.context || undefined,
    messages: strip(chat.messages), auto_allow: chat.auto_allow, system_prompt: chat.system_prompt || undefined,
    settings: { permission_mode: chat.mode, reasoning: chat.reasoning, tools_enabled: chat.tools_enabled },
    todos: chat.todos, topic_state: chat.topic_state || undefined,
    chat: { title: chat.title, created: chat.created, mode: chat.mode, reasoning: chat.reasoning, tools_enabled: chat.tools_enabled, system_prompt: chat.system_prompt || '',
      tree: chat.tree || undefined, options: chat.options || undefined, cwd: chat.cwd || undefined },
  };
  if (options) body.options = options;
  if (chat._temporary) body.temporary = true;
  if (chat.cwd && hostOk()) body.cwd = chat.cwd;
  if (continuing) body.continue = true;
  else if (chat._prefill) { body.prefill = chat._prefill; chat._prefill = ''; renderChips(); }      // one-shot
  try {
    await stream(path, body, reduce, C.abort.signal);
  } catch (e) {
    if (e.name !== 'AbortError') { chat.messages.push({ id: uid(), role: 'notice', content: e.status ? e.message : `Connection problem: ${e.message}`, error: true }); }
  } finally {
    clearInterval(ticker);
    const clean = (list) => { for (const m of list) { delete m._live; delete m._perm; delete m._running; delete m._thinkStart; delete m._wait; for (const c of m.tool_calls || []) if (c.sub) clean(c.sub); } };
    clean(chat.messages);
    chat.messages = chat.messages.filter((m) => m.role !== 'assistant' || m.content || m.reasoning_content || (m.tool_calls || []).length);
    if (C.userStopped) { const last = chat.messages[chat.messages.length - 1]; if (last && last.role === 'assistant' && last.content) last.stopped = true; }
    setStreaming(false);
    C.requestId = C.abort = null; C.live = null;
    if (C.act && shown()) { try { C.act.done(); } catch (e) { console.warn(e); } }
    emit('run-end', tag);
    if (shown()) { renderChat(); renderStatus(); renderInspector(); }
    await saveChat(chat);
    // a new task (or conversation) gets its own address once it is stored, so a reload reopens it
    if (shown() && !chat._temporary && chat.messages.length && location.hash === routeBase()) history.replaceState(null, '', `${routeBase()}/${encodeURIComponent(chat.id)}`);
    pollStatus();
    const secs = (performance.now() - t0) / 1000;
    if (secs > 15 && document.hidden && localStorage.getItem(notifyKey) === '1') { beep(); notify('Reply finished', chat.title || 'Astrala'); }
    if (shown()) await afterTurn({ unfinished: C.userStopped ? null : unfinished });
  }
}
/** Request options for this chat (`chat.options`), or null when none is set. */
function chatOptions(chat) {
  const o = chat.options || {}; const out = {};
  if (Number.isInteger(o.seed)) out.seed = o.seed;
  if ((o.stop || []).length) out.stop = o.stop.slice(0, 4);
  if (o.format === 'json') out.response_format = { type: 'json_object' };
  else if (o.format === 'schema' && o.schema) {
    try {
      const s = JSON.parse(o.schema);
      out.response_format = { type: 'json_schema', json_schema: s && s.schema && typeof s.schema === 'object' ? { name: s.name || 'response', schema: s.schema } : { name: 'response', schema: s } };
    } catch {}
  } else if (o.format === 'grammar' && o.grammar) out.grammar = o.grammar;
  return Object.keys(out).length ? out : null;
}
function advancedSummary() {
  const c = C.chat; if (!c) return '';
  const o = chatOptions(c) || {};
  return [c._prefill ? 'prefill' : null, o.seed != null ? `seed ${o.seed}` : null, o.stop ? 'stop' : null,
    o.response_format ? (o.response_format.type === 'json_object' ? 'JSON' : 'schema') : null, o.grammar ? 'grammar' : null].filter(Boolean).join(', ');
}
function openAdvanced() {
  const chat = C.chat; const o = { ...(chat.options || {}) };
  const prefill = h('textarea.input.dense', { rows: 2, placeholder: 'The reply starts with this text (next message only)' }); prefill.value = chat._prefill || '';
  const seed = h('input.input.dense', { type: 'number', step: 1, placeholder: 'Random', 'aria-label': 'Seed' }); seed.value = Number.isInteger(o.seed) ? o.seed : '';
  const stop = h('textarea.input.dense', { rows: 2, placeholder: 'One per line, up to 4' }); stop.value = (o.stop || []).join('\n');
  let format = o.format || 'none';
  const schema = h('textarea.input.dense.mono', { rows: 6, placeholder: '{"type": "object", "properties": {"name": {"type": "string"}}, "required": ["name"]}' }); schema.value = o.schema || '';
  const grammar = h('textarea.input.dense.mono', { rows: 5, placeholder: 'root ::= "yes" | "no"' }); grammar.value = o.grammar || '';
  const err = h('div.body-s.cx-adv-err', { role: 'alert' });
  const sync = () => { schema.closest('.cx-adv-schema').hidden = format !== 'schema'; grammar.closest('.cx-adv-grammar').hidden = format !== 'grammar'; };
  const seg = segmented([{ value: 'none', label: 'Text' }, { value: 'json', label: 'JSON object' }, { value: 'schema', label: 'JSON schema' }, { value: 'grammar', label: 'Grammar' }], format, (v) => { format = v; sync(); });
  const body = h('div.col.cx-adv',
    field('Prefill', prefill, 'One-shot: used for your next message only.'),
    field('Seed', seed, 'The same seed and prompt give the same reply where the backend supports it.'),
    field('Stop sequences', stop),
    h('div.label-m', 'Structured output'), seg,
    h('div.cx-adv-schema', field('JSON schema', schema, 'A JSON Schema, or {"name", "schema"}.')),
    h('div.cx-adv-grammar', field('Grammar (GBNF)', grammar, 'Only backends that support grammars use it; others report it as unsupported.')),
    err);
  const d = dialog({ title: 'Advanced options for this chat', iconName: 'tune', body,
    actions: [{ label: 'Clear all', run: (x) => { chat.options = {}; chat._prefill = ''; x.close(); renderChips(); if (chat.messages.length) saveChat(chat); } },
      { label: 'Cancel', run: (x) => x.close() },
      { label: 'Apply', kind: 'filled', run: (x) => {
        const n = seed.value.trim() === '' ? null : Number(seed.value);
        const stops = stop.value.split('\n').map((s) => s.replace(/\\n/g, '\n')).filter((s) => s.trim());
        let e = '';
        if (n != null && !Number.isInteger(n)) e = 'The seed must be a whole number.';
        else if (stops.length > 4) e = 'Use at most 4 stop sequences.';
        else if (format === 'schema') { try { const s = JSON.parse(schema.value); if (!s || typeof s !== 'object' || Array.isArray(s)) e = 'The schema must be a JSON object.'; } catch (ex) { e = `The schema is not valid JSON: ${ex.message}`; } }
        else if (format === 'grammar' && !grammar.value.trim()) e = 'Write a grammar or pick another output format.';
        err.textContent = e; schema.classList.toggle('err', !!e && format === 'schema');
        if (e) return;
        chat.options = { seed: n ?? undefined, stop: stops.length ? stops : undefined, format: format === 'none' ? undefined : format,
          schema: format === 'schema' ? schema.value : undefined, grammar: format === 'grammar' ? grammar.value : undefined };
        chat._prefill = prefill.value;
        x.close(); renderChips();
        if (chat.messages.length && !C.streaming) saveChat(chat);
      } }] });
  sync();
  return d;
}
/** codetab: choose this task's folder (chat.cwd). Mid-task it asks first and leaves a visible note in the conversation. */
async function changeFolder() {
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
  renderChat(); renderChips(); renderInspector();
  if (chat.messages.length) { await saveChat(chat); }
  wsKey = null;
}
/** What the model is told when a task is picked up again after compaction. */
const RESUME_TEXT = 'Continue the task from where you stopped. The summary above covers the earlier conversation; do not start over or repeat finished work.';
/** After a reply: compact when the context is nearly full (or no longer fits), and when the turn had stopped before
 *  the model finished (cut off by the output limit, or the conversation outgrew the context window), pick the task
 *  up again from the compacted conversation instead of leaving it for the user to say "continue". */
async function afterTurn({ unfinished = null } = {}) {
  const chat = C.chat;
  const { frac } = contextInfo();
  const full = unfinished === 'context';
  let compacted = false;
  if (S.settings.auto_compact && chat.messages.length > 4 && (full || (frac != null && frac >= (S.settings.compact_threshold || 0.85)))) {
    toast(full ? 'The conversation no longer fits the context window: compacting it.' : 'Context is nearly full: compacting the conversation.');
    compacted = await compactChat(true);
  }
  if (compacted && (unfinished === 'length' || unfinished === 'context') && C.chat === chat && !C.streaming && !C.queue.length) {
    chat.messages.push({ id: uid(), role: 'notice', content: 'Conversation compacted. Continuing the task where it stopped.' });
    await sendMessage({ id: uid(), role: 'user', content: RESUME_TEXT, auto_resume: true });
    return;
  }
  if (C.queue.length && !C.streaming) {
    const next = C.queue.shift();
    renderQueue();
    await sendMessage(next);
  }
}
async function stop() {
  const ctrl = C.abort;
  C.userStopped = true;
  try { await api('/api/stop', 'POST', { request_id: C.requestId }); } catch {}
  setTimeout(() => { if (ctrl && C.abort === ctrl) ctrl.abort(); }, 1500);
}
async function compactChat(auto = false) {
  const chat = C.chat;
  if (C.streaming || chat.messages.filter((m) => m.role === 'user').length < 2) { if (!auto) toast('Not enough conversation to compact yet.'); return false; }
  setStreaming(true);
  C.requestId = uid(); C.abort = new AbortController();
  C.live = { t0: performance.now(), tokens: 0, tps: 0, ttft: null };
  let text = ''; let failed = null;
  const note = h('div.msg.notice', h('span.spinner.small'), h('span', 'Compacting the conversation…'));
  put(els.messages, note); stick(true);
  try {
    await stream('/api/compact', { request_id: C.requestId, session_id: chat.id, agent_id: chat.agent_id === 'default' ? undefined : chat.agent_id, model: effectiveModel() || undefined, context: chat.context || undefined, messages: strip(chat.messages) },
      (ev) => { if (ev.type === 'text') text += ev.text; else if (ev.type === 'error') failed = ev.message; else if (ev.type === 'progress') { C.live.tokens = ev.tokens; C.live.tps = ev.tps; renderLive(); } }, C.abort.signal);
  } catch (e) { if (e.name !== 'AbortError') failed = e.message; }
  setStreaming(false); C.requestId = C.abort = null; C.live = null;
  if (failed || !text.trim()) { note.remove(); toast(failed || 'Compaction was cancelled.', { error: !!failed }); return false; }
  // Keep the last exchange verbatim; everything before it is represented by the summary.
  const msgs = chat.messages;
  let keepFrom = msgs.length;
  let users = 0;
  for (let i = msgs.length - 1; i >= 0; i--) { if (msgs[i].role === 'user') { users++; keepFrom = i; if (users >= 1) break; } }
  chat.messages = [...msgs.slice(0, keepFrom), { role: 'summary', content: text.trim() }, ...msgs.slice(keepFrom)];
  for (let i = chat.messages.length - 1; i >= 0; i--) if (chat.messages[i].stats) { chat.messages[i].stats.context_used = null; break; }
  renderChat(); renderStatus(); renderInspector();
  await saveChat(chat);
  if (!auto) toast('Conversation compacted. Earlier messages stay visible but are no longer sent to the model.');
  return true;
}

// ------------------------------------------------------------------ composer
function autosize() {
  const t = els.input;
  t.style.height = 'auto';
  t.style.height = Math.min(t.scrollHeight, 240) + 'px';
  t.style.overflowY = t.scrollHeight > 240 ? 'auto' : 'hidden';
}
function renderAttachments() {
  const box = els.attachments;
  box.textContent = '';
  C.attachments.forEach((src, i) => put(box, h('div.thumb', h('img', { src, alt: '' }),
    h('button', { title: 'Remove', onclick: () => { C.attachments.splice(i, 1); renderAttachments(); updateSend(); } }, icon('close', 's16')))));
  C.files.forEach((f, i) => put(box, h('div.cx-file-chip', { title: f.truncated ? 'Long file: only the beginning is sent' : f.name },
    icon(f.pending ? 'schedule' : f.kind === 'image' || f.kind === 'video' ? 'image' : f.kind === 'archive' ? 'inventory_2' : f.kind === 'sqlite' ? 'database' : f.kind === 'binary' ? 'terminal' : f.kind === 'xls' || f.kind === 'ods' || f.kind === 'numbers' ? 'table_chart' : f.kind === 'doc' || f.kind === 'odt' || f.kind === 'pages' ? 'description' : f.kind === 'pdf' || f.kind === 'docx' ? 'description' : f.kind === 'xlsx' || f.kind === 'csv' ? 'table_chart' : 'article', 's18'),
    h('span.cx-file-name', f.name), h('span.cx-file-size', f.pending ? 'reading…' : `${bytes(f.size)}${f.truncated ? ' · shortened' : ''}`),
    f.pending ? null : h('button.icon-btn.small', { title: `Remove ${f.name}`, onclick: () => { C.files.splice(i, 1); renderAttachments(); updateSend(); } }, icon('close', 's16')))));
}
/** Every kind of file has a way in:
 *  - audio: heard by a model that hears audio, otherwise its transcript (audio-input.js);
 *  - pictures: sent as pictures to a model that can see (formats this page cannot draw, such as Photoshop and camera
 *    RAW, are converted on this Mac first); otherwise the text in them is recognised on this Mac;
 *  - videos: frames taken here (sent as pictures, or the text in them) and the soundtrack (heard or transcribed);
 *  - everything else goes to the server, which reads PDF (scans too), Word, Excel and PowerPoint (old .doc/.xls/.ppt
 *    too), Outlook, OpenDocument, Pages/Numbers/Keynote, EPUB, email, RTF, CSV, SQLite, archives (the files inside),
 *    code and text, and the strings of programs; the pictures inside documents come back as pictures for a model that
 *    sees, or as their text. Only what this Mac cannot open at all is refused, with the reason. */
const IMAGE_EXT = /\.(png|jpe?g|jpe|gif|webp|bmp|tiff?|heic|heif|avif|svg|psd|psb|jp2|j2k|ico|icns|tga|exr|dng|cr2|cr3|crw|nef|nrw|arw|srf|sr2|raf|orf|rw2|pef|srw|erf|3fr|mrw|x3f)$/i;
const DRAWABLE = /\.(png|jpe?g|jpe|gif|webp|bmp|tiff?|heic|heif|avif|svg)$/i;   // what this page draws itself
const VIDEO_EXT = /\.(mp4|m4v|mov|webm|mkv|avi|wmv|flv|mpe?g|3gp|ogv|mts|m2ts)$/i;
const isImage = (file) => (file.type || '').startsWith('image/') || IMAGE_EXT.test(file.name || '');
const isVideo = (file) => (file.type || '').startsWith('video/') || (VIDEO_EXT.test(file.name || '') && !(file.type || '').startsWith('audio/'));
const mmss = (s) => { s = Math.max(0, Math.round(s || 0)); return `${Math.floor(s / 60)}:${String(s % 60).padStart(2, '0')}`; };
function addFile(file, opts = {}) {
  if (!file) return;
  const name = file.name || 'This file';
  if (!opts.asText && isVideo(file)) { addVideo(file); return; }
  if (isAudio(file)) { els.audioIn.add(file); return; }   // audioin
  const drawable = DRAWABLE.test(file.name || '') || /^image\/(png|jpeg|gif|webp|bmp|svg|avif|heic|heif|tiff)/.test(file.type || '');
  if (isImage(file) && !opts.asText && !opts.viaServer && canSee() && drawable) { addImage(file); return; }
  if (!file.size) { toast(`${name} is empty${file.type === '' ? ' (folders cannot be attached: attach the files inside)' : ''}.`, { error: true }); return; }
  if (file.size > 25 * 1048576) { toast(`${name} is larger than 25 MB. Attach a smaller file or split it.`, { error: true }); return; }
  const picture = isImage(file);
  const vision = canSee() && !opts.asText;
  const entry = { name: file.name || 'file', size: file.size, pending: true, kind: picture ? 'image' : '' };
  C.files.push(entry); C.extracting++; renderAttachments(); updateSend();
  fetch(`/api/attachments/extract?vision=${vision ? 1 : 0}&name=${encodeURIComponent(file.name || 'file')}`, { method: 'POST', headers: { 'Content-Type': 'application/octet-stream' }, body: file })
    .then(async (r) => {
      const j = await r.json().catch(() => ({}));
      if (!r.ok) throw new Error(`${name}: ${j.detail || (r.status === 415 ? 'this file type cannot be read.' : `the file could not be read (HTTP ${r.status}).`)}`);
      const pics = Array.isArray(j.pictures) ? j.pictures.filter((p) => typeof p === 'string' && p.startsWith('data:image/')) : [];
      pics.forEach((p) => C.attachments.push(p));
      Object.assign(entry, { text: j.text || '', chars: j.chars, truncated: !!j.truncated, kind: j.kind, scanned: !!j.scanned, pending: false });
      if (!entry.text.trim()) {
        if (pics.length) { const i = C.files.indexOf(entry); if (i >= 0) C.files.splice(i, 1); return; }   // a picture, now drawable
        throw new Error(`${name}: no text found in this file.`);
      }
      if (picture && !vision && !opts.asText) toast(`${shortModel(effectiveModel())} cannot see pictures, so the text in ${name} was read instead.`);
      else if (pics.length && !picture) toast(`${pics.length} picture${pics.length === 1 ? '' : 's'} from ${name} ${pics.length === 1 ? 'is' : 'are'} attached too.`);
    })
    .catch((e) => { const i = C.files.indexOf(entry); if (i >= 0) C.files.splice(i, 1); toast(e.message || String(e), { error: true }); })
    .finally(() => { C.extracting--; renderAttachments(); updateSend(); });
}
/** A picture bundle for the server (ocr_vision.hpp): magic, then little-endian u32-prefixed names and bytes. */
function pictureBundle(items) {
  const enc = new TextEncoder();
  const parts = [enc.encode('ASTRALA-PICTURES-1\n')];
  const u32 = (n) => { const b = new Uint8Array(4); new DataView(b.buffer).setUint32(0, n, true); return b; };
  for (const [name, bytes] of items) { const nb = enc.encode(name); parts.push(u32(nb.length), nb, u32(bytes.length), bytes); }
  return new Blob(parts, { type: 'application/octet-stream' });
}
const dataUrlBytes = (url) => { const bin = atob(url.slice(url.indexOf(',') + 1)); const out = new Uint8Array(bin.length); for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i); return out; };
/** A video: up to 8 frames spread over it (pictures for a model that sees, otherwise the text in them) and its
 *  soundtrack (heard or transcribed by audio-input.js). Read here, so a video of any size works without uploading it. */
async function addVideo(file) {
  const name = file.name || 'video';
  const entry = { name, size: file.size, pending: true, kind: 'video' };
  C.files.push(entry); C.extracting++; renderAttachments(); updateSend();
  const url = URL.createObjectURL(file);
  try {
    const v = document.createElement('video');
    v.muted = true; v.playsInline = true; v.preload = 'auto'; v.src = url;
    await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error(`${name}: the video took too long to open.`)), 20000);
      v.onloadeddata = () => { clearTimeout(timer); resolve(); };
      v.onerror = () => { clearTimeout(timer); reject(new Error(`${name}: this video could not be played here, so its frames and sound could not be taken. Convert it to MP4 (H.264) and attach it again.`)); };
    });
    const d = Number.isFinite(v.duration) ? v.duration : 0;
    const n = Math.max(1, Math.min(8, Math.ceil(d / 10)));
    const frames = [];
    for (let i = 0; i < n; i++) {
      const t = d ? Math.min((i + 0.5) * d / n, Math.max(0, d - 0.05)) : 0;
      if (t > 0 || i > 0) {
        await new Promise((resolve) => {
          const done = () => { v.removeEventListener('seeked', done); clearTimeout(timer); resolve(); };
          const timer = setTimeout(done, 5000);
          v.addEventListener('seeked', done);
          v.currentTime = t;
        });
      }
      const w0 = v.videoWidth, h0 = v.videoHeight;
      if (!w0 || !h0) break;
      const s = Math.min(1, 1568 / Math.max(w0, h0));
      const c = h('canvas', { width: Math.max(1, Math.round(w0 * s)), height: Math.max(1, Math.round(h0 * s)) });
      c.getContext('2d').drawImage(v, 0, 0, c.width, c.height);
      frames.push({ t, url: c.toDataURL('image/jpeg', 0.85) });
    }
    const sound = v.audioTracks ? v.audioTracks.length > 0 : true;
    const head = `Video ${name}: ${mmss(d)} long${v.videoWidth ? `, ${v.videoWidth}×${v.videoHeight}` : ''}${sound ? '' : ', no sound'}.`;
    if (!frames.length && !sound) throw new Error(`${name}: no picture or sound could be taken from this video.`);
    if (canSee()) {
      frames.forEach((f) => C.attachments.push(f.url));
      entry.text = frames.length ? `${head} ${frames.length} frame${frames.length === 1 ? ' from it is' : 's from it are'} attached as images (at ${frames.map((f) => mmss(f.t)).join(', ')}).` : head;
    } else if (frames.length) {
      const r = await fetch('/api/attachments/pictures', { method: 'POST', headers: { 'Content-Type': 'application/octet-stream' }, body: pictureBundle(frames.map((f) => [mmss(f.t), dataUrlBytes(f.url)])) });
      const j = await r.json().catch(() => ({}));
      if (!r.ok) throw new Error(`${name}: ${j.detail || `the frames could not be read (HTTP ${r.status}).`}`);
      const seen = (j.items || []).filter((it) => (it.text || '').trim()).map((it) => `[at ${it.name}]\n${it.text.trim()}`);
      entry.text = `${head}\n${seen.length ? `Text seen in its frames:\n\n${seen.join('\n\n')}` : `No text was seen in its frames (${shortModel(effectiveModel())} cannot see pictures; pick a model with vision to look at them).`}`;
    } else entry.text = head;
    Object.assign(entry, { chars: entry.text.length, truncated: false, pending: false });
    if (sound) els.audioIn.add(file, `${name} (sound)`);
  } catch (e) {
    const i = C.files.indexOf(entry); if (i >= 0) C.files.splice(i, 1);
    toast(e.message || String(e), { error: true });
  } finally {
    URL.revokeObjectURL(url);
    C.extracting--; renderAttachments(); updateSend();
  }
}
function addImage(file) {
  if (!file) return;
  const reader = new FileReader();
  const fallback = () => addFile(file, { viaServer: true });   // a format this page cannot draw: drawn on this Mac instead
  reader.onerror = fallback;
  reader.onload = () => {
    const img = new Image();
    img.onerror = () => { fallback(); };
    img.onload = () => {
      const max = 1568;
      const w0 = img.naturalWidth || img.width || 1024, h0 = img.naturalHeight || img.height || 1024;   // an SVG may have no size
      const scale = Math.min(1, max / Math.max(w0, h0));
      if (scale === 1 && file.size < 1_500_000 && /png|jpeg|webp/.test(file.type)) C.attachments.push(reader.result);
      else {
        const c = h('canvas', { width: Math.max(1, Math.round(w0 * scale)), height: Math.max(1, Math.round(h0 * scale)) });
        const g = c.getContext('2d');
        g.fillStyle = '#fff'; g.fillRect(0, 0, c.width, c.height);   // JPEG has no transparency: white, not black
        g.drawImage(img, 0, 0, c.width, c.height);
        C.attachments.push(c.toDataURL('image/jpeg', 0.9));
      }
      renderAttachments(); updateSend();
    };
    img.src = reader.result;
  };
  reader.readAsDataURL(file);
}

// ---- slash commands and @file mentions
const COMMANDS = [
  { name: 'new', icon: 'add', help: 'Start a new task (or conversation, in an agent)' },
  { name: 'folder', icon: 'folder_open', help: 'Choose the folder this task works in', when: () => folderOk() },
  { name: 'compact', icon: 'compress', help: 'Summarize earlier messages to free context' },
  { name: 'plan', icon: 'route', help: 'Switch to Plan mode (read-only tools)' },
  { name: 'ask', icon: 'shield', help: 'Switch to Ask mode (approve risky tools)' },
  { name: 'auto', icon: 'bolt', help: 'Switch to Auto mode (no approvals)' },
  { name: 'model', icon: 'deployed_code', help: 'Choose the model for this chat' },
  { name: 'agent', icon: 'smart_toy', help: 'Talk to an agent (opens it on the Agents page)' },
  { name: 'reasoning', icon: 'psychology', help: 'Set reasoning: off, low, high, max (as far as this chat’s model allows)', arg: 'off|low|high|max' },
  { name: 'tools', icon: 'build', help: 'Turn tools on or off for this chat' },
  { name: 'system', icon: 'tune', help: 'Edit the system prompt for this chat' },
  { name: 'export', icon: 'download', help: 'Export this chat: md or json', arg: 'md|json' },
  { name: 'regenerate', icon: 'refresh', help: 'Regenerate the last reply (the old one stays as a branch)' },
  { name: 'prompts', icon: 'library_books', help: 'Insert a prompt from the library' },
  { name: 'image', icon: 'image', help: 'Generate an image', arg: 'prompt', when: () => media('image') },
  { name: 'branches', icon: 'account_tree', help: 'Show the branches of this conversation' },
  { name: 'temporary', icon: 'visibility_off', help: 'Start a temporary chat (never saved)' },
  { name: 'advanced', icon: 'tune', help: 'Prefill, seed, stop sequences and structured output' },
  { name: 'init', icon: 'edit_note', help: 'Have the model write an AGENTS.md rules file for the working directory' },
  { name: 'search', icon: 'search', help: 'Search past conversations', arg: 'text' },
  { name: 'todos', icon: 'checklist', help: 'Show the todo list and metrics panel' },
  { name: 'settings', icon: 'settings', help: 'Open settings' },
  { name: 'help', icon: 'keyboard', help: 'Keyboard shortcuts and commands' },
];
async function runCommand(name, arg) {
  switch (name) {
    case 'new': case 'clear': newChat(); break;
    case 'folder': changeFolder(); break;
    case 'compact': compactChat(); break;
    case 'plan': case 'ask': case 'auto': if ((await setMode(name)) !== false) els.mode.set(C.chat.mode); break;
    case 'model': openModelMenu(); break;
    case 'agent': openAgentMenu(); break;
    case 'reasoning': {
      const R = reasoning();
      const v = { off: 'off', none: 'off', on: lastEffort, low: 'low', high: 'high', max: 'xhigh', xhigh: 'xhigh' }[arg.trim().toLowerCase()];
      if (R.kind === 'none' || R.kind === 'always') toast(R.why);
      else if (!v) openReasonMenu();
      else {
        setReasoning(v);
        toast(R.kind === 'effort' && v === 'off' && !R.canOff ? `This model cannot turn reasoning off: using its lowest level (${R.label('off')}).` : `Reasoning: ${R.label(v)}${R.kind === 'toggle' && v !== 'off' ? ' (this model only has on and off)' : ''}`);
      }
      break;
    }
    case 'tools': setChat({ tools_enabled: !C.chat.tools_enabled }, true); toast(`Tools ${C.chat.tools_enabled ? 'on' : 'off'} for this chat`); break;
    case 'system': {
      const v = await promptDialog({ title: 'System prompt for this chat', iconName: 'tune', multiline: true, value: C.chat.system_prompt || '', confirm: 'Apply',
        help: 'Overrides the agent’s or the global prompt for this chat only. Leave empty to go back to the default.', placeholder: S.settings.system_prompt });
      if (v !== null) { C.chat.system_prompt = v.trim(); renderInspector(); if (C.chat.messages.length) saveChat(C.chat); toast(v.trim() ? 'System prompt set for this chat' : 'Using the default system prompt'); }
      break;
    }
    case 'export': if (/^(md|json)$/.test(arg.trim())) { if (C.chat.messages.length) { await saveChat(C.chat); downloadUrl(`/api/sessions/${C.chat.id}/export?format=${arg.trim()}`); } else toast('Nothing to export yet.'); } else openExportMenu(); break;
    case 'regenerate': regenerate(); break;
    case 'prompts': openPrompts(); break;
    case 'image': if (arg.trim()) generatePicture(arg.trim()); else { els.input.value = '/image '; autosize(); els.input.focus(); } break;
    case 'branches': openBranches(); break;
    case 'temporary': if (C.chat._temporary) toast('This chat is already temporary.'); else if (C.chat.messages.length) newChat(C.agentId, { temporary: true }); else toggleTemporary(); break;
    case 'advanced': openAdvanced(); break;
    case 'init': submit('Explore this working directory (list it, read the key files) and then write an AGENTS.md file at its root describing the project: purpose, layout, how to run and test it, and conventions to follow. Keep it under 60 lines.'); break;
    case 'search': if (!root.classList.contains('side-open') && !root.classList.contains('side-open-mobile')) toggleSide(); els.search.value = arg; C.query = arg.trim(); loadChats(); els.search.focus(); break;
    case 'todos': C.side = 'todos'; if (els.insp.hidden) toggleInspector(); else renderInspector(); break;
    case 'settings': openSettings(); break;
    case 'help': openShortcuts(); break;
    default: if (wsCommands.some((c) => c.name === name)) return runWsCommand(name, arg); toast(`Unknown command /${name}`);
  }
}
// Custom commands (Settings → Memory → Commands, a project's commands, .astrala/commands/*.md in the working directory).
let wsCommands = []; let wsKey = null;
const wsScope = () => { const a = currentAgent(); return { project_id: (C.chat && C.chat.project_id) || undefined, cwd: (a && a.cwd) || (C.chat && folderOk() && C.chat.cwd) || undefined }; };
async function loadWsCommands() {
  const sc = wsScope(); const q = new URLSearchParams();
  if (sc.project_id) q.set('project', sc.project_id);
  if (sc.cwd) q.set('cwd', sc.cwd);
  try { wsCommands = (await api('/api/workspace/commands?' + q)).commands || []; } catch { wsCommands = []; }
}
async function runWsCommand(name, arg) {
  try {
    const r = await api('/api/workspace/commands/expand', 'POST', { name, arguments: arg, ...wsScope() });
    const msg = { id: uid(), role: 'user', content: r.text };
    if (C.streaming) { C.queue.push(msg); renderQueue(); updateSend(); } else await sendMessage(msg);
  } catch (e) { toastError(e); }
}
export const chatCommands = () => COMMANDS;
let sugItems = []; let sugSel = 0; let sugKind = null; let sugToken = null;
const fileSearch = debounce(async (q) => {
  try {
    const a = currentAgent();
    const dir = (a && a.cwd) || (C.chat && folderOk() && C.chat.cwd) || '';
    const r = await api(`/api/files?q=${encodeURIComponent(q)}${dir ? `&cwd=${encodeURIComponent(dir)}` : ''}`);
    if (sugKind !== 'file') return;
    sugItems = r.files.map((f) => ({ label: f.split('/').pop(), sub: f.includes('/') ? f.slice(0, f.lastIndexOf('/')) : '', value: f, icon: 'description' }));
    sugSel = 0; drawSuggest(r.files.length ? null : 'No matching files in the working directory');
  } catch {}
}, 120);
function updateSuggest() {
  const t = els.input; const val = t.value; const pos = t.selectionStart;
  const before = val.slice(0, pos);
  const slash = /^\/([a-z0-9_-]*)$/.exec(val.slice(0, pos));
  if (slash && pos === val.length) {
    sugKind = 'cmd';
    const key = (C.chat && C.chat.id) || '';
    if (wsKey !== key) { wsKey = key; loadWsCommands().then(() => { if (sugKind === 'cmd') updateSuggest(); }); }
    sugItems = COMMANDS.filter((c) => c.name.startsWith(slash[1]) && (!c.when || c.when())).map((c) => ({ label: '/' + c.name + (c.arg ? ` ${c.arg}` : ''), sub: c.help, value: c, icon: c.icon }))
      .concat(wsCommands.filter((c) => c.name.startsWith(slash[1]) && !COMMANDS.some((b) => b.name === c.name)).map((c) => ({
        label: '/' + c.name + (c.argument_hint ? ` ${c.argument_hint}` : ''), sub: c.description || 'Custom command',
        value: { name: c.name, arg: c.argument_hint || (/\$/.test(c.body || '') ? 'arguments' : '') }, icon: 'terminal' })));
    sugSel = 0; drawSuggest(); return;
  }
  const at = /(^|\s)@([\w.\-/~]*)$/.exec(before);
  if (at) { sugKind = 'file'; sugToken = { start: pos - at[2].length - 1, end: pos }; fileSearch(at[2]); return; }
  sugKind = null; els.suggest.hidden = true;
}
function drawSuggest(emptyText) {
  const box = els.suggest;
  box.textContent = '';
  if (!sugItems.length && !emptyText) { box.hidden = true; return; }
  box.hidden = false;
  put(box, h('div.sug-head', sugKind === 'cmd' ? 'Commands' : 'Files in the working directory'));
  if (emptyText) put(box, h('div.sug-empty', emptyText));
  sugItems.slice(0, 9).forEach((it, i) => put(box, h('button.sug-item' + (i === sugSel ? '.sel' : ''), { onmousedown: (e) => { e.preventDefault(); pickSuggest(i); } },
    icon(it.icon, 's20'), h('span.sl', it.label), h('span.ss', it.sub || ''))));
}
function pickSuggest(i) {
  const it = sugItems[i];
  if (!it) return;
  const t = els.input;
  if (sugKind === 'cmd') {
    if (it.value.arg) { t.value = `/${it.value.name} `; els.suggest.hidden = true; t.focus(); return; }
    t.value = ''; els.suggest.hidden = true; autosize(); updateSend(); runCommand(it.value.name, '');
  } else if (sugKind === 'file' && sugToken) {
    t.value = t.value.slice(0, sugToken.start) + '@' + it.value + ' ' + t.value.slice(sugToken.end);
    const p = sugToken.start + it.value.length + 2;
    t.setSelectionRange(p, p); els.suggest.hidden = true; autosize(); updateSend();
  }
}
function onKey(e) {
  if (!els.suggest.hidden && sugItems.length) {
    if (e.key === 'ArrowDown' || e.key === 'ArrowUp') { e.preventDefault(); sugSel = (sugSel + (e.key === 'ArrowDown' ? 1 : -1) + Math.min(sugItems.length, 9)) % Math.min(sugItems.length, 9); drawSuggest(); return; }
    if (e.key === 'Tab' || (e.key === 'Enter' && !e.shiftKey)) { e.preventDefault(); pickSuggest(sugSel); return; }
    if (e.key === 'Escape') { e.preventDefault(); e.stopPropagation(); els.suggest.hidden = true; return; }
  }
  if (e.key === 'Enter' && !e.shiftKey && !e.isComposing) { e.preventDefault(); submit(); }
  if (e.key === 'ArrowUp' && !els.input.value && C.chat.messages.length && !C.streaming) {
    const lastUser = [...C.chat.messages].reverse().find((m) => m.role === 'user');
    if (lastUser) { els.input.value = lastUser.content || ''; autosize(); updateSend(); e.preventDefault(); }
  }
}
