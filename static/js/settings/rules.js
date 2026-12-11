// Settings → Rules and audit: permission rules (allow / deny a tool, a command pattern or a folder), the offline
// switch, and the audit log of every tool action. Backend: astrala/features/rules.py, engine astrala/rules.py.

import { h, icon, api, BOOT, S, put, loadCss, patchSettings, downloadUrl } from '../core.js';
import { toast, toastError, confirmDialog, select, switchRow, emptyState } from '../ui.js';

const isServer = () => (BOOT.config || {}).mode === 'server';
const isAdmin = () => !isServer() || !!(BOOT.me && (BOOT.me.role === 'admin' || BOOT.me.is_admin));
const PAGE = 50;
let box = null;
let audit = { rows: [], offset: 0, more: false, filters: { tool: '', decision: '', session: '' } };

export const section = {
  id: 'rules', label: 'Rules and audit', icon: 'shield',
  render() {
    loadCss('/static/css/rules.css');
    box = h('div.col.gap16.rules-sec', h('div.muted', 'Loading…'));
    refresh();
    return box;
  },
};

async function refresh() {
  const el = box;
  let data, tools = [];
  try {
    [data, tools] = await Promise.all([api('/api/rules'), api('/api/tools').catch(() => [])]);
  } catch (e) { toastError(e); return; }
  if (el !== box || !el.isConnected) return;
  el.textContent = '';
  const names = (Array.isArray(tools) ? tools : tools.tools || []).map((t) => t.name);
  put(el, rulesCard(data, names), offlineCard(), auditCard());
  loadAudit(true);
}

// ------------------------------------------------------------------ rules
function rulesCard(data, names) {
  const list = h('div.col.rules-list');
  const rules = data.rules || [];
  if (!rules.length) put(list, h('div.body-s.muted', 'No rules yet. Tools that need approval ask every time (in Ask mode).'));
  for (const r of rules) {
    const global = r.scope === 'global';
    const canDelete = !global || data.can_global;
    put(list, h('div.rules-row',
      h('span.rules-effect.' + r.effect, r.effect === 'deny' ? 'Deny' : 'Allow'),
      h('code.rules-tool', r.tool),
      h('code.rules-pat', { title: r.pattern }, r.pattern),
      global ? h('span.rules-badge', 'Everyone') : null,
      canDelete ? h('button.icon-btn', {
        title: 'Delete rule', 'aria-label': `Delete rule ${r.effect} ${r.tool} ${r.pattern}`,
        onclick: async () => {
          if (!(await confirmDialog({ title: 'Delete this rule?', message: `${r.effect} ${r.tool} ${r.pattern}`, confirm: 'Delete', danger: true }))) return;
          try { await api(`/api/rules/${r.id}${global ? '?scope=global' : ''}`, 'DELETE'); refresh(); } catch (e) { toastError(e); }
        },
      }, icon('delete')) : null));
  }
  let effect = 'allow', scope = 'account';
  const dl = h('datalist', { id: 'rules-tools' }, ...names.map((n) => h('option', { value: n })));
  const tool = h('input', { list: 'rules-tools', placeholder: 'run_command', 'aria-label': 'Tool name', value: 'run_command' });
  const pat = h('input', { placeholder: 'git status*', 'aria-label': 'Pattern' });
  const add = async () => {
    try {
      await api('/api/rules', 'POST', { effect, tool: tool.value.trim(), pattern: pat.value.trim(), scope });
      toast('Rule added'); refresh();
    } catch (e) { toastError(e); }
  };
  pat.addEventListener('keydown', (e) => { if (e.key === 'Enter') add(); });
  const form = h('div.rules-form',
    select([{ value: 'allow', label: 'Allow' }, { value: 'deny', label: 'Deny' }], effect, (v) => { effect = v; }),
    tool, dl, pat,
    data.can_global ? select([{ value: 'account', label: 'Just me' }, { value: 'global', label: 'Everyone' }], scope, (v) => { scope = v; }) : null,
    h('button.btn.tonal', { onclick: add }, icon('add'), 'Add'));
  return h('div.card.outlined.col.gap8', h('div.title-s', 'Permission rules'),
    h('div.body-s.muted',
      'A deny always wins, in every mode including Auto. An allow lets a tool run without asking in Ask mode; Plan mode stays read-only. ',
      'run_command: a glob on the command (git status*, npm test). Commands joined with ; && || | are allowed only when every part matches, ',
      'and never with $(…), backticks, redirection to a file or a sudo/env prefix the pattern does not spell out. ',
      'write_file / edit_file: an absolute folder (~/project); the path is resolved first. Other tools: pattern *.'),
    list, form);
}

