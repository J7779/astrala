// Agent Studio → Test: the docked "Test your agent" panel (mountTestPanel: conversation + activity map, step trace per reply), test suites (run, history, diffs, import/export),
// guardrails, environments (promote / roll back / variables) with solution export and import, and insights
// (thumbs up/down and unanswered questions). Also exports openTemplateGallery() ("New agent from a template").

import { h, icon, api, stream, S, put, ago, num, downloadUrl, loadCss } from '../../core.js';
import { toast, toastError, dialog, confirmDialog, tabs, select, field, switchRow, emptyState, segmented } from '../../ui.js';
import Activity from './activity.js';

const API = '/api/studiotest';
const PANES = {};           // agent id -> test-pane conversation (kept while the page is open)
let sub = 'suites';
let meta = null;

const lines = (s) => String(s || '').split('\n').map((x) => x.trim()).filter(Boolean);
const pre = (text, cls = '') => h('pre.st-pre' + (cls ? '.' + cls : ''), typeof text === 'string' ? text : JSON.stringify(text, null, 2));
const chip = (text, cls = '') => h('span.st-chip' + (cls ? '.' + cls : ''), text);
const fmtS = (s) => (s == null ? '–' : `${Number(s).toFixed(s < 10 ? 2 : 1)} s`);
const card = (title, ic, ...kids) => h('section.st-card', h('h3', icon(ic), title), ...kids);

function modelOptions(first) {
  return [{ value: '', label: first }, ...(S.models || []).filter((m) => !m.embedding).map((m) => ({ value: m.id, label: `${m.provider_label || ''} · ${m.label || m.id}` }))];
}
async function targets(A) {
  const env = await api(`${API}/agents/${A.id}/environments`).catch(() => ({ versions: [], environments: [] }));
  return [{ value: 'draft', label: 'Draft (saved)' },
    ...env.environments.filter((e) => e.version != null).map((e) => ({ value: `env:${e.env}`, label: `${e.env} · version ${e.version}` })),
    ...env.versions.map((v) => ({ value: `version:${v.version}`, label: `Version ${v.version}${v.note ? ` · ${v.note}` : ''}` }))];
}

export const tab = {
  id: 'testing', label: 'Test', icon: 'science',
  async render(el, A, ctx) {
    loadCss('/static/css/studiotest.css');
    meta = meta || await api(`${API}/status`).catch(() => ({ expect_kinds: [], pii_types: [] }));
    const body = h('div.st-body');
    const bar = tabs([{ id: 'suites', label: 'Suites', icon: 'checklist' },
      { id: 'guard', label: 'Guardrails', icon: 'shield' }, { id: 'env', label: 'Environments', icon: 'deployed_code' },
      { id: 'insights', label: 'Insights', icon: 'insights' }], sub, (id) => { sub = id; draw(); });
    const draw = () => {
      body.textContent = '';
      const fn = { suites, guard, env: environments, insights }[sub] || suites;
      Promise.resolve(fn(body, A, ctx)).catch((e) => { put(body, h('div.banner.warn', icon('error'), e.message || String(e))); });
    };
    put(el, h('div.st', h('div.st-head', h('p.body-m.muted.grow', 'Keep tests that catch regressions before you publish. Chat with the agent and see its activity map in the “Test your agent” panel.'),
      ctx.openPanel ? h('button.btn.small.tonal', { onclick: () => ctx.openPanel() }, icon('forum'), 'Test your agent') : null,
      h('button.btn.small.text', { onclick: openTemplateGallery }, icon('auto_awesome'), 'New agent from a template')), bar, body));
    draw();
  },
};

