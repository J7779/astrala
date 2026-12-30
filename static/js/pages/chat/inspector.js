// The side panel: changes, todos, activity and context.

import { $, h, icon, S, put, num, compact, duration, shortModel, debounce } from '../../core.js';
import { progress } from '../../ui.js';
import { go, openSettings } from '../../app.js';
import { isAdvanced } from '../../mode.js';
import { renderChanges, tilde } from '../../code-env.js';
import { C, contextInfo, currentAgent, effectiveModel, els, folderOk, hostOk, lastStats } from './state.js';
import { changeFolder, saveChat } from './chats.js';
import { compactChat } from './turn.js';
import { ctxControl, loadInfo } from './context.js';

export const inspKey = 'astrala.inspector';
export function toggleInspector() {
  els.insp.hidden = !els.insp.hidden;
  els.root.classList.toggle('insp-open', !els.insp.hidden);
  localStorage.setItem(inspKey, els.insp.hidden ? '0' : '1');
  $('#toggle-insp', els.root).classList.toggle('on', !els.insp.hidden);
  C.infoKey = '';     // read the model's limits again each time the panel opens
  renderInspector();
}
/** Show the side panel on one of its tabs; `more` also opens Simple mode's "More options". */
export function openSide(tab, { more = false } = {}) {
  C.side = tab;
  if (more) C.moreOpen = true;
  if (els.insp.hidden) toggleInspector(); else renderInspector();
}
export function renderInspector() {
  const box = els.insp;
  if (!box || box.hidden || !C.chat) return;
  loadInfo();
  const advanced = isAdvanced();
  box.textContent = '';
  // codetab: the side panel has tabs: Changes (this task's edits), Todos, Activity (when the map module exists), Context
  const tabs = [hostOk() ? { id: 'changes', label: 'Changes', icon: 'edit' } : null, { id: 'todos', label: 'Todos', icon: 'checklist' },
    advanced && C.act && !C.embed /* an agent's entry has its own Activity button */ ? { id: 'activity', label: 'Activity', icon: 'hub' } : null,
    advanced ? { id: 'context', label: 'Context', icon: 'data_usage' } : { id: 'context', label: 'Details', icon: 'info' }].filter(Boolean);
  if (!tabs.some((t) => t.id === C.side)) C.side = 'context';
  put(box, h('div.insp-head', h('div.title-s.grow', 'Side panel'), h('button.icon-btn.small', { title: 'Close', onclick: toggleInspector }, icon('close'))),
    h('div.insp-tabs', { role: 'tablist', 'aria-label': 'Side panel' }, tabs.map((t) => h('button.insp-tab' + (t.id === C.side ? '.on' : ''), { type: 'button', role: 'tab', 'aria-selected': String(t.id === C.side), 'data-tab': t.id,
      onclick: () => { C.side = t.id; renderInspector(); box.querySelector(`.insp-tab[data-tab="${t.id}"]`)?.focus(); } }, icon(t.icon, 's16'), t.label))));
  if (C.side === 'changes') {
    const host = h('div.insp-body.code-changes', { role: 'tabpanel' });
    put(box, host);
    if (C.chat.messages.length && !C.chat._temporary && !C.streaming) renderChanges(host, C.chat.id);
    else put(host, h('div.body-s.muted', C.streaming ? 'Changes are listed when this reply finishes.' : 'Files this task writes or edits appear here, to accept or reject.'),
      h('a.btn.text.small.ce-wb-link', { href: '#/workbench' }, icon('terminal', 's18'), 'Open the Workbench'));
    return;
  }
  if (C.side === 'todos') {
    const todos = C.chat.todos || [];
    put(box, h('div.insp-body', { role: 'tabpanel' }, todos.length ? h('ul.todos', todos.map((t) => h('li.' + t.status, icon(t.status === 'completed' ? 'task_alt' : t.status === 'in_progress' ? 'pending' : 'radio_button_unchecked', 's18'), t.content)))
      : h('div.body-s.muted', 'No todos yet. The agent keeps a todo list here while it works on a longer task.')));
    return;
  }
  if (C.side === 'activity' && els.actHost) { put(box, h('div.insp-body', { role: 'tabpanel' }, els.actHost)); return; }
  put(box, h('div.insp-body', { role: 'tabpanel' }, advanced ? [replySection(), contextSection(), promptSection(), folderSection(), sessionSection()]
    : [spaceSection(), folderSection(), allowedSection(), moreOptions()]));
}

// ---- the sections of the Context tab
const compactButton = () => h('button.btn.small.tonal', { title: 'Replace earlier messages with a summary to make room', disabled: C.streaming || C.chat.messages.length < 3, onclick: () => compactChat() }, icon('compress'), 'Compact');
const usage = (frac) => progress(frac == null ? 0 : frac, 'thick' + (frac > 0.9 ? '.err' : frac > 0.7 ? '.warn' : ''));

