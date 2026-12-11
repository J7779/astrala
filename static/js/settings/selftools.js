// Settings → Management tools: the built-in `astrala_*` tools that let agents (and MCP clients) set up and run
// Astrala - per-area switches for the Code page's agent and for MCP, the limits, the role matrix (admins, server
// mode), a "Try it" box and the audit list. Backend: astrala/features/selftools.py, catalogue astrala/selftools.py.

import { h, icon, api, put, loadCss } from '../core.js';
import { toast, toastError, confirmDialog, select, switchRow, emptyState } from '../ui.js';

const PAGE = 50;
let box = null;
let st = null;
let audit = { rows: [], offset: 0, more: false, filters: { tool: '', outcome: '', via: '' } };

export const section = {
  id: 'selftools', label: 'Management tools', icon: 'build',
  render() {
    loadCss('/static/css/selftools.css');
    box = h('div.col.gap16.selftools-sec', h('div.muted', 'Loading…'));
    refresh();
    return box;
  },
};

async function refresh() {
  const el = box;
  try { st = await api('/api/selftools/state'); } catch (e) { toastError(e); return; }
  if (el !== box || !el.isConnected) return;
  el.textContent = '';
  put(el, introCard(), levelsCard('app'), levelsCard('mcp'), st.roles && (st.admin || !st.server) ? adminCard() : null,
    catalogueCard(), tryCard(), auditCard());
  loadAudit(true);
}

const LEVEL_LABEL = { off: 'Off', read: 'Read', write: 'Read and change' };
const RANK = { off: 0, read: 1, write: 2 };

function introCard() {
  return h('div.card.outlined.col.gap8',
    h('div.title-s', 'Agents that manage Astrala'),
    h('div.body-m', 'These built-in tools let an agent set Astrala up for you: create and configure agents, add knowledge, ',
      'run tests, schedule work, load models, tidy conversations. They can never do more than your own role allows, ',
      'never read API keys, secrets or security settings, and every change is recorded below.'),
    h('ul.body-s.muted.selftools-rules',
      h('li', 'A custom agent gets a management tool only when you tick it by name in that agent\'s Tools tab (an agent set to "All enabled tools" never gets them).'),
      h('li', 'The Code page\'s own agent uses the areas you switch on below.'),
      h('li', 'In Ask mode every change shows an approval card first. Deleting, publishing and unloading models ask even in Auto mode.'),
      h('li', 'Never available to published agents, web keys, widgets, triggers, schedules or the network listener.')));
}

function levelsCard(which) {
  const isApp = which === 'app';
  const cur = st.prefs[which];
  const rows = Object.entries(st.areas).map(([area, label]) => {
    const cap = (st.my_caps || {})[area] || 'off';
    const opts = ['off', 'read', 'write'].map((v) => ({ value: v, label: LEVEL_LABEL[v] + (RANK[v] > RANK[cap] ? ' (not for your role)' : '') }));
    const sel = select(opts, cur[area], async (v) => {
      if (RANK[v] > RANK[cap]) { toast(`Your role may use ${label} at most as "${LEVEL_LABEL[cap]}".`, { error: true }); sel.value = cur[area]; return; }
      try { st.prefs = await api('/api/selftools/prefs', 'PUT', { [which]: { [area]: v } }); cur[area] = v; toast(`${label}: ${LEVEL_LABEL[v]}`); } catch (e) { toastError(e); sel.value = cur[area]; }
    });
    sel.setAttribute('aria-label', `${label} for ${isApp ? 'the Code page agent' : 'MCP clients'}`);
    sel.dataset.area = area;
    return h('div.selftools-level', h('span.grow', label), sel);
  });
  const extra = isApp ? null : switchRow('Allow destructive tools over MCP',
    'Deleting agents, knowledge bases and conversations, publishing, unloading models. MCP clients cannot show Astrala\'s approval cards.' +
    (st.server && !st.admin ? ' Administrators only.' : ''),
    !!st.prefs.mcp_destructive, async (on) => {
      try { st.prefs = await api('/api/selftools/prefs', 'PUT', { mcp_destructive: on }); toast(on ? 'Destructive tools allowed over MCP' : 'Destructive tools off over MCP'); } catch (e) { toastError(e); refresh(); }
    }, { disabled: st.server && !st.admin });
  return h('div.card.outlined.col.gap8', { dataset: { which } },
    h('div.title-s', isApp ? 'Code page agent' : 'MCP clients (Astrala\'s MCP server)'),
    h('div.body-s.muted', isApp ? 'What the Code page\'s built-in agent may manage. Off by default.'
      : 'What external MCP clients using your personal API key may manage (Settings → MCP extras turns the server on). Changes over MCP run without an approval card, so they need "Read and change" here.'),
    h('div.selftools-levels', ...rows), extra);
}

