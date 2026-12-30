// Agent Studio → Test → Suites: scripted conversations with expectations per turn, runs, history and diffs.

import { h, icon, api, put, ago, downloadUrl } from '../../core.js';
import { toast, toastError, confirmDialog, select, field, emptyState } from '../../ui.js';
import { keepFocus } from './keep-focus.js';
import { API, testMeta, chip, card, modelOptions, targets, pickJson } from './testing-common.js';

/** The list of suites. `focusId`: the suite somebody just came back from. */
export async function suites(root, A, ctx, focusId = null) {
  const list = (await api(`${API}/agents/${A.id}/suites`)).suites;
  const importSuite = () => pickJson(async (data) => { await api(`${API}/agents/${A.id}/suites/import`, 'POST', data); toast('Suite imported'); root.textContent = ''; suites(root, A, ctx); });
  const create = async () => {
    try { const s = await api(`${API}/agents/${A.id}/suites`, 'POST', { name: 'New suite', cases: [] }); await openSuite(root, A, ctx, s.id, true); } catch (e) { toastError(e); }
  };
  put(root, h('div.st-row', h('span.grow.body-m.muted', 'Each case is a scripted conversation with expectations per turn.'),
    h('button.btn.small.text', { onclick: importSuite }, icon('file_upload'), 'Import'), h('button.btn.small.filled', { onclick: create }, icon('add'), 'New suite')));
  if (!list.length) {
    return put(root, emptyState('checklist', 'No test suites yet', 'Write down what the agent should answer, then run the suite after every change to see what broke. You can also have a conversation in the test panel and save it as a test.',
      h('div.st-row.st-first', h('button.btn.tonal', { onclick: create }, icon('add'), 'Write the first test'),
        ctx && ctx.openPanel ? h('button.btn.text', { onclick: () => ctx.openPanel() }, icon('forum'), 'Start with a conversation') : null)));
  }
  put(root, h('div.st-list', list.map((s) => h('button.st-suite', { dataset: { suite: s.id }, onclick: () => openSuite(root, A, ctx, s.id).catch(toastError) }, icon('checklist'), h('span.grow', h('b', s.name), h('span.muted', ` · ${s.cases} case${s.cases === 1 ? '' : 's'}`)),
    s.last_run ? chip(`${s.last_run.passed}/${s.last_run.total} passed · ${ago(s.last_run.started)}`, s.last_run.failed ? 'bad' : 'ok') : chip('not run', 'muted')))));
  if (focusId) root.querySelector(`[data-suite="${focusId}"]`)?.focus();
  return root;
}

// stored as JSON; still text when the row was read back from the form
const asText = (v) => (typeof v === 'string' ? v : JSON.stringify(v, null, 1));

function expectRow(ex, meta, onRemove) {
  const kinds = (meta.expect_kinds || []).map((k) => ({ value: k.kind, label: k.label }));
  const val = h(ex.kind === 'json_schema' ? 'textarea.input' : 'input.input', { rows: 3, value: ex.kind === 'json_schema' ? asText(ex.schema || { type: 'object' }) : (ex.value || ''), placeholder: 'value', 'aria-label': 'Expected value' });
  const args = h('input.input', { value: ex.arguments ? asText(ex.arguments) : '', placeholder: 'arguments (JSON, optional)', 'aria-label': 'Tool arguments', hidden: ex.kind !== 'tool' });
  const kind = select(kinds, ex.kind, (v) => { ex.kind = v; args.hidden = v !== 'tool'; }, 'input');
  kind.setAttribute('aria-label', 'Expectation');
  const row = h('div.st-expect', kind, val, args, ex.kind === 'judge' ? chip('model-judged', 'warn') : null, h('button.icon-btn', { title: 'Remove expectation', 'aria-label': 'Remove expectation', onclick: onRemove }, icon('close')));
  row.read = () => {
    const out = { kind: kind.value };
    if (kind.value === 'json_schema') out.schema = val.value; else out.value = val.value;
    if (kind.value === 'tool' && args.value.trim()) out.arguments = args.value;
    return out;
  };
  return row;
}

const newCase = () => ({ id: '', name: 'New case', turns: [{ user: '', expect: [] }] });

