// Tools tab: which built-in, MCP and management tools the agent may call, the subagents it may delegate to and its own
// custom tools (tool-editor.js). toolSwitches() is the short version of the same choice for the Simple form.

import { h, icon, S, put } from '../../core.js';
import { toast, confirmDialog, segmented, switchEl, switchRow } from '../../ui.js';
import { mark } from './draft.js';
import { editTool } from './tool-editor.js';

// Management tools (astrala_*) let an agent change Astrala itself: never part of "all", only ticked by name.
const isMgmt = (t) => /^astrala_/.test(t.name);
const plainTools = () => S.tools.filter((t) => !isMgmt(t));
const defaultNames = () => plainTools().filter((t) => t.enabled).map((t) => t.name);

// ------------------------------------------------------------------ Simple: a few switches
const GROUPS = [
  { id: 'read', label: 'Read files', tools: ['read_file', 'list_directory', 'glob', 'grep'] },
  { id: 'write', label: 'Create and change files', tools: ['write_file', 'edit_file'] },
  { id: 'run', label: 'Run commands', tools: ['run_command'] },
  { id: 'web', label: 'Search and read the web', tools: ['web_search', 'web_fetch'] },
];
/** The switches this account's tools add up to: the groups above plus everything else in one. */
function toolGroups(A) {
  const usable = plainTools().filter((t) => t.enabled || (A.tools && A.tools.includes(t.name)));
  const named = new Set(GROUPS.flatMap((g) => g.tools));
  return [...GROUPS.map((g) => ({ ...g, tools: usable.filter((t) => g.tools.includes(t.name)) })),
    { id: 'other', label: 'Everything else', tools: usable.filter((t) => !named.has(t.name)) }].filter((g) => g.tools.length);
}
const isOn = (A, name) => A.tools === null || A.tools.includes(name);
/** Does the agent have a tool choice the switches cannot show in full? */
const finerThanSwitches = (A) => !!A.tools && (A.tools.some((n) => n.startsWith('astrala_') || !S.tools.some((t) => t.name === n))
  || toolGroups(A).some((g) => { const n = g.tools.filter((t) => isOn(A, t.name)).length; return n > 0 && n < g.tools.length; }));

export function toolSwitches(A, ctx) {
  const wasAll = A.tools === null;
  const box = h('div.ag-switches');
  const setGroup = (g, on) => {
    const names = g.tools.map((t) => t.name);
    const now = (A.tools || defaultNames()).filter((n) => !names.includes(n));
    A.tools = on ? [...now, ...names] : now;
    // back to every tool: "all" again, which also takes in tools added later, as it was before
    const all = defaultNames();
    if (wasAll && A.tools.length === all.length && all.every((n) => A.tools.includes(n))) A.tools = null;
    mark(); ctx.refreshTabs(); draw(g.id);
  };
  const draw = (focus) => {
    box.textContent = '';
    put(box, switchRow('Use tools', 'Off: it only talks, and answers from its files.', A.tools_enabled, (v) => { A.tools_enabled = v; mark(); draw('master'); }, { label: 'Use tools' }));
    if (A.tools_enabled) {
      for (const g of toolGroups(A)) {
        const on = g.tools.filter((t) => isOn(A, t.name));
        const names = g.tools.map((t) => t.label).join(', ');
        const row = switchRow(g.label, on.length && on.length < g.tools.length ? `${on.length} of ${g.tools.length} on: ${on.map((t) => t.label).join(', ')}` : names.length > 90 ? `${names.slice(0, 90)}…` : names,
          on.length > 0, (v) => setGroup(g, v), { small: true, label: g.label });
        row.dataset.group = g.id;
        put(box, row);
      }
    }
    if (focus) (box.querySelector(`[data-group="${focus}"] input`) || box.querySelector('input')).focus();
  };
  draw();
  return box;
}

// ------------------------------------------------------------------ the tab
export const tab = {
  id: 'tools', label: 'Tools', icon: 'build', count: (A) => A.custom_tools.length || null,
  shown: (A) => A.custom_tools.length > 0 || A.subagents !== null || finerThanSwitches(A),
  render: toolsTab,
};

