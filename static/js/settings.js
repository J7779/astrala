// Settings: its own modal dialog with sections down the left side.

import { h, icon, S, api, emit, patchSettings, downloadUrl, modKey, put, defaultModel, shortModel, BOOT } from './core.js';
import { toast, toastError, dialog, confirmDialog, segmented, select, field, switchEl, switchRow } from './ui.js';
import { applyTheme, go, openShortcuts } from './app.js';
import { t } from './i18n.js';

const SECTIONS = [
  ['appearance', 'Appearance', 'palette'], ['generation', 'Generation', 'tune'], ['tools', 'Tools and permissions', 'shield'],
  ['mcp', 'MCP servers', 'extension'], ['context', 'Context', 'compress'], ['downloads', 'Downloads', 'cloud_download'],
  ['data', 'Data and privacy', 'database'], ['about', 'About', 'info'],
];
let current = 'appearance'; let dlg = null; let mcpTimer = 0;

// Sections that live in their own files (static/js/settings/<name>.js). Each exports
//   export const section = { id, label, icon, render() -> Node, visible?() -> bool }
// and is loaded the first time Settings opens. They are inserted before "About".
const EXT_FILES = ['appupdate', 'account', 'media', 'rules', 'engines', 'lanserve', 'memory', 'dataops', 'devtools', 'modelsx', 'appx', 'connectors', 'mcpx', 'selftools', 'license'];
const EXT = {}; let extLoaded = null; let extDone = false;
function loadExt() {
  if (!extLoaded) {
    extLoaded = Promise.all(EXT_FILES.map((n) => import(`./settings/${n}.js`).then((m) => {
      const s = m.section;
      if (!s || (s.visible && !s.visible()) || EXT[s.id]) return;
      EXT[s.id] = s;
      SECTIONS.splice(s.first ? 0 : SECTIONS.length - 1, 0, [s.id, s.label, s.icon]);
    }).catch(() => {}))).then(() => { extDone = true; });
  }
  return extLoaded;
}
/** Redraw the open Settings dialog (for extension sections after they change something). */
export const redrawSettings = () => { if (dlg && dlg.el.isConnected) draw(); };

export function openSettings(section) {
  if (section) current = section;
  if (dlg && dlg.el.isConnected) { draw(); return; }
  const nav = h('nav.settings-nav');
  const pane = h('div.settings-pane');
  dlg = dialog({ title: 'Settings', iconName: 'settings', size: 'xwide', className: 'settings-dialog', body: h('div.settings', nav, pane), onClose: () => { clearTimeout(mcpTimer); dlg = null; } });
  dlg.nav = nav; dlg.pane = pane;
  draw();
  loadExt().then(() => { if (dlg && dlg.el.isConnected) draw(); });
}
function draw() {
  const { nav, pane } = dlg;
  nav.textContent = '';
  for (const [id, label, ic] of SECTIONS) put(nav, h('button.list-item.dense' + (id === current ? '.on' : ''), { onclick: () => { current = id; draw(); } }, icon(ic, 's20'), h('span.tx', h('div.h', t('settings.' + id, null, label)))));
  pane.textContent = '';
  if (!SECTIONS.some((s) => s[0] === current)) { if (extDone) current = 'appearance'; else { put(pane, h('div.muted', 'Loading…')); return; } }
  const builtin = { appearance, generation, tools, mcp, context, downloads, data, about };
  put(pane, h('h3.title-l', t('settings.' + current, null, SECTIONS.find((s) => s[0] === current)[1])), EXT[current] ? EXT[current].render() : builtin[current]());
  pane.scrollTop = 0;
}
const numInput = (key, attrs = {}) => {
  const el = h('input', { type: 'number', value: S.settings[key] ?? '', ...attrs });
  el.addEventListener('input', () => { if (el.value !== '' && !Number.isNaN(+el.value)) patchSettings({ [key]: +el.value }); });
  return el;
};

