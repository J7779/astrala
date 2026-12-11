// Settings → Memory: persistent memory (view, search, edit, delete, export, clear, on/off, auto-memory), skills,
// custom slash commands and (administrators) hooks, for the account or one project. Backend: astrala/features/workspace.py.

import { h, icon, api, BOOT, put, loadCss, downloadUrl, debounce, ago } from '../core.js';
import { toast, toastError, confirmDialog, dialog, field, select, switchRow, tabs, emptyState } from '../ui.js';

const isServer = () => (BOOT.config || {}).mode === 'server';
const isAdmin = () => !isServer() || !!(BOOT.me && (BOOT.me.role === 'admin' || BOOT.me.is_admin));
let box = null; let pane = null; let tab = 'memory'; let scope = ''; let projects = []; let q = '';

export const section = {
  id: 'memory', label: 'Memory and skills', icon: 'neurology',
  render() {
    loadCss('/static/css/projects.css');
    const wanted = sessionStorage.getItem('astrala.ws.scope');
    if (wanted !== null) { scope = wanted; sessionStorage.removeItem('astrala.ws.scope'); }
    box = h('div.col.gap16.ws-sec', h('div.muted', 'Loading…'));
    init();
    return box;
  },
};

async function init() {
  const el = box;
  try { projects = (await api('/api/workspace/projects')).projects; } catch (e) { toastError(e); return; }
  if (el !== box) return;
  if (scope && !projects.some((p) => p.id === scope)) scope = '';
  el.textContent = '';
  const items = [{ id: 'memory', label: 'Memory', icon: 'neurology' }, { id: 'skills', label: 'Skills', icon: 'school' },
    { id: 'commands', label: 'Commands', icon: 'terminal' }];
  if (isAdmin()) items.push({ id: 'hooks', label: 'Hooks', icon: 'hub' });
  pane = h('div.col.gap12.ws-pane');
  const scopeSel = select([{ value: '', label: 'Personal (all chats)' }, ...projects.map((p) => ({ value: p.id, label: `Project: ${p.name}` }))], scope,
    (v) => { scope = v; draw(); }, 'input.dense#ws-scope');
  scopeSel.setAttribute('aria-label', 'Scope');
  put(el, h('div.ws-top', tabs(items, tab, (id) => { tab = id; draw(); }), h('span.grow'), scopeSel), pane);
  draw();
}

function draw() {
  if (!pane) return;
  pane.textContent = '';
  put(pane, h('div.muted', 'Loading…'));
  ({ memory: drawMemory, skills: drawSkills, commands: drawCommands, hooks: drawHooks })[tab]();
}
const qs = (extra = {}) => new URLSearchParams({ ...(scope ? { project: scope } : {}), ...extra }).toString();
const scopeName = () => (scope ? `project ${(projects.find((p) => p.id === scope) || {}).name || ''}` : 'personal memory');

