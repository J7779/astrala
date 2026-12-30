// Settings → Management tools: the built-in `astrala_*` tools that let agents (and MCP clients) set up and run
// Astrala - per-area switches for the Code page's agent and for MCP, the limits, the role matrix (admins, server
// mode), a "Try it" box and the audit list. Backend: astrala/features/selftools.py, catalogue astrala/selftools.py.

import { h, icon, api } from '../core.js';
import { toast, toastError, confirmDialog, select, switchRow } from '../ui.js';
import { isAdvanced } from '../mode.js';
import { attempt, auditLog, card, filterRow, fmtTime, intro, keep, more, pill, rest, sectionView, settle } from './parts.js';

const PAGE = 50;
const LEVELS = ['off', 'read', 'write'];   // in order: each one includes those before it
const LEVEL_LABEL = { off: 'Off', read: 'Read', write: 'Read and change' };
const LIMITS = { per_run: 10, per_minute: 20, creates_per_day: 20 };   // the server's defaults
const filters = { tool: '', outcome: '', via: '' };
let st = null;

const view = sectionView({ cls: 'selftools-sec', css: ['selftools'], build });
export const section = { id: 'selftools', label: 'Management tools', icon: 'build', render: view.render, onMode: view.onMode };

async function build() {
  st = await api('/api/selftools/state');
  const log = activity();
  const limitsChanged = Object.entries(LIMITS).some(([k, v]) => st.limits && st.limits[k] !== v);
  return [
    intro('Let an agent set Astrala up for you: agents, knowledge, tests, schedules, models and conversations. It can never do more than your own role allows, ',
      'never reads API keys, secrets or security settings, and every change is recorded below.'),
    safety(), levelsCard('app'), levelsCard('mcp'),
    rest('selftools', st.roles && (st.admin || !st.server) ? [adminCard(), st.server || limitsChanged] : null, catalogue(), tryCard(log)),
    log.card];
}

const safety = () => more('selftools.safety', 'When it asks, and who never gets these tools', h('ul.body-s.muted.sp-list',
  h('li', 'In Ask mode every change shows an approval card first. Deleting, publishing and unloading models ask even in Auto mode.'),
  h('li', 'A custom agent gets a management tool only when you tick it by name in that agent\'s Tools tab (an agent set to "All enabled tools" never gets them).'),
  h('li', 'Never available to published agents, web keys, widgets, triggers, schedules or the network listener.')), { open: isAdvanced() });

// ------------------------------------------------------------------ what may be managed
function levelsCard(which) {
  const isApp = which === 'app';
  const who = isApp ? 'the Code page agent' : 'MCP clients';
  const rank = (level) => LEVELS.indexOf(level);
  const cap = (area) => (st.my_caps || {})[area] || 'off';
  const areas = Object.entries(st.areas);
  const save = async (levels) => { st.prefs = await api('/api/selftools/prefs', 'PUT', { [which]: levels }); };

  const pickers = areas.map(([area, label]) => {
    const sel = select(LEVELS.map((v) => ({ value: v, label: LEVEL_LABEL[v] + (rank(v) > rank(cap(area)) ? ' (not for your role)' : '') })), st.prefs[which][area], async (v) => {
      if (rank(v) > rank(cap(area))) toast(`Your role may use ${label} at most as "${LEVEL_LABEL[cap(area)]}".`, { error: true });
      else await attempt(() => save({ [area]: v }), `${label}: ${LEVEL_LABEL[v]}`);
      sync();
    }, 'input.dense');
    sel.setAttribute('aria-label', `${label} for ${who}`);
    sel.dataset.area = area;
    return h('div.selftools-level', h('span.grow', label), sel);
  });

  // One choice for every area. When the areas differ it says so, and `now` lists what is allowed.
  const now = h('div.body-s');
  const all = select([...LEVELS.map((v) => ({ value: v, label: LEVEL_LABEL[v] })), { value: 'mixed', label: 'Varies by area' }], 'off', async (v) => {
    if (v === 'mixed') byArea.open = true;
    else if (isApp || v !== 'write' || await confirmDialog({ title: 'Let MCP clients change everything?', danger: true, confirm: 'Allow changes',
      message: 'Every program that uses your personal API key can then change every area without an approval card.' })) {
      await attempt(() => save(Object.fromEntries(areas.map(([area]) => [area, rank(v) > rank(cap(area)) ? cap(area) : v]))), `All areas: ${LEVEL_LABEL[v]}`);
    }
    sync();
  }, 'input.dense');
  all.setAttribute('aria-label', `Every area for ${who}`);
  const common = () => { const used = new Set(areas.map(([area]) => st.prefs[which][area])); return used.size === 1 ? [...used][0] : 'mixed'; };
  function sync() {
    all.value = common();
    const named = (level) => areas.filter(([area]) => st.prefs[which][area] === level).map(([, label]) => label).join(', ');
    now.hidden = all.value !== 'mixed';
    now.textContent = ['read', 'write'].filter(named).map((level) => `${LEVEL_LABEL[level]}: ${named(level)}`).join(' · ');
    for (const p of pickers) { const sel = p.querySelector('select'); sel.value = st.prefs[which][sel.dataset.area]; }
  }
  const byArea = more(`selftools.${which}`, 'Choose by area', h('div.selftools-levels', pickers), { open: isAdvanced() });
  sync();

  const locked = st.server && !st.admin;
  const destructive = isApp ? null : switchRow('Allow destructive tools over MCP',
    'Deleting agents, knowledge bases and conversations, publishing, unloading models. MCP clients cannot show Astrala\'s approval cards.' + (locked ? ' Administrators only.' : ''),
    !!st.prefs.mcp_destructive, async (on) => {
      if (!(await attempt(async () => { st.prefs = await api('/api/selftools/prefs', 'PUT', { mcp_destructive: on }); },
        on ? 'Destructive tools allowed over MCP' : 'Destructive tools off over MCP'))) view.refresh();
    }, { disabled: locked });
  return card({ title: isApp ? 'Code page agent' : 'MCP clients (Astrala\'s MCP server)', action: all,
    sub: isApp ? 'What the Code page\'s built-in agent may manage. Off by default.'
      : 'What programs using your personal API key may manage, once Settings → MCP extras turns the server on. Their changes run without an approval card.' }, now, byArea, destructive);
}