function appearance() {
  const theme = localStorage.getItem('astrala.theme') || S.settings.theme || 'auto';
  const accent = document.documentElement.dataset.accent || 'aurora';
  const accents = [['aurora', 'Aurora', 'linear-gradient(135deg, #7a66f0 20%, #27c2ae)'], ['nebula', 'Nebula', 'linear-gradient(135deg, #12a594 20%, #3d7fe0)'], ['ember', 'Ember', 'linear-gradient(135deg, #d0552a 20%, #f2a93b)']];
  const row = h('div.accent-row');
  const drawAcc = (cur) => { row.textContent = ''; for (const [id, label, color] of accents) put(row, h('button.accent' + (id === cur ? '.on' : ''), { onclick: () => { applyTheme(null, id); patchSettings({ accent: id }); drawAcc(id); } }, h('i', { style: { background: color } }), label)); };
  drawAcc(accent);
  return h('div.col.gap16',
    h('div.card.outlined.col', h('div.title-s', 'Theme'), segmented([{ value: 'auto', label: 'System', icon: 'contrast' }, { value: 'light', label: 'Light', icon: 'light_mode' }, { value: 'dark', label: 'Dark', icon: 'dark_mode' }], theme, (v) => { applyTheme(v); patchSettings({ theme: v }); }),
      h('div.title-s', 'Accent'), row),
    h('div.card.outlined.col', h('div.row', h('div.grow', h('div.title-s', 'Startup animation'), h('div.body-s.muted', 'Plays once per browser session, never with “reduce motion” on, and any click or key skips it.')),
      h('button.btn.small.tonal', { onclick: () => { sessionStorage.removeItem('astrala.splash'); location.reload(); } }, icon('play_arrow'), 'Replay'))));
}

function generation() {
  const sys = h('textarea', { rows: 7 });
  sys.value = S.settings.system_prompt || '';
  sys.addEventListener('input', () => patchSettings({ system_prompt: sys.value }));
  // model for new chats: every conversation keeps its own afterwards
  const models = S.models.filter((m) => !m.embedding && !m.missing);
  const saved = S.settings.default_model || '';
  const auto = defaultModel();
  const modelOpts = [{ value: '', label: `No preference${!saved && auto ? ` (now ${shortModel(auto)})` : ''}` }, ...models.map((m) => ({ value: m.id, label: `${m.provider_label} · ${m.label}` }))];
  if (saved && !models.some((m) => m.id === saved)) modelOpts.push({ value: saved, label: `${shortModel(saved)} (not available now)` });
  const budget = h('input', { type: 'number', min: 0, step: 1, value: S.settings.memory_budget_gb ?? 0 });
  budget.addEventListener('input', () => { if (budget.value !== '' && +budget.value >= 0) patchSettings({ memory_budget_gb: +budget.value }); });
  return h('div.col.gap16',
    h('div.card.outlined.col', field('Default model for new chats', select(modelOpts, saved, (v) => patchSettings({ default_model: v })),
      'A new conversation starts with this model. Each conversation then keeps its own: change it from the model picker in the chat.')),
    h('div.card.outlined.col', field('Default system prompt', sys, 'Used by ordinary chat. A model preset, an agent, or a single chat can each override it.')),
    h('div.card.outlined.col', h('div.title-s', 'Sampling defaults'), h('div.body-s.muted', 'A model’s startup settings and an agent’s settings take precedence over these.'),
      h('div.grid3', field('Temperature', numInput('temperature', { step: 0.05, min: 0, max: 2 })), field('Top P', numInput('top_p', { step: 0.01, min: 0, max: 1 })), field('Top K', numInput('top_k', { step: 1, min: 0 })),
        field('Max output tokens', numInput('max_tokens', { step: 256, min: 64 })), field('Max tool steps per reply', numInput('max_steps', { step: 1, min: 1 })),
        field('Reasoning effort', select([{ value: 'off', label: 'Off' }, { value: 'low', label: 'Low' }, { value: 'high', label: 'High' }, { value: 'xhigh', label: 'Max' }], S.settings.reasoning, (v) => patchSettings({ reasoning: v })),
          'Each model gets the nearest thing it supports.'))),
    h('div.card.outlined.col', h('div.title-s', 'Memory'),
      h('div.body-s.muted', 'Astrala loads the model a conversation needs and frees its memory afterwards, so several conversations can use different models.'),
      h('div.grid2',
        field('Unload models', select([{ value: '5', label: 'Right after each reply (default)' }, { value: '60', label: 'After 1 minute' }, { value: '300', label: 'After 5 minutes' }, { value: '900', label: 'After 15 minutes' }, { value: '3600', label: 'After 60 minutes' }, { value: '0', label: 'Never' }],
          String(S.settings.idle_unload_seconds ?? 5), (v) => patchSettings({ idle_unload_seconds: +v })),
          'How long a model stays in memory after its last reply. It loads again on your next message. A model’s startup settings can override this.'),
        field('Memory budget (GB)', budget, '0 keeps one local model in memory at a time. With a budget, several local models can stay loaded together while their combined size fits; the least recently used leaves first.')),
      switchRow('Load a chat’s model when I open the chat', 'Opening a conversation starts loading its model so the first reply comes sooner. It is skipped while another model is busy. Off: the model loads when you send a message.',
        S.settings.preload_on_open !== false, (v) => patchSettings({ preload_on_open: v }))));
}

