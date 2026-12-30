// The "Test your agent" panel docked beside the agent's settings: a conversation with the saved draft (or a version).
// Simple mode shows the conversation, with what the agent did in words under each reply. Advanced mode adds the
// activity map, the step trace, run options, token counts and "Save as test case".
// Approvals (with the exact arguments), refusals, guardrails and errors show in both modes.

import { h, icon, api, stream, put, num, loadCss } from '../../core.js';
import { toast, toastError, dialog, select, field, switchRow, emptyState } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import Activity, { stepList } from './activity.js';
import { onMode, advPart, refreshParts } from './mode-view.js';
import { API, pre, chip, modelOptions, targets } from './testing-common.js';
import { traceView } from './trace-view.js';

const PANES = {};           // agent id -> test-pane conversation (kept while the page is open)
const newPane = () => ({ msgs: [], traces: [], view: [], topic: null, target: 'draft', model: '', analytics: false, busy: false,
  show: 'conv', mapHost: null, map: null });

// mountTestPanel(el, { agent: () => A, isDirty, save }) → { element, refreshDirty(), focusInput() }
export function mountTestPanel(el, ctx) {
  loadCss('/static/css/studiotest.css'); loadCss('/static/css/activity.css');
  const A0 = ctx.agent();
  const st = PANES[A0.id] = PANES[A0.id] || newPane();
  if (!st.map) {
    st.mapHost = h('div.stp-maphost');
    st.map = Activity.create(st.mapHost, { listRenderer: (t) => traceView(t), onSelectTurn: (i) => st.selectTurn(i, 'map'),
      emptyText: 'Send a message in the conversation: each step (topic, knowledge, tools, files, guardrails, model calls) appears here as it happens.' });
  }
  let split = localStorage.getItem('astrala.ae.split') !== '0';

  // ---- conversation
  const log = h('div.st-log.stp-log', { 'aria-live': 'polite', 'aria-label': 'Test conversation' });
  const input = h('textarea.input.st-input', { rows: 2, placeholder: 'Message the agent…', 'aria-label': 'Test message' });
  const convBox = h('div.stp-conv', log, h('div.st-compose', input, h('button.btn.filled', { onclick: () => send(), 'aria-label': 'Send' }, icon('send'))),
    h('div.body-s.muted.stp-note', 'Text only here: attachments and audio work in “Open conversation”.'));
  const actBox = h('div.stp-act', st.mapHost);
  const bodyEl = h('div.stp-body', convBox, actBox);
  input.addEventListener('keydown', (e) => { if (e.key === 'Enter' && !e.shiftKey) { e.preventDefault(); send(); } });

  // ---- unsaved changes
  const banner = h('div.banner.warn.stp-dirty', { hidden: true, role: 'status' }, icon('info'), h('span.grow', 'Testing the saved draft — save to include your changes.'),
    h('button.btn.small.filled', { onclick: async () => { if (await ctx.save(true)) { toast('Saved: the next message uses your changes'); refreshDirty(); } } }, 'Save'));
  function refreshDirty() { banner.hidden = !(ctx.isDirty() && st.target === 'draft'); }

  // ---- what is shown: conversation, activity or both (Advanced); the conversation (Simple)
  const viewSeg = h('div.am-views.stp-seg.adv-only', { role: 'group', 'aria-label': 'Panel view' });
  const splitBtn = h('button.icon-btn.stp-split.adv-only', { title: 'Conversation and activity side by side', 'aria-label': 'Side by side', onclick: () => { split = !split; localStorage.setItem('astrala.ae.split', split ? '1' : '0'); layout(); } }, icon('view_sidebar'));
  function layout() {
    bodyEl.className = isAdvanced() ? `stp-body ${split ? 'split' : ''} v-${st.show}` : 'stp-body v-conv';
    splitBtn.setAttribute('aria-pressed', String(split));
    viewSeg.textContent = '';
    for (const v of [{ id: 'conv', label: 'Conversation', ic: 'forum' }, { id: 'act', label: 'Activity', ic: 'account_tree' }]) {
      put(viewSeg, h('button.am-seg' + (st.show === v.id ? '.on' : ''), { type: 'button', 'aria-pressed': String(st.show === v.id), onclick: () => { st.show = v.id; layout(); } }, icon(v.ic), v.label));
    }
  }
  const shown = (box) => getComputedStyle(box).display !== 'none';
  function selectTurn(i, from) {
    for (const it of st.view) if (it.node) it.node.classList.toggle('sel', it.kind === 'assistant' && it.turn === i);
    const item = st.view.find((x) => x.kind === 'assistant' && x.turn === i);
    if (from === 'map') {
      if (!split || !shown(actBox) || !shown(convBox)) { st.show = 'conv'; layout(); }
      if (item && item.node) item.node.scrollIntoView({ block: 'nearest' });
    } else {
      st.map.highlight(i);
      if (!shown(actBox)) { st.show = 'act'; layout(); }
    }
  }
  st.selectTurn = selectTurn;   // the map outlives this panel: its clicks go to the panel on screen

  const ui = { selectTurn, turn: (item) => st.map.turns[item.turn], focusInput: () => input.focus() };
  const starters = () => {
    const list = (ctx.agent().starters || []).filter((x) => x && x.trim()).slice(0, 4);
    return list.length ? h('div.stp-starters', list.map((s) => h('button.chip.small', { type: 'button', onclick: () => { input.value = s; send(); } }, s))) : null;
  };
  const empty = () => (isAdvanced()
    ? emptyState('forum', 'Test your agent', 'Messages run against the saved draft (or the version you pick under Run options). They are test sessions: not stored as chats and left out of the agent’s analytics.')
    : emptyState('forum', 'Try your agent', 'Ask it something people would ask. Test messages are not saved as chats.'));
  const redraw = () => {
    log.textContent = '';
    if (!st.view.length) put(log, h('div.stp-empty', empty(), starters()));
    for (const item of st.view) put(log, item.node || (item.node = renderItem(item, ui)));
    log.scrollTop = log.scrollHeight;
  };

  async function send() {
    const text = input.value.trim();
    if (!text || st.busy) return;
    const A = ctx.agent();
    st.busy = true; input.value = '';
    st.msgs.push({ role: 'user', content: text });
    st.view.push({ kind: 'user', text });
    const reply = { kind: 'assistant', text: '', trace: null, approvals: [], turn: st.map.begin(text) };
    st.view.push(reply); redraw();
    const live = () => { const old = reply.node; reply.node = renderItem(reply, ui); if (old && old.isConnected) old.replaceWith(reply.node); else redraw(); log.scrollTop = log.scrollHeight; };
    const onEvent = (ev) => {
      st.map.push(ev);
      if (ev.type === 'text' && !ev.parent) { reply.text += ev.text; live(); }
      else if (ev.type === 'permission') { reply.approvals.push(ev); live(); }
      else if (ev.type === 'topic_state' && !ev.parent) st.topic = ev.state;
      else if (ev.type === 'trace') { reply.trace = ev.trace; live(); }
      else if (ev.type === 'error') { reply.error = ev.message; live(); }
      else if (!isAdvanced()) { refreshSteps(reply, ui); log.scrollTop = log.scrollHeight; }
    };
    try {
      await stream(`${API}/agents/${A.id}/chat`, { messages: st.msgs, topic_state: st.topic, target: st.target, model: st.model || null, include_in_analytics: st.analytics }, onEvent);
      st.msgs.push({ role: 'assistant', content: reply.text });
      st.traces.push(reply.trace || {});
    } catch (e) { reply.error = e.message; st.map.push({ type: 'error', message: e.message }); st.map.done(); } finally { st.busy = false; reply.node = null; redraw(); input.focus(); }
  }
  const reset = () => { if (st.busy) return; Object.assign(st, { msgs: [], traces: [], view: [], topic: null }); st.map.reset(); redraw(); input.focus(); };

  const options = runOptions(A0, st, refreshDirty);
  const root = h('div.stp',
    h('div.stp-head', viewSeg, h('span.grow'), splitBtn,
      h('button.icon-btn', { title: 'New conversation', 'aria-label': 'New conversation', onclick: reset }, icon('restart_alt')),
      h('button.icon-btn.adv-only', { title: 'Save as test case', 'aria-label': 'Save as test case', onclick: () => saveCase(ctx.agent(), st) }, icon('playlist_add'))),
    banner, options, bodyEl);
  put(el, root);
  const show = () => { for (const item of st.view) item.node = null; refreshParts(root); layout(); redraw(); };
  onMode('test-panel', root, show);
  show(); refreshDirty();
  return { element: root, refreshDirty, focusInput: () => input.focus() };
}

