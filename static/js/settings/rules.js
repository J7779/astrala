// Settings → Rules and audit: permission rules (allow / deny a tool, a command pattern or a folder), the offline
// switch, and the audit log of every tool action. Backend: astrala/features/rules.py, engine astrala/rules.py.

import { h, icon, api, S, emit, downloadUrl } from '../core.js';
import { select, switchRow } from '../ui.js';
import { isAdvanced } from '../mode.js';
import { attempt, auditLog, card, filterRow, fmtTime, intro, isAdmin, keep, more, pill, removeBtn, sectionView } from './parts.js';

const filters = { tool: '', decision: '', session: '' };

const view = sectionView({ cls: 'rules-sec', css: ['rules'], build });
export const section = { id: 'rules', label: 'Rules and audit', icon: 'shield', render: view.render, onMode: view.onMode };

async function build() {
  const [data, tools] = await Promise.all([api('/api/rules'), api('/api/tools').catch(() => [])]);
  const names = (Array.isArray(tools) ? tools : tools.tools || []).map((t) => t.name);
  return [intro('Decide what tools may do without asking and what they may never do, and see everything they did.'),
    rulesCard(data, names), offlineCard(), auditCard()];
}

// ------------------------------------------------------------------ rules
function rulesCard(data, names) {
  const rules = data.rules || [];
  const list = h('div.col.rules-list', rules.length ? rules.map((r) => ruleRow(r, data.can_global))
    : h('div.body-s.muted', 'No rules yet. Tools that need approval ask every time (in Ask mode).'));
  const add = [ruleForm(data, names), patternHelp()];
  return card({ title: 'Permission rules',
    sub: 'A deny always wins, in every mode including Auto. An allow lets a tool run without asking in Ask mode; Plan mode stays read-only.' },
  list, isAdvanced() ? add : more('rules.add', 'Add a rule', add));
}

function ruleRow(r, canGlobal) {
  const global = r.scope === 'global';
  return h('div.rules-row', pill(r.effect === 'deny' ? 'Deny' : 'Allow', r.effect !== 'deny'),
    h('code.rules-tool', r.tool), h('code.rules-pat', { title: r.pattern }, r.pattern),
    global ? h('span.chip.small.static', 'Everyone') : null,
    !global || canGlobal ? removeBtn(`Delete rule ${r.effect} ${r.tool} ${r.pattern}`, { title: 'Delete this rule?', message: `${r.effect} ${r.tool} ${r.pattern}` },
      async () => { await api(`/api/rules/${r.id}${global ? '?scope=global' : ''}`, 'DELETE'); view.refresh(); }, { title: 'Delete rule' }) : null);
}

function ruleForm(data, names) {
  const labelled = (label, node) => { node.setAttribute('aria-label', label); return keep(`rule.${label}`, node); };
  const effect = labelled('Effect', select([{ value: 'allow', label: 'Allow' }, { value: 'deny', label: 'Deny' }], 'allow', null, 'input.dense'));
  const tool = labelled('Tool name', h('input.input.dense', { type: 'text', list: 'rules-tools', placeholder: 'run_command', value: 'run_command', spellcheck: 'false' }));
  const pattern = labelled('Pattern', h('input.input.dense', { type: 'text', placeholder: 'git status*', spellcheck: 'false' }));
  const scope = data.can_global ? labelled('Applies to', select([{ value: 'account', label: 'Just me' }, { value: 'global', label: 'Everyone' }], 'account', null, 'input.dense')) : null;
  const add = async () => {
    const rule = { effect: effect.value, tool: tool.value.trim(), pattern: pattern.value.trim(), scope: scope ? scope.value : 'account' };
    if (await attempt(() => api('/api/rules', 'POST', rule), 'Rule added')) view.refresh({ keepInput: false });
  };
  pattern.addEventListener('keydown', (e) => { if (e.key === 'Enter') add(); });
  return h('div.rules-form.sp-line', effect, tool, h('datalist', { id: 'rules-tools' }, names.map((n) => h('option', { value: n }))), pattern, scope,
    h('button.btn.tonal', { onclick: add }, icon('add'), 'Add'));
}

const patternHelp = () => more('rules.help', 'How patterns work', h('ul.sp-list.body-s.muted',
  h('li', h('code', 'run_command'), ': a glob on the command (', h('code', 'git status*'), ', ', h('code', 'npm test'), '). Commands joined with ; && || | are allowed only when every part matches, ',
    'and never with $(…), backticks, redirection to a file or a sudo/env prefix the pattern does not spell out.'),
  h('li', h('code', 'write_file'), ' / ', h('code', 'edit_file'), ': an absolute folder (~/project); the path is resolved first.'),
  h('li', 'Other tools: ', h('code', '*'), '.')));

// ------------------------------------------------------------------ offline
function offlineCard() {
  if (!isAdmin()) return null;
  const row = switchRow('Keep agents off the network', 'Leaves out web search, web fetch and MCP servers that are not on this machine. '
    + 'Shell commands and custom tool code can still reach the network.', !!(S.settings && S.settings.offline), async (v) => {
    // saved here and not with patchSettings(), which would leave the switch on when the server refused the change
    const saved = await attempt(async () => { Object.assign(S.settings, await api('/api/settings', 'PUT', { offline: v })); });
    if (saved) emit('settings'); else row.querySelector('input').checked = !v;
  });
  return card({ title: [icon('cloud_off', 's20'), 'Offline mode'] }, row);
}

// ------------------------------------------------------------------ audit
const HOW = { auto: 'Auto mode', rule: 'Allowed by a rule', deny_rule: 'Refused by a rule', offline: 'Offline' };

function auditCard() {
  const log = auditLog({ cls: 'rules', url: '/api/audit', filters, hasMore: (res) => res.more,
    empty: ['Nothing recorded', 'Every tool action the agents take appears here.'],
    columns: () => ['Time', 'Tool', 'Decision', 'Result', 'Arguments'],
    row: (r) => {
      const refused = r.decision === 'deny';
      return [h('td.nowrap', fmtTime(r.ts)), h('td', h('code', r.tool)),
        h('td', pill(refused ? 'Refused' : 'Allowed', !refused, r.decision), h('div.body-s.muted', { title: r.how || null }, HOW[r.how] || r.how || '')),
        h('td.nowrap', refused ? '–' : isAdvanced() ? `${r.ok ? 'ok' : 'error'} · ${r.duration}s · ${r.result_size} ch` : r.ok ? 'Done' : 'Failed'),
        h('td.rules-args.sp-cut', { title: r.arguments }, r.arguments)];
    } });
  const input = (key, label) => h('input.input.dense', { type: 'text', placeholder: label, 'aria-label': label, value: filters[key], onchange: (e) => { filters[key] = e.target.value.trim(); log.load(true); } });
  const decision = select([{ value: '', label: 'Any decision' }, { value: 'allow', label: 'Allowed' }, { value: 'deny', label: 'Refused' },
    ...['deny_rule', 'rule', 'auto', 'offline'].map((v) => ({ value: v, label: HOW[v] }))], filters.decision, (v) => { filters.decision = v; log.load(true); }, 'input.dense');
  decision.setAttribute('aria-label', 'Decision');
  const query = () => new URLSearchParams(Object.entries(filters).filter(([, v]) => v)).toString();
  log.load(true);
  return card({ title: 'Audit log', action: h('button.btn.small.tonal', { onclick: () => downloadUrl('/api/audit/export' + (query() ? '?' + query() : '')) }, icon('download'), 'Export CSV') },
    filterRow(filters, input('tool', 'Tool'), decision, input('session', 'Chat id')), log.nodes);
}