// ====================================================================== "Test your agent" panel (docked in the agent entry)
// mountTestPanel(el, { agent: () => A, isDirty, save }) → { element, refreshDirty(), focusInput() }
export function mountTestPanel(el, ctx) {
  loadCss('/static/css/studiotest.css'); loadCss('/static/css/activity.css');
  const A0 = ctx.agent();
  const st = PANES[A0.id] = PANES[A0.id] || { msgs: [], traces: [], view: [], topic: null, target: 'draft', model: '', analytics: false, busy: false,
    show: 'conv', mapHost: null, map: null };
  if (!st.map) {
    st.mapHost = h('div.stp-maphost');
    st.map = Activity.create(st.mapHost, { listRenderer: (t) => traceView(t), onSelectTurn: (i) => selectTurn(i, 'map'),
      emptyText: 'Send a message in the conversation: each step (topic, knowledge, tools, files, guardrails, model calls) appears here as it happens.' });
  }
  let split = localStorage.getItem('astrala.ae.split') !== '0';
  const log = h('div.st-log.stp-log', { 'aria-live': 'polite', 'aria-label': 'Test conversation' });
  const input = h('textarea.st-input', { rows: 2, placeholder: 'Message the agent…', 'aria-label': 'Test message' });
  const targetSel = select([{ value: 'draft', label: 'Draft (saved)' }], st.target, (v) => { st.target = v; refreshDirty(); });
  targets(A0).then((opts) => { targetSel.textContent = ''; for (const o of opts) put(targetSel, h('option', { value: o.value, selected: o.value === st.target }, o.label)); }).catch(() => {});
  const banner = h('div.banner.warn.stp-dirty', { hidden: true, role: 'status' }, icon('info'), h('span.grow', 'Testing the saved draft — save to include your changes.'),
    h('button.btn.small.filled', { onclick: async () => { if (await ctx.save(true)) { toast('Saved: the next message uses your changes'); refreshDirty(); } } }, 'Save'));
  function refreshDirty() { banner.hidden = !(ctx.isDirty() && st.target === 'draft'); }
  const convBox = h('div.stp-conv');
  const actBox = h('div.stp-act', st.mapHost);
  const bodyEl = h('div.stp-body');
  const viewSeg = h('div.am-views.stp-seg', { role: 'group', 'aria-label': 'Panel view' });
  const splitBtn = h('button.icon-btn.stp-split', { title: 'Conversation and activity side by side', 'aria-label': 'Side by side', onclick: () => { split = !split; localStorage.setItem('astrala.ae.split', split ? '1' : '0'); layout(); } }, icon('view_sidebar'));
  function layout() {
    bodyEl.className = `stp-body ${split ? 'split' : ''} v-${st.show}`;
    splitBtn.setAttribute('aria-pressed', String(split));
    viewSeg.textContent = '';
    for (const v of [{ id: 'conv', label: 'Conversation', ic: 'forum' }, { id: 'act', label: 'Activity', ic: 'account_tree' }]) {
      put(viewSeg, h('button.am-seg' + (st.show === v.id ? '.on' : ''), { type: 'button', 'aria-pressed': String(st.show === v.id), onclick: () => { st.show = v.id; layout(); } }, icon(v.ic), v.label));
    }
  }
  function selectTurn(i, from) {
    for (const it of st.view) if (it.node) it.node.classList.toggle('sel', it.kind === 'assistant' && it.turn === i);
    const item = st.view.find((x) => x.kind === 'assistant' && x.turn === i);
    if (from === 'map') { if (!split || getComputedStyle(actBox).display === 'none' || getComputedStyle(convBox).display === 'none') { st.show = 'conv'; layout(); } if (item && item.node) item.node.scrollIntoView({ block: 'nearest' }); }
    else { st.map.highlight(i); if (getComputedStyle(actBox).display === 'none') { st.show = 'act'; layout(); } }
  }
  const starters = () => {
    const list = (ctx.agent().starters || []).filter((x) => x && x.trim()).slice(0, 4);
    return list.length ? h('div.stp-starters', list.map((s) => h('button.chip.small', { type: 'button', onclick: () => { input.value = s; send(); } }, s))) : null;
  };
  const redraw = () => {
    log.textContent = '';
    if (!st.view.length) put(log, h('div.stp-empty', emptyState('forum', 'Test your agent', 'Messages run against the saved draft (or the version you pick under Run options). They are test sessions: not stored as chats and left out of the agent’s analytics.'), starters()));
    for (const item of st.view) put(log, item.node || (item.node = renderItem(item, selectTurn)));
    log.scrollTop = log.scrollHeight;
  };
  const send = async () => {
    const text = input.value.trim();
    if (!text || st.busy) return;
    const A = ctx.agent();
    st.busy = true; input.value = '';
    st.msgs.push({ role: 'user', content: text });
    st.view.push({ kind: 'user', text });
    const turn = st.map.begin(text);
    const reply = { kind: 'assistant', text: '', trace: null, approvals: [], turn };
    st.view.push(reply); redraw();
    const live = () => { const old = reply.node; reply.node = renderItem(reply, selectTurn); if (old && old.isConnected) old.replaceWith(reply.node); else redraw(); log.scrollTop = log.scrollHeight; };
    try {
      await stream(`${API}/agents/${A.id}/chat`, { messages: st.msgs, topic_state: st.topic, target: st.target, model: st.model || null, include_in_analytics: st.analytics }, (ev) => {
        st.map.push(ev);
        if (ev.type === 'text' && !ev.parent) { reply.text += ev.text; live(); } else if (ev.type === 'permission') { reply.approvals.push(ev); live(); } else if (ev.type === 'topic_state' && !ev.parent) st.topic = ev.state; else if (ev.type === 'trace') { reply.trace = ev.trace; live(); } else if (ev.type === 'error') { reply.error = ev.message; live(); }
      });
      st.msgs.push({ role: 'assistant', content: reply.text });
      st.traces.push(reply.trace || {});
    } catch (e) { reply.error = e.message; st.map.push({ type: 'error', message: e.message }); st.map.done(); } finally { st.busy = false; reply.node = null; redraw(); input.focus(); }
  };
  input.addEventListener('keydown', (e) => { if (e.key === 'Enter' && !e.shiftKey) { e.preventDefault(); send(); } });
  const saveCase = async () => {
    const A = ctx.agent();
    if (!st.msgs.length) return toast('Have a conversation first.');
    const suitesList = (await api(`${API}/agents/${A.id}/suites`)).suites;
    const sel = select([{ value: '', label: 'New suite “From the test pane”' }, ...suitesList.map((s) => ({ value: s.id, label: s.name }))], '');
    dialog({ title: 'Save as a test case', iconName: 'add_task', body: h('div.col', h('p.body-m', 'The user turns become a case; the topic and tools seen in the trace become expectations you can edit.'), field('Suite', sel)),
      actions: [{ label: 'Cancel' }, { label: 'Save case', kind: 'filled', run: async (d) => {
        try {
          let sid = sel.value;
          if (!sid) sid = (await api(`${API}/agents/${A.id}/suites`, 'POST', { name: 'From the test pane', cases: [] })).id;
          await api(`${API}/agents/${A.id}/cases/from-chat`, 'POST', { messages: st.msgs, traces: st.traces, suite_id: sid });
          d.close(); toast('Test case saved');
        } catch (e) { toastError(e); }
      } }] });
  };
  const reset = () => { if (st.busy) return; Object.assign(st, { msgs: [], traces: [], view: [], topic: null }); st.map.reset(); redraw(); input.focus(); };
  put(convBox, log, h('div.st-compose', input, h('button.btn.filled', { onclick: send, 'aria-label': 'Send' }, icon('send'))),
    h('div.body-s.muted.stp-note', 'Text only here: attachments and audio work in “Open conversation”.'));
  put(bodyEl, convBox, actBox);
  const root = h('div.stp',
    h('div.stp-head', viewSeg, h('span.grow'), splitBtn,
      h('button.icon-btn', { title: 'New conversation', 'aria-label': 'New conversation', onclick: reset }, icon('restart_alt')),
      h('button.icon-btn', { title: 'Save as test case', 'aria-label': 'Save as test case', onclick: saveCase }, icon('playlist_add'))),
    banner,
    h('details.stp-opts', h('summary', icon('tune'), 'Run options'),
      h('div.st-tools', field('Run against', targetSel), field('Model', select(modelOptions('Agent’s model'), st.model, (v) => { st.model = v; }))),
      switchRow('Count in analytics', 'Off: this conversation is a test session, excluded from the agent’s analytics.', st.analytics, (v) => { st.analytics = v; })),
    bodyEl);
  put(el, root);
  layout(); redraw(); refreshDirty();
  return { element: root, refreshDirty, focusInput: () => input.focus() };
}

