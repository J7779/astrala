// The side panel of the flow editor: forms for the selected node, the flow and its variables. Everything that can be
// drawn on the canvas can be done here too (connections are selects). `ed` is the editor in flows.js.

import { h, put, icon, S } from '../../core.js';
import { field, switchRow, select } from '../../ui.js';
import { TYPES, ENTITIES, SYSTEM, edgesOf, getEdge, summary } from './flow-model.js';

function input(ed, get, set, attrs = {}) { return ed.editable(h(attrs.multiline ? 'textarea' : 'input', { type: attrs.type || (attrs.multiline ? null : 'text'), rows: attrs.rows || null, placeholder: attrs.placeholder || null, min: attrs.min, max: attrs.max, step: attrs.step, class: 'input' }), get, set); }

function targetSelect(ed, f, n, key, label) {
  const opts = [{ value: '', label: '— not connected —' }, ...f.nodes.filter((o) => o.id !== n.id).map((o) => ({ value: o.id, label: `${TYPES[o.type].label}: ${summary(o).slice(0, 40)}` }))];
  const s = select(opts, getEdge(n, key), (v) => ed.connect(n, key, v));
  s.setAttribute('aria-label', `${label} connection`);
  return field(label, s);
}

export function nodeForm(ed, body, f, n) {
  if (!n) { put(body, h('p.body-m.muted', 'Select a node on the canvas (or in the list) to edit it. Add nodes with “Add node…”; with a node selected, a new node is connected to its first free output.')); return; }
  const t = TYPES[n.type];
  const errs = ed.errs(f.id, n.id);
  put(body, h('div.row.gap8', icon(t.icon), h('div.title-m.grow', t.label)), h('div.body-s.muted', t.hint));
  if (errs.length) put(body, h('ul.fl-nodeerrs', errs.map((e) => h('li.' + (e.level === 'error' ? 'err' : 'warn'), e.message))));
  const text = (k, label, help, rows = 3) => put(body, field(label, input(ed, () => n[k], (v) => { n[k] = v; }, { multiline: true, rows }), help));
  const line = (k, label, help, ph) => put(body, field(label, input(ed, () => n[k], (v) => { n[k] = v; }, { placeholder: ph }), help));
  const sw = (k, label, sub) => put(body, switchRow(label, sub, n[k], (v) => ed.change(() => { n[k] = v; }, { rerender: false })));
  const VARHELP = 'name = this flow only; global.name = the whole conversation. Use it in text as {name}.';
  switch (n.type) {
    case 'message': text('text', 'Message', 'Insert variables with {name}, {global.name}, {sys.date}.', 4); break;
    case 'question':
      text('text', 'Question'); line('var', 'Store the answer in', VARHELP, 'answer');
      put(body, field('Expected answer', select(ENTITIES.map(([v, l]) => ({ value: v, label: l })), n.entity, (v) => ed.change(() => { n.entity = v; }))));
      if (n.entity === 'choice') put(body, field('Options (one per line)', input(ed, () => (n.options || []).join('\n'), (v) => { n.options = v.split('\n').map((s) => s.trim()).filter(Boolean); }, { multiline: true, rows: 3 })));
      if (n.entity === 'regex') line('pattern', 'Pattern', 'A bounded regular expression; the matched text is stored.', 'ORD-\\d{4}');
      line('retry_text', 'Re-prompt when the answer does not fit', 'Empty: “Sorry, I didn’t get that.” + the question.');
      put(body, field('Retries', input(ed, () => n.max_retries, (v) => { n.max_retries = v; }, { type: 'number', min: 0, max: 5 })));
      sw('skip_if_known', 'Skip if already known', 'Do not ask when the variable already has a value.');
      break;
    case 'condition':
      (n.branches || []).forEach((b, i) => put(body, h('div.fl-branch',
        field(`Branch ${i + 1}: if`, input(ed, () => b.expr, (v) => { b.expr = v; }, { placeholder: 'age >= 18 and country == "NL"' })),
        h('button.btn.text', { onclick: () => ed.change(() => n.branches.splice(i, 1)), 'aria-label': `Remove branch ${i + 1}` }, icon('remove'), 'Remove'))));
      put(body, h('button.btn.tonal', { onclick: () => ed.change(() => n.branches.push({ expr: '', next: '' })), disabled: (n.branches || []).length >= 10 }, icon('add'), 'Add branch'),
        h('div.body-s.muted', `Expressions: == != < <= > >= and or not, contains, in, + - * / %, ${(ed.meta.functions || []).join('(), ')}(). The first branch that is true wins.`));
      break;
    case 'set': line('var', 'Variable', VARHELP, 'total'); line('expr', 'Value (expression)', 'Text in quotes: "hello". Example: number(qty) * 2', '"hello"'); break;
    case 'tool': {
      const dl = h('datalist', { id: 'fl-tools-' + n.id }, ed.tools.map((x) => h('option', { value: x })));
      const ti = input(ed, () => n.tool, (v) => { n.tool = v; }, { placeholder: 'tool name' }); ti.setAttribute('list', dl.id);
      put(body, field('Tool', ti, 'Any tool this agent may use. Approvals and the permission mode still apply.'), dl);
      put(body, field('Arguments (JSON)', ed.editable(h('textarea.input', { rows: 4 }), () => JSON.stringify(n.args || {}, null, 1), (v) => { try { n.args = JSON.parse(v || '{}'); } catch { /* keep the last valid value */ } }), 'Values may use {name}; a value that is exactly "{name}" keeps the variable’s type.'));
      line('var', 'Store the result in', VARHELP, 'result');
      break;
    }
    case 'generate':
      text('instructions', 'Instructions for the model', 'Added to the agent’s instructions for this reply. Variables allowed.', 4); line('var', 'Store the answer in (optional)', VARHELP);
      sw('knowledge', 'Use the agent’s knowledge', 'Retrieve from its knowledge bases and cite them.');
      break;
    case 'goto_flow': put(body, field('Flow', select([{ value: '', label: 'Choose…' }, ...ed.flows.filter((x) => x.id !== f.id).map((x) => ({ value: x.id, label: x.name }))], n.flow, (v) => ed.change(() => { n.flow = v; })), 'The other flow starts; this one ends.')); break;
    case 'goto_agent': {
      const agents = (S.agents || []).filter((a) => a.id !== ed.A.id);
      put(body, field('Agent', select([{ value: '', label: 'Choose…' }, ...agents.map((a) => ({ value: a.id, label: a.name }))], n.agent, (v) => ed.change(() => { n.agent = v; })), 'The rest of the conversation is answered by that agent. In a published agent it must be published too.'));
      text('text', 'Message before handing off (optional)', null, 2);
      break;
    }
    case 'end':
      put(body, field('End', select([{ value: 'flow', label: 'End this flow' }, { value: 'conversation', label: 'End the conversation (clears global variables)' }], n.scope, (v) => ed.change(() => { n.scope = v; }))));
      text('text', 'Last message (optional)', null, 2);
      break;
  }
  for (const [k, label] of edgesOf(n)) put(body, targetSelect(ed, f, n, k, label));
  put(body, h('div.row.gap8.wrap.fl-nodeacts',
    f.start !== n.id ? h('button.btn.tonal', { onclick: () => ed.change(() => { f.start = n.id; }) }, icon('flag'), 'Make start') : h('span.chip.small.static.tonal', icon('flag'), 'Start node'),
    h('span.grow'),
    h('button.btn.text.danger', { onclick: () => ed.deleteNode(n) }, icon('delete'), 'Delete node')));
}

