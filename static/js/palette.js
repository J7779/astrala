// Command palette (Ctrl/Cmd+K) and the keyboard shortcut sheet.

import { $, h, icon, S, api, emit, shortModel, modKey, clamp, put } from './core.js';
import { dialog } from './ui.js';
import { go, unloadModel, toggleTheme, openSettings, pageModule, chatWith, codeOk, newTask } from './app.js';

let open = null;

function score(q, text) {
  if (!q) return 1;
  const t = text.toLowerCase();
  const i = t.indexOf(q);
  if (i >= 0) return 100 - i - (t.length - q.length) * 0.01;
  let ti = 0; let sc = 0; let last = -2;
  for (const ch of q) { ti = t.indexOf(ch, ti); if (ti < 0) return 0; sc += ti === last + 1 ? 2 : 1; last = ti; ti++; }
  return sc;
}

// Other modules add entries (e.g. the pages in the More sheet): fn() → [{...same shape as below}].
const sources = [];
export function addPaletteSource(fn) { if (!sources.includes(fn)) sources.push(fn); }
async function actions() {
  // The Code page (#/code) is for accounts with host access; the conversation commands act on the open task.
  const code = codeOk();
  const chatCmd = (name, arg) => async () => { if (!/^#\/(code|agents\/[^/]+\/chat)/.test(location.hash)) go('/code'); await pageModule('chat'); emit('chat-command', { name, arg }); };
  const list = [
    code ? { label: 'New task', icon: 'add', hint: `${modKey} ⇧ O`, run: () => newTask() } : null,
    code ? { label: 'Go to Code', icon: 'code', run: () => go('/code') } : null,
    { label: 'Go to Agents', icon: 'smart_toy', run: () => go('/agents') },
    { label: 'Go to Models', icon: 'deployed_code', run: () => go('/models') },
    { label: 'Go to Analytics', icon: 'monitoring', run: () => go('/analytics') },
    { label: 'Go to Sessions', icon: 'history', run: () => go('/sessions') },
    { label: 'Open settings', icon: 'settings', hint: `${modKey} ,`, run: () => openSettings() },
    { label: 'Settings: tools and permissions', icon: 'shield', run: () => openSettings('tools') },
    { label: 'Settings: MCP servers', icon: 'extension', run: () => openSettings('mcp') },
    { label: 'Settings: data and privacy', icon: 'database', run: () => openSettings('data') },
    { label: 'Toggle light / dark theme', icon: 'contrast', hint: `${modKey} ⇧ L`, run: toggleTheme },
    { label: 'Keyboard shortcuts', icon: 'keyboard', hint: `${modKey} /`, run: openShortcuts },
    { label: 'Search Hugging Face for models', icon: 'travel_explore', run: async () => { go('/models'); await pageModule('models'); emit('open-hub-search', ''); } },
    code ? { label: 'Choose the folder of this task', icon: 'folder_open', run: chatCmd('folder') } : null,
    { label: 'Compact this conversation', icon: 'compress', run: chatCmd('compact') },
    { label: 'Mode: Ask (approve risky tools)', icon: 'shield', run: chatCmd('ask') },
    { label: 'Mode: Auto (no approvals)', icon: 'bolt', run: chatCmd('auto') },
    { label: 'Mode: Plan (read-only)', icon: 'route', run: chatCmd('plan') },
    { label: 'Edit this conversation’s system prompt', icon: 'tune', run: chatCmd('system') },
    { label: 'Export this conversation as Markdown', icon: 'article', run: chatCmd('export', 'md') },
    { label: 'Export this conversation as JSON', icon: 'code', run: chatCmd('export', 'json') },
    { label: 'Regenerate the last reply', icon: 'refresh', run: chatCmd('regenerate') },
    { label: 'Unload all models from memory', icon: 'eject', run: () => unloadModel() },
    { label: 'Settings: memory and default model', icon: 'memory', run: () => openSettings('generation') },
  ].filter(Boolean);
  if (code) for (const m of S.models.filter((x) => !x.embedding)) list.push({ label: `Use model in this task: ${shortModel(m.id)}`, sub: `${m.provider_label}${m.quant ? ' · ' + m.quant : ''}`, icon: 'deployed_code',
    run: async () => { if (!/^#\/(code|agents\/[^/]+\/chat)/.test(location.hash)) go('/code'); await pageModule('chat'); emit('chat-model', m.id); } });
  for (const a of S.agents) list.push({ label: `Talk to ${a.name}`, sub: a.description, icon: a.icon || 'smart_toy', run: () => chatWith(a.id) },
    { label: `Edit agent: ${a.name}`, icon: 'edit', run: () => go(`/agents/${a.id}`) });
  try {
    for (const c of (await api('/api/chats?limit=40')).chats) {
      const own = c.agent_id && c.agent_id !== 'default';
      if (!own && !code) continue;
      list.push({ label: c.title || (own ? 'New conversation' : 'New task'), sub: own ? `Conversation with ${c.agent_name || 'an agent'}` : 'Code task', icon: own ? 'forum' : 'code',
        run: () => go(own ? `/agents/${encodeURIComponent(c.agent_id)}/chat/${encodeURIComponent(c.id)}` : `/code/${encodeURIComponent(c.id)}`), group: 'chat' });
    }
  } catch {}
  for (const fn of sources) { try { list.push(...(await fn())); } catch (e) { console.error(e); } }
  return list;
}

export async function openPalette() {
  if (open) { open.querySelector('input').focus(); return; }
  const input = h('input', { type: 'text', placeholder: 'Type a command, model, agent or conversation…', 'aria-label': 'Command palette', spellcheck: 'false' });
  const list = h('div.palette-list', { role: 'listbox' });
  const scrim = h('div.scrim.palette-scrim');
  const box = h('div.palette', { role: 'dialog', 'aria-label': 'Command palette' }, h('div.palette-input', icon('search'), input, h('span.kbd', 'esc')), list);
  put(scrim, box);
  let items = await actions(); let shown = []; let sel = 0;
  const close = () => { scrim.remove(); open = null; };
  const render = () => {
    const q = input.value.trim().toLowerCase();
    shown = items.map((it) => ({ it, s: score(q, `${it.label} ${it.sub || ''}`) })).filter((x) => x.s > 0 && (q || !x.it.group)).sort((a, b) => b.s - a.s).slice(0, 40).map((x) => x.it);
    sel = clamp(sel, 0, Math.max(0, shown.length - 1));
    list.textContent = '';
    if (!shown.length) put(list, h('div.palette-empty', 'No matching command'));
    shown.forEach((it, i) => put(list, h('button.palette-item' + (i === sel ? '.sel' : ''), { role: 'option', onclick: () => { close(); it.run(); }, onmousemove: () => { if (sel !== i) { sel = i; [...list.children].forEach((c, j) => c.classList.toggle('sel', j === i)); } } },
      icon(it.icon, 's20'), h('span.grow.ellipsis', it.label, it.sub ? h('span.sub', it.sub) : null), it.hint ? h('span.kbd', it.hint) : null)));
  };
  input.addEventListener('input', () => { sel = 0; render(); });
  input.addEventListener('keydown', (e) => {
    if (e.key === 'ArrowDown' || e.key === 'ArrowUp') { e.preventDefault(); sel = clamp(sel + (e.key === 'ArrowDown' ? 1 : -1), 0, shown.length - 1); render(); list.children[sel]?.scrollIntoView({ block: 'nearest' }); }
    else if (e.key === 'Enter') { e.preventDefault(); const it = shown[sel]; if (it) { close(); it.run(); } }
    else if (e.key === 'Escape') { e.preventDefault(); e.stopPropagation(); close(); }
  });
  scrim.addEventListener('mousedown', (e) => { if (e.target === scrim) close(); });
  $('#overlays').append(scrim);
  open = scrim;
  render();
  input.focus();
}

export async function openShortcuts() {
  const keys = [
    [`${modKey} K`, 'Command palette'], [`${modKey} ⇧ O`, 'New task'], [`${modKey} ,`, 'Settings'], [`${modKey} /`, 'This list'],
    [`${modKey} 1 – 5`, 'The first five pages in the rail'], [`${modKey} ⇧ L`, 'Light / dark theme'], ['/', 'Focus the message box'],
    ['Enter', 'Send (queues the message while a reply is streaming)'], ['⇧ Enter', 'New line'], ['Esc', 'Stop the reply, or close a menu or dialog'], ['↑', 'Recall your last message (empty box)'],
    ['@', 'Attach a file from the working directory'],
  ];
  let cmds = [];
  try { cmds = (await pageModule('chat')).chatCommands(); } catch {}
  dialog({ title: 'Shortcuts and commands', iconName: 'keyboard', size: 'wide',
    body: h('div.shortcut-cols', h('div', h('div.section-title', 'Keyboard'), h('div.kv.keys', keys.map(([k, d]) => [h('span', h('span.kbd', k)), h('b', d)]))),
      h('div', h('div.section-title', 'Slash commands'), h('div.kv.keys', cmds.map((c) => [h('span', h('span.kbd', '/' + c.name)), h('b', c.help)])))),
    actions: [{ label: 'Close' }] });
}
