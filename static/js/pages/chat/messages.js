// The conversation on screen: drawing messages and patching them while a reply streams.

import { h, icon, put, api, copyText } from '../../core.js';
import { toast, toastError } from '../../ui.js';
import { AssistantView, userBubble, noticeEl, summaryEl } from '../chat-view.js';
import { C, els, hub, media } from './state.js';
import { saveChat } from './chats.js';
import { renderChips } from './status.js';
import { branchHere, branchKey, branchNav } from './branches.js';
import { emptyState } from './welcome.js';

const MAX_RENDERED = 80;
export const stick = (force) => { if (force || C.atBottom) els.scroll.scrollTop = els.scroll.scrollHeight; };
function viewCtx() {
  return {
    results: () => C.results,
    isLast: (m) => { const msgs = C.chat.messages; for (let i = msgs.length - 1; i >= 0; i--) if (msgs[i].role === 'assistant') return msgs[i] === m; return false; },
    regenerate: () => hub.regenerate(),
    busy: () => C.streaming,
    decide: async (callId, decision, m, rule) => {
      const owner = findOwner(callId) || m;
      if (owner && owner._perm) delete owner._perm[callId];
      touch(C.chat.messages.find((x) => x.role === 'assistant' && findCall(callId, [x])) || owner);
      try { await api('/api/permission', 'POST', rule !== undefined ? { id: callId, decision, rule } : { id: callId, decision }); } catch (e) { toastError(e); }
    },
    changed: () => { if (!C.streaming) saveChat(C.chat); },
    metaKey: (m) => `${media('tts')}|${!!m.stopped}|${m.stats ? m.stats.finish_reason : ''}|${!!m.edited}|${branchKey(m)}`,
    extraActions: (m) => {
      const busy = C.streaming; const out = [];
      if (!busy && viewCtx().isLast(m) && m.content && (m.stopped || (m.stats && m.stats.finish_reason === 'length')))
        out.push(h('button.btn.small.tonal.cx-continue', { title: 'Continue this reply where it stopped', onclick: () => hub.continueReply(m) }, icon('play_arrow'), 'Continue'));
      if (m.content && media('tts')) { const b = h('button.icon-btn.small.cx-speak', { title: 'Read aloud', onclick: () => C.mediaMod.speak(m.content, { button: b }) }, icon('play_arrow')); out.push(b); }
      if (!busy && m.content) out.push(h('button.icon-btn.small', { title: 'Edit this reply', onclick: () => hub.editReply(m) }, icon('edit')));
      if (!busy) out.push(h('button.icon-btn.small.adv-only', { title: 'Branch from here', onclick: () => branchHere(m) }, icon('account_tree')));
      return out;
    },
    after: (m) => branchNav(m),
  };
}
function rebuildResults() {
  C.results = new Map(C.chat.messages.filter((m) => m.role === 'tool').map((m) => [m.tool_call_id, m]));
}
export function elFor(m, index) {
  if (m.role === 'user') return userBubble(m, { onEdit: C.streaming ? null : () => hub.editMessage(index), onBranch: C.streaming ? null : () => branchHere(m),
    onCopy: async () => { if (await copyText(m.content || '')) toast('Copied'); }, extra: branchNav(m) });
  if (m.role === 'notice') return noticeEl(m);
  if (m.role === 'summary') return summaryEl(m);
  if (m.role === 'assistant') {
    let v = C.views.get(m);
    if (!v) { v = new AssistantView(m, viewCtx()); C.views.set(m, v); } else v.update();
    return v.root;
  }
  return null;
}
export function renderChat() {
  const box = els.messages;
  box.textContent = '';
  C.views = new Map();
  rebuildResults();
  const msgs = C.chat ? C.chat.messages : [];
  if (!msgs.length) { put(box, emptyState()); stick(true); return; }
  let start = 0;
  if (!C.showAll && msgs.length > MAX_RENDERED) {
    start = msgs.length - MAX_RENDERED;
    put(box, h('button.btn.tonal.show-earlier', { onclick: () => { C.showAll = true; renderChat(); } }, icon('expand_less'), `Show ${start} earlier messages`));
  }
  const lastSummary = msgs.map((m) => m.role).lastIndexOf('summary');
  for (let i = start; i < msgs.length; i++) {
    const node = elFor(msgs[i], i);
    if (node) { if (i < lastSummary) node.classList.add('compacted'); msgs[i]._el = node; put(box, node); }
  }
  if (!C.streaming && C.chat.mode === 'plan' && msgs.length && msgs[msgs.length - 1].role === 'assistant' && msgs[msgs.length - 1].content) {
    put(box, h('div.plan-next', icon('route', 's20'), h('span.grow', 'Plan mode: nothing was changed.'),
      h('button.btn.small.tonal', { onclick: async () => { C.chat.mode = 'ask'; renderChips(); hub.submit('Proceed with the plan.'); } }, icon('play_arrow'), 'Carry it out (Ask mode)')));
  }
  stick(true);
}
let raf = 0; const dirty = new Set();
export function touch(m) {
  if (!m) return;
  dirty.add(m);
  if (raf) return;
  raf = requestAnimationFrame(() => {
    raf = 0;
    for (const x of dirty) {
      const v = C.views.get(x);
      if (v) v.update();
      else if (x._root) {       // a root-level message not yet in the DOM
        const idx = C.chat.messages.indexOf(x);
        if (idx >= 0) { const node = elFor(x, idx); if (node && !node.isConnected) { els.messages.querySelector('.welcome')?.remove(); put(els.messages, node); x._el = node; } }
      }
    }
    dirty.clear();
    stick();
  });
}
export function findOwner(callId, list = C.chat.messages) {
  for (const m of list) {
    if (m.role !== 'assistant') continue;
    for (const c of m.tool_calls || []) {
      if (c.id === callId) return m;
      if (c.sub) { const o = findOwner(callId, c.sub); if (o) return o; }
    }
  }
  return null;
}
export function findCall(callId, list = C.chat.messages) {
  for (const m of list) for (const c of (m.role === 'assistant' && m.tool_calls) || []) {
    if (c.id === callId) return { call: c, owner: m };
    if (c.sub) { const r = findCall(callId, c.sub); if (r) return r; }
  }
  return null;
}
export function onMessagesClick(e) {
  const btn = e.target.closest('[data-copy]');
  if (btn) {
    const code = btn.closest('pre').querySelector('code').textContent;
    copyText(code).then((ok) => { if (ok) { btn.lastChild.textContent = 'Copied'; setTimeout(() => (btn.lastChild.textContent = 'Copy'), 1200); } });
    return;
  }
  const cite = e.target.closest('[data-cite]');
  if (cite) {
    const msg = cite.closest('.msg.assistant');
    const chip = msg && [...msg.querySelectorAll('.sources .chip')].find((c) => c.querySelector('b').textContent === cite.dataset.cite);
    if (chip) chip.click();
  }
}