function adminCard() {
  const roles = st.roles || {};
  const names = Object.keys(roles);
  const roleSelect = (role, area, label) => {
    const sel = select(LEVELS.map((v) => ({ value: v, label: LEVEL_LABEL[v] })), roles[role][area], async (v) => {
      await attempt(async () => { st.roles = (await api('/api/selftools/admin', 'PUT', { roles: { [role]: { [area]: v } } })).roles; }, `${role}: ${label} → ${LEVEL_LABEL[v]}`);
      sel.value = st.roles[role][area];
    }, 'input.dense');
    sel.setAttribute('aria-label', `${label} for role ${role}`);
    return h('td', sel);
  };
  const inputs = {};
  const num = (k, label) => { inputs[k] = keep(`limits.${k}`, h('input.input.dense', { type: 'number', min: 1, value: st.limits[k], 'aria-label': label })); return h('label.selftools-limit', h('span', label), inputs[k]); };
  const save = async () => {
    const body = {}; for (const [k, el] of Object.entries(inputs)) body[k] = parseInt(el.value, 10);
    if (!(await attempt(async () => { st.limits = (await api('/api/selftools/admin', 'PUT', { limits: body })).limits; }, 'Limits saved'))) return;
    for (const [k, el] of Object.entries(inputs)) el.value = st.limits[k];
    settle(view.root, 'limits.');
  };
  return card({ title: st.server ? 'Roles and limits' : 'Limits',
    sub: st.server ? 'Which roles may use which areas (everyone stays inside their own role\'s rights; users only ever see their own data).' : 'How much these tools may change before they have to stop.' },
  st.server ? h('div.sp-table-wrap', h('table.sp-table.selftools-roles', h('thead', h('tr', h('th', { scope: 'col' }, 'Area'), names.map((r) => h('th', { scope: 'col' }, r)))),
    h('tbody', Object.entries(st.areas).map(([area, label]) => h('tr', h('td', label), names.map((role) => roleSelect(role, area, label))))))) : null,
  h('div.selftools-limits', num('per_run', 'Changes per run'), num('per_minute', 'Changes per minute'), num('creates_per_day', 'Agents / knowledge bases created per day'),
    h('button.btn.small.tonal', { onclick: save }, 'Save limits')));
}

