// Chat page: the entry. It builds the page (session list, conversation, composer, side panel), connects its modules
// (pages/chat/*.js) and app events to it, and lends the chat UI to an agent's entry.
//   state      what is open and what follows from it        chats       opening, saving and changing conversations
//   messages   drawing the conversation                     events      a running reply's events, applied to it
//   turn       sending, streaming, stopping, compacting     replies     edit, regenerate, continue
//   branches   alternative continuations                    options     prefill, seed, stop sequences, output format
//   composer   the message box, commands and @ files        attachments files, pictures, video and sound
//   status     chips, model state, live figures             menus       model, reasoning, context, export, more
//   sidebar, inspector (with context), welcome              input       the box itself and the queue

import { h, icon, S, api, on, debounce, put, loadCss } from '../core.js';
import { toastError, segmented } from '../ui.js';
import { audioComposer } from '../audio-input.js';   // audioin
import { go, pageModule } from '../app.js';
import { envBar, loadEnv } from '../code-env.js';   // codetab
import { C, els, hub, hostOk, isCode, folderOk, currentAgent, effectiveModel } from './chat/state.js';
import { autosize, insertText, updateSend } from './chat/input.js';
import { addFile, renderAttachments } from './chat/attachments.js';
import { applyDefaults, changeFolder, loadChats, newChat, openChat, setChat, setMode, setModel, startModel, toggleTemporary, warm } from './chat/chats.js';
import { openAdvanced } from './chat/options.js';
import { renderChips, renderStatus } from './chat/status.js';
import { onMessagesClick, renderChat, stick } from './chat/messages.js';
import { stop } from './chat/turn.js';
import { continueReply, editMessage, editReply, regenerate } from './chat/replies.js';
import { renderInspector, toggleInspector, inspKey } from './chat/inspector.js';
import { openComposerMenu, openContextMenu, openExportMenu, openModelMenu, openPrompts, openReasonMenu } from './chat/menus.js';
import { renderFilters, renderList, toggleSide, sideOpenKey } from './chat/sidebar.js';
import { COMMANDS, runCommand } from './chat/commands.js';
import { onKey, submit, updateSuggest } from './chat/composer.js';

Object.assign(hub, { renderChat, renderList, renderFilters, renderChips, renderInspector, submit, openModelMenu, regenerate, continueReply, editMessage, editReply });

export const chatCommands = () => COMMANDS;

const MODES = [
  { value: 'ask', label: 'Ask', icon: 'shield', title: 'Ask before writing files, running commands, fetching pages or calling MCP tools' },
  { value: 'auto', label: 'Auto', icon: 'bolt', title: 'Auto: nothing needs approval. The model can change files and run commands on its own.' },
  { value: 'plan', label: 'Plan', icon: 'route', title: 'Plan: read-only tools only. The model investigates and proposes a plan.' },
];