/** Version, model and analytics of the next test message. In Simple mode it shows only while one of them is changed. */
function runOptions(A, st, onTarget) {
  const note = h('span.stp-optnote');
  const targetSel = select([{ value: 'draft', label: 'Draft (saved)' }], st.target, (v) => { st.target = v; onTarget(); changed(); });
  const modelSel = select(modelOptions('Agent’s model'), st.model, (v) => { st.model = v; changed(); });
  const label = (sel) => sel.selectedOptions[0]?.label || sel.value;
  function changed() {
    note.textContent = [st.target !== 'draft' ? label(targetSel) : '', st.model ? label(modelSel) : '', st.analytics ? 'counted in analytics' : ''].filter(Boolean).join(' · ');
  }
  targets(A).then((opts) => { targetSel.textContent = ''; for (const o of opts) put(targetSel, h('option', { value: o.value, selected: o.value === st.target }, o.label)); changed(); }).catch(() => {});
  changed();
  return advPart(h('details.stp-opts', h('summary', icon('tune'), 'Run options', note),
    h('div.st-tools', field('Run against', targetSel), field('Model', modelSel)),
    switchRow('Count in analytics', 'Off: this conversation is a test session, excluded from the agent’s analytics.', st.analytics, (v) => { st.analytics = v; changed(); })),
  () => st.target !== 'draft' || !!st.model || st.analytics);
}