// ------------------------------------------------------------------ memory
async function drawMemory() {
  const el = pane;
  let data;
  try { data = await api('/api/workspace/memory?' + qs(q ? { q } : {})); } catch (e) { toastError(e); return; }
  if (el !== pane) return;
  const pr = data.prefs;
  const setPref = async (patch) => { try { Object.assign(pr, await api('/api/workspace/prefs', 'PUT', patch)); } catch (e) { toastError(e); draw(); } };
  const search = h('input#ws-mem-search', { type: 'search', value: q, placeholder: 'Search memories', 'aria-label': 'Search memories',
    oninput: debounce((e) => { q = e.target.value.trim(); draw(); }, 250) });
  const input = h('textarea#ws-mem-new', { rows: 2, maxlength: data.max_chars, placeholder: 'Add a fact to remember, e.g. “I prefer metric units.”', 'aria-label': 'New memory' });
  const add = async () => {
    const text = input.value.trim();
    if (!text) return;
    try { await api('/api/workspace/memory', 'POST', { text, project_id: scope || undefined }); input.value = ''; draw(); } catch (e) { toastError(e); }
  };
  const list = h('div.ws-list#ws-mem-list');
  if (!data.memories.length) put(list, h('div.body-s.muted.ws-empty', q ? 'No memories match.' : `Nothing saved in ${scopeName()} yet.`));
  for (const m of data.memories) put(list, memRow(m));
  pane.textContent = '';
  put(pane,
    h('div.card.ws-card',
      switchRow('Use memory', 'Saved facts are added to the system prompt (within a small token budget) and the model can save, search and delete them.',
        pr.memory_enabled, (v) => setPref({ memory_enabled: v })),
      switchRow('Save without asking (auto-memory)', 'Off: in Ask mode the model asks before it saves a memory. Deleting always asks.',
        pr.auto_memory, (v) => setPref({ auto_memory: v })),
      h('div.ws-inline', h('span.body-m.grow', 'Memory budget in the system prompt'),
        select([200, 400, 600, 1000, 2000].map((n) => ({ value: n, label: `${n} tokens` })), pr.digest_tokens, (v) => setPref({ digest_tokens: Number(v) }), 'input.dense')),
      h('p.body-s.muted.ws-note', icon('info', 's16'), 'Memory is managed by you: it is not removed by the 28-day retention. Keys, passwords and tokens are refused.')),
    h('div.ws-add', input, h('button.btn.filled', { onclick: add }, icon('add'), 'Add')),
    h('div.ws-toolbar', h('div.search.grow', icon('search'), search),
      h('span.body-s.muted', `${data.memories.length} of ${data.limit}`),
      h('button.btn.text', { onclick: () => downloadUrl('/api/workspace/memory/export?format=md') }, icon('download'), 'Markdown'),
      h('button.btn.text', { onclick: () => downloadUrl('/api/workspace/memory/export?format=json') }, icon('download'), 'JSON'),
      h('button.btn.text.danger', { onclick: async () => {
        if (!(await confirmDialog({ title: `Clear ${scopeName()}?`, danger: true, confirm: 'Clear', message: 'Every memory in this scope is deleted. This cannot be undone.' }))) return;
        try { const r = await api('/api/workspace/memory/clear', 'POST', { project_id: scope || undefined }); toast(`${r.deleted} deleted`); draw(); } catch (e) { toastError(e); }
      } }, icon('delete'), 'Clear')),
    list);
}

function memRow(m) {
  const row = h('div.ws-row');
  const text = h('div.body-m.grow.ws-text', m.text);
  put(row, text, h('span.body-s.muted', { title: m.source === 'model' ? 'Saved by the model' : 'Added by you' }, m.source === 'model' ? icon('smart_toy', 's16') : icon('badge', 's16'), ago(m.updated)),
    h('button.icon-btn', { title: 'Edit', 'aria-label': 'Edit memory', onclick: async () => {
      const ta = h('textarea', { rows: 3, maxlength: 1000, 'aria-label': 'Memory' }); ta.value = m.text;
      dialog({ title: 'Edit memory', iconName: 'edit', body: field('', ta), actions: [{ label: 'Cancel', run: (x) => x.close() },
        { label: 'Save', kind: 'filled', run: async (x) => { try { await api(`/api/workspace/memory/${m.id}`, 'PUT', { text: ta.value }); x.close(); draw(); } catch (e) { toastError(e); } } }] });
    } }, icon('edit')),
    h('button.icon-btn', { title: 'Delete', 'aria-label': 'Delete memory', onclick: async () => {
      try { await api(`/api/workspace/memory/${m.id}`, 'DELETE'); row.remove(); } catch (e) { toastError(e); }
    } }, icon('delete')));
  return row;
}

