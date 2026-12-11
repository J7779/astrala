// Settings → MCP extras: Astrala as an MCP server (per account), local (stdio) MCP servers, tool pinning and
// untrusted-description flags, per-server limits, agent tools (browser, code interpreter).
// Backend: astrala/features/mcpx.py (/api/mcpx/*, /v1/mcp).

import { h, icon, api, put, loadCss, copyText } from '../core.js';
import { toast, toastError, field, switchRow, confirmDialog, dialog } from '../ui.js';

let box = null;
let timer = 0;

export const section = {
  id: 'mcpx', label: 'MCP extras', icon: 'extension',
  render() {
    loadCss('/static/css/mcpx.css');
    box = h('div.col.gap16.mcpx', h('div.muted', 'Loading…'));
    refresh();
    return box;
  },
};

async function refresh() {
  clearTimeout(timer);
  const el = box;
  let st;
  try { st = await api('/api/mcpx/state'); } catch (e) { if (el && el.isConnected) { el.textContent = ''; put(el, h('div.banner.err', icon('error'), h('div', e.message))); } return; }
  if (el !== box || !el.isConnected) return;
  el.textContent = '';
  put(el, serveSection(st));
  if (st.is_admin) put(el, toolsSection(st), stdioSection(st), pinsSection(st), serversSection(st));
  if ((st.stdio || []).some((s) => s.status === 'starting' || s.status === 'restarting')) timer = setTimeout(() => { if (box && box.isConnected) refresh(); }, 1500);
}

const run = async (fn, okMsg) => { try { await fn(); if (okMsg) toast(okMsg); } catch (e) { toastError(e); } refresh(); };
const heading = (text, sub) => h('div.mcpx-head', h('h3.title-s', text), sub ? h('p.body-s.muted', sub) : null);

// ---------------------------------------------------------------- Astrala as an MCP server
function serveSection(st) {
  const s = st.serve;
  const tools = h('div.mcpx-checks', s.all_tools.map((t) => h('label.mcpx-check',
    h('input', { type: 'checkbox', checked: s.tools.includes(t.name), disabled: !s.enabled, onchange: (e) => {
      const next = e.target.checked ? [...s.tools, t.name] : s.tools.filter((x) => x !== t.name);
      run(() => api('/api/mcpx/serve', 'PUT', { tools: next }));
    } }), h('span', h('code', t.name), ' ', h('span.muted', t.description)))));
  const snip = (label, text) => h('div.mcpx-snippet', h('div.row.gap8', h('span.label-m', label),
    h('button.icon-btn', { title: `Copy ${label} configuration`, 'aria-label': `Copy ${label} configuration`, onclick: () => { copyText(text); toast('Copied'); } }, icon('content_copy'))),
  h('pre.plain', text));
  return h('section.mcpx-card', { 'data-part': 'serve' },
    heading('Astrala as an MCP server', 'Let MCP clients (Claude Desktop or Code, Cursor, VS Code) use your local models, agents and knowledge bases. Every call needs one of your personal API keys and acts as you only.'),
    switchRow('Answer MCP clients', s.enabled ? `Endpoint: ${s.snippets.url}` : 'Off', s.enabled,
      (on) => run(() => api('/api/mcpx/serve', 'PUT', { enabled: on }), on ? 'MCP server on' : 'MCP server off'), { label: 'Answer MCP clients' }),
    s.enabled ? h('div.col.gap8', tools,
      h('details.mcpx-details', h('summary', 'Client configuration'),
        h('p.body-s.muted', 'Replace ak_YOUR_KEY with a key from Settings → API keys. Claude Desktop starts the astrala-mcp-stdio program that ships inside Astrala.app.'),
        snip('Claude Code', s.snippets.claude_code), snip('Claude Desktop', s.snippets.claude_desktop),
        snip('Cursor', s.snippets.cursor), snip('VS Code', s.snippets.vscode)),
      h('button.btn.text', { onclick: showAudit }, icon('history'), 'Recent calls')) : null);
}

async function showAudit() {
  let rows = [];
  try { rows = (await api('/api/mcpx/serve')).audit; } catch (e) { toastError(e); return; }
  dialog({ title: 'Recent MCP calls', iconName: 'history', body: rows.length ? h('ul.mcpx-audit', rows.slice(0, 50).map((r) => h('li',
    icon(r.ok ? 'check_circle' : 'error', 's16'), h('span', new Date(r.ts * 1000).toLocaleString()), h('code', r.tool || r.method), r.detail ? h('span.muted', r.detail) : null)))
    : h('p.muted', 'No calls yet.') });
}