function renderItem(item, selectTurn) {
  if (item.kind === 'user') return h('div.st-msg.user', item.text);
  const t = item.trace;
  const approvals = item.approvals.filter((p) => !p.done).map((p) => h('div.st-approve', icon('gpp_maybe'), h('span.grow', `Allow ${p.name}?`), pre(p.arguments || {}, 'small'),
    h('button.btn.small.tonal', { onclick: () => answer(p, 'allow') }, 'Allow'), h('button.btn.small.text', { onclick: () => answer(p, 'deny') }, 'Deny')));
  async function answer(p, decision) { try { await api('/api/permission', 'POST', { id: p.id, decision }); p.done = true; const n = renderItem(item, selectTurn); item.node.replaceWith(n); item.node = n; } catch (e) { toastError(e); } }
  const tools = t ? (t.tools || []).length : 0; const chunks = t ? ((t.knowledge || {}).chunks || []).length : 0;
  return h('div.st-msg.bot', { dataset: { turn: String(item.turn) } }, h('div.st-text', item.text || (t ? '' : '…')), item.error ? h('div.banner.warn', icon('error'), item.error) : null, approvals,
    h('div.st-chips', t ? chip(t.topic ? `topic: ${t.topic.name}` : 'no topic', t.topic ? 'ok' : 'muted') : null, tools ? chip(`${tools} tool call${tools > 1 ? 's' : ''}`) : null,
      chunks ? chip(`${chunks} excerpt${chunks > 1 ? 's' : ''}`) : null, t ? chip(`${num((t.tokens || {}).prompt)} in · ${num((t.tokens || {}).output)} out`, 'muted') : null,
      t ? chip(t.test_session ? 'test session' : 'counted in analytics', 'muted') : null,
      h('button.btn.small.text.stp-show', { type: 'button', onclick: () => selectTurn(item.turn, 'msg') }, icon('account_tree'), 'Activity')));
}

function traceView(t) {
  const sec = (title, ic, content, open = false) => h('details.st-sec', { open }, h('summary', icon(ic), title), content);
  const tools = t.tools || [];
  const g = t.guardrails || [];
  const chunks = (t.knowledge || {}).chunks || [];
  return h('div.st-trace',
    h('div.st-chips', chip(t.model || 'model ?'), chip(`${num((t.tokens || {}).prompt)} in · ${num((t.tokens || {}).output)} out`), chip(fmtS((t.timing || {}).total)),
      t.topic ? chip(`topic: ${t.topic.name}`, 'ok') : null, tools.length ? chip(`${tools.length} tool call${tools.length > 1 ? 's' : ''}`) : null,
      chunks.length ? chip(`${chunks.length} excerpts`) : null, g.length ? chip(`${g.length} guardrail event${g.length > 1 ? 's' : ''}`, 'warn') : null,
      chip(t.test_session ? 'test session' : 'counted in analytics', 'muted'), t.target ? chip(t.target, 'muted') : null),
    sec('Topic and flow', 'account_tree', h('div', t.topic ? h('p', h('b', t.topic.name), ` (${t.topic.kind}) — ${t.topic.why}`) : h('p.muted', 'No topic fired; the model answered with the agent instructions.'),
      (t.flows || []).length ? pre(t.flows) : h('p.muted', 'No flow events (shown here when a flows package emits them).'),
      t.variables ? field('Variables', pre(t.variables)) : null)),
    sec(`Tools (${tools.length})`, 'build', tools.length ? h('div.st-list', tools.map((c) => h('div.st-tool', h('div.st-row', h('b', c.name), chip(c.approval, c.approval === 'denied' || c.approval === 'refused' ? 'bad' : ''), c.is_error ? chip('error', 'bad') : null, h('span.grow'), h('span.muted', fmtS(c.duration))),
      field('Arguments', pre(c.arguments || {})), field('Result', pre(c.result || ''))))) : h('p.muted', 'No tool calls.'), tools.length > 0),
    sec(`Knowledge (${chunks.length})`, 'menu_book', chunks.length ? h('div.st-list', (t.knowledge.queries || []).map((q) => h('p', 'Query: ', h('i', q))),
      chunks.map((c) => h('div.st-chunk', h('div.st-row', h('b', `[${c.n}] ${c.title || ''}`), c.locator ? h('span.muted', c.locator) : null, h('span.grow'), chip(`score ${c.score != null ? Number(c.score).toFixed(3) : '–'}`)), h('div.body-s', c.snippet || '')))) : h('p.muted', 'No knowledge was retrieved.')),
    g.length ? sec(`Guardrails (${g.length})`, 'shield', h('div.st-list', g.map((e) => h('div.st-row', chip(e.action, e.action === 'block' ? 'bad' : 'warn'), h('b', e.kind), h('span.muted', `${e.stage || ''} · ${e.rule || ''}`), h('span.body-s', e.detail || '')))), true) : null,
    sec('System prompt', 'description', t.system_prompt ? pre(t.system_prompt) : h('p.muted', 'Not captured (the reply did not reach the model).')),
    sec('Timing', 'timer', h('div', h('p', `Total ${fmtS((t.timing || {}).total)} · first text after ${fmtS((t.timing || {}).first_text)}`),
      (t.timing || {}).steps?.length ? pre(t.timing.steps) : null, (t.notices || []).length ? field('Notices', pre(t.notices.join('\n'))) : null)));
}