// ------------------------------------------------------------------ skills
async function drawSkills() {
  const el = pane;
  let data; let prefs;
  try { [data, prefs] = await Promise.all([api('/api/workspace/skills?' + qs()), api('/api/workspace/prefs')]); } catch (e) { toastError(e); return; }
  if (el !== pane) return;
  const file = h('input', { type: 'file', accept: '.md,.markdown,.zip', hidden: true, onchange: async (e) => {
    const f = e.target.files[0]; if (!f) return;
    try {
      const r = await fetch(`/api/workspace/skills/import?${qs({ name: f.name })}`, { method: 'POST', body: f, credentials: 'same-origin' });
      if (!r.ok) throw new Error(((await r.json().catch(() => ({}))).detail) || `Import failed (${r.status})`);
      toast('Skill imported'); draw();
    } catch (err) { toastError(err); }
  } });
  const list = h('div.ws-list#ws-skill-list');
  if (!data.skills.length) put(list, h('div.body-s.muted.ws-empty', 'No skills of your own here yet.'));
  for (const s of data.skills) {
    put(list, h('div.ws-row', h('span.ws-name', s.name), h('span.body-s.muted.grow.ws-text', s.description),
      toggle(s.enabled, async (v) => { await api(`/api/workspace/skills/${s.id}`, 'PUT', { enabled: v }); }, `Enable ${s.name}`),
      h('button.icon-btn', { title: 'Edit', 'aria-label': `Edit ${s.name}`, onclick: () => editSkill(s) }, icon('edit')),
      h('button.icon-btn', { title: 'Delete', 'aria-label': `Delete ${s.name}`, onclick: async () => {
        if (!(await confirmDialog({ title: `Delete skill ${s.name}?`, danger: true, confirm: 'Delete' }))) return;
        try { await api(`/api/workspace/skills/${s.id}`, 'DELETE'); draw(); } catch (e) { toastError(e); }
      } }, icon('delete'))));
  }
  const off = new Set(prefs.disabled_builtin_skills || []);
  const builtin = data.builtin.length ? h('div.ws-list', data.builtin.map((s) => h('div.ws-row', h('span.ws-name', s.name), h('span.body-s.muted.grow.ws-text', s.description),
    h('button.icon-btn', { title: 'View', 'aria-label': `View ${s.name}`, onclick: () => viewSkill(s) }, icon('visibility')),
    toggle(!off.has(s.name), async (v) => { v ? off.delete(s.name) : off.add(s.name); await api('/api/workspace/prefs', 'PUT', { disabled_builtin_skills: [...off] }); }, `Enable ${s.name}`)))) : null;
  const folder = data.folder.length ? h('div.ws-list', data.folder.map((s) => h('div.ws-row', h('span.ws-name', s.name), h('span.body-s.muted.grow.ws-text', s.description),
    h('span.chip.small.static', 'from .astrala/skills')))) : null;
  pane.textContent = '';
  put(pane,
    switchRow('Use skills', 'The model sees each skill’s name and description and loads the full instructions with load_skill when a task matches.',
      data.enabled, async (v) => { try { await api('/api/workspace/prefs', 'PUT', { skills_enabled: v }); } catch (e) { toastError(e); } }),
    h('div.ws-toolbar', h('span.title-s.grow', scope ? 'Skills of this project' : 'Your skills'), file,
      h('button.btn.text', { onclick: () => file.click() }, icon('upload'), 'Import .md / .zip'),
      h('button.btn.tonal#ws-skill-new', { onclick: () => editSkill(null) }, icon('add'), 'New skill')),
    list,
    folder ? [h('div.title-s', 'In the project’s working directory'), folder] : null,
    builtin ? [h('div.title-s', 'Built-in examples'), builtin] : null);
}

function toggle(on, change, label) {
  const input = h('input', { type: 'checkbox', checked: on, 'aria-label': label, onchange: async (e) => { try { await change(e.target.checked); } catch (err) { toastError(err); e.target.checked = !e.target.checked; } } });
  return h('span.switch.small', input, h('span.track'), h('span.thumb'));
}

function viewSkill(s) {
  dialog({ title: s.name, iconName: 'school', size: 'wide', body: h('div.col.gap8', h('p.body-m', s.description),
    s.allowed_tools && s.allowed_tools.length ? h('p.body-s.muted', `Tools: ${s.allowed_tools.join(', ')}`) : null, h('pre.ws-pre', s.body)),
  actions: [{ label: 'Close', run: (x) => x.close() }] });
}

function editSkill(s) {
  const name = h('input', { value: s ? s.name : '', placeholder: 'release-notes', maxlength: 48, 'aria-label': 'Skill name' });
  const desc = h('input', { value: s ? s.description : '', placeholder: 'When the model should use it', maxlength: 500, 'aria-label': 'Skill description' });
  const tools = h('input', { value: s ? (s.allowed_tools || []).join(', ') : '', placeholder: 'read_file, list_files (optional)', 'aria-label': 'Allowed tools' });
  const body = h('textarea.mono', { rows: 12, 'aria-label': 'Instructions' }); body.value = s ? s.body : '';
  dialog({ title: s ? 'Edit skill' : 'New skill', iconName: 'school', size: 'wide',
    body: h('div.col.gap12', field('Name', name), field('Description', desc, 'The model chooses a skill by this line.'), field('Allowed tools', tools, 'Advisory: shown to the model when it loads the skill.'), field('Instructions (Markdown)', body)),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Save', kind: 'filled', run: async (x) => {
      const out = { name: name.value.trim(), description: desc.value.trim(), allowed_tools: tools.value.split(/[,\s]+/).filter(Boolean), body: body.value };
      try {
        if (s) await api(`/api/workspace/skills/${s.id}`, 'PUT', out);
        else await api('/api/workspace/skills', 'POST', { ...out, project_id: scope || undefined });
        x.close(); draw();
      } catch (e) { toastError(e); }
    } }] });
}

