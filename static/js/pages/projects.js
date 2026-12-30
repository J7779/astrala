// Projects page (#/projects, #/projects/<id>): a project groups chats and carries instructions, defaults (model, agent,
// permission mode), knowledge bases and, for administrators, a working directory. Backend: astrala/features/workspace.py.
// Simple mode asks for a name, a folder and instructions, and shows a default only when it is set.

import { h, icon, api, S, on, put, loadCss, uid, ago, shortModel, emit } from '../core.js';
import { toast, toastError, confirmDialog, dialog, field, select, emptyState } from '../ui.js';
import { isAdvanced } from '../mode.js';
import { go } from '../app.js';

let box; let canCwd = false; let open = ''; let seq = 0;   // open: the project on screen ('' = the list)
const ICONS = ['folder', 'code', 'science', 'school', 'lightbulb', 'planet', 'travel_explore', 'edit_note', 'database', 'rocket_launch', 'palette', 'experiment'];

export async function mount(el) {
  loadCss('/static/css/projects.css');
  box = h('div.page-inner.pj-page');
  put(el, h('div.page-scroll', box));
  on('mode', () => { if (S.page === 'projects') show([open]); });
}

export async function show(params = []) {
  open = params[0] || '';
  if (open) await showProject(open);
  else await showList();
}

export function hide() { seq += 1; }   // answers still on their way are dropped

function swatch(p, big = false) {
  return h('span.pj-icon' + (big ? '.big' : ''), { style: p.color ? { background: p.color, color: '#fff' } : {} }, icon(p.icon || 'folder'));
}

// ------------------------------------------------------------------ list
async function showList() {
  const mine = ++seq;
  let data;
  try { data = await api('/api/workspace/projects'); } catch (e) { if (mine === seq) toastError(e); return; }
  if (mine !== seq) return;
  canCwd = !!data.can_set_cwd;
  box.textContent = '';
  const grid = h('div.pj-grid');
  put(box, h('header.page-head', h('div.grow', h('h1.headline', 'Projects'),
    h('p.body-m.muted', isAdvanced() ? 'Group chats with shared instructions, defaults, knowledge, memory, skills and commands.' : 'Keep related chats together, with a shared folder and instructions.')),
  h('button.btn.filled#pj-new', { onclick: () => editProject(null) }, icon('add'), 'New project')), grid);
  if (!data.projects.length) {
    put(grid, emptyState('folder_open', 'No projects yet', 'Create one to keep related chats, instructions and memory together.',
      h('button.btn.tonal', { onclick: () => editProject(null) }, icon('add'), 'New project')));
    return;
  }
  for (const p of data.projects) {
    put(grid, h('button.pj-card', { onclick: () => go(`/projects/${p.id}`), 'aria-label': `Open project ${p.name}` },
      h('div.pj-card-head', swatch(p), h('div.title-m.pj-name', p.name)),
      p.description ? h('div.body-s.muted.pj-desc', p.description) : null,
      h('div.pj-meta.body-s.muted', icon('forum', 's16'), `${p.chats} chat${p.chats === 1 ? '' : 's'}`,
        p.cwd ? [icon('folder', 's16'), h('span.pj-path', { title: p.cwd }, p.cwd.split('/').pop())] : null,
        h('span.grow'), ago(p.updated))));
  }
}