function adminCard() {
  const roles = st.roles || {};
  const head = h('tr', h('th', 'Area'), ...Object.keys(roles).map((r) => h('th', r)));
  const body = Object.entries(st.areas).map(([area, label]) => h('tr', h('td', label), ...Object.keys(roles).map((role) => {
    const sel = select(['off', 'read', 'write'].map((v) => ({ value: v, label: LEVEL_LABEL[v] })), roles[role][area], async (v) => {
      try { const r = await api('/api/selftools/admin', 'PUT', { roles: { [role]: { [area]: v } } }); st.roles = r.roles; toast(`${role}: ${label} → ${LEVEL_LABEL[v]}`); } catch (e) { toastError(e); }
    });
    sel.setAttribute('aria-label', `${label} for role ${role}`);
    return h('td', sel);
  })));
  const lim = st.limits;
  const inputs = {};
  const num = (k, label) => { inputs[k] = h('input', { type: 'number', min: 1, value: lim[k], 'aria-label': label }); return h('label.selftools-limit', h('span', label), inputs[k]); };
  return h('div.card.outlined.col.gap8',
    h('div.title-s', 'Roles and limits'),
    st.server ? h('div.body-s.muted', 'Which roles may use which areas (everyone stays inside their own role\'s rights; users only ever see their own data).') : null,
    st.server ? h('div.selftools-table-wrap', h('table.selftools-table', h('thead', head), h('tbody', ...body))) : null,
    h('div.selftools-limits', num('per_run', 'Changes per run'), num('per_minute', 'Changes per minute'), num('creates_per_day', 'Agents / knowledge bases created per day'),
      h('button.btn.small.tonal', { onclick: async () => {
        const body = {}; for (const [k, el] of Object.entries(inputs)) body[k] = parseInt(el.value, 10);
        try { st.limits = (await api('/api/selftools/admin', 'PUT', { limits: body })).limits; toast('Limits saved'); } catch (e) { toastError(e); }
      } }, 'Save limits')));
}

function catalogueCard() {
  const byArea = {};
  for (const t of st.tools) (byArea[t.area] = byArea[t.area] || []).push(t);
  const groups = Object.entries(st.areas).map(([area, label]) => h('div.col.gap4',
    h('div.label-l', label),
    ...(byArea[area] || []).map((t) => h('div.selftools-tool' + (t.available && t.role_ok ? '' : '.off'),
      h('code', t.name), h('span.grow.body-s', t.description),
      h('span.chip.small.static' + (t.mutating ? '.warn' : ''), t.always_ask ? 'always asks' : t.mutating ? 'asks' : 'read'),
      t.min_role !== 'user' ? h('span.chip.small.static', t.min_role) : null,
      !t.available ? h('span.chip.small.static', 'feature off') : null))));
  return h('details.card.outlined.selftools-cat', h('summary.title-s', `All ${st.tools.length} tools`), h('div.col.gap12', ...groups));
}

