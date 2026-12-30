// Settings → Tools and permissions: the default permission mode, the working folder and which tools are on.

import { h, icon, S, api, patchSettings, put } from '../core.js';
import { confirmDialog, segmented, field, switchEl, switchRow } from '../ui.js';
import { isAdvanced } from '../mode.js';
import { advancedSetting, named, syncAdvanced } from './shell-parts.js';

function permissionCard() {
  const mode = segmented([{ value: 'ask', label: 'Ask', icon: 'shield' }, { value: 'auto', label: 'Auto', icon: 'bolt' }, { value: 'plan', label: 'Plan', icon: 'route' }], S.settings.permission_mode, async (v) => {
    if (v === 'auto' && !(await confirmDialog({ title: 'Make Auto the default?', iconName: 'bolt', danger: true, confirm: 'Use Auto by default',
      message: 'New chats will start in Auto mode: the model can write files, run terminal commands, fetch pages and call MCP tools without asking.\n\nAsk is the safer default; you can still choose Auto for a single chat from the composer.' }))) return false;
    patchSettings({ permission_mode: v });
  }, 'mode-seg');
  return h('div.card.outlined.col', h('div.title-s', 'Default permission mode'), named(mode, 'Default permission mode'),
    h('div.body-s.muted', h('b', 'Ask'), ': file writes, terminal commands, web fetches, MCP and custom tools wait for your approval. ', h('b', 'Auto'), ': nothing needs approval. ', h('b', 'Plan'), ': only read-only tools; the model proposes a plan.'));
}

function folderCard() {
  const cwd = h('input.mono', { type: 'text', value: S.settings.cwd || '', spellcheck: 'false' });
  cwd.addEventListener('input', () => patchSettings({ cwd: cwd.value }));
  return h('div.card.outlined.col', field('Working folder', cwd, 'Relative paths and terminal commands start here. Agents can set their own.'),
    advancedSetting(switchRow('Load project rules', 'Read AGENTS.md or CLAUDE.md from the working folder into the system prompt.', S.settings.load_rules !== false, (v) => patchSettings({ load_rules: v })), 'load_rules'),
    advancedSetting(switchRow('Subagents', 'Let models hand tasks to the enabled subagents (Agents → Subagents).', S.settings.subagents_enabled !== false, (v) => patchSettings({ subagents_enabled: v })), 'subagents_enabled'));
}

/** Every tool with its switch: open in Advanced mode, folded with a count in Simple mode. */
function toolsCard() {
  const list = h('div.col.gap8');
  const count = h('span.body-s.muted');
  const recount = () => { const off = S.tools.filter((x) => !x.enabled).length; count.textContent = `${S.tools.length - off} on${off ? `, ${off} off` : ''}`; };
  const draw = () => {
    list.textContent = '';
    const groups = {};
    for (const x of S.tools) (groups[x.source] = groups[x.source] || []).push(x);
    for (const [source, items] of Object.entries(groups)) {
      put(list, h('div.label-m.muted', source === 'built-in' ? 'Built-in' : `MCP · ${source}`));
      for (const x of items) put(list, h('label.tool-toggle', switchEl(x.enabled, (v) => { x.enabled = v; patchSettings({ disabled_tools: S.tools.filter((y) => !y.enabled).map((y) => y.name) }); recount(); }, { small: true, label: x.label }),
        h('div.grow', h('div.row.gap8', h('span', x.label), x.needs_approval ? h('span.chip.small.static.tonal', 'asks first') : null, x.read_only ? h('span.chip.small.static', 'read-only') : null),
          h('div.body-s.muted', x.description.slice(0, 150)))));
    }
    recount();
  };
  draw();
  api('/api/tools').then((r) => { S.tools = r.tools; draw(); }).catch(() => {});
  return h('details.card.outlined.settings-more.settings-tools', { open: isAdvanced() },
    h('summary', h('span.title-s', 'Tools'), count, icon('expand_more')), list);
}

export const section = {
  id: 'tools', label: 'Tools and permissions', icon: 'shield',
  render: () => h('div.col.gap16', permissionCard(), folderCard(), toolsCard()),
  onMode(pane) { syncAdvanced(pane); pane.querySelector('.settings-tools').open = isAdvanced(); },
};