function tools() {
  const cwd = h('input.mono', { type: 'text', value: S.settings.cwd || '', spellcheck: 'false' });
  cwd.addEventListener('input', () => patchSettings({ cwd: cwd.value }));
  const list = h('div.col.gap8');
  const drawTools = () => {
    list.textContent = '';
    const groups = {};
    for (const t of S.tools) (groups[t.source] = groups[t.source] || []).push(t);
    for (const [source, items] of Object.entries(groups)) {
      put(list, h('div.label-m.muted', source === 'built-in' ? 'Built-in' : `MCP · ${source}`));
      for (const t of items) put(list, h('label.tool-toggle', switchEl(t.enabled, (v) => { t.enabled = v; patchSettings({ disabled_tools: S.tools.filter((x) => !x.enabled).map((x) => x.name) }); }, { small: true, label: t.label }),
        h('div.grow', h('div.row.gap8', h('span', t.label), t.needs_approval ? h('span.chip.small.static.tonal', 'asks first') : null, t.read_only ? h('span.chip.small.static', 'read-only') : null),
          h('div.body-s.muted', t.description.slice(0, 150)))));
    }
  };
  drawTools();
  api('/api/tools').then((r) => { S.tools = r.tools; drawTools(); }).catch(() => {});
  const mode = segmented([{ value: 'ask', label: 'Ask', icon: 'shield' }, { value: 'auto', label: 'Auto', icon: 'bolt' }, { value: 'plan', label: 'Plan', icon: 'route' }], S.settings.permission_mode, async (v) => {
    if (v === 'auto' && !(await confirmDialog({ title: 'Make Auto the default?', iconName: 'bolt', danger: true, confirm: 'Use Auto by default',
      message: 'New chats will start in Auto mode: the model can write files, run terminal commands, fetch pages and call MCP tools without asking.\n\nAsk is the safer default; you can still choose Auto for a single chat from the composer.' }))) return false;
    patchSettings({ permission_mode: v });
  }, 'mode-seg');
  return h('div.col.gap16',
    h('div.card.outlined.col', h('div.title-s', 'Default permission mode'), mode,
      h('div.body-s.muted', h('b', 'Ask'), ': file writes, terminal commands, web fetches, MCP and custom tools wait for your approval. ', h('b', 'Auto'), ': nothing needs approval. ', h('b', 'Plan'), ': only read-only tools; the model proposes a plan.')),
    h('div.card.outlined.col', field('Working directory', cwd, 'Relative paths and terminal commands start here. Agents can set their own.'),
      switchRow('Load project rules', 'Read AGENTS.md or CLAUDE.md from the working directory into the system prompt.', S.settings.load_rules !== false, (v) => patchSettings({ load_rules: v })),
      switchRow('Subagents', 'Let models hand tasks to the enabled subagents (Agents → Subagents).', S.settings.subagents_enabled !== false, (v) => patchSettings({ subagents_enabled: v }))),
    h('div.card.outlined.col', h('div.title-s', 'Tools'), list));
}