export async function mount(el) {
  // codetab: everything lives in one element (display: contents) that embedAgentChat moves between hosts
  els.page = el;
  els.root = h('div.chat-root');
  put(el, els.root);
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
    pick: () => changeFolder(), getModel: () => effectiveModel(), onModel: (chip) => openModelMenu(chip), showFolder: () => folderOk() });
  els.reason = h('button.chip.state', { title: 'Reasoning effort', 'aria-haspopup': 'menu', onclick: openReasonMenu });
  els.attach = h('button.icon-btn', { title: 'Attach any file: pictures, video, audio, PDF, Office (old and new), Pages, Numbers, Keynote, OpenDocument, email, archives, databases, code or text', onclick: () => els.file.click() }, icon('attach_file'));
  els.more = h('button.icon-btn#composer-more', { title: 'More: prompts, image generation, notifications', 'aria-label': 'More composer actions', 'aria-haspopup': 'menu', onclick: openComposerMenu }, icon('add'));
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
      els.export = h('button.icon-btn', { title: 'Export this task', 'aria-label': 'Export this task', 'aria-haspopup': 'menu', onclick: openExportMenu }, icon('download')),
      h('button.icon-btn#toggle-insp', { title: 'Changes, todos, activity and context', onclick: toggleInspector }, icon('view_sidebar'))),
    els.banner, els.scroll, h('footer.composer-wrap', composer, h('div.composer-hint.body-s.muted')));
  put(els.root, h('div.chat-layout', side, h('div.side-scrim', { onclick: toggleSide }), main, els.insp));
  els.root.classList.toggle('side-open', localStorage.getItem(sideOpenKey) !== '0' && innerWidth > 900);
  if (localStorage.getItem(inspKey) === '1' && innerWidth > 1280) toggleInspector();

  els.input.addEventListener('input', () => { autosize(); updateSuggest(); updateSend(); warm(); });
  els.input.addEventListener('keydown', onKey);
  els.input.addEventListener('paste', (e) => {
    const files = [...e.clipboardData.items].filter((i) => i.kind === 'file').map((i) => i.getAsFile()).filter(Boolean);
    if (files.length) { e.preventDefault(); files.forEach(addFile); }
  });
  els.input.addEventListener('blur', () => setTimeout(() => { if (document.activeElement !== els.input) els.suggest.hidden = true; }, 150));
  els.messages.addEventListener('click', onMessagesClick);
  els.root.addEventListener('dragover', (e) => { if ([...e.dataTransfer.items].some((i) => i.kind === 'file')) e.preventDefault(); });
  els.root.addEventListener('drop', (e) => { const files = [...e.dataTransfer.files]; if (files.length) { e.preventDefault(); files.forEach(addFile); } });

  on('status', renderStatus); on('agents', () => { renderChips(); renderList(); });
  on('models', () => {
    if (C.chat && !C.chat.messages.length) {
      startModel(C.chat);
      if (!!els.messages.querySelector('.cx-get-model') === !!effectiveModel()) renderChat();      // the empty state asks for a model only while there is none
    }
    renderChips();
  });
  on('settings', () => { if (C.chat && !C.chat.messages.length) applyDefaults(C.chat); renderChips(); });
  // Simple / Advanced: redraw what depends on it. The message box and a conversation on screen stay as they are (their
  // figures and extra buttons are .adv-only), so nothing typed, opened or streaming is lost.
  on('mode', () => { renderChips(); renderFilters(); renderList(); renderInspector(); if (!C.chat.messages.length) renderChat(); });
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

export async function show(params) {
  if (C.embed) releaseAgentChat();         // the Code page takes the chat UI back from an agent entry
  if (params[0] && (!C.chat || C.chat.id !== params[0])) await openChat(params[0]);
  if (innerWidth > 700) setTimeout(() => els.input.focus(), 30);
}

// ------------------------------------------------------------------ embedding in an agent entry (seam 2)
/** Mount the chat UI into `hostEl`, fixed to one agent (its own conversation list, no agent picker). One instance:
 *  it is moved here from the Code page and back by releaseAgentChat(). */
export async function embedAgentChat(hostEl, { agentId, chatId } = {}) {
  if (!els.root) await pageModule('chat');
  if (!agentId) throw new Error('embedAgentChat needs an agentId');
  const same = C.embed && C.embed.agentId === agentId;
  const full = same && C.embed.full ? C.embed.full : await api(`/api/agents/${encodeURIComponent(agentId)}`).catch(() => null);
  C.embed = { agentId, host: hostEl, full };
  if (els.root.parentNode !== hostEl) hostEl.append(els.root);
  els.root.classList.add('embedded');
  if (!same) { C.filter = { archived: false, folder: '', tag: '' }; C.query = ''; els.search.value = ''; C.chats = []; }
  if (chatId) {
    if (!C.chat || C.chat.id !== chatId) { const prev = C.chat; await openChat(chatId); if (C.chat === prev && !same) newChat(agentId); }
  } else if (!same || !C.chat || C.chat.agent_id !== agentId) newChat(agentId);
  renderChat(); renderChips(); renderInspector();
  loadChats();
  return { element: els.root };
}
/** Put the chat UI back on the Code page (a reply that is still streaming keeps going and is saved). */
export function releaseAgentChat() {
  if (!els.root) return;
  const was = C.embed;
  C.embed = null;
  els.root.classList.remove('embedded');
  if (els.root.parentNode !== els.page) els.page.append(els.root);
  if (was) { C.filter = { archived: false, folder: '', tag: '' }; C.query = ''; els.search.value = ''; newChat(); loadChats(); }
}
