// Starting a run: the dialog, and the fields it shares with batches and schedules.

import { h, S, api, shortModel } from '../../core.js';
import { toast, toastError, confirmDialog, dialog, field, select, segmented, switchEl } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { go } from '../../app.js';
import { isAdmin } from './state.js';

/** Model, agent, permission mode and the rest: {node, value()}. `opts.simple` folds what most runs do not need. */
export function runFields(opts = {}) {
  const models = [{ value: '', label: 'Default model' }, ...S.models.filter((m) => !m.embedding && !m.missing).map((m) => ({ value: m.id, label: m.label || shortModel(m.id) }))];
  const agents = [{ value: '', label: 'Astrala (default)' }, ...S.agents.map((a) => ({ value: a.id, label: a.name }))];
  const v = { model: opts.model || '', agent_id: opts.agent_id || '', mode: opts.mode || 'ask', cwd: opts.cwd || '', max_turns: opts.max_turns || '', tools: opts.tools !== false };
  const modes = opts.schedule ? [{ value: 'plan', label: 'Plan' }, { value: 'ask', label: 'Ask' }] : [{ value: 'plan', label: 'Plan' }, { value: 'ask', label: 'Ask' }, { value: 'auto', label: 'Auto' }];
  const model = field('Model', select(models, v.model, (x) => { v.model = x; }, 'input'));
  const agent = field('Agent', select(agents, v.agent_id, (x) => { v.agent_id = x; }, 'input'));
  const mode = field('Permission mode', segmented(modes, v.mode, async (x) => {
    if (x === 'auto' && !(await confirmDialog({ title: 'Run in Auto mode?', message: 'Every tool runs without asking, including commands and file writes, while nobody is watching.', confirm: 'Use Auto', danger: true }))) return false;
    v.mode = x; return true;
  }, 'danger-on'), opts.schedule ? 'Scheduled runs cannot ask: tools that need approval are refused unless you pre-approve them below.' : 'A tool that needs approval makes the run wait until you answer.');
  const cwd = isAdmin() ? field('Working directory (optional)', h('input.input', { value: v.cwd, placeholder: '~/project', oninput: (e) => { v.cwd = e.target.value.trim(); } })) : null;
  const limits = opts.schedule ? null : h('div.grid2', field('Max steps', h('input.input', { type: 'number', min: 1, max: 200, value: v.max_turns, placeholder: '30', oninput: (e) => { v.max_turns = e.target.value; } })),
    h('label.row.gap8.tools-switch', switchEl(v.tools, (x) => { v.tools = x; }, { label: 'Tools' }), h('span.body-m', 'Tools on')));
  const node = opts.simple ? h('div.col.gap12.run-fields', model, mode, h('details.more-opts', h('summary', 'More options'), h('div.col.gap12', agent, cwd, limits)))
    : h('div.col.gap12', h('div.grid2', model, agent), mode, cwd, limits);
  const value = () => {
    const o = { mode: v.mode };
    if (v.model) o.model = v.model;
    if (v.agent_id) o.agent_id = v.agent_id;
    if (v.cwd) o.cwd = v.cwd;
    if (!opts.schedule) { if (v.max_turns) o.max_turns = Number(v.max_turns); if (!v.tools) o.tools = false; }
    return o;
  };
  return { node, value };
}

export function newRun() {
  const prompt = h('textarea.input.mono-ish', { rows: 6, placeholder: 'What should the run do?', 'aria-label': 'Prompt' });
  const f = runFields({ simple: !isAdvanced() });
  dialog({ title: 'New background run', iconName: 'play_arrow', size: 'wide', body: h('div.col.gap12', field('Prompt', prompt), f.node),
    actions: ['spacer', { label: 'Cancel' }, { label: 'Start', kind: 'filled', run: async (d) => {
      if (!prompt.value.trim()) { toast('Write a prompt first.'); return; }
      try { const r = await api('/api/runs', 'POST', { prompt: prompt.value, ...f.value() }); d.close(); toast('Run started'); go(`/runs/${r.id}`); } catch (e) { toastError(e); }
    } }] });
}
