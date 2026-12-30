// Settings → MCP extras: Astrala as an MCP server (per account), local (stdio) MCP servers, tool pinning and
// untrusted-description flags, per-server limits, agent tools (browser, code interpreter).
// Backend: astrala/features/mcpx.py (/api/mcpx/*, /v1/mcp).

import { h, icon, api, copyText } from '../core.js';
import { toast, toastError, field, switchRow, dialog, emptyState } from '../ui.js';
import { isAdvanced } from '../mode.js';
import { attempt, card, fmtTime, iconBtn, intro, keep, more, removeBtn, rest, sectionView, settle } from './parts.js';

const TIMEOUT = 120; const MAX_OUTPUT = 50000;   // the server's defaults
let timer = 0;

const view = sectionView({ cls: 'mcpx', css: ['mcpx'], build });
export const section = { id: 'mcpx', label: 'MCP extras', icon: 'extension', render: view.render, onMode: view.onMode };

async function build() {
  clearTimeout(timer);
  const st = await api('/api/mcpx/state');
  if ((st.stdio || []).some((s) => s.status === 'starting' || s.status === 'restarting')) timer = setTimeout(() => { if (view.root && view.root.isConnected) view.refresh(); }, 1500);
  const lead = intro('MCP is a common way for AI apps to share tools. Let other apps use Astrala', st.is_admin ? ', or run tool servers on this computer.' : '.');
  if (!st.is_admin) return [lead, serveCard(st)];
  const attention = st.changed.length || flagged(st).length;
  const limited = (st.servers || []).some((s) => s.timeout !== TIMEOUT || s.max_output !== MAX_OUTPUT);
  return [lead, attention ? pinsCard(st) : null, serveCard(st), stdioCard(st),
    rest('mcpx', [toolsCard(st), st.settings.browser || st.settings.interpreter_server], attention ? null : pinsCard(st), [limitsCard(st), limited])];
}

/** Do something, then show the new state. What is typed in a form stays unless `clears` says it was saved. */
const run = async (fn, done, { clears = false } = {}) => { const ok = await attempt(fn, done); view.refresh({ keepInput: !(ok && clears) }); };

// ---------------------------------------------------------------- Astrala as an MCP server
function serveCard(st) {
  const s = st.serve;
  const on = s.all_tools.filter((t) => s.tools.includes(t.name)).length;
  const checks = h('div.mcpx-checks', s.all_tools.map((t) => h('label.mcpx-check',
    h('input', { type: 'checkbox', checked: s.tools.includes(t.name), 'aria-label': t.name, onchange: (e) => {
      const next = e.target.checked ? [...s.tools, t.name] : s.tools.filter((x) => x !== t.name);
      run(() => api('/api/mcpx/serve', 'PUT', { tools: next }));
    } }), h('span', h('code', t.name), ' ', h('span.muted', t.description)))));
  const snippet = (label, text) => h('div.mcpx-snippet', h('div.row.gap8', h('span.label-m', label),
    iconBtn('content_copy', `Copy ${label} configuration`, () => { copyText(text); toast('Copied'); })), h('pre.plain', text));
  return card({ title: 'Astrala as an MCP server', part: 'serve',
    sub: 'Let apps such as Claude, Cursor or VS Code use your local models, agents and knowledge bases. Every call needs one of your personal API keys and acts as you only.' },
  switchRow('Answer MCP clients', s.enabled ? `Endpoint: ${s.snippets.url}` : 'Off', s.enabled,
    (v) => run(() => api('/api/mcpx/serve', 'PUT', { enabled: v }), v ? 'MCP server on' : 'MCP server off'), { label: 'Answer MCP clients' }),
  s.enabled ? [
    more('serve.config', 'Client configuration', [
      h('p.body-s.muted.sp-sub', 'Replace ak_YOUR_KEY with a key from Settings → API keys. Claude Desktop starts the astrala-mcp-stdio program that ships inside Astrala.app.'),
      snippet('Claude Code', s.snippets.claude_code), snippet('Claude Desktop', s.snippets.claude_desktop), snippet('Cursor', s.snippets.cursor), snippet('VS Code', s.snippets.vscode)]),
    more('serve.tools', `Tools clients may use (${on} of ${s.all_tools.length})`, checks, { open: isAdvanced() }),
    h('div', h('button.btn.text', { onclick: showCalls }, icon('history'), 'Recent calls'))] : null);
}

async function showCalls() {
  let rows = [];
  try { rows = (await api('/api/mcpx/serve')).audit; } catch (e) { toastError(e); return; }
  dialog({ title: 'Recent MCP calls', iconName: 'history', body: rows.length ? h('ul.mcpx-audit', rows.slice(0, 50).map((r) => h('li',
    icon(r.ok ? 'check_circle' : 'error', 's16'), r.ok ? null : h('span.mcpx-err', 'Failed'), h('span', fmtTime(r.ts)), h('code', r.tool || r.method), r.detail ? h('span.muted', r.detail) : null)))
    : emptyState('history', 'No calls yet', 'Calls appear here once an app that you set up uses Astrala.') });
}