async function openSuite(root, A, ctx, sid, fresh = false) {
  const [suite, meta] = await Promise.all([api(`${API}/suites/${sid}`), testMeta()]);
  if (fresh && !suite.cases.length) suite.cases.push(newCase());
  root.textContent = '';
  const name = h('input', { type: 'text', value: suite.name, 'aria-label': 'Suite name' });
  const casesBox = h('div.st-list');
  const readers = [];
  const drawCases = () => keepFocus(casesBox, () => {
    const open = [...casesBox.children].map((el) => el.open);
    casesBox.textContent = ''; readers.length = 0;
    suite.cases.forEach((c, ci) => {
      const cname = h('input', { type: 'text', value: c.name, 'aria-label': 'Case name' });
      const turnsBox = h('div.st-list');
      const turnReaders = [];
      c.turns.forEach((t, ti) => {
        const user = h('textarea.input', { rows: 2, value: t.user, 'aria-label': `Turn ${ti + 1} user message` });
        const exBox = h('div.st-list');
        const rows = [];
        const addEx = (ex) => { const r = expectRow(ex, meta, () => { rows.splice(rows.indexOf(r), 1); r.remove(); add.focus(); }); rows.push(r); put(exBox, r); return r; };
        const add = h('button.btn.small.text', { onclick: () => addEx({ kind: 'contains', value: '' }).querySelector('input, textarea').focus() }, icon('add'), 'Expectation');
        t.expect.forEach(addEx);
        turnReaders.push(() => ({ user: user.value, expect: rows.map((r) => r.read()) }));
        put(turnsBox, h('div.st-turn', h('div.st-row', h('b', `Turn ${ti + 1}`), h('span.grow'), add), user, exBox));
      });
      readers.push(() => ({ id: c.id, name: cname.value, turns: turnReaders.map((r) => r()) }));
      put(casesBox, h('details.st-case', { open: open[ci] || (ci === suite.cases.length - 1 && !c.turns[0].user) }, h('summary', h('b', c.name), h('span.muted', ` · ${c.turns.length} turn${c.turns.length > 1 ? 's' : ''}`)),
        field('Name', cname), turnsBox,
        h('div.st-row', h('button.btn.small.text', { onclick: () => { Object.assign(suite, collect()); suite.cases[ci].turns.push({ user: '', expect: [] }); drawCases(); focusTurn(ci, true); } }, icon('chat_bubble'), 'Add turn'),
          h('span.grow'), h('button.btn.small.text', { onclick: () => runSuite([c.id]) }, icon('play_arrow'), 'Run this case'),
          h('button.btn.small.text.danger', { onclick: () => { Object.assign(suite, collect()); suite.cases.splice(ci, 1); casesBox.children[ci].remove(); drawCases(); } }, icon('delete'), 'Remove'))));
    });
  });
  // the message box of a case's first (or last) turn, with the case open
  const focusTurn = (ci, last = false) => {
    const el = casesBox.children[ci]; if (!el) return;
    el.open = true;
    const boxes = el.querySelectorAll('.st-turn > textarea'); (last ? boxes[boxes.length - 1] : boxes[0])?.focus();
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
      pollRun(r.run_id, results, () => loadHistory()).catch(toastError);
    } catch (e) { toastError(e); }
  };
  const loadHistory = async () => {
    const runs = (await api(`${API}/suites/${sid}/runs`)).runs;
    history.textContent = '';
    put(history, runs.length ? runs.map((r) => h('button.st-suite', { onclick: () => pollRun(r.id, results) }, chip(r.status, r.status === 'done' ? (r.failed ? 'bad' : 'ok') : 'muted'),
      h('span.grow', `${r.passed}/${r.total} passed · ${r.target || ''} · ${r.model || ''}`), h('span.muted', ago(r.started)))) : h('p.muted', 'No runs yet.'));
    if (runs[0] && !results.childElementCount) pollRun(runs[0].id, results);
  };
  const onKey = (e) => {
    if (!(e.ctrlKey || e.metaKey)) return;
    if (e.key.toLowerCase() === 's') { e.preventDefault(); save().catch(toastError); } else if (e.key === 'Enter') { e.preventDefault(); runSuite(null); }
  };
  put(root, h('div.st-suite-edit', { onkeydown: onKey },
    h('div.st-row', h('button.btn.small.text', { onclick: () => { root.textContent = ''; suites(root, A, ctx, sid); } }, icon('arrow_back'), 'Suites'), h('span.grow'),
      h('button.btn.small.text', { onclick: () => downloadUrl(`${API}/suites/${sid}/export`) }, icon('file_download'), 'Export'),
      h('button.btn.small.text.danger', { onclick: async () => { if (await confirmDialog({ title: 'Delete this suite?', danger: true, confirm: 'Delete', message: 'Its cases and run history are removed.' })) { await api(`${API}/suites/${sid}`, 'DELETE'); root.textContent = ''; suites(root, A, ctx); } } }, icon('delete'), 'Delete')),
    field('Suite name', name), casesBox,
    h('div.st-row', h('button.btn.small.tonal', { onclick: () => { Object.assign(suite, collect()); suite.cases.push(newCase()); drawCases(); focusTurn(suite.cases.length - 1); } }, icon('add'), 'Add case'),
      h('span.grow'), h('button.btn.small.tonal', { title: 'Save (Ctrl+S)', onclick: () => save().catch(toastError) }, icon('save'), 'Save')),
    card('Run', 'play_arrow', h('div.st-tools', field('Against', targetSel), field('Model', modelSel)),
      h('p.body-s.muted', 'Tool calls that need approval are refused in unattended runs. Model-judged expectations ask the chosen model whether the reply meets the criterion; treat them as a second opinion.'),
      h('div.st-row', h('span.grow'), h('button.btn.filled', { title: 'Save and run every case (Ctrl+Enter)', onclick: () => runSuite(null) }, icon('play_arrow'), 'Run all')), results),
    card('History', 'history', history)));
  drawCases();
  if (fresh) focusTurn(0);
  loadHistory().catch(toastError);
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
