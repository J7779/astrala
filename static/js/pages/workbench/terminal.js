// Workbench → Terminal: a command runner (not a TTY). The Project tab runs its commands through the same functions.
// The server decides whether a command needs a confirmation (the permission mode); the dialog shows the exact command.

import { h, icon, api, put } from '../../core.js';
import { toastError, confirmDialog } from '../../ui.js';
import { W, q, rootPath, sendToChat } from './shared.js';

let polling = null;
export function stopPolling() { if (polling) { clearTimeout(polling); polling = null; } }

const history = [];

export function outputBox() { return h('pre.wb-out#wb-out', { 'aria-live': 'polite' }); }

export function renderTerminal(body) {
  const out = outputBox();
  let hi = history.length;
  const input = h('input.input.wb-cmd#wb-cmd', { placeholder: 'Command, e.g. git log --oneline -5 (no shell: pipes and ; are plain text)', 'aria-label': 'Command', autocomplete: 'off', spellcheck: false,
    onkeydown: (e) => {
      if (e.key === 'Enter') run();
      else if (e.key === 'ArrowUp' && hi > 0) { input.value = history[--hi]; e.preventDefault(); }
      else if (e.key === 'ArrowDown') { hi = Math.min(history.length, hi + 1); input.value = history[hi] || ''; e.preventDefault(); }
    } });
  const stop = h('button.btn.text#wb-stop', { hidden: true }, icon('stop'), 'Stop');
  const status = h('span.muted.body-s.wb-status');
  const send = h('button.btn.text.small#wb-send', { onclick: () => sendToChat(`I ran \`${out.dataset.cmd || ''}\` in ${rootPath()}:\n\n\`\`\`\n${out.textContent.slice(-12000)}\n\`\`\`\n\n`) }, icon('forum'), 'Send output to chat');
  const runIt = h('button.btn.filled#wb-run', { onclick: () => run() }, icon('play_arrow'), 'Run');
  const past = h('div.wb-past');
  put(body, h('div.wb-term', h('div.wb-row.wb-cwd', icon('folder', 's18'), h('code', rootPath())), h('div.wb-row', input, runIt, stop),
    h('div.wb-row', status, h('span.grow'), send), out, past));
  input.focus();
  api('/api/devtools/term').then((d) => {
    if (!d.jobs.length) return;
    put(past, h('div.label-l', 'Recent'));
    for (const j of d.jobs.slice(0, 15)) put(past, h('button.wb-commit-row', { onclick: () => follow(j.id, out, status, stop) }, h('code.wb-name', j.command), h('span.muted.body-s', j.done ? `exit ${j.code}` : 'running')));
  }).catch(() => {});

  async function run() {
    const command = input.value.trim();
    if (!command) return;
    if (history[history.length - 1] !== command) history.push(command);
    hi = history.length;
    const job = await startCommand('/api/devtools/term', { command });
    if (job) { input.value = ''; follow(job, out, status, stop); }
  }
}

export async function startCommand(path, payload) {
  try {
    let r = await api(path, 'POST', { root: W.root, ...payload });
    if (r.needs_confirm) {
      const ok = await confirmDialog({ title: 'Run this command?', message: `${r.command}\n\nin ${r.cwd}`, confirm: 'Run', iconName: 'terminal' });
      if (!ok) return null;
      r = await api(path, 'POST', { root: W.root, ...payload, confirmed: true });
    }
    return r.job;
  } catch (e) { toastError(e); return null; }
}

export function follow(id, out, status, stop, onDone) {
  stopPolling();
  out.textContent = '';
  let offset = 0;
  stop.hidden = false;
  stop.onclick = () => api(`/api/devtools/term/${id}/stop`, 'POST').catch(toastError);
  const tick = async () => {
    let v;
    try { v = await api(q(`/api/devtools/term/${id}`, { offset })); } catch (e) { status.textContent = e.message; stop.hidden = true; return; }
    out.dataset.cmd = v.command;
    if (v.out) { out.append(v.out); out.scrollTop = out.scrollHeight; }
    offset = v.offset;
    status.textContent = v.done ? (v.timed_out ? 'Timed out' : v.stopped ? 'Stopped' : `Exit code ${v.code}`) : `Running: ${v.command}`;
    if (v.done) { stop.hidden = true; polling = null; if (onDone) onDone(v); return; }
    polling = setTimeout(tick, 300);
  };
  tick();
}
