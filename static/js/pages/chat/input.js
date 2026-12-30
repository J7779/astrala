// The message box: its text, size, send button and the queue of messages waiting for the current reply.

import { h, icon, put } from '../../core.js';
import { C, els } from './state.js';

export function autosize() {
  const t = els.input;
  t.style.height = 'auto';
  t.style.height = Math.min(t.scrollHeight, 240) + 'px';
  t.style.overflowY = t.scrollHeight > 240 ? 'auto' : 'hidden';
}
export function updateSend() {
  const hasText = !!els.input.value.trim() || C.attachments.length > 0 || C.files.length > 0 || els.audioIn.count() > 0;
  const stopMode = C.streaming && !hasText;
  els.send.classList.toggle('stop', stopMode);
  els.send.classList.toggle('queueing', C.streaming && hasText);
  els.send.firstChild.textContent = stopMode ? 'stop' : C.streaming ? 'playlist_add' : 'arrow_upward';
  els.send.title = stopMode ? 'Stop (Esc)' : C.streaming ? 'Queue this message' : 'Send (Enter)';
  els.send.disabled = !C.streaming && !hasText;
}
export function insertText(text) {
  const t = els.input; const s = t.selectionStart ?? t.value.length; const e = t.selectionEnd ?? s;
  const pre = t.value.slice(0, s); const sep = pre && !/\s$/.test(pre) ? ' ' : '';
  t.value = pre + sep + text + t.value.slice(e);
  const p = (pre + sep + text).length;
  t.focus(); t.setSelectionRange(p, p); autosize(); updateSend();
}
export function renderQueue() {
  els.queue.textContent = '';
  if (!C.queue.length) return;
  put(els.queue, h('span.label-s.muted', 'QUEUED'), C.queue.map((m, i) => h('span.chip.small.tonal', { title: m.content }, icon('schedule'), h('span.t', m.content.slice(0, 48) || (m.files ? m.files[0].name : 'Image')),
    h('button.icon-btn.small', { style: { width: '20px', height: '20px', marginRight: '-6px' }, title: 'Remove from queue', onclick: () => { C.queue.splice(i, 1); renderQueue(); } }, icon('close', 's16')))));
}