async function saveCase(A, st) {
  if (!st.msgs.length) return toast('Have a conversation first.');
  let suitesList;
  try { suitesList = (await api(`${API}/agents/${A.id}/suites`)).suites; } catch (e) { return toastError(e); }
  const sel = select([{ value: '', label: 'New suite “From the test pane”' }, ...suitesList.map((s) => ({ value: s.id, label: s.name }))], '');
  return dialog({ title: 'Save as a test case', iconName: 'playlist_add', body: h('div.col', h('p.body-m', 'The user turns become a case; the topic and tools seen in the trace become expectations you can edit.'), field('Suite', sel)),
    actions: [{ label: 'Cancel' }, { label: 'Save case', kind: 'filled', run: async (d) => {
      try {
        let sid = sel.value;
        if (!sid) sid = (await api(`${API}/agents/${A.id}/suites`, 'POST', { name: 'From the test pane', cases: [] })).id;
        await api(`${API}/agents/${A.id}/cases/from-chat`, 'POST', { messages: st.msgs, traces: st.traces, suite_id: sid });
        d.close(); toast('Test case saved');
      } catch (e) { toastError(e); }
    } }] });
}

// ---- one message
function renderItem(item, ui) {
  if (item.kind === 'user') return h('div.st-msg.user', item.text);
  return h('div.st-msg.bot', { dataset: { turn: String(item.turn) } },
    isAdvanced() || item.text ? h('div.st-text', item.text || (item.trace ? '' : '…')) : null,
    item.error ? h('div.banner.warn', icon('error'), item.error) : null, approvalCards(item, ui),
    isAdvanced() ? traceChips(item, ui) : stepsEl(item, ui));
}

function approvalCards(item, ui) {
  const answer = async (p, decision) => {
    try {
      await api('/api/permission', 'POST', { id: p.id, decision });
      p.done = true;
      const n = renderItem(item, ui);
      item.node.replaceWith(n); item.node = n;
      const next = n.querySelector('.st-approve button'); if (next) next.focus(); else ui.focusInput();
    } catch (e) { toastError(e); }
  };
  return item.approvals.filter((p) => !p.done).map((p) => h('div.st-approve', icon('gpp_maybe'), h('span.grow', `Allow ${p.name}?`), pre(p.arguments || {}, 'small'),
    h('button.btn.small.tonal', { onclick: () => answer(p, 'allow') }, 'Allow'), h('button.btn.small.text', { onclick: () => answer(p, 'deny') }, 'Deny')));
}

function traceChips(item, ui) {
  const t = item.trace;
  const tools = t ? (t.tools || []).length : 0; const chunks = t ? ((t.knowledge || {}).chunks || []).length : 0;
  return h('div.st-chips', t ? chip(t.topic ? `topic: ${t.topic.name}` : 'no topic', t.topic ? 'ok' : 'muted') : null, tools ? chip(`${tools} tool call${tools > 1 ? 's' : ''}`) : null,
    chunks ? chip(`${chunks} excerpt${chunks > 1 ? 's' : ''}`) : null, t ? chip(`${num((t.tokens || {}).prompt)} in · ${num((t.tokens || {}).output)} out`, 'muted') : null,
    t ? chip(t.test_session ? 'test session' : 'counted in analytics', 'muted') : null,
    h('button.btn.small.text.stp-show', { type: 'button', onclick: () => ui.selectTurn(item.turn, 'msg') }, icon('account_tree'), 'Activity'));
}

/** Simple mode: what the agent did for this reply. The error is above the list already. */
function stepsEl(item, ui) {
  const turn = ui.turn(item);
  if (!turn) return null;
  const list = stepList(turn, { skip: 'error' });
  if (!list) return null;
  if (list.tagName !== 'OL' || !list.querySelector('[data-kind]')) return h('div.stp-did', list);
  return h('details.stp-did', { open: item.didOpen !== false, ontoggle: (e) => { item.didOpen = e.target.open; } }, h('summary', 'What it did'), list);
}
function refreshSteps(item, ui) {
  const old = item.node && item.node.querySelector('.stp-did'); const now = stepsEl(item, ui);
  if (old && now) old.replaceWith(now); else if (now && item.node) item.node.append(now);
}