// ------------------------------------------------------------------ the tools themselves
function catalogue() {
  const tool = (t) => h('div.selftools-tool' + (t.available && t.role_ok ? '' : '.off'),
    h('code', t.name), h('span.grow.body-s', t.description),
    h('span.chip.small.static' + (t.mutating ? '.warn' : ''), t.always_ask ? 'always asks' : t.mutating ? 'asks' : 'read'),
    t.min_role !== 'user' ? h('span.chip.small.static', t.min_role) : null,
    !t.available ? h('span.chip.small.static', 'feature off') : null);
  return h('div.card.outlined', more('selftools.all', `All ${st.tools.length} tools`,
    Object.entries(st.areas).map(([area, label]) => h('div.col.gap4', h('div.label-l', label), st.tools.filter((t) => t.area === area).map(tool)))));
}

function tryCard(log) {
  const usable = st.tools.filter((t) => t.available && t.role_ok);
  const pick = keep('try.tool', select(usable.map((t) => ({ value: t.name, label: `${t.title} (${t.name})` })), usable[0] && usable[0].name, null, 'input.dense.sp-wide'));
  pick.setAttribute('aria-label', 'Tool to run');
  const args = keep('try.args', h('textarea.input.mono', { rows: 3, placeholder: '{"agent": "My agent"}', 'aria-label': 'Arguments (JSON)', spellcheck: 'false' }));
  const out = h('pre.selftools-out', { hidden: true, 'aria-live': 'polite' });
  const run = async () => {
    const t = usable.find((x) => x.name === pick.value);
    if (!t) return;
    let a = {};
    try { a = args.value.trim() ? JSON.parse(args.value) : {}; } catch { toast('The arguments must be JSON, e.g. {"agent": "My agent"}', { error: true }); return; }
    const confirm = t.mutating && await confirmDialog({ title: `Run ${t.title}?`, message: `This changes something: ${t.name} ${JSON.stringify(a)}`, confirm: 'Run', danger: t.always_ask });
    if (t.mutating && !confirm) return;
    try {
      const r = await api('/api/selftools/try', 'POST', { tool: t.name, args: a, confirm });
      out.hidden = false; out.textContent = (r.ok ? '' : 'Not done: ') + r.result;
      out.classList.toggle('err', !r.ok);
      log.load(true);
    } catch (e) { toastError(e); }
  };
  return card({ title: 'Try it', sub: 'Run one tool by hand, as yourself. Changes ask for confirmation.' },
    h('div.selftools-try.sp-line', pick, h('button.btn.small.filled', { onclick: run }, icon('play_arrow'), 'Run')), args, out);
}

// ------------------------------------------------------------------ activity
const OUTCOME = { ok: 'Done', denied: 'Declined', refused: 'Refused', error: 'Failed' };
const VIA = { tool: 'Agent', mcp: 'MCP', try: 'Try it' };

function activity() {
  const log = auditLog({ cls: 'selftools', url: '/api/selftools/audit', page: PAGE, filters, hasMore: (res) => res.rows.length === PAGE,
    empty: ['Nothing yet', 'Every management action (done, declined or refused) appears here.'],
    columns: (res) => ['When', res.all_accounts ? 'Account' : null, 'Source', 'Tool', 'Target', 'Outcome', 'Summary'].filter(Boolean),
    row: (r, res) => [h('td.nowrap', fmtTime(r.ts)), res.all_accounts ? h('td', r.user_id) : null, h('td', VIA[r.via] || r.via),
      h('td', h('code', r.tool)), h('td.sp-cut', { title: r.target || '' }, r.target || ''),
      h('td', pill(OUTCOME[r.outcome] || r.outcome, r.outcome === 'ok')), h('td.sp-cut', { title: r.summary || '' }, r.summary || '')] });
  const pick = (key, label, any, names) => {
    const sel = select([{ value: '', label: any }, ...Object.entries(names).map(([value, text]) => ({ value, label: text }))], filters[key], (v) => { filters[key] = v; log.load(true); }, 'input.dense');
    sel.setAttribute('aria-label', label);
    return sel;
  };
  const tool = h('input.input.dense', { type: 'text', placeholder: 'Tool', 'aria-label': 'Filter by tool', value: filters.tool, onchange: (e) => { filters.tool = e.target.value.trim(); log.load(true); } });
  log.load(true);
  return { load: log.load, card: card({ title: st.server && st.admin ? 'Activity (every account)' : 'Activity' },
    filterRow(filters, tool, pick('outcome', 'Filter by outcome', 'Any outcome', OUTCOME), pick('via', 'Filter by source', 'Any source', VIA)), log.nodes) };
}