// ------------------------------------------------------------------ one project
async function showProject(pid) {
  const mine = ++seq;
  let p;
  try { p = await api(`/api/workspace/projects/${encodeURIComponent(pid)}`); } catch (e) { if (mine === seq) { toastError(e); go('/projects'); } return; }
  try { canCwd = !!(await api('/api/workspace/projects')).can_set_cwd; } catch {}
  if (mine !== seq) return;
  const adv = isAdvanced();
  box.textContent = '';
  const agent = p.default_agent ? (S.agents.find((a) => a.id === p.default_agent) || { name: p.default_agent }) : null;
  const extras = p.memories + p.skills + p.commands;
  // [shown in Simple mode, icon, label, value]: a default that is set always shows
  const facts = [[p.default_mode, 'tune', 'Permission mode', p.default_mode ? p.default_mode[0].toUpperCase() + p.default_mode.slice(1) : 'App default'],
    [p.default_model, 'deployed_code', 'Model', p.default_model ? shortModel(p.default_model) : 'App default'],
    [agent, 'smart_toy', 'Agent', agent ? agent.name : 'Astrala'],
    [p.cwd, 'folder', adv ? 'Working directory' : 'Folder', p.cwd || (canCwd ? 'App default' : 'Not available (set by an administrator)')],
    [p.knowledge.length, 'menu_book', 'Knowledge bases', p.knowledge.length ? String(p.knowledge.length) : 'None'],
    [extras, 'neurology', 'Memory, skills, commands', `${p.memories} · ${p.skills} · ${p.commands}`]].filter((f) => adv || f[0]).map(([, ...f]) => fact(...f));
  const chats = h('div.pj-chats');
  if (!p.chat_list.length) put(chats, h('div.body-s.muted.pj-empty', 'No chats in this project yet.'));
  for (const c of p.chat_list) {
    put(chats, h('div.pj-chat',
      h('button.pj-chat-open', { onclick: () => go(`/chat/${c.id}`) }, icon('chat_bubble', 's20'), h('span.grow.pj-chat-title', c.title || 'New chat'),
        h('span.body-s.muted', ago(c.updated))),
      h('button.icon-btn', { title: 'Remove from project (the chat is kept)', 'aria-label': `Remove ${c.title || 'chat'} from project`,
        onclick: async () => { try { await api(`/api/workspace/projects/${p.id}/chats/${c.id}`, 'DELETE'); showProject(p.id); } catch (e) { toastError(e); } } },
      icon('remove'))));
  }
  put(box,
    h('header.page-head.pj-head',
      h('button.icon-btn', { title: 'All projects', 'aria-label': 'All projects', onclick: () => go('/projects') }, icon('arrow_back')),
      swatch(p, true),
      h('div.grow', h('h1.headline#pj-title', p.name), p.description ? h('p.body-m.muted', p.description) : null),
      h('div.pj-actions',
        h('button.btn.filled#pj-newchat', { onclick: () => newChatIn(p) }, icon('chat'), 'New chat'),
        h('button.btn.tonal#pj-edit', { onclick: () => editProject(p) }, icon('edit'), 'Edit'),
        adv || extras ? h('button.btn.text', { onclick: () => { sessionStorage.setItem('astrala.ws.scope', p.id); import('../settings.js').then((m) => m.openSettings('memory')); } },
          icon('neurology'), 'Memory and skills') : null,
        h('button.icon-btn#pj-delete', { title: 'Delete project', 'aria-label': 'Delete project', onclick: () => deleteProject(p) }, icon('delete')))),
    facts.length ? h('div.pj-facts', facts) : null,
    p.instructions ? h('section.pj-section', h('div.section-title', icon('article', 's16'), 'Instructions'), h('pre.pj-instr', p.instructions)) : null,
    h('section.pj-section', h('div.section-title', icon('forum', 's16'), `Chats (${p.chat_list.length})`), chats));
}

function fact(ic, label, value) {
  return h('div.pj-fact', icon(ic, 's20'), h('div', h('div.label-m.muted', label), h('div.body-m.pj-fact-v', { title: value }, value)));
}

async function newChatIn(p) {
  // The chat is created here with the project's defaults and filed under the project, then opened in the chat page.
  const id = uid();
  const chat = { id, title: '', messages: [], created: Date.now() / 1000, mode: p.default_mode || 'ask', tools_enabled: true, project_id: p.id };
  if (p.default_model) chat.model = p.default_model;
  if (p.default_agent) chat.agent_id = p.default_agent;
  if (p.cwd) chat.cwd = p.cwd;
  try {
    await api(`/api/chats/${id}`, 'PUT', chat);
    await api(`/api/workspace/projects/${p.id}/chats/${id}`, 'PUT');
  } catch (e) { toastError(e); return; }
  go(`/chat/${id}`);
  emit('workspace-project-chat', { id, project: p.id });
}

async function deleteProject(p) {
  if (!(await confirmDialog({ title: `Delete ${p.name}?`, danger: true, confirm: 'Delete',
    message: 'The project, its memories, skills and commands are deleted. Its chats are kept and no longer belong to a project.' }))) return;
  try { await api(`/api/workspace/projects/${p.id}`, 'DELETE'); toast('Project deleted'); go('/projects'); } catch (e) { toastError(e); }
}

// ------------------------------------------------------------------ editor
function kbOptions() {
  const out = [];
  for (const a of S.agents || []) for (const k of a.knowledge || []) out.push({ agent_id: a.id, kb_id: k.id, label: `${k.name} (${a.name})` });
  return out;
}

/** What a folded “More options” already holds, so that nothing acts unseen. */
function setExtras(v) {
  const a = v.default_agent && ((S.agents || []).find((x) => x.id === v.default_agent) || { name: v.default_agent });
  const set = [v.default_model ? shortModel(v.default_model) : '', a ? a.name : '', v.knowledge.length ? `${v.knowledge.length} knowledge base${v.knowledge.length === 1 ? '' : 's'}` : ''].filter(Boolean);
  return set.length ? h('span.body-s.muted', set.join(' · ')) : null;
}

