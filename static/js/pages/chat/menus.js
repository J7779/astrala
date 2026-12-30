// The page's menus: model, agent, reasoning, context, export and the composer's "more" menu.

import { h, icon, S, num, bytes, shortModel, patchSettings, downloadUrl, copyText, refreshModels, defaultModel, modelOf } from '../../core.js';
import { toast, toastError, menu, promptDialog, avatar, capChips } from '../../ui.js';
import { go, unloadModel } from '../../app.js';
import { isAdvanced } from '../../mode.js';
import { C, contextInfo, currentAgent, describeState, effectiveModel, els, fixedModel, hostOk, isCode, media, notifyKey, reasoning } from './state.js';
import { insertText } from './input.js';
import { newChat, saveChat, setChat, setModel, setReasoning, toggleTemporary } from './chats.js';
import { advancedSummary, openAdvanced } from './options.js';
import { compactChat, generatePicture } from './turn.js';
import { openSide } from './inspector.js';

/** The prompt library; the chosen prompt goes into the message box. */
export function openPrompts() {
  import('../../prompts.js').then((m) => m.openPromptLibrary({ onInsert: (text) => insertText(text) })).catch(toastError);
}
/** The composer's "more" menu. In Simple mode it also holds the tools switch, which has a chip of its own otherwise. */
export function openComposerMenu() {
  const on = localStorage.getItem(notifyKey) === '1';
  const tools = !!C.chat.tools_enabled;
  menu(els.more, [
    { label: 'Attach files', sub: 'Any file: pictures, video, audio, documents, archives, databases, code', icon: 'attach_file', run: () => els.file.click() },
    { label: 'Prompt library', sub: 'Insert a saved prompt (/prompts)', icon: 'library_books', run: () => openPrompts() },
    media('image') ? { label: 'Generate image', sub: 'Describe a picture (/image)', icon: 'image', run: async () => {
      const p = await promptDialog({ title: 'Generate image', iconName: 'image', label: 'Prompt', multiline: true, confirm: 'Generate' });
      if (p && p.trim()) generatePicture(p.trim());
    } } : null,
    isAdvanced() ? null : { label: tools ? 'Tools: on' : 'Tools: off', sub: 'Lets the model work with files, the web and other tools', icon: 'build', on: tools, run: () => setChat({ tools_enabled: !tools }, true) },
    { label: 'Advanced options', sub: advancedSummary() || 'Prefill, seed, stop sequences, structured output', icon: 'tune', on: !!advancedSummary(), run: () => openAdvanced() },
    { label: C.chat._temporary ? 'Leave temporary chat' : 'Temporary chat', sub: 'Never saved, not in the sidebar, gone on reload', icon: 'visibility_off', on: !!C.chat._temporary,
      run: () => (C.chat._temporary || !C.chat.messages.length ? toggleTemporary() : newChat(C.agentId, { temporary: true })) },
    'divider',
    { label: on ? 'Notify when long replies finish: on' : 'Notify when long replies finish: off', sub: 'A sound and a desktop notification when a reply over 15 s finishes in a background tab', icon: 'schedule', on,
      run: () => {
        localStorage.setItem(notifyKey, on ? '0' : '1');
        if (!on && 'Notification' in window && Notification.permission === 'default') Notification.requestPermission().catch(() => {});
        toast(on ? 'Finish notifications off' : 'Finish notifications on');
      } },
  ].filter(Boolean), { width: 360 });
}