// ---------------------------------------------------------------- agent tools (admin)
function toolsCard(st) {
  const set = (patch) => run(() => api('/api/mcpx/admin/settings', 'PUT', patch));
  return card({ title: 'Agent tools', part: 'tools', sub: 'Extra tools for chats and agents. Each one can also be switched off in Settings → Tools and permissions.' },
    switchRow('Browser for every chat', st.browser.available ? 'Off: only agents that list "browser_open" in their tools get it.' : 'Playwright is not installed.',
      st.settings.browser, (on) => set({ browser: on }), { label: 'Browser for every chat', disabled: !st.browser.available }),
    st.mode === 'local' ? h('p.body-s.muted.sp-sub', st.interpreter.available ? 'Code interpreter: on (sandboxed; asks before each run in Ask mode). Screenshot and clipboard tools ask every time and are left out in Auto mode.' : st.interpreter.why)
      : switchRow('Code interpreter on this server', st.interpreter.available ? 'Sandboxed JavaScript for data analysis; only roles granted "javascript_run" get it.' : st.interpreter.why,
        st.settings.interpreter_server, (on) => set({ interpreter_server: on }), { label: 'Code interpreter on this server', disabled: !st.interpreter.available }));
}

// ---------------------------------------------------------------- stdio servers (admin)
const lines = (t) => t.split('\n').map((x) => x.trim()).filter(Boolean);
function pairs(t) {
  const out = {};
  for (const l of lines(t)) { const i = l.indexOf('='); if (i > 0) out[l.slice(0, i).trim()] = l.slice(i + 1); }
  return out;
}

function stdioCard(st) {
  const about = { title: 'Local MCP servers', part: 'stdio', sub: 'Programs on this computer that give chats more tools. They run with Astrala\'s permissions (not sandboxed): add only programs you trust.' };
  if (!st.stdio_allowed) return card(about, h('div.banner.info', icon('info'), h('div', 'Local MCP servers are off on this deployment (tools.allow_stdio_mcp in astrala.toml).')));
  return card(about, h('div.mcpx-list', st.stdio.length ? st.stdio.map(serverRow) : h('p.body-s.muted.sp-sub', 'None yet. Add one below; there are suggestions to start from.')), addServer(st.catalog));
}

function serverRow(s) {
  const ok = s.status === 'connected';
  const act = (verb) => () => run(() => api(`/api/mcpx/stdio/${s.name}/${verb}`, 'POST', {}));
  return h('div.mcpx-row', { 'data-server': s.name },
    h('span.mcpx-dot.' + (ok ? 'ok' : s.status === 'stopped' ? 'off' : 'bad'), { 'aria-hidden': 'true' }),
    h('div.mcpx-row-main', h('div', h('strong', s.name), ' ', h('span.muted', `${s.status}${ok ? ` · ${s.tools.length} tool${s.tools.length === 1 ? '' : 's'}` : ''}${s.restarts ? ` · ${s.restarts} restarts` : ''}`)),
      h('code.mcpx-cmd', [s.command, ...s.args].join(' ')), s.error ? h('div.mcpx-err.body-s', { role: 'alert' }, s.error) : null),
    h('div.mcpx-actions',
      s.enabled ? iconBtn('stop', `Stop ${s.name}`, act('stop'), { title: 'Stop' }) : iconBtn('play_arrow', `Start ${s.name}`, act('start'), { title: 'Start' }),
      iconBtn('restart_alt', `Restart ${s.name}`, act('restart'), { title: 'Restart' }),
      iconBtn('article', `Log of ${s.name}`, () => showLog(s.name), { title: 'Log' }),
      removeBtn(`Remove ${s.name}`, { title: `Remove ${s.name}?`, message: 'The program is stopped and its settings removed.', confirm: 'Remove' },
        async () => { await api(`/api/mcpx/stdio/${s.name}`, 'DELETE'); view.refresh(); }, { title: 'Remove' })));
}