// ====================================================================== suites
async function suites(root, A) {
  const list = (await api(`${API}/agents/${A.id}/suites`)).suites;
  const importSuite = () => pickJson(async (data) => { await api(`${API}/agents/${A.id}/suites/import`, 'POST', data); toast('Suite imported'); root.textContent = ''; suites(root, A); });
  const create = async () => { const s = await api(`${API}/agents/${A.id}/suites`, 'POST', { name: 'New suite', cases: [] }); openSuite(root, A, s.id); };
  put(root, h('div.st-row', h('span.grow.body-m.muted', 'Each case is a scripted conversation with expectations per turn.'),
    h('button.btn.small.text', { onclick: importSuite }, icon('file_upload'), 'Import'), h('button.btn.small.filled', { onclick: create }, icon('add'), 'New suite')));
  if (!list.length) return put(root, emptyState('checklist', 'No test suites yet', 'Create one, or save a conversation from the test pane as a case.'));
  put(root, h('div.st-list', list.map((s) => h('button.st-suite', { onclick: () => openSuite(root, A, s.id) }, icon('checklist'), h('span.grow', h('b', s.name), h('span.muted', ` · ${s.cases} case${s.cases === 1 ? '' : 's'}`)),
    s.last_run ? chip(`${s.last_run.passed}/${s.last_run.total} passed · ${ago(s.last_run.started)}`, s.last_run.failed ? 'bad' : 'ok') : chip('not run', 'muted')))));
}

function expectRow(ex, onRemove) {
  const kinds = (meta.expect_kinds || []).map((k) => ({ value: k.kind, label: k.label }));
  const val = h(ex.kind === 'json_schema' ? 'textarea' : 'input', { rows: 3, value: ex.kind === 'json_schema' ? JSON.stringify(ex.schema || { type: 'object' }, null, 1) : (ex.value || ''), placeholder: 'value', 'aria-label': 'Expected value' });
  const args = h('input', { value: ex.arguments ? JSON.stringify(ex.arguments) : '', placeholder: 'arguments (JSON, optional)', 'aria-label': 'Tool arguments', hidden: ex.kind !== 'tool' });
  const kind = select(kinds, ex.kind, (v) => { ex.kind = v; args.hidden = v !== 'tool'; });
  const row = h('div.st-expect', kind, val, args, ex.kind === 'judge' ? chip('model-judged', 'warn') : null, h('button.icon-btn', { title: 'Remove expectation', onclick: onRemove }, icon('close')));
  row.read = () => {
    const out = { kind: kind.value };
    if (kind.value === 'json_schema') out.schema = val.value; else out.value = val.value;
    if (kind.value === 'tool' && args.value.trim()) out.arguments = args.value;
    return out;
  };
  return row;
}

