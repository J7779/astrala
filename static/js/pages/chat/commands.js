// Slash commands: the built-in ones and the custom ones of the account, project and working folder.

import { S, api, uid, downloadUrl, reasoningFor } from '../../core.js';
import { toast, toastError, promptDialog } from '../../ui.js';
import { openSettings, openShortcuts } from '../../app.js';
import { C, currentAgent, els, folderOk, hub, media, reasoning } from './state.js';
import { autosize, renderQueue, updateSend } from './input.js';
import { changeFolder, loadChats, newChat, saveChat, setChat, setMode, setReasoning, toggleTemporary } from './chats.js';
import { openAdvanced } from './options.js';
import { openBranches } from './branches.js';
import { compactChat, generatePicture, sendMessage } from './turn.js';
import { regenerate } from './replies.js';
import { openSide, renderInspector } from './inspector.js';
import { openAgentMenu, openExportMenu, openModelMenu, openPrompts, openReasonMenu } from './menus.js';
import { toggleSide } from './sidebar.js';

export const COMMANDS = [
  { name: 'new', icon: 'add', help: 'Start a new task (or conversation, in an agent)' },
  { name: 'folder', icon: 'folder_open', help: 'Choose the folder this task works in', when: () => folderOk() },
  { name: 'compact', icon: 'compress', help: 'Summarize earlier messages to free context' },
  { name: 'plan', icon: 'route', help: 'Switch to Plan mode (read-only tools)' },
  { name: 'ask', icon: 'shield', help: 'Switch to Ask mode (approve risky tools)' },
  { name: 'auto', icon: 'bolt', help: 'Switch to Auto mode (no approvals)' },
  { name: 'model', icon: 'deployed_code', help: 'Choose the model for this chat' },
  { name: 'agent', icon: 'smart_toy', help: 'Talk to an agent (opens it on the Agents page)' },
  { name: 'reasoning', icon: 'psychology', help: 'Set how much the model reasons, as far as this chat’s model allows',
    get arg() { return C.chat ? reasoning().options.map((o) => o.label.toLowerCase()).join('|') || undefined : 'level'; } },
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
/** The setting /reasoning <arg> means: a level this chat's model has, by name or value, else any level Astrala knows (the
 *  model then uses its nearest one). undefined: no such level. */
function reasoningArg(R, arg) {
  if (arg === 'on') return C.lastEffort;
  const a = arg === 'none' ? 'off' : arg;
  const hit = [...R.options, ...reasoningFor(null).options].find((o) => o.value === a || o.label.toLowerCase() === a);
  return hit ? hit.value : ['xhigh', 'max'].includes(a) ? a : undefined;   // the highest names work on every model
}
export async function runCommand(name, arg) {
  switch (name) {
    case 'new': case 'clear': newChat(); break;
    case 'folder': changeFolder(); break;
    case 'compact': compactChat(); break;
    case 'plan': case 'ask': case 'auto': if ((await setMode(name)) !== false) els.mode.set(C.chat.mode); break;
    case 'model': openModelMenu(); break;
    case 'agent': openAgentMenu(); break;
    case 'reasoning': {
      const R = reasoning();
      const v = reasoningArg(R, arg.trim().toLowerCase());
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
    case 'init': hub.submit('Explore this working directory (list it, read the key files) and then write an AGENTS.md file at its root describing the project: purpose, layout, how to run and test it, and conventions to follow. Keep it under 60 lines.'); break;
    case 'search': if (!els.root.classList.contains('side-open') && !els.root.classList.contains('side-open-mobile')) toggleSide(); els.search.value = arg; C.query = arg.trim(); loadChats(); els.search.focus(); break;
    case 'todos': openSide('todos'); break;
    case 'settings': openSettings(); break;
    case 'help': openShortcuts(); break;
    default: if (wsCommands.some((c) => c.name === name)) return runWsCommand(name, arg); toast(`Unknown command /${name}`);
  }
}
// Custom commands (Settings → Memory → Commands, a project's commands, .astrala/commands/*.md in the working directory).
export let wsCommands = [];
const wsScope = () => { const a = currentAgent(); return { project_id: (C.chat && C.chat.project_id) || undefined, cwd: (a && a.cwd) || (C.chat && folderOk() && C.chat.cwd) || undefined }; };
export async function loadWsCommands() {
  const sc = wsScope(); const q = new URLSearchParams();
  if (sc.project_id) q.set('project', sc.project_id);
  if (sc.cwd) q.set('cwd', sc.cwd);
  try { wsCommands = (await api('/api/workspace/commands?' + q)).commands || []; } catch { wsCommands = []; }
}
export async function runWsCommand(name, arg) {
  try {
    const r = await api('/api/workspace/commands/expand', 'POST', { name, arguments: arg, ...wsScope() });
    const msg = { id: uid(), role: 'user', content: r.text };
    if (C.streaming) { C.queue.push(msg); renderQueue(); updateSend(); } else await sendMessage(msg);
  } catch (e) { toastError(e); }
}
