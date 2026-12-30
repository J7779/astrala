// Topics tab: phrases or a pattern that take over a message, giving focused instructions or running scripted steps.

import { h, icon, S, api, debounce, uid, put } from '../../core.js';
import { toast, dialog, confirmDialog, segmented, select, field, switchEl, emptyState } from '../../ui.js';
import { mark } from './draft.js';

export const tab = {
  id: 'topics', label: 'Topics', icon: 'topic', count: (A) => A.topics.length || null, shown: (A) => A.topics.length > 0,
  render: topicsTab,
};

function topicsTab(A, ctx) {
  const box = h('div.col.gap16');
  const probe = h('input.input.dense', { type: 'text', placeholder: 'Type a message to see which topic it triggers…' });
  const probeOut = h('span.body-s.muted');
  probe.addEventListener('input', debounce(async () => {
    if (!probe.value.trim()) { probeOut.textContent = ''; return; }
    try { const r = await api('/api/topics/match', 'POST', { topics: A.topics, text: probe.value }); probeOut.textContent = r.topic ? `Triggers “${r.topic}” (matched ${r.trigger})` : 'No topic: the model answers normally.'; } catch {}
  }, 200));
  put(box, h('div.row.wrap', h('p.body-m.muted.grow', 'A topic takes over when a message matches one of its trigger phrases. It can add focused instructions for that reply, or run scripted steps: say something, ask a question, call a tool, or have the model write.'),
    h('button.btn.filled', { onclick: () => editTopic(A, null, ctx) }, icon('add'), 'New topic')));
  put(box, h('div.card.outlined.col.gap8', h('div.title-s', 'Try a message'), probe, probeOut));
  if (!A.topics.length) put(box, emptyState('topic', 'No topics yet', 'Without topics every message goes straight to the model.'));
  else put(box, h('div.card.outlined.model-list', A.topics.map((t, i) => h('div.model-row',
    h('span.model-ico', icon(t.kind === 'script' ? 'route' : 'edit_note')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s', t.name), h('span.chip.small.static.tonal', t.kind === 'script' ? `${t.steps.length} scripted steps` : 'instructions')),
      h('div.body-s.muted.ellipsis', t.triggers.length ? t.triggers.map((x) => `“${x}”`).join(', ') : t.regex ? `/${t.regex}/` : 'No triggers yet')),
    switchEl(t.enabled, (v) => { t.enabled = v; mark(); }, { label: `Enable ${t.name}` }),
    h('button.icon-btn', { title: 'Edit', onclick: () => editTopic(A, i, ctx) }, icon('edit')),
    h('button.icon-btn', { title: 'Delete', onclick: async () => { if (await confirmDialog({ title: `Delete topic ${t.name}?`, danger: true, confirm: 'Delete' })) { A.topics.splice(i, 1); mark(); ctx.redraw(); } } }, icon('delete'))))));
  return box;
}