function addServer(catalog) {
  const name = keep('add.name', h('input', { type: 'text', placeholder: 'my-server', spellcheck: 'false', 'aria-label': 'Server name' }));
  const cmd = keep('add.command', h('input', { type: 'text', placeholder: 'npx', spellcheck: 'false', 'aria-label': 'Command' }));
  const args = keep('add.args', h('textarea', { rows: 3, placeholder: 'One argument per line', spellcheck: 'false', 'aria-label': 'Arguments' }));
  const env = keep('add.env', h('textarea', { rows: 2, placeholder: 'NAME=value (one per line; {{secret:NAME}} uses a stored secret)', spellcheck: 'false', 'aria-label': 'Environment' }));
  const sec = keep('add.secret', h('textarea', { rows: 2, placeholder: 'TOKEN=value (stored encrypted, never shown again)', spellcheck: 'false', autocomplete: 'off', 'aria-label': 'Secret environment' }));
  const fill = (c) => { name.value = c.name; cmd.value = c.command; args.value = (c.args || []).join('\n'); env.value = Object.entries(c.env || {}).map(([k, v]) => `${k}=${v}`).join('\n'); name.focus(); };
  const add = () => run(async () => {
    await api('/api/mcpx/stdio', 'POST', { name: name.value, command: cmd.value, args: lines(args.value), env: pairs(env.value), secret_env: pairs(sec.value) });
    sec.value = '';
  }, 'Server added', { clears: true });
  return more('add', 'Add a local server', [
    h('div.mcpx-list', h('div.label-m', 'Suggestions (nothing is installed or run until you add it)'),
      catalog.map((c) => h('div.mcpx-row', h('div.mcpx-row-main', h('strong', c.name), h('div.body-s.muted', c.what),
        h('code.mcpx-cmd', [c.command, ...c.args].join(' '))), h('button.btn.text', { onclick: () => fill(c), 'aria-label': `Use ${c.name} suggestion` }, 'Use')))),
    field('Name', name), field('Command', cmd, 'The program only - no shell. Each argument goes on its own line below.'),
    field('Arguments', args), field('Environment', env), field('Secret environment', sec),
    h('div', h('button.btn.filled', { onclick: add }, icon('add'), 'Add and start'))]);
}

async function showLog(name) {
  let text = '';
  try { text = (await api(`/api/mcpx/stdio/${name}/log`)).log; } catch (e) { toastError(e); return; }
  dialog({ title: `Log: ${name}`, iconName: 'article', size: 'wide', body: h('pre.plain.mcpx-log', text || '(empty)') });
}

// ---------------------------------------------------------------- pinning and flags (admin)
const flagged = (st) => (st.tools || []).filter((t) => t.flags && t.flags.length);

function pinsCard(st) {
  const suspicious = flagged(st);
  const row = (iconName, head, text, cls, action) => h('div.mcpx-row' + cls, icon(iconName), h('div.mcpx-row-main', head, h('div.body-s.mcpx-untrusted', text)), action || null);
  return card({ title: 'Tool definitions', part: 'pins',
    sub: 'Each MCP tool\'s definition is remembered when first seen. If a server changes it later, the tool is withheld until you approve the new definition. Descriptions are untrusted text from the server.' },
  st.changed.length || suspicious.length ? null : h('p.body-s.muted.sp-sub', 'No changed or flagged tools.'),
  st.changed.map((c) => row('gpp_maybe', h('div', h('strong', `${c.server} / ${c.tool}`), ' ', h('span.muted', 'changed its definition')), c.pending_desc || '(no description)', '.mcpx-changed',
    h('button.btn.tonal', { onclick: () => run(() => api('/api/mcpx/pins/approve', 'POST', { server: c.server, tool: c.tool }), 'Approved'), 'aria-label': `Approve new definition of ${c.tool}` }, 'Approve'))),
  suspicious.map((t) => row('flag', h('div', h('code', t.name), ' ', h('span.mcpx-flags', t.flags.map((f) => h('span.mcpx-flag', f.replace('_', ' '))))), t.description, '')));
}

function limitsCard(st) {
  if (!st.servers || !st.servers.length) return null;
  return card({ title: 'Per-server limits', part: 'limits', sub: 'How long a tool call may take and how much of its output the model sees.' }, st.servers.map((s) => {
    const key = `limit.${s.name}.`;
    const t = keep(key + 'timeout', h('input.input.dense', { type: 'number', min: 1, max: 900, value: s.timeout, 'aria-label': `Timeout for ${s.name}` }));
    const m = keep(key + 'output', h('input.input.dense', { type: 'number', min: 1000, max: 400000, step: 1000, value: s.max_output, 'aria-label': `Output cap for ${s.name}` }));
    const save = () => run(async () => { await api(`/api/mcpx/servers/${s.name}/options`, 'PUT', { timeout: Number(t.value), max_output: Number(m.value) }); settle(view.root, key); }, 'Saved');
    return h('div.mcpx-row', h('div.mcpx-row-main', h('span', h('strong', s.name), h('span.muted', ` ${s.transport}`))),
      h('label.mcpx-num', 'seconds', t), h('label.mcpx-num', 'characters', m), h('button.btn.text', { onclick: save, 'aria-label': `Save limits for ${s.name}` }, 'Save'));
  }));
}