function mcp() {
  const list = h('div.col.gap8');
  const refresh = async () => {
    clearTimeout(mcpTimer);
    let servers;
    try { servers = (await api('/api/mcp')).servers; S.tools = (await api('/api/tools')).tools; } catch { return; }
    if (!dlg || current !== 'mcp') return;
    list.textContent = '';
    if (!servers.length) put(list, h('div.body-m.muted', 'No MCP servers yet.'));
    for (const s of servers) {
      const detail = s.status === 'connected' ? `${s.tools.length} tool${s.tools.length === 1 ? '' : 's'} · ${s.transport === 'sse' ? 'SSE' : 'Streamable HTTP'}` : s.status === 'error' ? s.error : s.status;
      put(list, h('div.card.outlined.row', h('span.dot.' + s.status),
        h('div.grow', h('div.title-s', s.name), h('div.body-s.muted.mono.ellipsis', s.url), h('div.body-s' + (s.status === 'error' ? '' : '.muted'), { style: s.status === 'error' ? { color: 'var(--error)' } : {} }, detail)),
        switchEl(s.enabled, async (v) => { await api(`/api/mcp/${s.name}/enabled`, 'POST', { enabled: v }); refresh(); }, { label: `Enable ${s.name}` }),
        h('button.icon-btn', { title: 'Reconnect', onclick: async () => { await api(`/api/mcp/${s.name}/reconnect`, 'POST', {}); refresh(); } }, icon('sync')),
        h('button.icon-btn', { title: 'Remove', onclick: async () => { if (await confirmDialog({ title: `Remove ${s.name}?`, confirm: 'Remove', danger: true })) { await api(`/api/mcp/${s.name}`, 'DELETE'); refresh(); } } }, icon('delete'))));
    }
    if (servers.some((s) => s.status === 'connecting')) mcpTimer = setTimeout(refresh, 1000);
  };
  const url = h('input', { type: 'url', placeholder: 'https://example.com/mcp', spellcheck: 'false' });
  const name = h('input', { type: 'text', placeholder: 'Optional' });
  const token = h('input', { type: 'password', placeholder: 'Optional', autocomplete: 'off' });
  refresh();
  return h('div.col.gap16', list,
    h('div.card.outlined.col', h('div.title-s', 'Add a server'), field('Server URL', url), h('div.grid2', field('Name', name), field('Bearer token', token)),
      h('div.row', h('span.body-s.muted.grow', 'Streamable HTTP is tried first, then SSE. MCP tools always ask before running unless the chat is in Auto mode.'),
        h('button.btn.filled', { onclick: async () => { try { await api('/api/mcp', 'POST', { url: url.value, name: name.value, token: token.value }); url.value = name.value = token.value = ''; refresh(); } catch (e) { toastError(e); } } }, icon('add'), 'Add server'))));
}

function context() {
  const pct = h('span.label-l', `${Math.round((S.settings.compact_threshold || 0.85) * 100)}%`);
  const slider = h('input', { type: 'range', min: 50, max: 95, step: 5, value: Math.round((S.settings.compact_threshold || 0.85) * 100), oninput: (e) => { pct.textContent = `${e.target.value}%`; patchSettings({ compact_threshold: +e.target.value / 100 }); } });
  return h('div.col.gap16', h('div.card.outlined.col',
    switchRow('Auto-compact', 'When a chat fills its context window past the threshold, summarize the earlier messages and continue from the summary.', S.settings.auto_compact !== false, (v) => patchSettings({ auto_compact: v })),
    h('div.row', h('span.grow', 'Compact when the context is this full'), pct), slider,
    h('div.body-s.muted', 'You can compact any chat by hand from the context meter next to the send button, or with /compact.')));
}

function downloads() {
  const dir = h('input.mono', { type: 'text', value: S.settings.download_dir || '', placeholder: '~/.cache/huggingface/hub (shared Hugging Face cache)', spellcheck: 'false' });
  dir.addEventListener('change', () => patchSettings({ download_dir: dir.value.trim() }, true));
  const token = h('input', { type: 'password', placeholder: S.settings.has_hf_token ? 'A token is saved (type to replace)' : 'hf_…', autocomplete: 'off' });
  return h('div.col.gap16',
    h('div.card.outlined.col', field('Download folder', dir, 'Where new models are stored, in Hugging Face cache layout. Empty uses the shared cache so other apps can use the same files. Astrala always lists models from the shared cache too.')),
    h('div.card.outlined.col', field('Hugging Face access token', token, 'Only needed for gated or private repos. Stored in data/config.json on this Mac and never shown again.'),
      h('div.row', h('span.grow'), S.settings.has_hf_token ? h('button.btn.small.text.danger', { onclick: async () => { await patchSettings({ hf_token: '' }, true); toast('Token removed'); draw(); } }, 'Remove token') : null,
        h('button.btn.small.tonal', { onclick: async () => { if (!token.value.trim()) return; await patchSettings({ hf_token: token.value.trim() }, true); toast('Token saved'); draw(); } }, 'Save token'))));
}

