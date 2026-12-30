// Overview tab. Simple mode: the whole agent as one short form (name, what it should do, model, tools, files, then
// talk to it). Advanced mode: identity, permission mode, working directory and management; the rest has its own tabs.

import { $, h, icon, S, api, put, ago, downloadUrl, refreshAgents } from '../../core.js';
import { toast, toastError, confirmDialog, segmented, field, avatar } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { bind, isDirty, mark, save } from './draft.js';
import { go, talk } from './access.js';
import { removeAgent } from './list.js';
import { modelSelect } from './model.js';
import { toolSwitches } from './tools.js';
import { quickSources } from './knowledge.js';

const MODES = [{ value: 'ask', label: 'Ask', icon: 'shield' }, { value: 'auto', label: 'Auto', icon: 'bolt' }, { value: 'plan', label: 'Plan', icon: 'route' }];

export const tab = {
  id: 'overview', label: 'Overview', icon: 'badge', shown: () => true, followsMode: true,
  render: (A, ctx) => (isAdvanced() ? advancedView(A, ctx) : simpleForm(A, ctx)),
};

// ------------------------------------------------------------------ controls both views use
function nameField(A, ctx) {
  const name = bind(A, 'name', h('input', { type: 'text', value: A.name, maxlength: 60 }));
  name.addEventListener('input', () => ctx.setTitle(A.name));
  return field('Name', name);
}
function descriptionField(A) {
  const desc = bind(A, 'description', h('textarea', { rows: 2, maxlength: 500, placeholder: 'One or two sentences on what this agent is for.' }));
  desc.value = A.description;
  return field('Description', desc, 'Shown on the agent card and at the top of a new chat.');
}
function lookFields(A) {
  const refresh = () => {
    const s = $('#agent-avatar'); if (s) { s.textContent = ''; put(s, avatar(A)); }
    for (const [box, v] of [[icons, A.icon], [colors, A.color]]) box.querySelectorAll('button').forEach((b) => { const on = b.dataset.v === v; b.classList.toggle('on', on); b.setAttribute('aria-pressed', String(on)); });
  };
  const icons = h('div.icon-grid', { role: 'group', 'aria-label': 'Icon' }, (S.agentMeta.icons || []).map((i) => h('button.icon-btn', { type: 'button', dataset: { v: i }, title: i.replace(/_/g, ' '), 'aria-label': i.replace(/_/g, ' '), onclick: () => { A.icon = i; refresh(); mark(); } }, icon(i))));
  const colors = h('div.color-row', { role: 'group', 'aria-label': 'Colour' }, (S.agentMeta.colors || []).map((c, n) => h('button.swatch', { type: 'button', dataset: { v: c }, style: { background: c }, title: c, 'aria-label': `Colour ${n + 1}`, onclick: () => { A.color = c; refresh(); mark(); } })));
  refresh();
  return [h('div.field', h('span.lab', 'Icon'), icons), h('div.field', h('span.lab', 'Colour'), colors)];
}
const permissionMode = (A) => segmented(MODES, A.permission_mode, async (v) => {
  if (v === 'auto' && !(await confirmDialog({ title: 'Make Auto this agent’s default?', iconName: 'bolt', danger: true, confirm: 'Use Auto',
    message: 'Chats with this agent will start in Auto mode: its tools, including file writes, terminal commands and custom tools, run without asking. You can still switch mode in any chat.' }))) return false;
  A.permission_mode = v; mark();
}, 'mode-seg');
function cwdField(A) {
  const cwd = bind(A, 'cwd', h('input.mono', { type: 'text', value: A.cwd, placeholder: `Default: ${S.settings.cwd || ''}`, spellcheck: 'false' }));
  return field('Working directory', cwd, 'Where relative paths and commands start. Empty uses the global setting.');
}
async function duplicate(A) {
  try { const c = await api(`/api/agents/${A.id}/duplicate`, 'POST', {}); await refreshAgents(); toast(`Created ${c.name}`); go(`/agents/${c.id}`); } catch (e) { toastError(e); }
}
const manageButtons = (A, analytics) => h('div.row.wrap',
  h('button.btn.small.tonal', { onclick: async () => { if (isDirty() && !(await save(true))) return; downloadUrl(`/api/agents/${A.id}/export`); } }, icon('file_download'), 'Export'),
  h('button.btn.small.tonal', { onclick: () => duplicate(A) }, icon('file_copy'), 'Duplicate'),
  analytics ? h('button.btn.small.tonal', { onclick: () => go('/analytics') }, icon('monitoring'), 'Analytics') : null,
  h('button.btn.small.text.danger', { onclick: () => removeAgent(A) }, icon('delete'), 'Delete'));
const dates = (A) => h('div.body-s.muted', `Created ${ago(A.created)} · updated ${ago(A.updated)}`);

// ------------------------------------------------------------------ Simple: one form
function simpleForm(A, ctx) {
  const what = bind(A, 'instructions', h('textarea.instructions', { rows: 8, placeholder: 'You are …\n\nSay what the agent is for, how it should answer and what it should not do.' }));
  what.value = A.instructions;
  const settings = Object.keys(A.settings || {}).length;
  return h('div.col.gap16.ag-form',
    h('section.card.outlined.col', nameField(A, ctx), field('What should it do?', what, 'In your own words. The agent follows this in every conversation.'),
      field('Model', modelSelect(A), 'Pick one to always use it, or let each chat choose.'),
      settings ? h('div.body-s.muted', `This agent also has ${settings} model setting${settings > 1 ? 's' : ''} of its own, in the Model tab.`) : null),
    h('section.card.outlined.col', h('h2.title-s', 'What it can use'), toolSwitches(A, ctx),
      h('div.field', h('span.lab', 'Before it changes something'), permissionMode(A),
        h('span.help', 'Ask: you approve file changes, commands and web pages it opens. Auto: nothing needs approval. Plan: it only reads.'))),
    h('section.card.outlined.col', h('h2.title-s', 'What it should know'), quickSources(A, ctx)),
    h('details.card.outlined.ag-more', { open: !!A.cwd }, h('summary', h('span.title-s', 'More options'), h('span.body-s.muted', A.cwd ? 'Has its own working directory' : 'Description, icon, colour, working directory')),
      h('div.col', descriptionField(A), lookFields(A), cwdField(A))),
    h('div.row.wrap', h('button.btn.tonal', { onclick: async () => { if (isDirty() && !(await save(true))) return; talk(A.id); } }, icon('forum'), 'Talk to it'), h('span.grow'), manageButtons(A, false)),
    dates(A));
}

// ------------------------------------------------------------------ Advanced
function advancedView(A, ctx) {
  return h('div.editor-cols',
    h('div.col.gap16', h('div.card.outlined.col', nameField(A, ctx), descriptionField(A), lookFields(A))),
    h('div.col.gap16',
      h('div.card.outlined.col', h('div.title-s', 'Permission mode'), permissionMode(A),
        h('div.body-s.muted', 'Ask: approve file writes, commands, web fetches, MCP and custom tools. Auto: nothing needs approval. Plan: read-only tools only.'),
        cwdField(A)),
      h('div.card.outlined.col', h('div.title-s', 'Manage'), manageButtons(A, true), dates(A))));
}