function tryCard() {
  const usable = st.tools.filter((t) => t.available && t.role_ok);
  const pick = select(usable.map((t) => ({ value: t.name, label: `${t.title} (${t.name})` })), usable[0] && usable[0].name, () => {});
  pick.setAttribute('aria-label', 'Tool to run');
  const args = h('textarea.selftools-args', { rows: 3, placeholder: '{"agent": "My agent"}', 'aria-label': 'Arguments (JSON)', spellcheck: false });
  const out = h('pre.selftools-out', { hidden: true, 'aria-live': 'polite' });
  const run = async () => {
    const t = usable.find((x) => x.name === pick.value);
    if (!t) return;
    let a = {};
    try { a = args.value.trim() ? JSON.parse(args.value) : {}; } catch { toast('The arguments must be JSON, e.g. {"agent": "My agent"}', { error: true }); return; }
    let confirm = false;
    if (t.mutating) {
      confirm = await confirmDialog({ title: `Run ${t.title}?`, message: `This changes something: ${t.name} ${JSON.stringify(a)}`, confirm: 'Run', danger: t.always_ask });
      if (!confirm) return;
    }
    try {
      const r = await api('/api/selftools/try', 'POST', { tool: t.name, args: a, confirm });
      out.hidden = false; out.textContent = (r.ok ? '' : 'Not done: ') + r.result;
      out.classList.toggle('err', !r.ok);
      loadAudit(true);
    } catch (e) { toastError(e); }
  };
  return h('div.card.outlined.col.gap8',
    h('div.title-s', 'Try it'),
    h('div.body-s.muted', 'Run one tool by hand, as yourself. Changes ask for confirmation.'),
    h('div.selftools-try', pick, h('button.btn.small.filled', { onclick: run }, icon('play_arrow'), 'Run')),
    args, out);
}

function auditCard() {
  const f = audit.filters;
  const inp = h('input', { placeholder: 'Tool', 'aria-label': 'Filter by tool', value: f.tool, onchange: (e) => { f.tool = e.target.value.trim(); loadAudit(true); } });
  const outcome = select([{ value: '', label: 'Any outcome' }, { value: 'ok', label: 'Done' }, { value: 'denied', label: 'Declined' },
    { value: 'refused', label: 'Refused' }, { value: 'error', label: 'Failed' }], f.outcome, (v) => { f.outcome = v; loadAudit(true); });
  outcome.setAttribute('aria-label', 'Filter by outcome');
  const via = select([{ value: '', label: 'Any source' }, { value: 'tool', label: 'Agent' }, { value: 'mcp', label: 'MCP' }, { value: 'try', label: 'Try it' }],
    f.via, (v) => { f.via = v; loadAudit(true); });
  via.setAttribute('aria-label', 'Filter by source');
  return h('div.card.outlined.col.gap8',
    h('div.title-s', st.server && st.admin ? 'Activity (every account)' : 'Activity'),
    h('div.selftools-filters', icon('filter_list'), inp, outcome, via),
    h('div.selftools-audit', h('div.muted', 'Loading…')),
    h('button.btn.text.selftools-more', { hidden: true, onclick: () => loadAudit(false) }, 'Load more'));
}

const fmtTime = (ts) => new Date(ts * 1000).toLocaleString();
const OUTCOME = { ok: 'Done', denied: 'Declined', refused: 'Refused', error: 'Failed' };
const VIA = { tool: 'Agent', mcp: 'MCP', try: 'Try it' };

async function loadAudit(reset) {
  const el = box;
  if (!el) return;
  if (reset) { audit.rows = []; audit.offset = 0; }
  const params = new URLSearchParams({ limit: PAGE, offset: audit.offset });
  for (const [k, v] of Object.entries(audit.filters)) if (v) params.set(k, v);
  let res;
  try { res = await api('/api/selftools/audit?' + params); } catch (e) { toastError(e); return; }
  if (el !== box || !el.isConnected) return;
  audit.rows.push(...res.rows); audit.offset += res.rows.length; audit.more = res.rows.length === PAGE;
  const wrap = el.querySelector('.selftools-audit');
  if (!wrap) return;
  wrap.textContent = '';
  if (!audit.rows.length) put(wrap, emptyState('history', 'Nothing yet', 'Every management action (done, declined or refused) appears here.'));
  else {
    put(wrap, h('table.selftools-table',
      h('thead', h('tr', h('th', 'When'), res.all_accounts ? h('th', 'Account') : null, h('th', 'Source'), h('th', 'Tool'), h('th', 'Target'), h('th', 'Outcome'), h('th', 'Summary'))),
      h('tbody', ...audit.rows.map((r) => h('tr',
        h('td.nowrap', fmtTime(r.ts)), res.all_accounts ? h('td', r.user_id) : null, h('td', VIA[r.via] || r.via),
        h('td', h('code', r.tool)), h('td.selftools-target', r.target || ''),
        h('td', h('span.selftools-outcome.' + r.outcome, OUTCOME[r.outcome] || r.outcome)), h('td.selftools-sum', { title: r.summary || '' }, r.summary || ''))))));
  }
  const more = el.querySelector('.selftools-more');
  if (more) more.hidden = !audit.more;
}