function toolsTab(A, ctx) {
  const box = h('div.col.gap16');
  const mgmt = S.tools.filter(isMgmt); const plain = plainTools();
  const builtin = plain.filter((t) => t.source === 'built-in'); const mcp = plain.filter((t) => t.source !== 'built-in');
  const listBox = h('div.col.gap8');
  const drawList = () => {
    listBox.textContent = '';
    if (A.tools === null) { put(listBox, h('div.body-s.muted', `All ${plain.length} tools that are enabled in Settings are available to this agent, including MCP tools added later.`),
      mgmt.length ? h('div.body-s.muted', 'Management tools (create and configure agents, knowledge, tests and more) are not included. Choose "Only selected" to give this agent some of them.') : null); return; }
    const group = (title, items) => items.length ? [title ? h('div.label-m.muted', title) : null, h('div.check-grid', items.map((t) => h('label.check', { title: t.description },
      h('input.cb', { type: 'checkbox', checked: A.tools.includes(t.name), onchange: (e) => { A.tools = e.target.checked ? [...A.tools, t.name] : A.tools.filter((x) => x !== t.name); mark(); } }),
      h('span', t.label), t.needs_approval ? h('span.chip.small.static.tonal', 'asks') : null, t.read_only ? null : h('span.chip.small.static.warn', 'writes'))))] : null;
    put(listBox, group('Built-in', builtin), group('MCP servers', mcp),
      mgmt.length ? [h('div.label-m.muted', 'Astrala management'), h('div.body-s.muted', 'These let the agent change Astrala itself, within what your account may do. Every change asks for approval and is recorded in Settings → Management tools.')] : null,
      group('', mgmt));
  };
  drawList();
  put(box, h('div.card.outlined.col',
    switchRow('Tools', 'Let this agent call tools at all.', A.tools_enabled, (v) => { A.tools_enabled = v; mark(); }),
    h('div.row.wrap', h('div.title-s.grow', 'Built-in and MCP tools'), segmented([{ value: 'all', label: 'All enabled tools' }, { value: 'some', label: 'Only selected' }], A.tools === null ? 'all' : 'some',
      (v) => { A.tools = v === 'all' ? null : defaultNames(); mark(); drawList(); })),
    listBox));
  // subagents
  const subs = S.subagents.filter((s) => s.enabled);
  put(box, h('div.card.outlined.col', h('div.row.wrap', h('div.grow', h('div.title-s', 'Subagents'), h('div.body-s.muted', 'Helpers this agent may delegate to.')),
    segmented([{ value: 'all', label: 'All enabled' }, { value: 'some', label: 'Only selected' }, { value: 'none', label: 'None' }], A.subagents === null ? 'all' : A.subagents.length ? 'some' : 'none',
      (v) => { A.subagents = v === 'all' ? null : v === 'none' ? [] : subs.map((s) => s.id); mark(); ctx.redraw(); })),
    A.subagents && A.subagents.length ? h('div.check-grid', subs.map((s) => h('label.check', { title: s.description }, h('input.cb', { type: 'checkbox', checked: A.subagents.includes(s.id), onchange: (e) => { A.subagents = e.target.checked ? [...A.subagents, s.id] : A.subagents.filter((x) => x !== s.id); mark(); } }), h('span.mono', s.name)))) : null));
  // custom tools
  const custom = h('div.card.outlined.col', h('div.row.wrap', h('div.grow', h('div.title-s', 'Custom tools'), h('div.body-s.muted', 'JavaScript functions you write here. Each call runs in its own process with a timeout.')),
    h('button.btn.small.filled', { onclick: () => editTool(A, null, ctx) }, icon('add'), 'New tool')));
  if (!A.custom_tools.length) put(custom, h('div.body-s.muted', 'No custom tools yet.'));
  A.custom_tools.forEach((t, i) => put(custom, h('div.model-row',
    h('span.model-ico', icon('code')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s.mono', t.name), !t.trusted ? h('span.chip.small.static.warn', icon('gpp_maybe'), 'imported: review before use') : null, t.needs_approval ? h('span.chip.small.static.tonal', 'asks') : h('span.chip.small.static.warn', 'runs without asking')),
      h('div.body-s.muted.ellipsis', t.description || 'No description')),
    switchEl(t.enabled && t.trusted, (v) => { if (!t.trusted) { toast('Open the tool, read its code, then trust it.'); ctx.redraw(); return; } t.enabled = v; mark(); }, { label: `Enable ${t.name}`, disabled: !t.trusted }),
    h('button.icon-btn', { title: 'Edit and test', onclick: () => editTool(A, i, ctx) }, icon('edit')),
    h('button.icon-btn', { title: 'Delete', onclick: async () => { if (await confirmDialog({ title: `Delete tool ${t.name}?`, danger: true, confirm: 'Delete' })) { A.custom_tools.splice(i, 1); mark(); ctx.redraw(); } } }, icon('delete')))));
  put(box, custom);
  return box;
}