// ---------------------------------------------------------------- agent tools (admin)
function toolsSection(st) {
  const local = st.mode === 'local';
  return h('section.mcpx-card', { 'data-part': 'tools' },
    heading('Agent tools', 'Extra tools for chats and agents. Each one can also be switched off in Settings → Tools.'),
    switchRow('Browser for every chat', st.browser.available ? 'Off: only agents that list "browser_open" in their tools get it.' : 'Playwright is not installed.',
      st.settings.browser, (on) => run(() => api('/api/mcpx/admin/settings', 'PUT', { browser: on })), { label: 'Browser for every chat', disabled: !st.browser.available }),
    local ? h('p.body-s.muted', st.interpreter.available ? 'Code interpreter: on (sandboxed; asks before each run in Ask mode). Screenshot and clipboard tools ask every time and are left out in Auto mode.' : st.interpreter.why)
      : switchRow('Code interpreter on this server', st.interpreter.available ? 'Sandboxed JavaScript for data analysis; only roles granted "javascript_run" get it.' : st.interpreter.why,
        st.settings.interpreter_server, (on) => run(() => api('/api/mcpx/admin/settings', 'PUT', { interpreter_server: on })), { label: 'Code interpreter on this server', disabled: !st.interpreter.available }));
}

// ---------------------------------------------------------------- stdio servers (admin)
const lines = (t) => t.split('\n').map((x) => x.trim()).filter(Boolean);
function pairs(t) {
  const out = {};
  for (const l of lines(t)) { const i = l.indexOf('='); if (i > 0) out[l.slice(0, i).trim()] = l.slice(i + 1); }
  return out;
}

function stdioSection(st) {
  const card = h('section.mcpx-card', { 'data-part': 'stdio' },
    heading('Local MCP servers', 'Programs on this computer that speak MCP over stdin/stdout. They run with Astrala\'s permissions (not sandboxed): add only programs you trust.'));
  if (!st.stdio_allowed) { put(card, h('div.banner.info', icon('info'), h('div', 'Local MCP servers are off on this deployment (tools.allow_stdio_mcp in astrala.toml).'))); return card; }
  const list = h('div.mcpx-list');
  if (!st.stdio.length) put(list, h('p.body-s.muted', 'None yet.'));
  for (const s of st.stdio) {
    const ok = s.status === 'connected';
    put(list, h('div.mcpx-row', { 'data-server': s.name },
      h('span.mcpx-dot.' + (ok ? 'ok' : s.status === 'stopped' ? 'off' : 'bad'), { title: s.status }),
      h('div.mcpx-row-main', h('div', h('strong', s.name), ' ', h('span.muted', `${s.status}${ok ? ` · ${s.tools.length} tools` : ''}${s.restarts ? ` · ${s.restarts} restarts` : ''}`)),
        h('code.mcpx-cmd', [s.command, ...s.args].join(' ')), s.error ? h('div.mcpx-err.body-s', s.error) : null),
      h('div.mcpx-actions',
        s.enabled ? h('button.icon-btn', { title: 'Stop', 'aria-label': `Stop ${s.name}`, onclick: () => run(() => api(`/api/mcpx/stdio/${s.name}/stop`, 'POST', {})) }, icon('stop'))
          : h('button.icon-btn', { title: 'Start', 'aria-label': `Start ${s.name}`, onclick: () => run(() => api(`/api/mcpx/stdio/${s.name}/start`, 'POST', {})) }, icon('play_arrow')),
        h('button.icon-btn', { title: 'Restart', 'aria-label': `Restart ${s.name}`, onclick: () => run(() => api(`/api/mcpx/stdio/${s.name}/restart`, 'POST', {})) }, icon('restart_alt')),
        h('button.icon-btn', { title: 'Log', 'aria-label': `Log of ${s.name}`, onclick: () => showLog(s.name) }, icon('article')),
        h('button.icon-btn', { title: 'Remove', 'aria-label': `Remove ${s.name}`, onclick: async () => {
          if (await confirmDialog({ title: `Remove ${s.name}?`, message: 'The program is stopped and its settings removed.', confirm: 'Remove', danger: true })) run(() => api(`/api/mcpx/stdio/${s.name}`, 'DELETE'));
        } }, icon('delete')))));
  }
  const name = h('input', { placeholder: 'my-server', spellcheck: 'false', 'aria-label': 'Server name' });
  const cmd = h('input', { placeholder: 'npx', spellcheck: 'false', 'aria-label': 'Command' });
  const args = h('textarea', { rows: 3, placeholder: 'One argument per line', spellcheck: 'false', 'aria-label': 'Arguments' });
  const env = h('textarea', { rows: 2, placeholder: 'NAME=value (one per line; {{secret:NAME}} uses a stored secret)', spellcheck: 'false', 'aria-label': 'Environment' });
  const sec = h('textarea', { rows: 2, placeholder: 'TOKEN=value (stored encrypted, never shown again)', spellcheck: 'false', 'aria-label': 'Secret environment' });
  const fill = (c) => { name.value = c.name; cmd.value = c.command; args.value = (c.args || []).join('\n'); env.value = Object.entries(c.env || {}).map(([k, v]) => `${k}=${v}`).join('\n'); name.focus(); };
  const add = h('details.mcpx-details', h('summary', 'Add a local server'),
    h('div.col.gap8',
      field('Name', name), field('Command', cmd, 'The program only - no shell. Each argument goes on its own line below.'),
      field('Arguments', args), field('Environment', env), field('Secret environment', sec),
      h('div.row.gap8', h('button.btn.filled', { onclick: () => run(async () => {
        await api('/api/mcpx/stdio', 'POST', { name: name.value, command: cmd.value, args: lines(args.value), env: pairs(env.value), secret_env: pairs(sec.value) });
        sec.value = '';
      }, 'Server added') }, icon('add'), 'Add and start')),
      h('div.mcpx-catalog', h('div.label-m', 'Suggestions (nothing is installed or run until you add it)'),
        st.catalog.map((c) => h('div.mcpx-row', h('div.mcpx-row-main', h('strong', c.name), h('div.body-s.muted', c.what),
          h('code.mcpx-cmd', [c.command, ...c.args].join(' '))), h('button.btn.text', { onclick: () => fill(c), 'aria-label': `Use ${c.name} suggestion` }, 'Use'))))));
  put(card, list, add);
  return card;
}