// ------------------------------------------------------------------ model
const RECENT_MODELS = 4; const MANY_MODELS = 7;      // with more than MANY_MODELS the menu gets a filter and a "Recent" group
/** What to offer first: this chat's model, the default, then the models of the latest conversations. */
function recentModels(current, byDefault) {
  const ids = [current, byDefault, ...[...C.chats].sort((a, b) => b.updated - a.updated).map((c) => c.model)];
  return [...new Set(ids)].map(modelOf).filter((m) => m && !m.embedding && !m.missing).slice(0, RECENT_MODELS);
}
const loadedState = (id) => (S.loaded.find((l) => l.model === id) || {}).state;
/** One model: its name and what it can do. Publisher, size and quantisation are for Advanced mode, or to tell twins apart. */
function modelItem(m, { current, byDefault, twin }) {
  const advanced = isAdvanced(); const mem = loadedState(m.id);
  const chip = (cls, ...kids) => h('span.chip.small.static.cap' + cls, ...kids);
  const details = [m.label.includes('/') ? m.label.split('/')[0] : null, m.size ? bytes(m.size) : null, m.quant].filter(Boolean).join(' · ');
  return { label: m.label.split('/').pop(), sub: advanced || twin ? details : null, icon: 'deployed_code', on: m.id === current, keywords: `${m.id} ${m.label}`, disabled: m.missing, run: () => setModel(m.id),
    extra: h('div.caps', m.id === byDefault ? h('span.chip.small.static.cap.mark', { title: 'New chats start with this model' }, icon('star'), 'Default') : null,
      m.missing ? chip('.cx-missing', { title: 'The model file is no longer on this computer' }, icon('warning'), 'File missing')
        : mem === 'ready' ? chip('.ok', 'In memory') : mem ? chip('', mem === 'unloading' ? 'Unloading…' : 'Loading…') : null,
      capChips(advanced || !m.capabilities ? m.capabilities : { ...m.capabilities, context_max: null })) };
}
/** Open the model menu at `from` (an element, or the event of a click on one), else at the model chip on screen. */
export async function openModelMenu(from) {
  const at = from instanceof Event ? from.currentTarget : from;
  const anchor = at instanceof Element ? at : isAdvanced() ? els.modelChip : els.env.modelEl;
  try { await refreshModels(); } catch {}
  const st = S.status || {}; const cur = effectiveModel(); const lock = fixedModel(); const a = currentAgent(); const def = defaultModel(); const advanced = isAdvanced();
  const mine = !!cur && st.model === cur;
  const items = [h('div.menu-status', h('span.dot.' + (!mine ? 'none' : st.state === 'idle' && st.sleeping ? 'asleep' : st.state || 'none')),
    h('div.tx', h('div.h', cur ? shortModel(cur) : 'No model chosen'),
      h('div.s', !cur ? 'Pick a model for this conversation.' : `${mine ? describeState(st) : 'Checking…'}${mine && st.error ? ` · ${st.error}` : ''}`)),
    lock ? icon('lock', 's20') : null)];
  if (lock) items.push({ label: `Fixed by ${a.name}`, sub: 'This agent always uses this model. Change it in Agent Studio.', icon: 'lock', disabled: true });
  const models = S.models.filter((x) => !x.embedding); const many = models.length > MANY_MODELS;
  const names = new Map(); for (const m of models) { const n = m.label.split('/').pop(); names.set(n, (names.get(n) || 0) + 1); }
  const item = (m) => modelItem(m, { current: cur, byDefault: def, twin: names.get(m.label.split('/').pop()) > 1 });
  const recent = many && !lock ? recentModels(cur, def) : [];
  if (recent.length) items.push({ header: 'Recent' }, ...recent.map(item));
  const groups = new Map();
  for (const m of models) (groups.get(m.provider) || groups.set(m.provider, []).get(m.provider)).push(m);
  for (const p of lock ? [] : S.providers) {
    const list = groups.get(p.id) || [];
    if (!list.length && !p.available) continue;
    items.push({ header: p.label, trailing: advanced || !p.available ? h('span.chip.small.static' + (p.available ? '.ok' : ''), p.available ? 'available' : 'not running') : null });
    if (!list.length && (advanced || !models.length)) items.push({ label: 'No models yet', sub: p.managed ? 'Download one from the Models page.' : 'This server reports no models.', icon: 'info', disabled: true });
    for (const m of list) if (!recent.includes(m)) items.push(item(m));      // each model is listed once
  }
  items.push('divider');
  if (cur && !lock) {
    items.push(cur === S.settings.default_model ? { label: 'New chats start with this model', icon: 'check', disabled: true }
      : { label: 'Use for new chats', sub: `Make ${shortModel(cur)} the default model${def && def !== cur ? ` (now ${shortModel(def)})` : ''}`, icon: 'star',
        run: async () => { await patchSettings({ default_model: cur }, true); toast(`New chats will start with ${shortModel(cur)}.`); } });
  }
  if (lock) items.push({ label: 'Edit agent', sub: 'Change or release its model', icon: 'smart_toy', run: () => go(`/agents/${a.id}`) });
  if (advanced && cur && loadedState(cur)) items.push({ label: 'Unload this model', sub: 'Free its memory now; it loads again on your next message', icon: 'eject', run: () => unloadModel(cur) });
  items.push({ label: 'Model library', sub: advanced ? 'Download, configure and unload models' : 'Get and manage models', icon: 'cloud_download', run: () => go('/models') });
  menu(anchor, items, { search: !lock && many ? 'Filter models' : null, width: 420 });
}
/** codetab: talking to a custom agent happens in its entry on the Agents page; the Code page is the built-in agent. */
export function openAgentMenu() {
  const items = [{ header: 'Talk to' }];
  if (hostOk()) items.push({ label: 'Code', sub: 'The built-in coding agent, in a folder you choose', icon: 'code', on: isCode(), run: () => go('/code') });
  for (const a of S.agents) items.push({ label: a.name, sub: a.description || 'Studio agent', avatar: avatar(a, 'small'), on: C.chat.agent_id === a.id, run: () => go(`/agents/${encodeURIComponent(a.id)}/chat`) });
  items.push('divider', { label: 'Agents', sub: 'Create, edit and test agents', icon: 'smart_toy', run: () => go('/agents') });
  menu(isCode() ? els.title : els.agentChip, items, { width: 340 });
}
export function openReasonMenu() {
  const R = reasoning();
  if (R.kind === 'none' || R.kind === 'always') { toast(R.why); return; }
  if (R.kind === 'toggle') { setReasoning(R.on(C.chat.reasoning) ? 'off' : C.lastEffort); return; }     // a plain on / off switch
  menu(els.reason, [{ header: 'Reasoning effort' },
    ...R.options.map((o) => ({ label: o.label, sub: o.sub, disabled: o.disabled, on: !o.disabled && R.label(C.chat.reasoning) === o.label, run: () => setReasoning(o.value) }))]);
}
export function openContextMenu() {
  const { size, used } = contextInfo();
  menu(els.ctx, [{ header: size ? `${num(used)} of ${num(size)} tokens used` : 'Context' },
    { label: 'Compact conversation', sub: 'Replace earlier messages with a summary to free context', icon: 'compress', disabled: C.streaming || C.chat.messages.length < 3, run: () => compactChat() },
    { label: S.settings.auto_compact ? 'Auto-compact is on' : 'Auto-compact is off', sub: `Compacts automatically above ${Math.round((S.settings.compact_threshold || 0.85) * 100)}% context`, icon: 'auto_awesome',
      run: () => { patchSettings({ auto_compact: !S.settings.auto_compact }); toast(`Auto-compact ${!S.settings.auto_compact ? 'off' : 'on'}`); } },
    { label: 'Context window…', sub: `${size ? `${num(size)} tokens for this chat. ` : ''}Change it in the side panel, next to the system prompt`, icon: 'tune', run: () => openSide('context', { more: true }) }], { alignRight: true, width: 340 });
}
export function openExportMenu(e) {
  const anchor = e && e.currentTarget ? e.currentTarget : els.export;
  const advanced = isAdvanced();
  const ready = async () => {
    if (!C.chat.messages.length) { toast('Nothing to export yet.'); return false; }
    if (C.chat._temporary) { toast('A temporary chat is not stored, so it cannot be exported.'); return false; }
    await saveChat(C.chat); return true;
  };
  const run = async (fmt) => { if (await ready()) downloadUrl(`/api/sessions/${C.chat.id}/export?format=${fmt}`); };
  const share = async (full) => { if (await ready()) downloadUrl(`/api/chats/${C.chat.id}/share?reasoning=${full ? 1 : 0}&tools=${full ? 1 : 0}`); };
  menu(anchor, [{ header: 'Export this chat' }, { label: 'Markdown', sub: 'Readable transcript with reasoning and tool calls', icon: 'article', run: () => run('md') },
    advanced ? { label: 'JSON', sub: 'Full transcript with per-reply metrics', icon: 'code', run: () => run('json') } : null,
    { label: 'Share as HTML', sub: 'A standalone page with reasoning and tool calls', icon: 'share', run: () => share(true) },
    advanced ? { label: 'Share as HTML (replies only)', sub: 'Without reasoning and tool calls', icon: 'share', run: () => share(false) } : null,
    'divider', { label: 'Copy as Markdown', icon: 'content_copy', run: async () => {
      if (!C.chat.messages.length) return;
      await saveChat(C.chat);
      const r = await fetch(`/api/sessions/${C.chat.id}/export?format=md`);
      if (await copyText(await r.text())) toast('Transcript copied');
    } }].filter(Boolean), { alignRight: true });
}
