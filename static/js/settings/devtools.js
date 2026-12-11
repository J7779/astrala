// Settings → Coding tools: the workbench's default working directory, which parts are on (the command runner
// included), the commit-message style for "write it for me" and the limits. Backend: astrala/features/devtools.py
// (GET/PUT /api/devtools/settings, admin-only).

import { h, icon, api, BOOT, put, loadCss } from '../core.js';
import { toast, toastError, field, switchRow, select } from '../ui.js';

const isServer = () => (BOOT.config || {}).mode === 'server';
const isAdmin = () => !isServer() || !!(BOOT.me && (BOOT.me.role === 'admin' || BOOT.me.is_admin));

const FEATURES = [
  ['files', 'File browser', 'Tree, viewer, search, outline.'],
  ['git', 'Git panel', 'Status, diffs, per-hunk staging, commits, branches, stash.'],
  ['review', 'Review changes', 'Accept or reject what an agent run changed, hunk by hunk.'],
  ['terminal', 'Terminal', 'Run commands in the working directory (same rules and permission mode as the agent’s terminal tool).'],
  ['project', 'Project tools', 'Detected test / lint / build commands and the TODO list.'],
];

export const section = {
  id: 'devtools', label: 'Coding tools', icon: 'terminal',
  visible: isAdmin,
  render() {
    loadCss('/static/css/workbench.css');
    const box = h('div.col.gap16.dt-sec', h('div.muted', 'Loading…'));
    load(box);
    return box;
  },
};

async function load(box) {
  let s;
  try { s = await api('/api/devtools/settings'); } catch (e) { box.textContent = e.message; return; }
  box.textContent = '';
  const cwd = h('input.input#dt-cwd', { value: s.default_cwd, placeholder: 'Empty: the chat working directory (Settings → General)' });
  const limits = {};
  const num = (k, label, unit) => { limits[k] = h('input.input', { type: 'number', min: 1, value: s.limits[k], 'aria-label': label }); return field(`${label} (${unit})`, limits[k]); };
  const style = select([{ value: 'conventional', label: 'Conventional Commits (feat: …)' }, { value: 'plain', label: 'One plain line' }, { value: 'detailed', label: 'Summary and bullet points' }], s.commit_style, (v) => { s.commit_style = v; }, 'input');
  put(box,
    h('p.body-m.muted', 'The Workbench (', h('a', { href: '#/workbench' }, 'open'), ') browses, diffs and runs commands on this machine. It is for administrators only and never available to published agents.'),
    field('Default working directory', cwd, 'An absolute folder on the server. You can open others from the Workbench.'),
    h('div.label-l', 'Parts that are on'),
    FEATURES.map(([k, label, sub]) => switchRow(label, sub, s.features[k] !== false, (v) => { s.features[k] = v; })),
    field('Commit message style', style, 'Used by “Write it for me” in the Git panel.'),
    h('div.label-l', 'Limits'),
    h('div.dt-limits', num('command_timeout', 'Command time limit', 'seconds'), num('max_output_kb', 'Command output kept', 'KB'), num('max_file_kb', 'Largest file shown', 'KB')),
    h('div', h('button.btn.filled#dt-save', { onclick: async () => {
      try {
        const lim = Object.fromEntries(Object.entries(limits).map(([k, el]) => [k, Number(el.value)]));
        await api('/api/devtools/settings', 'PUT', { default_cwd: cwd.value.trim(), features: s.features, commit_style: s.commit_style, limits: lim });
        toast('Coding tools saved.');
        load(box);
      } catch (e) { toastError(e); }
    } }, icon('save'), 'Save')));
}
