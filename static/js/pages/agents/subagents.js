// The Subagents list of the Agent Studio: helpers any agent can hand a task to through the delegate tool.

import { h, icon, S, api, emit, patchSettings, put, shortModel } from '../../core.js';
import { toast, toastError, dialog, confirmDialog, select, field, switchEl, switchRow, emptyState } from '../../ui.js';
import { advancedSetting } from '../../settings/shell-parts.js';

const AT_ONCE = [{ value: '0', label: 'Automatic: as many as fit' }, { value: '1', label: 'One at a time' }, ...[2, 3, 4, 6, 8, 12, 16].map((n) => ({ value: String(n), label: `Up to ${n}` }))];
const CONTEXT = [{ value: '0', label: 'Automatic: the largest that fits' }, ...[32000, 64000, 100000, 128000].map((n) => ({ value: String(n), label: `${n.toLocaleString()} tokens` }))];
/** A select's options, plus the saved value when it is not one of them (set through the API). */
const withSaved = (options, saved, label) => (options.some((o) => o.value === saved) ? options : [...options, { value: saved, label }]);

/** "3 with 100,000 tokens each, or 5 with 64,000." from GET /api/subagents `room` */
export function roomText(room) {
  if (!room) return 'How many fit is worked out from free memory when a local model loads.';
  if (!room.fits.length) return 'The loaded model has no room for more than one at a time.';
  return `The loaded model has room for ${room.fits.map((f, i) => `${f.count} with ${f.tokens.toLocaleString()} tokens${i ? '' : ' each'}`).join(', or ')}.`;
}

/** How many subagents work at the same time, and how much context each gets. */
function parallelCard() {
  const parallel = String(S.settings.subagent_parallel ?? 0), context = String(S.settings.subagent_context ?? 0);
  const room = h('div.body-s.muted', { 'aria-live': 'polite' });
  const draw = () => api('/api/subagents').then((r) => { room.textContent = roomText(r.room); }).catch(() => {});
  draw();
  const save = (key) => async (v) => { await patchSettings({ [key]: +v }, true); draw(); };
  return h('div.card.outlined.col.subagent-parallel', h('div.title-s', 'Working at the same time'),
    h('div.body-s.muted', 'When a reply hands out several tasks, the subagents share the model’s context memory. More room for each means fewer at once.'),
    room,
    advancedSetting(h('div.grid2',
      field('Subagents at once', select(withSaved(AT_ONCE, parallel, `Up to ${parallel}`), parallel, save('subagent_parallel')), 'Applies fully the next time the model loads.'),
      field('Context for each', select(withSaved(CONTEXT, context, `${(+context).toLocaleString()} tokens`), context, save('subagent_context')), 'A fixed size can mean fewer at once.')),
    'subagent_parallel', 'subagent_context'));
}

export function renderSubagents(redraw) {
  const box = h('div.col.gap16');
  const saveAll = async () => { try { S.subagents = (await api('/api/subagents', 'PUT', { subagents: S.subagents })).subagents; emit('agents'); } catch (e) { toastError(e); } };
  const edit = (s, isNew) => {
    const d = { ...s, tools: s.tools ? [...s.tools] : null };
    const name = h('input', { type: 'text', value: d.name, placeholder: 'lowercase-name' });
    const desc = h('textarea', { rows: 2, placeholder: 'When should the main model use this subagent?' }); desc.value = d.description;
    const prompt = h('textarea', { rows: 6 }); prompt.value = d.system_prompt;
    const model = select([{ value: '', label: 'Same model as the main agent (recommended)' }, ...S.models.filter((m) => !m.embedding).map((m) => ({ value: m.id, label: `${m.provider_label} · ${m.label}` }))], d.model);
    const toolBox = h('div.check-grid');
    const all = S.tools.filter((t) => t.name !== 'delegate');
    const drawTools = () => { toolBox.textContent = ''; for (const t of all) put(toolBox, h('label.check', h('input.cb', { type: 'checkbox', checked: d.tools === null || d.tools.includes(t.name), onchange: (e) => { if (d.tools === null) d.tools = all.map((x) => x.name); d.tools = e.target.checked ? [...new Set([...d.tools, t.name])] : d.tools.filter((x) => x !== t.name); } }), h('span', t.label), t.read_only ? null : h('span.chip.small.static.warn', 'writes'))); };
    drawTools();
    dialog({ title: isNew ? 'New subagent' : `Subagent · ${s.name}`, iconName: 'account_tree', size: 'wide',
      body: h('div.col', h('div.grid2', field('Name', name, 'The main model refers to it by this name.'), field('Model', model, 'A different model means swapping models mid-task.')),
        field('Description', desc, 'Shown to the main model so it knows when to delegate.'), field('System prompt', prompt),
        h('div.section-title', 'Allowed tools'), toolBox, h('div.body-s.muted', 'Approvals still apply inside subagents, with the same permission mode as the chat.')),
      actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Save', kind: 'filled', run: async (x) => {
        Object.assign(d, { name: name.value.trim(), description: desc.value, system_prompt: prompt.value, model: model.value });
        if (!d.name) { toast('Give the subagent a name.'); return; }
        if (isNew) S.subagents.push(d); else Object.assign(s, d);
        await saveAll(); x.close(); redraw();
      } }] });
  };
  put(box, h('div.row.wrap', h('p.body-m.muted.grow', 'Subagents are helpers the main model can hand a task to through the delegate tool. Each works on its own with its own prompt and tools and reports back; its activity shows nested in the chat.'),
    switchRow('Let models delegate', '', S.settings.subagents_enabled !== false, (v) => patchSettings({ subagents_enabled: v })),
    h('button.btn.filled', { onclick: () => edit({ name: '', description: '', system_prompt: '', tools: ['read_file', 'list_directory', 'glob', 'grep'], model: '', enabled: true }, true) }, icon('add'), 'New subagent')));
  put(box, parallelCard());
  put(box, h('div.card.outlined.model-list', S.subagents.length ? S.subagents.map((s) => h('div.model-row',
    h('span.model-ico', icon('account_tree')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s.mono', s.name), s.model ? h('span.chip.small.static.tonal', shortModel(s.model)) : null,
      h('span.chip.small.static.tonal', s.tools === null ? 'all tools' : `${s.tools.length} tools`)), h('div.body-s.muted', s.description)),
    switchEl(s.enabled, async (v) => { s.enabled = v; await saveAll(); }, { label: `Enable ${s.name}` }),
    h('button.icon-btn', { title: 'Edit', onclick: () => edit(s, false) }, icon('edit')),
    h('button.icon-btn', { title: 'Delete', onclick: async () => { if (await confirmDialog({ title: `Delete subagent ${s.name}?`, danger: true, confirm: 'Delete' })) { S.subagents = S.subagents.filter((x) => x !== s); await saveAll(); redraw(); } } }, icon('delete'))))
    : emptyState('account_tree', 'No subagents', 'Add one, or restore the defaults.')));
  put(box, h('div.row', h('button.btn.text', { onclick: async () => { const r = await api('/api/subagents'); if (await confirmDialog({ title: 'Restore the default subagents?', message: 'Replaces the list with explorer, coder, researcher and reviewer.', confirm: 'Restore' })) { S.subagents = JSON.parse(JSON.stringify(r.defaults)); await saveAll(); redraw(); } } }, icon('restart_alt'), 'Restore defaults')));
  return box;
}