function editTopic(A, index, ctx) {
  const isNew = index === null;
  const t = isNew ? { id: uid().slice(0, 10), name: '', enabled: true, triggers: [], regex: '', kind: 'instructions', instructions: '', steps: [] } : JSON.parse(JSON.stringify(A.topics[index]));
  const name = h('input', { type: 'text', value: t.name, placeholder: 'e.g. Opening hours' });
  const triggers = h('textarea', { rows: 4, placeholder: 'One phrase per line, e.g.\nopening hours\nwhen are you open' }); triggers.value = t.triggers.join('\n');
  const regex = h('input.mono', { type: 'text', value: t.regex, placeholder: 'Optional regular expression, e.g. ORD-\\d+', spellcheck: 'false' });
  const instr = h('textarea', { rows: 8, placeholder: 'What the model should do when this topic is triggered.' }); instr.value = t.instructions;
  const stepsBox = h('div.col.gap8');
  const toolNames = [...S.tools.map((x) => x.name), ...A.custom_tools.map((x) => x.name)].filter((n) => n !== 'delegate');
  const drawSteps = () => {
    stepsBox.textContent = '';
    t.steps.forEach((s, i) => {
      const text = h('textarea', { rows: s.type === 'model' ? 3 : 2, placeholder: { say: 'Text to send. Use {{input}} or {{variable}}.', ask: 'Question to ask the user.', model: 'Prompt for the model. Use {{input}}, {{variable}}, {{last}}.', tool: '' }[s.type], oninput: (e) => { s.text = e.target.value; } }); text.value = s.text || '';
      const varName = h('input.mono.dense', { type: 'text', value: s.var || '', placeholder: s.type === 'ask' ? 'variable for the answer' : 'save result as (optional)', oninput: (e) => { s.var = e.target.value; } });
      const args = h('textarea.mono', { rows: 2, placeholder: '{"path": "{{input}}"}', oninput: (e) => { s._args = e.target.value; } }); args.value = s._args ?? JSON.stringify(s.args || {}, null, 0);
      put(stepsBox, h('div.card.filled.step',
        h('div.row.gap8', h('span.step-n', String(i + 1)),
          select([{ value: 'say', label: 'Say' }, { value: 'ask', label: 'Ask the user' }, { value: 'tool', label: 'Call a tool' }, { value: 'model', label: 'Have the model write' }], s.type, (v) => { s.type = v; drawSteps(); }, 'input.dense'),
          s.type === 'tool' ? select(['', ...toolNames].map((n) => ({ value: n, label: n || 'Choose a tool…' })), s.tool || '', (v) => { s.tool = v; }, 'input.dense') : null,
          h('span.grow'),
          h('button.icon-btn.small', { title: 'Move up', disabled: i === 0, onclick: () => { [t.steps[i - 1], t.steps[i]] = [t.steps[i], t.steps[i - 1]]; drawSteps(); } }, icon('arrow_upward')),
          h('button.icon-btn.small', { title: 'Move down', disabled: i === t.steps.length - 1, onclick: () => { [t.steps[i + 1], t.steps[i]] = [t.steps[i], t.steps[i + 1]]; drawSteps(); } }, icon('arrow_downward')),
          h('button.icon-btn.small', { title: 'Remove step', onclick: () => { t.steps.splice(i, 1); drawSteps(); } }, icon('close'))),
        s.type === 'tool' ? field('Arguments (JSON, values may use {{variables}})', args) : text,
        s.type !== 'say' ? h('div.field.dense', varName) : null));
    });
    put(stepsBox, h('button.btn.small.tonal', { onclick: () => { t.steps.push({ type: 'say', text: '', var: '' }); drawSteps(); } }, icon('add'), 'Add step'));
  };
  const kindBox = h('div');
  const drawKind = () => { kindBox.textContent = ''; put(kindBox, t.kind === 'script' ? h('div.col.gap8', h('div.body-s.muted', 'Steps run in order. “Ask” waits for the user’s next message. Tool steps follow the chat’s permission mode.'), stepsBox) : field('Instructions for this topic', instr, 'Added to the system prompt for the matching reply.')); if (t.kind === 'script') drawSteps(); };
  drawKind();
  dialog({ title: isNew ? 'New topic' : `Topic · ${t.name}`, iconName: 'topic', size: 'wide',
    body: h('div.col', h('div.grid2', field('Name', name), field('Pattern', regex, 'Also triggers when the message matches this expression.')),
      field('Trigger phrases', triggers, 'A phrase matches when it appears in the message, or when all of its meaningful words do.'),
      h('div.row', h('div.title-s.grow', 'When triggered'), segmented([{ value: 'instructions', label: 'Give instructions', icon: 'edit_note' }, { value: 'script', label: 'Run scripted steps', icon: 'route' }], t.kind, (v) => { t.kind = v; drawKind(); })),
      kindBox),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: isNew ? 'Add topic' : 'Apply', kind: 'filled', run: (x) => {
      t.name = name.value.trim() || 'Topic'; t.triggers = triggers.value.split('\n').map((s) => s.trim()).filter(Boolean); t.regex = regex.value.trim(); t.instructions = instr.value;
      for (const s of t.steps) { if (s.type === 'tool') { try { s.args = JSON.parse(s._args ?? JSON.stringify(s.args || {})); } catch { toast('A tool step has arguments that are not valid JSON.', { error: true }); return; } } delete s._args; }
      if (t.regex) { try { new RegExp(t.regex); } catch { toast('The pattern is not a valid regular expression.', { error: true }); return; } }
      if (isNew) A.topics.push(t); else A.topics[index] = t;
      x.close(); mark(); ctx.redraw();
    } }] });
}
