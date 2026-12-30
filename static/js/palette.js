// Command palette (Ctrl/Cmd+K). It lists the same things in Simple and Advanced mode.

import { $, h, icon, S, api, emit, shortModel, modKey, clamp, put } from './core.js';
import { go, pageModule, chatWith, codeOk, newTask } from './shell/router.js';
import { unloadModel } from './shell/status.js';
import { toggleTheme } from './shell/theme.js';
import { openSettings, openShortcuts } from './shell/overlays.js';
import { pageCommands, modeCommand, shellCommands } from './shell/commands.js';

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

// Other modules can add entries: fn() → [{...same shape as below}].
const sources = [];
export function addPaletteSource(fn) { if (!sources.includes(fn)) sources.push(fn); }
async function actions() {
  // The Code page (#/code) is for accounts with host access; the conversation commands act on the open task.
  const code = codeOk();
  const chatCmd = (name, arg) => async () => { if (!/^#\/(code|agents\/[^/]+\/chat)/.test(location.hash)) go('/code'); await pageModule('chat'); emit('chat-command', { name, arg }); };
  const list = [
    code ? { label: 'New task', icon: 'add', hint: `${modKey} ⇧ O`, run: () => newTask() } : null,
    ...pageCommands(),
    { label: 'Open settings', icon: 'settings', hint: `${modKey} ,`, run: () => openSettings() },
    modeCommand(),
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
  list.push(...shellCommands());
  for (const fn of sources) { try { list.push(...(await fn())); } catch (e) { console.error(e); } }
  return list;
}

export async function openPalette() {
  if (open) { open.querySelector('input').focus(); return; }
  const input = h('input', { type: 'text', placeholder: 'Type a command, model, agent or conversation…', 'aria-label': 'Command palette', spellcheck: 'false',
    role: 'combobox', 'aria-expanded': 'true', 'aria-controls': 'palette-list', 'aria-autocomplete': 'list' });
  const list = h('div.palette-list#palette-list', { role: 'listbox', 'aria-label': 'Commands' });
  const scrim = h('div.scrim.palette-scrim');
  const box = h('div.palette', { role: 'dialog', 'aria-modal': 'true', 'aria-label': 'Command palette' }, h('div.palette-input', icon('search'), input, h('span.kbd', 'esc')), list);
  put(scrim, box);
  const back = document.activeElement;
  open = scrim;   // before the wait, so a second Ctrl/Cmd+K does not open another one
  const items = await actions(); let shown = []; let sel = 0;
  const close = () => { scrim.remove(); open = null; };
  const dismiss = () => { close(); back?.focus?.(); };   // closed without choosing: the focus goes back
  const mark = () => {
    [...list.children].forEach((c, i) => { c.classList.toggle('sel', i === sel); c.setAttribute('aria-selected', String(i === sel)); });
    input.setAttribute('aria-activedescendant', `palette-${sel}`);
  };
  const render = () => {
    const q = input.value.trim().toLowerCase();
    shown = items.map((it) => ({ it, s: score(q, `${it.label} ${it.sub || ''}`) })).filter((x) => x.s > 0 && (q || !x.it.group)).sort((a, b) => b.s - a.s).slice(0, 40).map((x) => x.it);
    sel = clamp(sel, 0, Math.max(0, shown.length - 1));
    list.textContent = '';
    if (!shown.length) put(list, h('div.palette-empty', 'No matching command'));
    shown.forEach((it, i) => put(list, h(`button.palette-item#palette-${i}`, { type: 'button', role: 'option', tabindex: '-1', onclick: () => { close(); it.run(); }, onmousemove: () => { if (sel !== i) { sel = i; mark(); } } },
      icon(it.icon, 's20'), h('span.grow.ellipsis', it.label, it.sub ? h('span.sub', it.sub) : null), it.hint ? h('span.kbd', it.hint) : null)));
    if (shown.length) mark(); else input.removeAttribute('aria-activedescendant');
  };
  input.addEventListener('input', () => { sel = 0; render(); });
  input.addEventListener('keydown', (e) => {
    if (e.key === 'ArrowDown' || e.key === 'ArrowUp') { e.preventDefault(); sel = clamp(sel + (e.key === 'ArrowDown' ? 1 : -1), 0, Math.max(0, shown.length - 1)); if (shown.length) mark(); list.children[sel]?.scrollIntoView({ block: 'nearest' }); }
    else if (e.key === 'Enter') { e.preventDefault(); const it = shown[sel]; if (it) { close(); it.run(); } }
    else if (e.key === 'Tab') e.preventDefault();   // the arrow keys move through the list; the focus stays here
    else if (e.key === 'Escape') { e.preventDefault(); e.stopPropagation(); dismiss(); }
  });
  scrim.addEventListener('mousedown', (e) => { if (e.target === scrim) dismiss(); });
  $('#overlays').append(scrim);
  render();
  input.focus();
}