async function openSuite(root, A, sid) {
  const suite = await api(`${API}/suites/${sid}`);
  root.textContent = '';
  const name = h('input', { value: suite.name, 'aria-label': 'Suite name' });
  const casesBox = h('div.st-list');
  const readers = [];
  const drawCases = () => {
    casesBox.textContent = ''; readers.length = 0;
    suite.cases.forEach((c, ci) => {
      const cname = h('input', { value: c.name, 'aria-label': 'Case name' });
      const turnsBox = h('div.st-list');
      const turnReaders = [];
      c.turns.forEach((t, ti) => {
        const user = h('textarea', { rows: 2, value: t.user, 'aria-label': `Turn ${ti + 1} user message` });
        const exBox = h('div.st-list');
        const rows = [];
        const addEx = (ex) => { const r = expectRow(ex, () => { rows.splice(rows.indexOf(r), 1); r.remove(); }); rows.push(r); put(exBox, r); };
        t.expect.forEach(addEx);
        turnReaders.push(() => ({ user: user.value, expect: rows.map((r) => r.read()) }));
        put(turnsBox, h('div.st-turn', h('div.st-row', h('b', `Turn ${ti + 1}`), h('span.grow'), h('button.btn.small.text', { onclick: () => addEx({ kind: 'contains', value: '' }) }, icon('add'), 'Expectation')), user, exBox));
      });
      readers.push(() => ({ id: c.id, name: cname.value, turns: turnReaders.map((r) => r()) }));
      put(casesBox, h('details.st-case', { open: ci === suite.cases.length - 1 && !c.turns[0].user }, h('summary', h('b', c.name), h('span.muted', ` · ${c.turns.length} turn${c.turns.length > 1 ? 's' : ''}`)),
        field('Name', cname), turnsBox,
        h('div.st-row', h('button.btn.small.text', { onclick: () => { suite.cases[ci] = readers[ci](); suite.cases[ci].turns.push({ user: '', expect: [] }); drawCases(); } }, icon('chat_bubble'), 'Add turn'),
          h('span.grow'), h('button.btn.small.text', { onclick: () => runSuite([c.id]) }, icon('play_arrow'), 'Run this case'),
          h('button.btn.small.text.danger', { onclick: () => { suite.cases.splice(ci, 1); drawCases(); } }, icon('delete'), 'Remove'))));
    });
  };
  const collect = () => ({ name: name.value, description: suite.description || '', cases: readers.map((r) => r()) });
  const save = async (quiet) => { const s = await api(`${API}/suites/${sid}`, 'PUT', collect()); suite.cases = s.cases; if (!quiet) toast('Suite saved'); drawCases(); };
  const targetSel = select([{ value: 'draft', label: 'Draft (saved)' }], 'draft');
  targets(A).then((opts) => { targetSel.textContent = ''; for (const o of opts) put(targetSel, h('option', { value: o.value }, o.label)); }).catch(() => {});
  const modelSel = select(modelOptions('Agent’s model'), '');
  const results = h('div.st-results');
  const history = h('div.st-list');
  const runSuite = async (ids) => {
    try {
      await save(true);
      const r = await api(`${API}/suites/${sid}/run`, 'POST', { target: targetSel.value, model: modelSel.value || null, case_ids: ids || null });
      pollRun(r.run_id, results, () => loadHistory());
    } catch (e) { toastError(e); }
  };
  const loadHistory = async () => {
    const runs = (await api(`${API}/suites/${sid}/runs`)).runs;
    history.textContent = '';
    put(history, runs.length ? runs.map((r) => h('button.st-suite', { onclick: () => pollRun(r.id, results) }, chip(r.status, r.status === 'done' ? (r.failed ? 'bad' : 'ok') : 'muted'),
      h('span.grow', `${r.passed}/${r.total} passed · ${r.target || ''} · ${r.model || ''}`), h('span.muted', ago(r.started)))) : h('p.muted', 'No runs yet.'));
    if (runs[0] && !results.childElementCount) pollRun(runs[0].id, results);
  };
  put(root, h('div.st-suite-edit',
    h('div.st-row', h('button.btn.small.text', { onclick: () => { root.textContent = ''; suites(root, A); } }, icon('arrow_back'), 'Suites'), h('span.grow'),
      h('button.btn.small.text', { onclick: () => downloadUrl(`${API}/suites/${sid}/export`) }, icon('file_download'), 'Export'),
      h('button.btn.small.text.danger', { onclick: async () => { if (await confirmDialog({ title: 'Delete this suite?', danger: true, confirm: 'Delete', message: 'Its cases and run history are removed.' })) { await api(`${API}/suites/${sid}`, 'DELETE'); root.textContent = ''; suites(root, A); } } }, icon('delete'), 'Delete')),
    field('Suite name', name), casesBox,
    h('div.st-row', h('button.btn.small.tonal', { onclick: () => { Object.assign(suite, collect()); suite.cases.push({ id: '', name: 'New case', turns: [{ user: '', expect: [] }] }); drawCases(); } }, icon('add'), 'Add case'),
      h('span.grow'), h('button.btn.small.tonal', { onclick: () => save().catch(toastError) }, icon('save'), 'Save')),
    card('Run', 'play_circle', h('div.st-tools', field('Against', targetSel), field('Model', modelSel)),
      h('p.body-s.muted', 'Tool calls that need approval are refused in unattended runs. Model-judged expectations ask the chosen model whether the reply meets the criterion; treat them as a second opinion.'),
      h('div.st-row', h('span.grow'), h('button.btn.filled', { onclick: () => runSuite(null) }, icon('play_arrow'), 'Run all')), results),
    card('History', 'history', history)));
  drawCases();
  loadHistory();
}

async function pollRun(rid, box, done) {
  const r = await api(`${API}/runs/${rid}`);
  box.textContent = '';
  const diff = r.diff || {};
  put(box, h('div.st-row', chip(r.status, r.status === 'done' ? (r.failed ? 'bad' : 'ok') : 'muted'), h('b', `${r.passed}/${r.total} passed`), h('span.muted', `${r.target || ''} · ${r.model || ''}`),
    r.error ? h('span.body-s', r.error) : null, h('span.grow'), r.status === 'running' ? h('button.btn.small.text', { onclick: () => api(`${API}/runs/${rid}/cancel`, 'POST', {}) }, 'Cancel') : null));
  put(box, h('div.st-table', { role: 'table', 'aria-label': 'Results' }, r.results.map((c) => {
    const d = diff[c.case_id] || {};
    return h('details.st-result', h('summary', icon(c.ok ? 'check_circle' : 'cancel', c.ok ? 'ok' : 'bad'), h('span.grow', c.name), d.status ? chip(d.status, d.status === 'regressed' ? 'bad' : d.status === 'fixed' ? 'ok' : 'muted') : null, d.reply_changed ? chip('reply changed', 'muted') : null),
      c.error ? h('div.banner.warn', c.error) : null,
      (c.turns || []).map((t, i) => h('div.st-turn', h('div', h('b', `Turn ${i + 1}: `), t.user), h('div.st-text', t.reply || '(no reply)'),
        h('div.st-list', t.checks.map((k) => h('div.st-row', icon(k.ok ? 'check' : 'close', k.ok ? 'ok' : 'bad'), h('span', k.label), k.model_judged ? chip('model-judged', 'warn') : null, h('span.muted.body-s', k.detail)))),
        d.previous_reply && d.previous_reply[i] !== t.reply ? h('details', h('summary', 'Previous reply'), h('div.st-text.muted', d.previous_reply[i] || '')) : null)),
      (d.checks || []).length ? h('p.body-s', 'Changed since the last run: ', d.checks.map((x) => `${x.label} (${x.was ? 'pass' : 'fail'} → ${x.now ? 'pass' : 'fail'})`).join('; ')) : null);
  })));
  if (r.status === 'running' && box.isConnected) setTimeout(() => pollRun(rid, box, done), 800);
  else if (done) done();
}

