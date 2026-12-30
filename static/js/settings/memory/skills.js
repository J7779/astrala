// Settings → Memory and skills → Skills: instructions the model loads when a task matches.

import { h, icon, api } from '../../core.js';
import { toast, toastError, dialog, field, switchRow } from '../../ui.js';
import { attempt, iconBtn, more, removeBtn, rest, toggle } from '../parts.js';
import { isAdvanced } from '../../mode.js';

export async function skillsPane(ctx) {
  const [data, prefs] = await Promise.all([api('/api/workspace/skills?' + ctx.qs()), api('/api/workspace/prefs')]);
  const file = h('input', { type: 'file', accept: '.md,.markdown,.zip', hidden: true, onchange: async (e) => {
    const f = e.target.files[0]; if (!f) return;
    try {
      const r = await fetch(`/api/workspace/skills/import?${ctx.qs({ name: f.name })}`, { method: 'POST', body: f, credentials: 'same-origin' });
      if (!r.ok) throw new Error(((await r.json().catch(() => ({}))).detail) || `Import failed (${r.status})`);
      toast('Skill imported'); ctx.redraw();
    } catch (err) { toastError(err); }
    e.target.value = '';   // so the same file can be chosen again
  } });
  const row = (s, ...controls) => h('div.ws-row', h('span.ws-name', s.name), h('span.body-s.muted.grow.ws-text', s.description), ...controls);
  const list = h('div.ws-list#ws-skill-list', data.skills.length
    ? data.skills.map((s) => row(s, toggle(s.enabled, (v) => api(`/api/workspace/skills/${s.id}`, 'PUT', { enabled: v }), `Enable ${s.name}`),
      iconBtn('edit', `Edit ${s.name}`, () => editSkill(s, ctx), { title: 'Edit' }),
      removeBtn(`Delete ${s.name}`, { title: `Delete skill ${s.name}?` }, async () => { await api(`/api/workspace/skills/${s.id}`, 'DELETE'); ctx.redraw(); }, { title: 'Delete' })))
    : h('div.body-s.muted.ws-empty', 'No skills of your own here yet. Write one with New skill, or import a .md or .zip file.'));
  const off = new Set(prefs.disabled_builtin_skills || []);
  const setBuiltin = async (name, on) => {
    const next = new Set(off); if (on) next.delete(name); else next.add(name);
    await api('/api/workspace/prefs', 'PUT', { disabled_builtin_skills: [...next] });
    if (on) off.delete(name); else off.add(name);
  };
  const offCount = data.builtin.filter((s) => off.has(s.name)).length;
  return [
    switchRow('Use skills', 'The model sees each skill’s name and description, and reads the full instructions when a task matches.',
      data.enabled, async (v) => { if (!(await attempt(() => api('/api/workspace/prefs', 'PUT', { skills_enabled: v })))) ctx.redraw(); }),
    h('div.ws-toolbar', h('span.title-s.grow', ctx.scope ? 'Skills of this project' : 'Your skills'), file,
      h('button.btn.text', { onclick: () => file.click() }, icon('upload'), 'Import .md / .zip'),
      h('button.btn.tonal#ws-skill-new', { onclick: () => editSkill(null, ctx) }, icon('add'), 'New skill')),
    list,
    data.folder.length ? [h('div.title-s', 'In the project’s working directory'),
      h('div.ws-list', data.folder.map((s) => row(s, h('span.chip.small.static', 'from .astrala/skills'))))] : null,
    data.builtin.length ? more('skills.builtin', `Built-in examples (${data.builtin.length}${offCount ? `, ${offCount} off` : ''})`,
      h('div.ws-list', data.builtin.map((s) => row(s, iconBtn('visibility', `View ${s.name}`, () => viewSkill(s), { title: 'View' }),
        toggle(!off.has(s.name), (v) => setBuiltin(s.name, v), `Enable ${s.name}`)))), { open: isAdvanced() }) : null];
}

function viewSkill(s) {
  dialog({ title: s.name, iconName: 'school', size: 'wide', body: h('div.col.gap8', h('p.body-m', s.description),
    s.allowed_tools && s.allowed_tools.length ? h('p.body-s.muted', `Tools: ${s.allowed_tools.join(', ')}`) : null, h('pre.ws-pre', s.body)),
  actions: [{ label: 'Close', run: (x) => x.close() }] });
}

function editSkill(s, ctx) {
  const allowed = s ? s.allowed_tools || [] : [];
  const name = h('input', { type: 'text', value: s ? s.name : '', placeholder: 'release-notes', maxlength: 48, 'aria-label': 'Skill name' });
  const desc = h('input', { type: 'text', value: s ? s.description : '', placeholder: 'When the model should use it', maxlength: 500, 'aria-label': 'Skill description' });
  const tools = h('input', { type: 'text', value: allowed.join(', '), placeholder: 'read_file, list_files (optional)', 'aria-label': 'Allowed tools' });
  const body = h('textarea.mono', { rows: 12, 'aria-label': 'Instructions' }); body.value = s ? s.body : '';
  dialog({ title: s ? 'Edit skill' : 'New skill', iconName: 'school', size: 'wide',
    body: h('div.col.gap12', field('Name', name), field('Description', desc, 'The model chooses a skill by this line.'), field('Instructions (Markdown)', body),
      rest('skill', [field('Allowed tools', tools, 'Advisory: shown to the model when it loads the skill.'), allowed.length > 0])),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Save', kind: 'filled', run: async (x) => {
      const out = { name: name.value.trim(), description: desc.value.trim(), allowed_tools: tools.value.split(/[,\s]+/).filter(Boolean), body: body.value };
      if (await attempt(() => (s ? api(`/api/workspace/skills/${s.id}`, 'PUT', out)
        : api('/api/workspace/skills', 'POST', { ...out, project_id: ctx.scope || undefined })))) { x.close(); ctx.redraw(); }
    } }] });
}
