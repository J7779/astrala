// The composer: sending, keyboard handling and the suggestions for / commands and @ files.

import { h, icon, put, api, uid, debounce } from '../../core.js';
import { toast } from '../../ui.js';
import { C, currentAgent, els, folderOk } from './state.js';
import { autosize, renderQueue, updateSend } from './input.js';
import { renderAttachments } from './attachments.js';
import { sendMessage } from './turn.js';
import { COMMANDS, loadWsCommands, runCommand, runWsCommand, wsCommands } from './commands.js';

export async function submit(text) {
  text = (text ?? els.input.value).trim();
  if (!text && !C.attachments.length && !C.files.length && !els.audioIn.count()) return;
  if (C.extracting) { toast('Wait until the attached files are read.'); return; }
  if (els.audioIn.busy()) { toast('Wait until the audio is recorded and ready.'); return; }   // audioin
  if (text.startsWith('/') && !C.attachments.length && !C.files.length && !els.audioIn.count()) {
    const [name, ...rest] = text.slice(1).split(/\s+/);
    if (COMMANDS.some((c) => c.name === name)) { els.input.value = ''; autosize(); els.suggest.hidden = true; updateSend(); return runCommand(name, rest.join(' ')); }
    if (wsCommands.some((c) => c.name === name)) { els.input.value = ''; autosize(); els.suggest.hidden = true; updateSend(); return runWsCommand(name, rest.join(' ')); }
  }
  const msg = { id: uid(), role: 'user', content: text };
  if (C.attachments.length) msg.images = C.attachments.splice(0);
  if (C.files.length) msg.files = C.files.splice(0).map((f) => ({ name: f.name, text: f.text, size: f.size, chars: f.chars, kind: f.kind }));
  if (els.audioIn.count()) msg.audio = els.audioIn.take();   // audioin: [{ id, name, seconds, transcript }]
  els.input.value = ''; autosize(); renderAttachments(); els.suggest.hidden = true;
  if (C.streaming) { C.queue.push(msg); renderQueue(); updateSend(); return; }
  await sendMessage(msg);
}
let sugItems = []; let sugSel = 0; let sugKind = null; let sugToken = null;
const fileSearch = debounce(async (q) => {
  try {
    const a = currentAgent();
    const dir = (a && a.cwd) || (C.chat && folderOk() && C.chat.cwd) || '';
    const r = await api(`/api/files?q=${encodeURIComponent(q)}${dir ? `&cwd=${encodeURIComponent(dir)}` : ''}`);
    if (sugKind !== 'file') return;
    sugItems = r.files.map((f) => ({ label: f.split('/').pop(), sub: f.includes('/') ? f.slice(0, f.lastIndexOf('/')) : '', value: f, icon: 'description' }));
    sugSel = 0; drawSuggest(r.files.length ? null : 'No matching files in the working directory');
  } catch {}
}, 120);
export function updateSuggest() {
  const t = els.input; const val = t.value; const pos = t.selectionStart;
  const before = val.slice(0, pos);
  const slash = /^\/([a-z0-9_-]*)$/.exec(val.slice(0, pos));
  if (slash && pos === val.length) {
    sugKind = 'cmd';
    const key = (C.chat && C.chat.id) || '';
    if (C.wsKey !== key) { C.wsKey = key; loadWsCommands().then(() => { if (sugKind === 'cmd') updateSuggest(); }); }
    sugItems = COMMANDS.filter((c) => c.name.startsWith(slash[1]) && (!c.when || c.when())).map((c) => ({ label: '/' + c.name + (c.arg ? ` ${c.arg}` : ''), sub: c.help, value: c, icon: c.icon }))
      .concat(wsCommands.filter((c) => c.name.startsWith(slash[1]) && !COMMANDS.some((b) => b.name === c.name)).map((c) => ({
        label: '/' + c.name + (c.argument_hint ? ` ${c.argument_hint}` : ''), sub: c.description || 'Custom command',
        value: { name: c.name, arg: c.argument_hint || (/\$/.test(c.body || '') ? 'arguments' : '') }, icon: 'terminal' })));
    sugSel = 0; drawSuggest(); return;
  }
  const at = /(^|\s)@([\w.\-/~]*)$/.exec(before);
  if (at) { sugKind = 'file'; sugToken = { start: pos - at[2].length - 1, end: pos }; fileSearch(at[2]); return; }
  sugKind = null; els.suggest.hidden = true;
}
function drawSuggest(emptyText) {
  const box = els.suggest;
  box.textContent = '';
  if (!sugItems.length && !emptyText) { box.hidden = true; return; }
  box.hidden = false;
  put(box, h('div.sug-head', sugKind === 'cmd' ? 'Commands' : 'Files in the working directory'));
  if (emptyText) put(box, h('div.sug-empty', emptyText));
  sugItems.slice(0, 9).forEach((it, i) => put(box, h('button.sug-item' + (i === sugSel ? '.sel' : ''), { onmousedown: (e) => { e.preventDefault(); pickSuggest(i); } },
    icon(it.icon, 's20'), h('span.sl', it.label), h('span.ss', it.sub || ''))));
}
function pickSuggest(i) {
  const it = sugItems[i];
  if (!it) return;
  const t = els.input;
  if (sugKind === 'cmd') {
    if (it.value.arg) { t.value = `/${it.value.name} `; els.suggest.hidden = true; t.focus(); return; }
    t.value = ''; els.suggest.hidden = true; autosize(); updateSend(); runCommand(it.value.name, '');
  } else if (sugKind === 'file' && sugToken) {
    t.value = t.value.slice(0, sugToken.start) + '@' + it.value + ' ' + t.value.slice(sugToken.end);
    const p = sugToken.start + it.value.length + 2;
    t.setSelectionRange(p, p); els.suggest.hidden = true; autosize(); updateSend();
  }
}
export function onKey(e) {
  if (!els.suggest.hidden && sugItems.length) {
    if (e.key === 'ArrowDown' || e.key === 'ArrowUp') { e.preventDefault(); sugSel = (sugSel + (e.key === 'ArrowDown' ? 1 : -1) + Math.min(sugItems.length, 9)) % Math.min(sugItems.length, 9); drawSuggest(); return; }
    if (e.key === 'Tab' || (e.key === 'Enter' && !e.shiftKey)) { e.preventDefault(); pickSuggest(sugSel); return; }
    if (e.key === 'Escape') { e.preventDefault(); e.stopPropagation(); els.suggest.hidden = true; return; }
  }
  if (e.key === 'Enter' && !e.shiftKey && !e.isComposing) { e.preventDefault(); submit(); }
  if (e.key === 'ArrowUp' && !els.input.value && C.chat.messages.length && !C.streaming) {
    const lastUser = [...C.chat.messages].reverse().find((m) => m.role === 'user');
    if (lastUser) { els.input.value = lastUser.content || ''; autosize(); updateSend(); e.preventDefault(); }
  }
}