function editProject(p) {
  const v = p ? { ...p, knowledge: [...(p.knowledge || [])] } : { name: '', description: '', icon: 'folder', color: '', cwd: '', instructions: '',
    default_model: '', default_agent: '', default_mode: '', knowledge: [] };
  const name = h('input#pj-f-name', { type: 'text', value: v.name, maxlength: 80, placeholder: 'Website redesign', 'aria-label': 'Name' });
  const desc = h('input', { type: 'text', value: v.description, maxlength: 500, placeholder: 'What this project is about', 'aria-label': 'Description' });
  let iconV = v.icon || 'folder';
  const icons = h('div.pj-iconpick', { role: 'radiogroup', 'aria-label': 'Icon' });
  const drawIcons = () => { icons.textContent = ''; for (const n of ICONS) put(icons, h('button.icon-btn' + (n === iconV ? '.on' : ''), { type: 'button', role: 'radio', 'aria-checked': n === iconV, title: n, onclick: () => { iconV = n; drawIcons(); } }, icon(n))); };
  drawIcons();
  const color = h('input', { type: 'color', value: v.color || '#5847c8', 'aria-label': 'Colour' });
  let useColor = !!v.color;
  const colorOn = h('input', { type: 'checkbox', checked: useColor, 'aria-label': 'Use a colour', onchange: (e) => { useColor = e.target.checked; } });
  const cwd = h('input#pj-f-cwd', { type: 'text', value: v.cwd || '', placeholder: '/Users/me/code/project', 'aria-label': 'Working directory' });
  const instr = h('textarea#pj-f-instr', { rows: 6, value: v.instructions, placeholder: isAdvanced() ? 'Rules for every chat in this project (added to the system prompt, after AGENTS.md / CLAUDE.md from the working directory).' : 'What the model should know or do in every chat of this project.', 'aria-label': 'Instructions' });
  instr.value = v.instructions || '';
  const models = [{ value: '', label: 'App default' }, ...(S.models || []).filter((m) => !m.embedding).map((m) => ({ value: m.id, label: shortModel(m.id) }))];
  if (v.default_model && !models.some((m) => m.value === v.default_model)) models.push({ value: v.default_model, label: shortModel(v.default_model) });
  const model = select(models, v.default_model, null, 'input');
  const agent = select([{ value: '', label: 'Astrala (default)' }, ...(S.agents || []).map((a) => ({ value: a.id, label: a.name }))], v.default_agent, null, 'input');
  const mode = select([{ value: '', label: 'App default' }, { value: 'ask', label: 'Ask' }, { value: 'plan', label: 'Plan' }, { value: 'auto', label: 'Auto' }], v.default_mode, null, 'input');
  const kbs = kbOptions();
  const has = (k) => v.knowledge.some((x) => x.agent_id === k.agent_id && x.kb_id === k.kb_id);
  const kbList = kbs.length ? h('div.pj-kbs', kbs.map((k) => h('label.pj-kb', h('input', { type: 'checkbox', checked: has(k), onchange: (e) => {
    v.knowledge = v.knowledge.filter((x) => !(x.agent_id === k.agent_id && x.kb_id === k.kb_id));
    if (e.target.checked) v.knowledge.push({ agent_id: k.agent_id, kb_id: k.kb_id });
  } }), k.label))) : h('div.body-s.muted', 'No knowledge bases you can use. Create one in an agent first.');
  const adv = isAdvanced();
  const folder = canCwd ? field(adv ? 'Working directory' : 'Folder', cwd, adv ? 'A folder on the server for file tools, AGENTS.md / CLAUDE.md and .astrala/commands and skills. Administrators only.'
    : 'Where the model reads and changes files in this project’s chats.') : null;
  const colour = h('label.pj-color', colorOn, 'Colour', color);
  const modeField = field('Permission mode', mode);
  const defaults = h('div.pj-row3', field('Default model', model), field('Default agent', agent), adv || !v.default_mode ? modeField : null);
  const knowledge = field('Knowledge bases', kbList, 'Searched with the project_knowledge tool in this project’s chats.');
  const body = adv ? h('div.col.gap12.pj-form', field('Name', name), field('Description', desc), field('Icon', icons), colour, folder, field('Instructions', instr), defaults, knowledge)
    : h('div.col.gap12.pj-form', field('Name', name), folder, field('Instructions', instr), v.default_mode ? modeField : null,   // a permission mode that is set is never folded away
      h('details.more-opts', h('summary', 'More options', setExtras(v)), h('div.col.gap12', field('Description', desc), field('Icon', icons), colour, defaults, knowledge)));
  const save = async () => {
    const out = { name: name.value.trim(), description: desc.value.trim(), icon: iconV, color: useColor ? color.value : '', instructions: instr.value,
      default_model: model.value, default_agent: agent.value, default_mode: mode.value, knowledge: v.knowledge };
    if (canCwd) out.cwd = cwd.value.trim();
    if (!out.name) { toast('Give the project a name.'); name.focus(); return false; }
    if (out.default_mode === 'auto' && v.default_mode !== 'auto' && !(await confirmDialog({ title: 'Start chats in Auto mode?', confirm: 'Use Auto',
      message: 'In Auto mode nothing needs your approval: the model can change files and run commands on its own in this project’s new chats.' }))) return false;
    try {
      const r = p ? await api(`/api/workspace/projects/${p.id}`, 'PUT', out) : await api('/api/workspace/projects', 'POST', out);
      toast(p ? 'Project saved' : 'Project created');
      go(`/projects/${r.id}`);
      return true;
    } catch (e) { toastError(e); return false; }
  };
  const d = dialog({ title: p ? 'Edit project' : 'New project', iconName: 'folder', body, size: 'wide',
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: p ? 'Save' : 'Create', kind: 'filled', run: async (x) => { if (await save()) x.close(); } }] });
  setTimeout(() => name.focus(), 50);
  return d;
}