// ------------------------------------------------------------------ offline
function offlineCard() {
  if (isServer() && !isAdmin()) return null;
  return h('div.card.outlined.col', h('div.title-s.row.gap8', icon('cloud_off'), 'Offline mode'),
    switchRow('Keep agents off the network', 'Leaves out web search, web fetch and MCP servers that are not on this machine. '
      + 'Shell commands and custom tool code can still reach the network.',
    !!(S.settings && S.settings.offline), (v) => patchSettings({ offline: v }, true)));
}

// ------------------------------------------------------------------ audit
function auditCard() {
  const f = audit.filters;
  const inp = (key, ph) => h('input', { placeholder: ph, 'aria-label': ph, value: f[key], onchange: (e) => { f[key] = e.target.value.trim(); loadAudit(true); } });
  const decisions = [{ value: '', label: 'Any decision' }, { value: 'allow', label: 'Allowed' }, { value: 'deny', label: 'Refused' },
    { value: 'deny_rule', label: 'Refused by a rule' }, { value: 'rule', label: 'Allowed by a rule' }, { value: 'auto', label: 'Auto mode' },
    { value: 'offline', label: 'Offline' }];
  const qs = () => new URLSearchParams(Object.entries(f).filter(([, v]) => v)).toString();
  return h('div.card.outlined.col.gap8',
    h('div.row.gap8.rules-head', h('div.title-s', 'Audit log'), h('span.grow'),
      h('button.btn.small.tonal', { onclick: () => downloadUrl('/api/audit/export' + (qs() ? '?' + qs() : '')) }, icon('download'), 'Export CSV')),
    h('div.rules-filters', icon('filter_list'), inp('tool', 'Tool'),
      select(decisions, f.decision, (v) => { f.decision = v; loadAudit(true); }), inp('session', 'Chat id')),
    h('div.rules-audit', h('div.muted', 'Loading…')),
    h('button.btn.text.rules-more', { hidden: true, onclick: () => loadAudit(false) }, 'Load more'));
}

const fmtTime = (ts) => new Date(ts * 1000).toLocaleString();

async function loadAudit(reset) {
  const el = box;
  if (reset) { audit.rows = []; audit.offset = 0; }
  const params = new URLSearchParams({ limit: PAGE, offset: audit.offset });
  for (const [k, v] of Object.entries(audit.filters)) if (v) params.set(k, v);
  let res;
  try { res = await api('/api/audit?' + params); } catch (e) { toastError(e); return; }
  if (el !== box || !el.isConnected) return;
  audit.rows.push(...res.rows); audit.offset += res.rows.length; audit.more = res.more;
  const wrap = el.querySelector('.rules-audit');
  wrap.textContent = '';
  if (!audit.rows.length) put(wrap, emptyState('history', 'Nothing recorded', 'Every tool action the agents take appears here.'));
  else {
    put(wrap, h('table.rules-table', h('thead', h('tr', ...['Time', 'Tool', 'Decision', 'Result', 'Arguments'].map((t) => h('th', t)))),
      h('tbody', ...audit.rows.map((r) => h('tr',
        h('td.nowrap', fmtTime(r.ts)), h('td', h('code', r.tool)),
        h('td', h('span.rules-effect.' + (r.decision === 'deny' ? 'deny' : 'allow'), r.decision), h('div.body-s.muted', r.how || '')),
        h('td.nowrap', r.decision === 'deny' ? '–' : `${r.ok ? 'ok' : 'error'} · ${r.duration}s · ${r.result_size} ch`),
        h('td.rules-args', { title: r.arguments }, r.arguments))))));
  }
  el.querySelector('.rules-more').hidden = !audit.more;
}
