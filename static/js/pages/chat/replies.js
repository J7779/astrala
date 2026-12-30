// What can be done with a message that is already there: edit and resend, edit a reply, regenerate, continue.

import { h, strip, uid } from '../../core.js';
import { dialog } from '../../ui.js';
import { C } from './state.js';
import { saveChat } from './chats.js';
import { fork } from './branches.js';
import { renderChat } from './messages.js';
import { runTurn } from './turn.js';

export async function regenerate() {
  if (C.streaming || !C.chat) return;
  const msgs = C.chat.messages;
  let i = msgs.length - 1;
  while (i >= 0 && msgs[i].role !== 'user') i--;
  if (i < 0) return;
  fork(i + 1);           // the old reply stays as a branch
  C.chat.topic_state = null;
  await runTurn();
}
export function editMessage(index) {
  const m = C.chat.messages[index];
  if (!m || C.streaming) return;
  const ta = h('textarea.input', { rows: Math.min(12, (m.content || '').split('\n').length + 1) });
  ta.value = m.content || '';
  const d = dialog({ title: 'Edit and resend', iconName: 'edit',
    body: h('div.col', ta, h('div.body-s.muted', 'The original message and its replies stay available as a branch.')),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Resend', kind: 'filled', icon: 'send', run: async (x) => {
      x.close();
      const edited = { ...strip(m), id: uid(), content: ta.value.trim() };
      fork(index);
      C.chat.messages.push(edited);
      C.chat.topic_state = null;
      await runTurn();
    } }] });
  ta.addEventListener('keydown', (e) => { if (e.key === 'Enter' && (e.metaKey || e.ctrlKey)) { e.preventDefault(); d.footer.lastChild.click(); } });
}
export function editReply(m) {
  if (C.streaming) return;
  const ta = h('textarea.input.mono', { rows: Math.min(18, (m.content || '').split('\n').length + 2) });
  ta.value = m.content || '';
  dialog({ title: 'Edit reply', iconName: 'edit', size: 'large',
    body: h('div.col', ta, h('div.body-s.muted', 'The edited text is what the model sees from now on. The reply is marked as edited.')),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Save', kind: 'filled', icon: 'check', run: (x) => {
      x.close();
      if (ta.value === m.content) return;
      m.content = ta.value; m.edited = true;
      renderChat(); saveChat(C.chat);
    } }] });
}
export async function continueReply(m) {
  if (C.streaming || C.chat.messages[C.chat.messages.length - 1] !== m) return;
  await runTurn('/api/chat', { continue: true });
}