function data() {
  const st = S.status || {};
  const days = S.settings.retention_days ?? st.retention_days ?? 28;
  const label = (d) => (d === 0 ? 'Kept until you delete them' : `Kept for ${d} days`);
  const title = h('div.title-s', label(days));
  // the retention period is a server-wide setting: admins only in server mode
  const canSet = !(BOOT.config && BOOT.config.mode === 'server') || !!(BOOT.me && BOOT.me.is_admin);
  const pick = canSet ? select([{ value: 7, label: '7 days' }, { value: 28, label: '28 days' }, { value: 90, label: '90 days' }, { value: 0, label: 'Forever' }], days,
    async (v) => { try { await patchSettings({ retention_days: Number(v) }, true); title.textContent = label(Number(v)); toast(Number(v) ? `Conversations are now kept ${v} days.` : 'Conversations are now kept until you delete them.'); } catch (e) { toastError(e); } }, 'input dense') : null;
  if (pick) pick.setAttribute('aria-label', 'Keep conversations for');
  return h('div.col.gap16',
    h('div.card.outlined.col', h('div.row', icon('schedule'), h('div.grow', title,
      h('div.body-s.muted', days === 0 ? 'Nothing is deleted automatically.' : 'Sessions, per-reply metrics, tool and approval records, download history and undo checkpoints older than that are deleted automatically when Astrala starts and once a day while it runs. Conversations marked “Keep past retention” stay.')), pick),
      st.purged ? h('div.body-s.muted', `Last clean-up: ${new Date(st.purged.at * 1000).toLocaleString()}${st.purged.sessions ? ` · ${st.purged.sessions} sessions removed` : ''}`) : null),
    h('div.card.outlined.col', h('div.title-s', 'Export'), h('div.row.wrap',
      h('button.btn.small.tonal', { onclick: () => downloadUrl('/api/export/sessions?format=json') }, icon('code'), 'Sessions (JSON)'),
      h('button.btn.small.tonal', { onclick: () => downloadUrl('/api/export/sessions?format=md') }, icon('article'), 'Sessions (Markdown)'),
      h('button.btn.small.tonal', { onclick: () => downloadUrl('/api/export/metrics?format=csv') }, icon('article'), 'Metrics (CSV)'),
      h('button.btn.small.tonal', { onclick: () => downloadUrl('/api/export/metrics?format=json') }, icon('code'), 'Metrics (JSON)')),
      h('div.body-s.muted', 'Per-agent exports and date filters are on the Analytics page.')),
    h('div.card.outlined.col', h('div.title-s', 'Clear data'), h('div.body-s.muted', 'Deletes sessions and metrics. Agents, knowledge bases, models and settings stay.'),
      h('div.row.wrap', h('button.btn.small.outlined.danger', { onclick: async () => {
        if (!(await confirmDialog({ title: 'Clear everything?', danger: true, confirm: 'Delete all', iconName: 'delete', message: 'All sessions, metrics and download history for every agent are permanently deleted.' }))) return;
        try { const r = await api('/api/data/clear', 'POST', { scope: 'all', confirm: 'all' }); toast(`Deleted ${r.deleted.sessions} sessions`); emit('data-cleared'); } catch (e) { toastError(e); }
      } }, icon('delete'), 'Clear everything'), h('button.btn.small.text', { onclick: () => { dlg.close(); go('/analytics'); } }, 'Clear one agent in Analytics'))),
    h('div.card.outlined.col', h('div.title-s', 'Where it lives'), h('div.body-s.muted', 'Everything stays on this Mac: data/astrala.db (sessions and metrics), data/config.json (settings), data/agents (agents), data/models.ini (model presets). Nothing is sent anywhere except the requests you make to Hugging Face, web tools and your own MCP servers.')));
}

function about() {
  const st = S.status || {};
  return h('div.col.gap16',
    h('div.card.filled.row', h('img', { src: '/static/brand/icon.svg', width: 64, height: 64, alt: '' }),
      h('div.grow', h('div.title-l', 'Astrala'), h('div.body-m.muted', `${st.tagline || 'Local models, charted by starlight'} · version ${st.version || ''}`))),
    h('div.card.outlined', h('div.kv', h('span', 'llama.cpp runtime'), h('b', st.llama_runtime || 'not found'), h('span', 'System memory'), h('b', st.system_memory ? `${st.system_memory.total_gb} GB` : '–'),
      h('span', 'Retention'), h('b', (S.settings.retention_days ?? st.retention_days ?? 28) === 0 ? 'Forever' : `${S.settings.retention_days ?? st.retention_days ?? 28} days`), h('span', 'API'), h('b.mono', `${location.origin}/v1/chat/completions`))),
    h('div.row.wrap', h('button.btn.tonal', { onclick: () => openShortcuts() }, icon('keyboard'), 'Keyboard shortcuts'), h('span.body-s.muted', `${modKey} K opens the command palette from anywhere.`)));
}