// ====================================================================== guardrails
async function guard(root, A) {
  const { config: c } = await api(`${API}/agents/${A.id}/guardrails`);
  const ta = (v, rows = 3, label) => h('textarea', { rows, value: v, 'aria-label': label });
  const enabled = { v: c.enabled };
  const phrases = ta(c.blocked.phrases.join('\n'), 3, 'Blocked phrases');
  const patterns = ta(c.blocked.patterns.join('\n'), 2, 'Blocked patterns');
  const topics = ta(c.blocked.topics.map((t) => `${t.name}: ${t.keywords.join(', ')}`).join('\n'), 3, 'Blocked topics');
  const refusal = h('input', { value: c.blocked.refusal, 'aria-label': 'Refusal message' });
  const checkOut = { v: c.blocked.check_output };
  const pin = segmented([{ value: 'off', label: 'Off' }, { value: 'redact', label: 'Redact' }, { value: 'block', label: 'Block' }], c.pii.input);
  const pout = segmented([{ value: 'off', label: 'Off' }, { value: 'redact', label: 'Redact' }], c.pii.output);
  const types = new Set(c.pii.types);
  const typeBox = h('div.st-row', (meta.pii_types || []).map((t) => h('label.check', h('input.cb', { type: 'checkbox', checked: types.has(t), onchange: (e) => (e.target.checked ? types.add(t) : types.delete(t)) }), t.replace('_', ' '))));
  const custom = ta(c.pii.custom.map((x) => `${x.name}: ${x.pattern}`).join('\n'), 2, 'Custom PII patterns');
  const maxIn = h('input', { type: 'number', min: 0, value: c.max_input_chars, 'aria-label': 'Maximum input length' });
  const schema = ta(c.output.json_schema ? JSON.stringify(c.output.json_schema, null, 1) : '', 3, 'Output JSON schema');
  const forbid = ta(c.output.forbid_patterns.join('\n'), 2, 'Forbidden output patterns');
  const cite = { v: c.output.require_citation };
  const action = segmented([{ value: 'block', label: 'Withhold the reply' }, { value: 'flag', label: 'Only record it' }], c.output.action);
  const outMsg = h('input', { value: c.output.message, 'aria-label': 'Message when a reply is withheld' });
  const mod = { v: c.moderation.enabled };
  const policy = ta(c.moderation.policy, 3, 'Moderation policy');
  const modModel = select(modelOptions('Agent’s model'), c.moderation.model);
  const inj = { v: c.injection.enabled };
  const read = () => ({
    enabled: enabled.v,
    blocked: { phrases: lines(phrases.value), patterns: lines(patterns.value), refusal: refusal.value, check_output: checkOut.v,
      topics: lines(topics.value).map((l) => { const [n, k] = l.includes(':') ? [l.slice(0, l.indexOf(':')), l.slice(l.indexOf(':') + 1)] : [l, l]; return { name: n.trim(), keywords: k.split(',').map((x) => x.trim()).filter(Boolean) }; }) },
    pii: { input: pin.value, output: pout.value, types: [...types], custom: lines(custom.value).map((l) => ({ name: l.split(':')[0].trim(), pattern: l.slice(l.indexOf(':') + 1).trim() })) },
    max_input_chars: Number(maxIn.value || 0),
    output: { json_schema: schema.value.trim() || null, forbid_patterns: lines(forbid.value), require_citation: cite.v, action: action.value, message: outMsg.value },
    moderation: { enabled: mod.v, policy: policy.value, model: modModel.value }, injection: { enabled: inj.v } });
  const save = async () => { try { await api(`${API}/agents/${A.id}/guardrails`, 'PUT', { config: read() }); toast('Guardrails saved'); } catch (e) { toastError(e); } };
  const tryText = ta('', 2, 'Text to try');
  const tryOut = h('div');
  const tryIt = async () => {
    try {
      const r = await api(`${API}/agents/${A.id}/guardrails/check`, 'POST', { text: tryText.value, config: read() });
      tryOut.textContent = '';
      put(tryOut, field('As a user message', pre(r.input.action === 'block' ? `Refused: ${r.input.refusal}` : r.input.text)), field('As a reply', pre(r.output.text)),
        h('div.st-row', [...r.input.events, ...r.output.events].map((e) => chip(`${e.kind}: ${e.action}`, e.action === 'block' ? 'bad' : 'warn'))), r.injection.length ? chip(`injection: ${r.injection.join(', ')}`, 'warn') : null);
    } catch (e) { toastError(e); }
  };
  const events = await api(`${API}/agents/${A.id}/guardrails/events`).catch(() => ({ counts: [], recent: [], total: 0 }));
  put(root, h('div.st-grid',
    card('Guardrails', 'shield', switchRow('Guardrails on', 'Enforced for every channel: chat, test pane, suites, published page, widget and API.', enabled.v, (v) => { enabled.v = v; }),
      h('p.body-s.muted', 'Replies are checked before anyone sees them, so with reply checks on, replies appear when complete instead of word by word.')),
    card('Blocked content', 'block', field('Phrases (one per line, whole words)', phrases), field('Topics (Name: keyword, keyword)', topics), field('Patterns (one regular expression per line)', patterns),
      field('Refusal message', refusal), switchRow('Also check replies', '', checkOut.v, (v) => { checkOut.v = v; })),
    card('Personal data', 'badge', field('In user messages', pin), field('In replies', pout), field('Detect', typeBox), field('Custom patterns (name: pattern)', custom), field('Maximum message length (characters, 0 = no limit)', maxIn)),
    card('Reply rules', 'rule', field('Must match JSON schema (optional)', schema), field('Must not contain (patterns)', forbid), switchRow('Must cite a source when knowledge is used', '', cite.v, (v) => { cite.v = v; }),
      field('When a rule is broken', action), field('Message shown instead', outMsg)),
    card('Moderation and injection', 'policy', switchRow('Moderate user messages with a model', 'A refusal or an unclear answer blocks the message.', mod.v, (v) => { mod.v = v; }), field('Policy', policy), field('Moderation model', modModel),
      switchRow('Flag prompt injection in tool results and knowledge', 'Suspicious content is labelled and wrapped as data, never dropped.', inj.v, (v) => { inj.v = v; })),
    h('div.st-row', h('span.grow'), h('button.btn.filled', { onclick: save }, icon('save'), 'Save guardrails')),
    card('Try it', 'science', tryText, h('div.st-row', h('span.grow'), h('button.btn.small.tonal', { onclick: tryIt }, 'Check')), tryOut),
    card(`Triggered in the last 28 days (${events.total})`, 'monitoring', events.counts.length ? h('div.st-row', events.counts.map((x) => chip(`${x.kind} · ${x.action}: ${x.n}`, x.action === 'block' ? 'bad' : 'warn'))) : h('p.muted', 'Nothing yet (test sessions are not counted).'),
      events.recent.length ? h('div.st-list', events.recent.slice(0, 20).map((e) => h('div.st-row.body-s', h('span.muted', ago(e.ts)), h('b', e.kind), h('span', e.detail || ''), e.channel ? chip('published', 'muted') : null))) : null)));
}