// ------------------------------------------------------------------ commands
async function drawCommands() {
  const el = pane;
  let data;
  try { data = await api('/api/workspace/commands?' + qs()); } catch (e) { toastError(e); return; }
  if (el !== pane) return;
  const list = h('div.ws-list#ws-cmd-list');
  if (!data.mine.length) put(list, h('div.body-s.muted.ws-empty', 'No commands here yet.'));
  for (const c of data.mine) {
    put(list, h('div.ws-row', h('span.ws-name', '/' + c.name + (c.arguments.length ? ' ' + c.arguments.map((a) => `<${a}>`).join(' ') : '')),
      h('span.body-s.muted.grow.ws-text', c.description),
      h('button.icon-btn', { title: 'Edit', 'aria-label': `Edit /${c.name}`, onclick: () => editCommand(c) }, icon('edit')),
      h('button.icon-btn', { title: 'Delete', 'aria-label': `Delete /${c.name}`, onclick: async () => {
        if (!(await confirmDialog({ title: `Delete /${c.name}?`, danger: true, confirm: 'Delete' }))) return;
        try { await api(`/api/workspace/commands/${c.id}`, 'DELETE'); draw(); } catch (e) { toastError(e); }
      } }, icon('delete'))));
  }
  const folder = data.commands.filter((c) => c.source === 'folder');
  pane.textContent = '';
  put(pane,
    h('p.body-s.muted', 'A command is a Markdown template you run as /name in a chat. $ARGUMENTS is everything after the name; $1 … $9 are its words; declared arguments are $name (or name=value).'),
    h('div.ws-toolbar', h('span.title-s.grow', scope ? 'Commands of this project' : 'Your commands'),
      h('button.btn.tonal#ws-cmd-new', { onclick: () => editCommand(null) }, icon('add'), 'New command')),
    list,
    folder.length ? [h('div.title-s', 'From .astrala/commands in the working directory'),
      h('div.ws-list', folder.map((c) => h('div.ws-row', h('span.ws-name', '/' + c.name), h('span.body-s.muted.grow.ws-text', c.description || c.body.slice(0, 80)))))] : null);
}

function editCommand(c) {
  const name = h('input', { value: c ? c.name : '', placeholder: 'review', maxlength: 32, 'aria-label': 'Command name' });
  const desc = h('input', { value: c ? c.description : '', placeholder: 'Shown in the / menu', maxlength: 300, 'aria-label': 'Command description' });
  const args = h('input', { value: c ? c.arguments.join(', ') : '', placeholder: 'file, focus (optional)', 'aria-label': 'Argument names' });
  const body = h('textarea.mono', { rows: 8, 'aria-label': 'Template', placeholder: 'Review $file with a focus on $focus. Extra notes: $ARGUMENTS' }); body.value = c ? c.body : '';
  dialog({ title: c ? `Edit /${c.name}` : 'New command', iconName: 'terminal', size: 'wide',
    body: h('div.col.gap12', field('Name', name), field('Description', desc), field('Arguments', args), field('Template', body)),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Save', kind: 'filled', run: async (x) => {
      const out = { name: name.value.trim(), description: desc.value.trim(), arguments: args.value.split(/[,\s]+/).filter(Boolean), body: body.value };
      try {
        if (c) await api(`/api/workspace/commands/${c.id}`, 'PUT', out);
        else await api('/api/workspace/commands', 'POST', { ...out, project_id: scope || undefined });
        x.close(); draw();
      } catch (e) { toastError(e); }
    } }] });
}

