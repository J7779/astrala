// Branches: alternative continuations kept when a message is edited, a reply regenerated or a branch started.

import { h, icon, strip } from '../../core.js';
import { toast, dialog } from '../../ui.js';
import { C, els, ensureIds, hub } from './state.js';
import { saveChat } from './chats.js';
import { renderStatus } from './status.js';

const MAX_BRANCHES = 24;             // stored inactive branches per chat; the oldest are dropped beyond this
// chat.messages is always the active path. chat.tree = { forks: { [anchor]: [slot, …] } }, where `anchor` is the
// id of the message a fork follows ('^' = the start) and each slot is a stored alternative continuation
// `{at, m: [messages…]}` or null for the one that is active (the rest of chat.messages after the anchor; inside a
// stored continuation, null means the continuation stored with it). Forks inside inactive branches stay keyed by
// their own (unique) anchor ids. At most MAX_BRANCHES alternatives are stored: the oldest go first, then any
// forks whose anchor no longer exists anywhere are pruned.
const forks = () => ((C.chat.tree = C.chat.tree || {}).forks = C.chat.tree.forks || {});
const anchorAt = (i) => (i > 0 ? C.chat.messages[i - 1].id : '^');
/** Store messages[i..] as an inactive branch and cut the active path there (a new sibling follows). */
export function fork(i) {
  const msgs = C.chat.messages; ensureIds(msgs);
  if (i >= msgs.length) return;
  const A = anchorAt(i); const F = forks();
  const slots = F[A] || [null];
  let cur = slots.indexOf(null); if (cur < 0) { slots.push(null); cur = slots.length - 1; }
  slots[cur] = { at: Date.now(), m: strip(msgs.slice(i)) };
  slots.push(null);
  F[A] = slots;
  msgs.length = i;
  capBranches();
}
export function branchHere(m) {
  const i = C.chat.messages.indexOf(m);
  if (i < 0 || C.streaming) return;
  if (i === C.chat.messages.length - 1) { toast('This is already the latest message: just write the next one.'); els.input.focus(); return; }
  fork(i + 1);
  hub.renderChat(); saveChat(C.chat); els.input.focus();
  toast('New branch: write the next message. The previous continuation is kept as a branch.');
}
/** Make alternative `j` of the fork at `anchor` active. */
function switchBranch(anchor, j) {
  const F = forks(); const slots = F[anchor]; const msgs = C.chat.messages;
  const i = anchor === '^' ? 0 : msgs.findIndex((x) => x.id === anchor) + 1;
  if (!slots || (anchor !== '^' && i === 0) || !slots[j]) return false;
  let cur = slots.indexOf(null);
  const rest = msgs.slice(i);
  if (cur < 0) { slots.push(null); cur = slots.length - 1; }
  const next = slots[j].m;
  if (rest.length) slots[cur] = { at: Date.now(), m: strip(rest) };
  slots[j] = null;
  if (!rest.length) { slots.splice(cur, 1); }
  C.chat.messages = msgs.slice(0, i).concat(next);
  if (slots.length <= 1) delete F[anchor];
  return true;
}
function goBranch(chain) {
  if (C.streaming) return;
  for (const [a, j] of chain) switchBranch(a, j);
  C.chat.topic_state = null; C.showAll = false;
  hub.renderChat(); hub.renderInspector(); renderStatus(); saveChat(C.chat);
}
function capBranches() {
  const F = forks();
  const count = () => Object.values(F).reduce((n, s) => n + s.filter(Boolean).length, 0);
  while (count() > MAX_BRANCHES) {
    let best = null;
    for (const [a, s] of Object.entries(F)) s.forEach((x, k) => { if (x && (!best || x.at < best.x.at)) best = { a, k, x }; });
    F[best.a].splice(best.k, 1);
    if (F[best.a].length <= 1) delete F[best.a];
  }
  // prune forks whose anchor message no longer exists in the active path or any stored branch
  const ids = new Set(['^']);
  const walk = (list) => { for (const m of list) if (m.id) ids.add(m.id); };
  walk(C.chat.messages); for (const s of Object.values(F)) for (const x of s) if (x) walk(x.m);
  for (const a of Object.keys(F)) if (!ids.has(a)) delete F[a];
}
/** The fork whose alternatives start with message m (on the active path), if any. */
function forkOf(m) {
  if (!C.chat.tree || !C.chat.tree.forks) return null;
  const i = C.chat.messages.indexOf(m);
  if (i < 0) return null;
  const A = anchorAt(i); const slots = C.chat.tree.forks[A];
  return slots && slots.length > 1 ? { A, slots, cur: slots.indexOf(null) } : null;
}
export const branchKey = (m) => { const f = forkOf(m); return f ? `${f.cur}/${f.slots.length}` : ''; };
export function branchNav(m) {
  const f = forkOf(m);
  if (!f) return null;
  const go2 = (d) => { const j = f.cur + d; if (j >= 0 && j < f.slots.length) goBranch([[f.A, j]]); };
  return h('div.cx-branch-nav', { role: 'group', 'aria-label': 'Branches' },
    h('button.icon-btn.small', { title: 'Previous branch', disabled: f.cur <= 0 || C.streaming, onclick: () => go2(-1) }, icon('chevron_left')),
    h('span.cx-branch-pos', `${f.cur + 1}/${f.slots.length}`),
    h('button.icon-btn.small', { title: 'Next branch', disabled: f.cur >= f.slots.length - 1 || C.streaming, onclick: () => go2(1) }, icon('chevron_right')),
    h('button.icon-btn.small.adv-only', { title: 'All branches', onclick: openBranches }, icon('account_tree')));
}
const preview = (list) => {
  const m = list.find((x) => (x.role === 'user' || x.role === 'assistant') && x.content) || list[0];
  return m ? `${m.role === 'user' ? 'You' : 'Reply'}: ${(m.content || '').replace(/\s+/g, ' ').slice(0, 90) || '(no text)'}` : '(empty)';
};
export function openBranches() {
  const F = (C.chat.tree && C.chat.tree.forks) || {};
  const rows = [];
  // walk a path; at every fork list its alternatives (indented), descending into stored ones
  const walk = (msgs, chain, depth, isRoot, active) => {
    for (let i = 0; i < msgs.length; i++) {
      const A = i > 0 ? msgs[i - 1].id : isRoot ? '^' : null;
      const slots = A && F[A];
      if (!slots || slots.length < 2) continue;
      slots.forEach((x, j) => {
        const list = x ? x.m : msgs.slice(i);
        const on = active && !x;
        rows.push(h('button.cx-branch-row' + (on ? '.on' : ''), { style: { marginLeft: `${depth * 16}px` }, disabled: on || C.streaming,
          onclick: () => { d.close(); goBranch(chain.concat([[A, j]])); } },
          icon(on ? 'check' : 'account_tree', 's18'), h('span.cx-branch-label', `${j + 1}/${slots.length}`), h('span.cx-branch-text', preview(list))));
        if (x) walk(x.m, chain.concat([[A, j]]), depth + 1, false, false);
      });
    }
  };
  walk(C.chat.messages, [], 0, true, true);
  const d = dialog({ title: 'Branches', iconName: 'account_tree',
    body: rows.length ? h('div.cx-branches', rows) : h('div.body-m.muted', 'This conversation has no branches yet. Edit a message, regenerate a reply or use “Branch from here”.'),
    actions: [{ label: 'Close' }] });
}