// ====================================================================== environments and solutions
async function environments(root, A) {
  const st = await api(`${API}/agents/${A.id}/environments`);
  const versions = st.versions.map((v) => ({ value: String(v.version), label: `Version ${v.version}${v.note ? ` · ${v.note}` : ''}` }));
  const redraw = () => { root.textContent = ''; environments(root, A); };
  const envCard = (e) => {
    const pick = select([{ value: '', label: 'Choose a version' }, ...versions], '');
    const vars = h('textarea', { rows: 3, value: Object.entries(e.vars || {}).map(([k, v]) => `${k}=${v}`).join('\n'), 'aria-label': `${e.env} variables` });
    return card(e.env, e.env === 'production' ? 'public' : e.env === 'test' ? 'science' : 'construction',
      h('p', e.version != null ? h('b', `Version ${e.version}`) : h('span.muted', 'No version yet'), e.env === 'production' && st.live_version != null ? h('span.muted', ` · published live: version ${st.live_version}`) : null),
      versions.length ? h('div.st-row', pick, h('button.btn.small.tonal', { onclick: async () => { if (!pick.value) return; try { await api(`${API}/agents/${A.id}/environments/${e.env}/promote`, 'POST', { version: Number(pick.value) }); toast(`Version ${pick.value} → ${e.env}`); redraw(); } catch (x) { toastError(x); } } }, icon('arrow_upward'), 'Promote'),
        h('button.btn.small.text', { onclick: async () => { try { await api(`${API}/agents/${A.id}/environments/${e.env}/rollback`, 'POST', {}); toast('Rolled back'); redraw(); } catch (x) { toastError(x); } } }, icon('undo'), 'Roll back')) : h('p.body-s.muted', 'Publish the agent to create versions.'),
      field('Variables (NAME=value; use {{env.NAME}} in instructions; secrets go in the vault as {{secret:NAME}})', vars),
      h('div.st-row', h('span.grow'), h('button.btn.small.text', { onclick: async () => {
        const obj = {}; for (const l of lines(vars.value)) { const i = l.indexOf('='); if (i > 0) obj[l.slice(0, i).trim()] = l.slice(i + 1).trim(); }
        try { await api(`${API}/agents/${A.id}/environments/${e.env}/vars`, 'PUT', { vars: obj }); toast('Variables saved'); } catch (x) { toastError(x); }
      } }, icon('save'), 'Save variables')));
  };
  const files = { v: false };
  put(root, h('div.st-grid', h('p.body-m.muted', 'Production is what the published agent serves: promoting to production makes that version live.'),
    h('div.st-envs', st.environments.map(envCard)),
    st.history.length ? card('History', 'history', h('div.st-list', st.history.map((x) => h('div.st-row.body-s', h('span.muted', ago(x.ts)), h('b', x.env), `${x.action}: ${x.previous ?? '–'} → ${x.version}`)))) : null,
    card('Solution', 'inventory_2', h('p.body-m', 'One file with the agent, its topics, tools, action definitions (no secrets), knowledge settings, guardrails, test suites and variables.'),
      switchRow('Include knowledge files (pasted text and uploads)', '', false, (v) => { files.v = v; }),
      h('div.st-row', h('button.btn.small.tonal', { onclick: () => downloadUrl(`${API}/agents/${A.id}/solution${files.v ? '?files=true' : ''}`) }, icon('file_download'), 'Export solution'),
        h('button.btn.small.text', { onclick: () => importSolution(A) }, icon('file_upload'), 'Import solution…')))));
}

function pickJson(onData) {
  const input = h('input', { type: 'file', accept: '.json,application/json', hidden: true, onchange: async () => {
    const f = input.files[0]; if (!f) return;
    try { await onData(JSON.parse(await f.text())); } catch (e) { toastError(e.message.includes('JSON') ? new Error('That file is not valid JSON.') : e); }
  } });
  document.body.append(input); input.click(); setTimeout(() => input.remove(), 60000);
}