async function showLog(name) {
  let text = '';
  try { text = (await api(`/api/mcpx/stdio/${name}/log`)).log; } catch (e) { toastError(e); return; }
  dialog({ title: `Log: ${name}`, iconName: 'article', size: 'wide', body: h('pre.plain.mcpx-log', text || '(empty)') });
}

// ---------------------------------------------------------------- pinning and flags (admin)
function pinsSection(st) {
  const flagged = (st.tools || []).filter((t) => t.flags && t.flags.length);
  const card = h('section.mcpx-card', { 'data-part': 'pins' },
    heading('Tool definitions', 'Each MCP tool\'s definition is remembered when first seen. If a server changes it later, the tool is withheld until you approve the new definition. Descriptions are untrusted text from the server.'));
  if (!st.changed.length && !flagged.length) { put(card, h('p.body-s.muted', 'No changed or flagged tools.')); return card; }
  for (const c of st.changed) {
    put(card, h('div.mcpx-row.mcpx-changed', h('span', icon('gpp_maybe')),
      h('div.mcpx-row-main', h('div', h('strong', `${c.server} / ${c.tool}`), ' ', h('span.muted', 'changed its definition')),
        h('div.body-s.mcpx-untrusted', c.pending_desc || '(no description)')),
      h('button.btn.tonal', { onclick: () => run(() => api('/api/mcpx/pins/approve', 'POST', { server: c.server, tool: c.tool }), 'Approved'), 'aria-label': `Approve new definition of ${c.tool}` }, 'Approve')));
  }
  for (const t of flagged) {
    put(card, h('div.mcpx-row', h('span', icon('flag')),
      h('div.mcpx-row-main', h('div', h('code', t.name), ' ', h('span.mcpx-flags', t.flags.map((f) => h('span.mcpx-flag', f.replace('_', ' '))))),
        h('div.body-s.mcpx-untrusted', t.description))));
  }
  return card;
}

function serversSection(st) {
  if (!st.servers || !st.servers.length) return null;
  return h('section.mcpx-card', { 'data-part': 'limits' }, heading('Per-server limits', 'How long a tool call may take and how much of its output the model sees.'),
    st.servers.map((s) => {
      const t = h('input', { type: 'number', min: 1, max: 900, value: s.timeout, 'aria-label': `Timeout for ${s.name}` });
      const m = h('input', { type: 'number', min: 1000, max: 400000, step: 1000, value: s.max_output, 'aria-label': `Output cap for ${s.name}` });
      return h('div.mcpx-row', h('div.mcpx-row-main', h('strong', s.name), h('span.muted', ` ${s.transport}`)),
        h('label.mcpx-num', 's', t), h('label.mcpx-num', 'chars', m),
        h('button.btn.text', { onclick: () => run(() => api(`/api/mcpx/servers/${s.name}/options`, 'PUT', { timeout: Number(t.value), max_output: Number(m.value) }), 'Saved') }, 'Save'));
    }));
}
