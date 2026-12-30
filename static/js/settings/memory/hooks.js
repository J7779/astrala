// Settings → Memory and skills → Hooks (administrators): programs run around tool calls and chat turns.

import { h, icon, api } from '../../core.js';
import { toast, toastError, confirmDialog, dialog, emptyState, field, select } from '../../ui.js';
import { iconBtn, removeBtn, toggle } from '../parts.js';

const save = (hooks) => api('/api/workspace/hooks', 'PUT', { hooks });

export async function hooksPane(ctx) {
  const data = await api('/api/workspace/hooks');
  const hooks = data.hooks;
  const test = async (hk) => {
    try { const r = await api('/api/workspace/hooks/test', 'POST', { id: hk.id }); toast(r.timed_out ? 'Timed out' : `Exit code ${r.code}${r.stderr ? ': ' + r.stderr.slice(0, 120) : ''}`); } catch (e) { toastError(e); }
  };
  const row = (hk, i) => {
    const command = hk.shell ? hk.command : hk.command.join(' ');
    return h('div.ws-row', h('span.chip.small.static', hk.event), h('code.ws-name', hk.matcher),
      h('code.body-s.grow.ws-text', { title: command }, (hk.shell ? 'sh -c ' : '') + command), h('span.body-s.muted', `${hk.timeout}s`),
      toggle(hk.enabled, async (v) => { await save(hooks.map((x) => (x === hk ? { ...hk, enabled: v } : x))); hk.enabled = v; }, `Enable hook ${i + 1}`),
      iconBtn('play_arrow', `Test hook ${i + 1}`, () => test(hk), { title: 'Run once with a sample payload' }),
      iconBtn('edit', `Edit hook ${i + 1}`, () => editHook(hooks, hk, ctx), { title: 'Edit' }),
      removeBtn(`Delete hook ${i + 1}`, { title: 'Delete this hook?', message: `${hk.event} · ${hk.matcher}\n${command}` },
        async () => { await save(hooks.filter((x) => x !== hk)); ctx.redraw(); }, { title: 'Delete' }));
  };
  return [
    h('p.body-s.muted.ws-note', icon('shield', 's16'),
      'Hooks run programs on this machine with a JSON payload on standard input. A pre-tool hook that exits non-zero (or times out) blocks the call and its output is shown as the reason. ' +
      'They apply to every account’s chats, never to published agents, and every run is written to the audit log.'),
    data.active ? null : h('p.body-s.ws-warn', icon('warning', 's16'), 'The agent loop in this build does not call hooks yet: they are saved but not run in chats.'),
    h('div.ws-toolbar', h('span.grow'), h('button.btn.tonal#ws-hook-new', { onclick: () => editHook(hooks, null, ctx) }, icon('add'), 'New hook')),
    h('div.ws-list#ws-hook-list', hooks.length ? hooks.map(row)
      : emptyState('hub', 'No hooks', 'Run a program before or after tool calls, or when a chat turn starts and stops. Choose New hook to add one.'))];
}

function editHook(hooks, old, ctx) {
  const hk = old || { event: 'pre_tool', matcher: '*', command: [], shell: false, timeout: 10, enabled: true, description: '' };
  const event = select(['pre_tool', 'post_tool', 'session_start', 'session_stop'].map((v) => ({ value: v, label: v })), hk.event, null, 'input');
  const matcher = h('input', { type: 'text', value: hk.matcher, placeholder: '* or run_command or write_*', 'aria-label': 'Tool matcher' });
  const cmd = h('textarea.mono', { rows: 4, 'aria-label': 'Command' });
  cmd.value = hk.shell ? hk.command : (hk.command || []).join('\n');
  const help = h('span.help', '');
  const mode = select([{ value: 'argv', label: 'Program and arguments (no shell)' }, { value: 'shell', label: 'Shell command' }], hk.shell ? 'shell' : 'argv', () => setHelp(), 'input');
  const setHelp = () => {
    help.textContent = mode.value === 'shell' ? 'One shell command line, run with /bin/sh -c. Only choose this when you need shell syntax.'
      : 'One argument per line; the first is the absolute path of the program (no shell).';
  };
  setHelp();
  const timeout = h('input', { type: 'number', min: 1, max: 120, value: hk.timeout, 'aria-label': 'Timeout in seconds' });
  dialog({ title: old ? 'Edit hook' : 'New hook', iconName: 'hub', size: 'wide',
    body: h('div.col.gap12', field('Event', event), field('Tool name pattern', matcher, 'For pre_tool and post_tool: a glob on the tool name.'),
      field('How to run', mode), h('label.field', h('span.lab', 'Command'), cmd, help), field('Timeout (seconds)', timeout)),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Save', kind: 'filled', run: async (x) => {
      const shell = mode.value === 'shell';
      const out = { ...hk, event: event.value, matcher: matcher.value.trim() || '*', shell, timeout: Number(timeout.value) || 10,
        command: shell ? cmd.value.trim() : cmd.value.split('\n').map((s) => s.trim()).filter(Boolean) };
      if (shell && !(await confirmDialog({ title: 'Run through a shell?', confirm: 'Use shell', message: 'The command line is interpreted by /bin/sh. Prefer a program with arguments unless you need pipes or redirection.' }))) return;
      try { await save(old ? hooks.map((o) => (o === old ? out : o)) : [...hooks, out]); x.close(); ctx.redraw(); } catch (e) { toastError(e); }
    } }] });
}
