// Workbench → Project: the test, lint and build commands found in the folder, with a pass/fail summary, and TODOs.

import { h, icon, api, put } from '../../core.js';
import { toastError } from '../../ui.js';
import { W, view, q, rootPath, sendToChat } from './shared.js';
import { outputBox, startCommand, follow } from './terminal.js';

export async function renderProject(body) {
  const out = outputBox();
  const status = h('span.muted.body-s.wb-status');
  const stop = h('button.btn.text', { hidden: true }, icon('stop'), 'Stop');
  const summary = h('div.wb-summary');
  const cmds = h('div.wb-cmds');
  const todos = h('div.wb-todos', h('button.btn.text.small#wb-todos', { onclick: () => loadTodos(todos) }, icon('checklist'), 'Find TODO / FIXME'));
  put(body, h('div.wb-term', h('div.label-l', 'Detected commands'), cmds, h('div.wb-row', status, h('span.grow'), stop), summary, out, h('div.label-l', 'TODOs'), todos));
  let d;
  try { d = await api(q('/api/devtools/project', { root: W.root })); } catch (e) { put(cmds, h('div.wb-err', e.message)); return; }
  if (!d.commands.length) put(cmds, h('div.wb-hint', 'No package.json scripts, pyproject, Makefile, Cargo.toml or go.mod found.'));
  for (const c of d.commands) {
    put(cmds, h('div.wb-cmdrow', h('span.wb-kind', c.kind), h('code.wb-name', c.command), h('span.muted.body-s', c.source),
      h('button.btn.tonal.small', { dataset: { kind: c.kind }, onclick: async () => {
        summary.textContent = '';
        const job = await startCommand('/api/devtools/project/run', { kind: c.kind });
        if (job) follow(job, out, status, stop, (v) => showSummary(v, summary, out));
      } }, icon(c.kind === 'test' ? 'science' : 'play_arrow'), c.kind === 'test' ? 'Run tests' : 'Run')));
  }
}

function showSummary(v, box, out) {
  const s = v.summary || {};
  box.textContent = '';
  const bad = (s.failed || 0) + (s.errors || 0);
  put(box, h('span.chip' + (s.ok ? '.wb-ok' : '.wb-bad'), icon(s.ok ? 'check_circle' : 'error', 's16'), s.ok ? 'Passed' : 'Failed'),
    s.runner ? h('span.body-m', `${s.passed || 0} passed · ${s.failed || 0} failed${s.errors ? ` · ${s.errors} errors` : ''}${s.skipped ? ` · ${s.skipped} skipped` : ''}`) : null,
    !s.ok || bad ? h('button.btn.tonal.small#wb-fix', { onclick: () => sendToChat(`These checks fail in ${rootPath()} (\`${v.command}\`). Find the cause and fix it, then run them again.\n\n\`\`\`\n${out.textContent.slice(-12000)}\n\`\`\``) }, icon('build'), 'Fix failures') : null);
}

async function loadTodos(box) {
  let d;
  try { d = await api(q('/api/devtools/todos', { root: W.root })); } catch (e) { toastError(e); return; }
  box.textContent = '';
  if (!d.todos.length) put(box, h('div.wb-hint', 'No TODO, FIXME, XXX or HACK comments.'));
  for (const t of d.todos) put(box, h('button.wb-hit', { onclick: () => { W.open = { path: t.path, line: t.line }; view.openTab('files'); } },
    h('span.wb-hit-path', h('span.wb-kind', t.tag), ` ${t.path}:${t.line}`), h('span.wb-hit-text', t.text)));
}