function replySection() {
  const s = lastStats(); const st = S.status || {};
  const metric = (label, value, sub) => h('div.metric', h('div.label-s.muted', label), h('div.mv', value), sub ? h('div.body-s.muted', sub) : null);
  return [h('div.section-title', icon('speed', 's16'), 'Last reply'),
    s ? h('div.metric-grid',
      metric('Speed', s.tps ? `${s.tps}` : '–', 'tokens / s'), metric('First token', s.ttft != null ? duration(s.ttft) : '–', 'time to first token'),
      metric('Prompt', num(s.prompt_tokens), s.cached_tokens ? `${num(s.cached_tokens)} cached` : 'tokens'), metric('Output', num(s.output_tokens), 'tokens'),
      metric('Wall time', duration(s.elapsed), s.prompt_tps ? `prompt ${compact(s.prompt_tps)} tok/s` : ''), metric('Memory', s.memory_gb ? `${s.memory_gb} GB` : st.memory_gb ? `${st.memory_gb} GB` : '–', 'model'))
      : h('div.body-s.muted', 'Metrics appear after the first reply.')];
}
function contextSection() {
  const { size, used, frac } = contextInfo();
  return [h('div.section-title', icon('data_usage', 's16'), 'Context'),
    h('div.col.gap8', usage(frac),
      h('div.row.body-s', h('span.grow', size ? `${num(used)} of ${num(size)} tokens` : used ? `${num(used)} tokens (window size unknown)` : 'No tokens used yet'), compactButton()),
      ctxControl())];
}
/** Simple mode: how full the conversation is, without the numbers. */
function spaceSection() {
  const { used, frac } = contextInfo();
  return [h('div.section-title', icon('data_usage', 's16'), 'Conversation space'),
    h('div.col.gap8', usage(frac),
      h('div.row.body-s', h('span.grow', !used ? 'Nothing used yet' : frac == null ? 'This model does not say how much it can hold' : `${Math.max(1, Math.round(frac * 100))}% used`), compactButton()),
      h('div.body-s.muted', S.settings.auto_compact ? 'When it is nearly full, earlier messages are summarised to make room.' : 'When it is nearly full, use Compact to summarise earlier messages and make room.'))];
}
function promptSection() {
  const chat = C.chat; const a = currentAgent();
  const inherited = () => (a && a.instructions ? `Agent: ${a.name}` : 'Global default');
  const srcEl = h('span.chip.small.static.tonal', chat.system_prompt ? 'This chat' : a && a.instructions ? `Agent: ${a.name}` : (C.lastContext && C.lastContext.system === 'model') ? 'Model preset' : 'Global default');
  const save = debounce(() => { if (chat.messages.length) saveChat(chat); }, 300);
  const set = (text) => { chat.system_prompt = text; srcEl.textContent = text.trim() ? 'This chat' : inherited(); save(); };
  const sys = h('textarea.input.dense', { rows: 5, 'aria-label': 'System prompt for this chat', placeholder: a && a.instructions ? a.instructions.slice(0, 400) : (S.settings.system_prompt || '').slice(0, 400), oninput: () => set(sys.value) });
  sys.value = chat.system_prompt || '';
  return [h('div.section-title', icon('tune', 's16'), 'System prompt', h('span.grow'), srcEl),
    h('div.col.gap8', sys, h('div.body-s.muted', 'Write here to override the prompt for this chat only. Leave empty to use the agent’s or the global default.'),
      h('div.row.wrap', h('button.btn.small.text', { onclick: () => { sys.value = ''; set(''); } }, icon('restart_alt'), 'Use default'),
        a ? h('button.btn.small.text', { onclick: () => go(`/agents/${a.id}`) }, icon('smart_toy'), 'Edit agent') : h('button.btn.small.text', { onclick: () => openSettings('generation') }, icon('settings'), 'Edit global default')))];
}
function folderSection() {
  if (!folderOk()) return null;
  return [h('div.section-title', icon('folder_open', 's16'), 'Working folder'), h('div.row.gap8', h('span.mono.ellipsis.grow', { title: C.chat.cwd || '' }, C.chat.cwd ? tilde(C.chat.cwd) : `Default: ${tilde(S.settings.cwd) || '~'}`),
    h('button.btn.small.text', { onclick: () => changeFolder() }, icon('folder'), 'Change'))];
}
/** Simple mode: tools this chat no longer asks about are always shown (Advanced lists them under "This session"). */
function allowedSection() {
  const names = C.chat.auto_allow || [];
  return names.length ? [h('div.section-title', icon('shield', 's16'), 'Always allowed'), h('div.body-s', names.join(', '))] : null;
}
/** Simple mode: the context window and the system prompt, closed until asked for unless this chat changes one of them. */
function moreOptions() {
  const d = h('details.cx-more-options', { open: C.moreOpen ?? !!(C.chat.context || C.chat.system_prompt) }, h('summary', icon('tune', 's18'), h('span.grow', 'More options'), icon('expand_more', 's20 chev')),
    h('div.section-title', icon('data_usage', 's16'), 'Context window'), ctxControl(), promptSection());
  d.firstChild.addEventListener('click', () => { C.moreOpen = !d.open; });
  return d;
}
function sessionSection() {
  const a = currentAgent();
  const totals = C.chat.messages.reduce((t, m) => { if (m.stats) { t.replies++; t.out += m.stats.output_tokens || 0; t.secs += m.stats.elapsed || 0; } if (m.role === 'tool') t.tools++; return t; }, { replies: 0, out: 0, secs: 0, tools: 0 });
  return [h('div.section-title', icon('history', 's16'), 'This session'),
    h('div.kv',
      h('span', 'Replies'), h('b', num(totals.replies)), h('span', 'Tokens generated'), h('b', num(totals.out)),
      h('span', 'Tool calls'), h('b', num(totals.tools)), h('span', 'Generation time'), h('b', duration(totals.secs)),
      h('span', 'Model'), h('b.ellipsis', { title: effectiveModel() || '' }, shortModel(effectiveModel())),
      hostOk() && !(a && a.cwd) ? null : [h('span', 'Working directory'), h('b.ellipsis.mono', { title: (a && a.cwd) || S.settings.cwd }, ((a && a.cwd) || S.settings.cwd || '').replace(/^\/Users\/[^/]+/, '~'))],
      C.lastContext && C.lastContext.rules ? [h('span', 'Project rules'), h('b', C.lastContext.rules)] : null,
      (C.chat.auto_allow || []).length ? [h('span', 'Always allowed'), h('b', C.chat.auto_allow.join(', '))] : null)];
}