// ------------------------------------------------------------------ hooks (administrators)
async function drawHooks() {
  const el = pane;
  let data;
  try { data = await api('/api/workspace/hooks'); } catch (e) { toastError(e); return; }
  if (el !== pane) return;
  const hooks = data.hooks;
  const saveAll = async () => { try { const r = await api('/api/workspace/hooks', 'PUT', { hooks }); hooks.splice(0, hooks.length, ...r.hooks); draw(); } catch (e) { toastError(e); draw(); } };
  const list = h('div.ws-list#ws-hook-list');
  if (!hooks.length) put(list, emptyState('hub', 'No hooks', 'Run a program before or after tool calls, or when a chat turn starts and stops.'));
  hooks.forEach((hk, i) => put(list, h('div.ws-row',
    h('span.chip.small.static', hk.event), h('code.ws-name', hk.matcher),
    h('code.body-s.grow.ws-text', { title: hk.shell ? hk.command : hk.command.join(' ') }, (hk.shell ? 'sh -c ' : '') + (hk.shell ? hk.command : hk.command.join(' '))),
    h('span.body-s.muted', `${hk.timeout}s`),
    toggle(hk.enabled, async (v) => { hk.enabled = v; await api('/api/workspace/hooks', 'PUT', { hooks }); }, `Enable hook ${i + 1}`),
    h('button.icon-btn', { title: 'Run once with a sample payload', 'aria-label': `Test hook ${i + 1}`, onclick: async () => {
      try { const r = await api('/api/workspace/hooks/test', 'POST', { id: hk.id }); toast(r.timed_out ? 'Timed out' : `Exit code ${r.code}${r.stderr ? ': ' + r.stderr.slice(0, 120) : ''}`); } catch (e) { toastError(e); }
    } }, icon('play_arrow')),
    h('button.icon-btn', { title: 'Edit', 'aria-label': `Edit hook ${i + 1}`, onclick: () => editHook(hooks, i, saveAll) }, icon('edit')),
    h('button.icon-btn', { title: 'Delete', 'aria-label': `Delete hook ${i + 1}`, onclick: async () => { hooks.splice(i, 1); await saveAll(); } }, icon('delete')))));
  pane.textContent = '';
  put(pane,
    h('p.body-s.muted.ws-note', icon('shield', 's16'),
      'Hooks run programs on this machine with a JSON payload on standard input. A pre-tool hook that exits non-zero (or times out) blocks the call and its output is shown as the reason. ' +
      'They apply to every account’s chats, never to published agents, and every run is written to the audit log.'),
    data.active ? null : h('p.body-s.ws-warn', icon('warning', 's16'), 'The agent loop in this build does not call hooks yet: they are saved but not run in chats.'),
    h('div.ws-toolbar', h('span.grow'), h('button.btn.tonal#ws-hook-new', { onclick: () => editHook(hooks, -1, saveAll) }, icon('add'), 'New hook')),
    list);
}

function editHook(hooks, i, saveAll) {
  const hk = i >= 0 ? hooks[i] : { event: 'pre_tool', matcher: '*', command: [], shell: false, timeout: 10, enabled: true, description: '' };
  const event = select(['pre_tool', 'post_tool', 'session_start', 'session_stop'].map((v) => ({ value: v, label: v })), hk.event, null, 'input');
  const matcher = h('input', { value: hk.matcher, placeholder: '* or run_command or write_*', 'aria-label': 'Tool matcher' });
  let shell = hk.shell;
  const cmd = h('textarea.mono', { rows: 4, 'aria-label': 'Command' });
  cmd.value = hk.shell ? hk.command : (hk.command || []).join('\n');
  const help = h('span.help', '');
  const setHelp = () => { help.textContent = shell ? 'One shell command line, run with /bin/sh -c. Only choose this when you need shell syntax.' : 'One argument per line; the first is the absolute path of the program (no shell).'; };
  setHelp();
  const mode = select([{ value: 'argv', label: 'Program and arguments (no shell)' }, { value: 'shell', label: 'Shell command' }], shell ? 'shell' : 'argv', (v) => { shell = v === 'shell'; setHelp(); }, 'input');
  const timeout = h('input', { type: 'number', min: 1, max: 120, value: hk.timeout, 'aria-label': 'Timeout in seconds' });
  dialog({ title: i >= 0 ? 'Edit hook' : 'New hook', iconName: 'hub', size: 'wide',
    body: h('div.col.gap12', field('Event', event), field('Tool name pattern', matcher, 'For pre_tool and post_tool: a glob on the tool name.'),
      field('How to run', mode), h('label.field', h('span.lab', 'Command'), cmd, help), field('Timeout (seconds)', timeout)),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Save', kind: 'filled', run: async (x) => {
      const out = { ...hk, event: event.value, matcher: matcher.value.trim() || '*', shell, timeout: Number(timeout.value) || 10,
        command: shell ? cmd.value.trim() : cmd.value.split('\n').map((s) => s.trim()).filter(Boolean) };
      if (shell && !(await confirmDialog({ title: 'Run through a shell?', confirm: 'Use shell', message: 'The command line is interpreted by /bin/sh. Prefer a program with arguments unless you need pipes or redirection.' }))) return;
      const backup = hooks.slice();
      if (i >= 0) hooks[i] = out; else hooks.push(out);
      try { const r = await api('/api/workspace/hooks', 'PUT', { hooks }); hooks.splice(0, hooks.length, ...r.hooks); x.close(); draw(); } catch (e) { hooks.splice(0, hooks.length, ...backup); toastError(e); }
    } }] });
}
