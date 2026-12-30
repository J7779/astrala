// Settings → Coding tools: the workbench's default working directory, which parts are on (the command runner
// included), the commit-message style for "write it for me" and the limits. Backend: astrala/features/devtools.py
// (GET/PUT /api/devtools/settings, admin-only).

import { h, icon, api } from '../core.js';
import { field, select, switchRow, topDialog } from '../ui.js';
import { attempt, card, intro, isAdmin, keep, rest, sectionView } from './parts.js';

const FEATURES = [
  ['files', 'File browser', 'Tree, viewer, search, outline.'],
  ['git', 'Git panel', 'Status, diffs, per-hunk staging, commits, branches, stash.'],
  ['review', 'Review changes', 'Accept or reject what an agent run changed, hunk by hunk.'],
  ['terminal', 'Terminal', 'Run commands in the working directory (same rules and permission mode as the agent’s terminal tool).'],
  ['project', 'Project tools', 'Detected test / lint / build commands and the TODO list.'],
];
const LIMITS = [['command_timeout', 'Command time limit (seconds)', 300], ['max_output_kb', 'Command output kept (KB)', 1024], ['max_file_kb', 'Largest file shown (KB)', 2048]];
const STYLES = [{ value: 'conventional', label: 'Conventional Commits (feat: …)' }, { value: 'plain', label: 'One plain line' }, { value: 'detailed', label: 'Summary and bullet points' }];

const view = sectionView({ cls: 'dt-sec', css: ['workbench'], build });
export const section = { id: 'devtools', label: 'Coding tools', icon: 'terminal', visible: isAdmin, render: view.render, onMode: view.onMode };

async function build() {
  const s = await api('/api/devtools/settings');
  const cwd = keep('dt.cwd', h('input.input#dt-cwd', { type: 'text', value: s.default_cwd, placeholder: 'Empty: the chat working directory (Settings → Tools and permissions)', spellcheck: 'false' }));
  const features = {};
  const parts = FEATURES.map(([k, label, sub]) => {
    const row = switchRow(label, sub, s.features[k] !== false);
    features[k] = keep(`dt.part.${k}`, row.querySelector('input'));
    return row;
  });
  const limits = {};
  const limitFields = LIMITS.map(([k, label]) => { limits[k] = keep(`dt.limit.${k}`, h('input.input', { type: 'number', min: 1, value: s.limits[k] })); return field(label, limits[k]); });
  const style = keep('dt.style', select(STYLES, s.commit_style, null, 'input'));
  const save = async () => {
    const number = (el) => Number(el.value);
    const body = { default_cwd: cwd.value.trim(), features: { ...s.features, ...Object.fromEntries(Object.entries(features).map(([k, el]) => [k, el.checked])) },
      commit_style: style.value, limits: Object.fromEntries(Object.entries(limits).map(([k, el]) => [k, number(el)])) };
    if (await attempt(() => api('/api/devtools/settings', 'PUT', body), 'Coding tools saved.')) view.refresh({ keepInput: false });
  };
  return [
    intro('The Workbench (', h('a', { href: '#/workbench', onclick: () => topDialog()?.close() }, 'open'), ') browses files, shows changes and runs commands on this machine. It is for administrators only and never available to published agents.'),
    field('Default working directory', cwd, 'An absolute folder on the server. You can open others from the Workbench.'),
    card({ title: 'Parts that are on' }, h('div.col.gap4', parts)),
    rest('devtools',
      [field('Commit message style', style, 'Used by “Write it for me” in the Git panel.'), s.commit_style !== 'conventional'],
      [card({ title: 'Limits' }, h('div.dt-limits', limitFields)), LIMITS.some(([k, , normal]) => s.limits[k] !== normal)]),
    h('div', h('button.btn.filled#dt-save', { onclick: save }, icon('save'), 'Save'))];
}