export function flowForm(ed, body, f) {
  const tr = f.trigger;
  put(body,
    field('Name', input(ed, () => f.name, (v) => { f.name = v; })),
    field('Description', input(ed, () => f.description, (v) => { f.description = v; }, { multiline: true, rows: 2 }), 'What the flow is for. Intent recognition reads it.'),
    switchRow('Enabled', 'Disabled flows never run.', f.enabled, (v) => ed.change(() => { f.enabled = v; }, { rerender: false })),
    field('Kind', select(SYSTEM.map(([v, l]) => ({ value: v, label: l })), f.system, (v) => ed.change(() => { f.system = v; })),
      'System flows replace the defaults: conversation start (greeting), fallback when nothing matches, escalate (“talk to a human”), and on error.'));
  if (!f.system || f.system === 'escalate') {
    put(body,
      field('Trigger phrases (one per line)', input(ed, () => tr.phrases.join('\n'), (v) => { tr.phrases = v.split('\n').map((s) => s.trim()).filter(Boolean); }, { multiline: true, rows: 3 }), 'Matches when the phrase, or all its key words, appear in the message.'),
      field('Pattern (regular expression)', input(ed, () => tr.regex, (v) => { tr.regex = v; }, { placeholder: 'ORD-\\d+' }), 'Optional. Repeated groups, back-references and look-around are refused.'));
    if (!f.system) put(body, switchRow('Intent recognition', 'When no phrase matches, the model picks the flow from its description (one short call per message, cached).', tr.intent, (v) => ed.change(() => { tr.intent = v; })),
      tr.intent ? field('Minimum confidence', input(ed, () => tr.threshold, (v) => { tr.threshold = v; }, { type: 'number', min: 0.3, max: 0.95, step: 0.05 })) : null);
  }
  const startSel = select(f.nodes.map((n) => ({ value: n.id, label: `${TYPES[n.type].label}: ${summary(n).slice(0, 40)}` })), f.start, (v) => ed.change(() => { f.start = v; }));
  put(body, field('Start node', startSel));
}

export function varsForm(ed, body, f) {
  put(body, h('div.body-s.muted', 'Declare variables to give them a default value. Variables set by questions, set-variable, tool and generative nodes exist without declaring them.'));
  (f.variables || []).forEach((v, i) => put(body, h('div.fl-var',
    field('Name', input(ed, () => v.name, (x) => { v.name = x; })),
    field('Scope', select([{ value: 'flow', label: 'This flow' }, { value: 'global', label: 'Conversation (global.)' }], v.scope, (x) => ed.change(() => { v.scope = x; }))),
    field('Default', input(ed, () => v.default, (x) => { v.default = x; })),
    h('button.icon-btn', { title: 'Remove variable', 'aria-label': `Remove variable ${v.name}`, onclick: () => ed.change(() => f.variables.splice(i, 1)) }, icon('delete')))));
  put(body, h('button.btn.tonal', { onclick: () => ed.change(() => { f.variables = f.variables || []; f.variables.push({ name: 'var' + ((f.variables.length || 0) + 1), scope: 'flow', default: '', description: '' }); }) }, icon('add'), 'Add variable'));
  const set = [...new Set(f.nodes.map((n) => n.var).filter(Boolean))];
  put(body, h('div.title-s', 'Set in this flow'), set.length ? h('div.row.wrap.gap8', set.map((v) => h('code.fl-chipcode', v))) : h('div.body-s.muted', 'None yet.'),
    h('div.title-s', 'System (read-only)'), h('div.row.wrap.gap8', (ed.meta.system_vars || []).map((v) => h('code.fl-chipcode', v))));
}