export function importSolution(A) {
  pickJson(async (solution) => {
    const p = await api(`${API}/solutions/preview`, 'POST', { solution });
    const mode = segmented([{ value: 'new', label: 'Create a new agent' }, ...(A ? [{ value: 'replace', label: `Replace ${A.name}` }] : []), ...p.conflicts.filter((c) => !A || c.id !== A.id).map((c) => ({ value: `replace:${c.id}`, label: `Replace ${c.name}` }))], 'new');
    const k = p.counts;
    dialog({ title: `Import ${p.name}`, iconName: 'inventory_2', body: h('div.col',
      h('ul.body-m', h('li', `${k.topics} topics, ${k.knowledge} knowledge bases, ${k.files} files`), h('li', `${k.suites} test suites (${k.cases} cases)`), h('li', `Guardrails ${k.guardrails ? 'on' : 'off'}`),
        k.custom_tools.length ? h('li', `Custom tools: ${k.custom_tools.join(', ')}`) : null, Object.keys(k.env_vars).length ? h('li', `Variables: ${Object.entries(k.env_vars).map(([e, v]) => `${e} (${v.join(', ')})`).join('; ')}`) : null),
      p.conflicts.length ? h('div.banner.warn', icon('warning'), `You already have an agent named ${p.name}.`) : null,
      p.notes.map((n) => h('div.banner', icon('info'), n)), field('How', mode)),
    actions: [{ label: 'Cancel' }, { label: 'Import', kind: 'filled', run: async (d) => {
      try {
        const v = mode.value;
        const target = v === 'replace' ? A.id : v.startsWith('replace:') ? v.slice(8) : null;
        const r = await api(`${API}/solutions/import`, 'POST', { solution, on_conflict: target ? 'replace' : 'new', target_id: target });
        d.close(); toast(`Imported ${r.agent.name}`); for (const n of r.notes) toast(n);
        location.hash = `#/agents/${r.agent.id}`;
      } catch (e) { toastError(e); }
    } }] });
  });
}

// ====================================================================== insights
async function insights(root, A) {
  const r = await api(`${API}/agents/${A.id}/insights`);
  const toCase = async (q) => { try { await api(`${API}/agents/${A.id}/gaps/to-case`, 'POST', { question: q }); toast('Added to the “Unanswered questions” suite'); } catch (e) { toastError(e); } };
  const reasons = { fallback: 'fallback', low_confidence: 'low confidence', guardrail_refusal: 'guardrail refusal' };
  put(root, h('div.st-grid',
    h('div.st-envs', card('Thumbs up', 'thumb_up', h('b.st-big', String(r.up))), card('Thumbs down', 'thumb_down', h('b.st-big', String(r.down)))),
    card('Feedback', 'reviews', r.feedback.length ? h('div.st-list', r.feedback.slice(0, 100).map((f) => h('div.st-item', h('div.st-row', icon(f.rating === 'up' ? 'thumb_up' : 'thumb_down', f.rating === 'up' ? 'ok' : 'bad'), h('span.muted', ago(f.ts)), h('span.grow'),
      f.question ? h('button.btn.small.text', { onclick: () => toCase(f.question) }, icon('task_alt'), 'Test case') : null),
    f.question ? h('div', h('b', 'Q: '), f.question) : null, f.reply ? h('div.body-s.muted', f.reply) : null, f.comment ? h('div.body-s', '“', f.comment, '”') : null))) : h('p.muted', 'No ratings yet (people rate replies on the published page and widget).')),
    card(`Unanswered questions (${r.gaps.length})`, 'help', r.gaps.length ? h('div.st-list', r.gaps.slice(0, 100).map((g) => h('div.st-item', h('div.st-row', chip(reasons[g.reason] || g.reason, g.reason === 'guardrail_refusal' ? 'warn' : 'bad'), h('span.muted', g.ts ? ago(g.ts) : ''), h('span.grow'),
      h('button.btn.small.text', { onclick: () => toCase(g.question) }, icon('task_alt'), 'Test case')), h('div', g.question), g.reply ? h('div.body-s.muted', g.reply) : null))) : h('p.muted', 'Nothing found in the stored conversations.'))));
}

// ====================================================================== templates gallery
export async function openTemplateGallery() {
  loadCss('/static/css/studiotest.css');
  const { templates } = await api(`${API}/templates`);
  const d = dialog({ title: 'New agent from a template', iconName: 'auto_awesome', size: 'wide', body: h('div.st-gallery', templates.map((t) => h('div.st-tpl',
    h('div.st-row', h('span.avatar', { style: { background: t.color || 'var(--primary)' } }, icon(t.icon || 'smart_toy', 'fill')), h('div.grow', h('b', t.name), h('div.body-s.muted', t.category))),
    h('p.body-s', t.description), h('div.st-row', t.suggested_tools.length ? chip(`tools: ${t.suggested_tools.join(', ')}`, 'muted') : null, t.needs_knowledge ? chip('needs a knowledge base', 'muted') : null,
      t.guardrails ? chip('guardrails', 'muted') : null, t.cases ? chip(`${t.cases} tests`, 'muted') : null),
    h('div.st-row', h('span.grow'), h('button.btn.small.filled', { onclick: async () => {
      try { const r = await api(`${API}/templates/${t.id}/create`, 'POST', {}); d.close(); toast(`Created ${r.agent.name}`); for (const n of r.notes) toast(n); location.hash = `#/agents/${r.agent.id}`; } catch (e) { toastError(e); }
    } }, icon('add'), 'Use template'))))), actions: [{ label: 'Close' }] });
  return d;
}
