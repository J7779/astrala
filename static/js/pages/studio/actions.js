// Agent Studio → Actions: HTTP actions this agent can call (editor, test runner, OpenAPI import), other agents it
// may hand questions to, and triggers that run it (schedule, webhook, folder watch).
// Backend: astrala/features/actions.py (/api/actions/agents/{id}, /api/actions/items/…, /api/actions/triggers/…).

import { h, icon, api, put, loadCss, ago, dateTime, BOOT } from '../../core.js';
import { toast, toastError, field, select, dialog, confirmDialog, switchRow, switchEl, segmented, emptyState } from '../../ui.js';
import { connectionDialog } from '../../settings/connectors.js';

const METHODS = ['GET', 'POST', 'PUT', 'PATCH', 'DELETE'];
const KIND_ICON = { schedule: 'schedule', webhook: 'webhook', folder: 'folder_eye' };
const pretty = (v) => { try { return JSON.stringify(v, null, 2); } catch { return String(v); } };

export const tab = {
  id: 'actions', label: 'Actions', icon: 'bolt',
  async render(el, A, ctx) {
    loadCss('/static/css/actions.css');
    const st = { A, ctx, el };
    await draw(st);
  },
};

async function draw(st) {
  const { el, A } = st;
  let d;
  try { d = await api(`/api/actions/agents/${A.id}`); } catch (e) {
    el.textContent = '';
    put(el, emptyState('lock', 'Actions unavailable', e.message || 'You cannot edit this agent\'s actions.'));
    return;
  }
  st.d = d;
  el.textContent = '';
  const toolsList = Array.isArray(A.tools) ? A.tools : null;
  const missing = (name, has) => has && toolsList && !toolsList.includes(name);
  put(el, h('div.col.gap16.act-tab',
    h('p.body-m.muted', 'Let this agent call web APIs, ask your other agents, and run on its own. Credentials stay in Settings → Connections & secrets; the agent only ever sees results.'),
    missing('call_action', d.actions.length) || missing('ask_agent', d.handoffs.length) ? h('div.banner.warn', icon('warning'),
      h('div.grow', 'This agent has a fixed tool list without ', h('b', 'call_action'), ' / ', h('b', 'ask_agent'), '. Add them so it can use what is set up here.'),
      h('button.btn.text', { onclick: async () => {
        for (const n of ['call_action', 'ask_agent']) if (!A.tools.includes(n)) A.tools.push(n);
        await st.ctx.save(true); draw(st);
      } }, 'Add')) : null,
    actionsCard(st), handoffCard(st), triggersCard(st)));
}

// ------------------------------------------------------------------ actions
function actionsCard(st) {
  const { d } = st;
  const connName = (id) => d.connections.find((c) => c.id === id)?.name || 'missing connection';
  const rows = d.actions.map((a) => h('div.list-item.static.act-row',
    h('span.chip.small.static.act-method', { 'data-m': a.method }, a.method),
    h('span.tx', h('div.h.mono', a.name, a.enabled ? null : h('span.chip.small.static', 'off')),
      h('div.s.ellipsis', `${connName(a.connection_id)} · ${a.path}${a.needs_approval ? ' · asks first' : ''}`)),
    h('button.icon-btn.small', { title: `Test ${a.name}`, 'aria-label': `Test ${a.name}`, onclick: () => testDialog(a) }, icon('play_arrow')),
    h('button.icon-btn.small', { title: `Edit ${a.name}`, 'aria-label': `Edit ${a.name}`, onclick: () => actionDialog(st, a) }, icon('edit')),
    h('button.icon-btn.small.danger', { title: `Delete ${a.name}`, 'aria-label': `Delete ${a.name}`, onclick: async () => {
      if (!(await confirmDialog({ title: `Delete ${a.name}?`, message: 'The agent will no longer be able to call it.', confirm: 'Delete', danger: true }))) return;
      try { await api(`/api/actions/items/${a.id}`, 'DELETE'); draw(st); } catch (e) { toastError(e); }
    } }, icon('delete'))));
  const noConn = !d.connections.length;
  return h('section.card.outlined.col.gap8',
    h('div.row.wrap', h('h3.title-m.grow', 'HTTP actions'),
      h('button.btn.text', { onclick: () => connectionDialog(null, () => draw(st)) }, icon('link'), 'Connection'),
      h('button.btn.text', { disabled: noConn, onclick: () => importDialog(st) }, icon('file_upload'), 'Import OpenAPI'),
      h('button.btn.tonal', { disabled: noConn, onclick: () => actionDialog(st, null) }, icon('add'), 'New action')),
    noConn ? h('div.banner.info', icon('info'), h('div', 'First add a connection (the API\'s base URL and how to sign in).')) : null,
    rows.length ? h('div.col.gap4', rows) : h('div.muted.body-m', 'No actions yet.'));
}

function actionDialog(st, a) {
  const { d, A } = st;
  const v = a || { name: '', description: '', method: 'GET', path: '/', connection_id: d.connections[0]?.id, extract: '', max_chars: 4000,
    params: { type: 'object', properties: {}, required: [] }, needs_approval: null, enabled: true };
  const nameIn = h('input', { type: 'text', value: v.name, placeholder: 'search_issues', spellcheck: 'false' });
  const descIn = h('input', { type: 'text', value: v.description, placeholder: 'What it does, for the model' });
  const connSel = select(d.connections.map((c) => ({ value: c.id, label: `${c.name} — ${c.base_url}` })), v.connection_id);
  let method = v.method;
  let approval = v.needs_approval == null ? method !== 'GET' : v.needs_approval;
  let enabled = v.enabled;
  const approvalRow = h('div');
  const drawApproval = () => { approvalRow.textContent = ''; put(approvalRow, switchRow('Ask before running', 'Recommended for anything that changes data.', approval, (x) => { approval = x; })); };
  drawApproval();
  const methodSeg = segmented(METHODS.map((m) => ({ value: m, label: m })), method, (m) => { method = m; if (v.needs_approval == null && !a) { approval = m !== 'GET'; drawApproval(); } });
  const pathIn = h('input', { type: 'text', value: v.path, placeholder: '/repos/{owner}/{repo}/issues', spellcheck: 'false' });
  const paramsIn = h('textarea.mono', { rows: 8, spellcheck: 'false' });
  paramsIn.value = pretty(v.params);
  const extractIn = h('input', { type: 'text', value: v.extract, placeholder: '$.items[*].title', spellcheck: 'false' });
  const maxIn = h('input', { type: 'number', min: 200, max: 50000, value: v.max_chars });
  dialog({
    title: a ? `Edit ${a.name}` : 'New action', iconName: 'bolt', size: 'wide',
    body: h('div.col',
      h('div.grid2', field('Name', nameIn), field('Connection', connSel)),
      field('Description', descIn),
      field('Method', h('div.act-seg', methodSeg)),
      field('Path', pathIn, 'Appended to the connection\'s base URL. {name} placeholders come from path parameters.'),
      field('Parameters (JSON schema)', paramsIn, 'Each property has a type and "x-in": path, query, header or body.'),
      h('div.grid2', field('Pick from the response', extractIn, 'Optional, e.g. $.data[*].name'), field('Result limit (characters)', maxIn)),
      approvalRow,
      switchRow('Enabled', null, enabled, (x) => { enabled = x; })),
    actions: [{ label: 'Cancel' }, { label: 'Save', kind: 'filled', run: async (dl) => {
      let params;
      try { params = JSON.parse(paramsIn.value || '{}'); } catch { toastError(new Error('The parameters are not valid JSON.')); return; }
      const body = { name: nameIn.value.trim(), description: descIn.value.trim(), connection_id: connSel.value, method, path: pathIn.value.trim(),
        params, extract: extractIn.value.trim(), max_chars: Number(maxIn.value) || 4000, needs_approval: approval, enabled };
      try {
        await api(a ? `/api/actions/items/${a.id}` : `/api/actions/agents/${A.id}/actions`, a ? 'PUT' : 'POST', body);
        dl.close(); toast('Saved'); draw(st);
      } catch (e) { toastError(e); }
    } }],
  });
}

function testDialog(a) {
  const skeleton = {};
  for (const [k, p] of Object.entries(a.params.properties || {})) skeleton[k] = p.default ?? (p.type === 'integer' || p.type === 'number' ? 0 : p.type === 'boolean' ? false : '');
  const argsIn = h('textarea.mono', { rows: 6, spellcheck: 'false', 'aria-label': 'Arguments' });
  argsIn.value = pretty(skeleton);
  const out = h('div.col.gap8.act-test-out');
  dialog({
    title: `Test ${a.name}`, iconName: 'play_arrow', size: 'wide',
    body: h('div.col', field('Arguments', argsIn, a.method !== 'GET' ? 'This sends a real ' + a.method + ' request.' : null), out),
    actions: [{ label: 'Close' }, { label: 'Send', kind: 'filled', icon: 'send', run: async () => {
      let args;
      try { args = JSON.parse(argsIn.value || '{}'); } catch { toastError(new Error('The arguments are not valid JSON.')); return; }
      out.textContent = '';
      put(out, h('div.muted', 'Sending…'));
      try {
        const r = await api(`/api/actions/items/${a.id}/test`, 'POST', { arguments: args });
        out.textContent = '';
        if (r.error) { put(out, h('div.banner.warn', icon('error'), h('div', r.error))); return; }
        put(out,
          h('div.row.gap8', h('span.chip.small.static' + (r.ok ? '.ok' : '.err'), `HTTP ${r.status}`), h('span.muted.body-s', `${r.duration}s`)),
          h('div.label-m', 'Request (secrets masked)'),
          h('pre.act-pre', `${r.request.method} ${r.request.url}\n${Object.entries(r.request.headers).map(([k, v]) => `${k}: ${v}`).join('\n')}${r.request.body ? '\n\n' + r.request.body : ''}`),
          h('div.label-m', 'What the agent sees'),
          h('pre.act-pre', r.text),
          h('details', h('summary.label-m', 'Raw response'), h('pre.act-pre', r.response.body)));
      } catch (e) { out.textContent = ''; toastError(e); }
    } }],
  });
}

function importDialog(st) {
  const { d, A } = st;
  const textIn = h('textarea.mono', { rows: 10, placeholder: 'Paste an OpenAPI 3 document (JSON or YAML)…', spellcheck: 'false', 'aria-label': 'OpenAPI document' });
  const fileIn = h('input', { type: 'file', accept: '.json,.yaml,.yml,application/json,text/yaml', 'aria-label': 'OpenAPI file',
    onchange: async () => {
      const f = fileIn.files[0];
      if (!f) return;
      if (f.size > 1024 * 1024) { toastError(new Error('The file is larger than 1 MB.')); return; }
      textIn.value = await f.text();
    } });
  const step = h('div.col');
  const dl = dialog({ title: 'Import from OpenAPI', iconName: 'upload_file', size: 'wide', body: step, actions: [] });
  const first = () => {
    step.textContent = '';
    put(step, textIn, h('div.row', fileIn));
    dl.footer?.remove();
    const foot = h('footer', h('button.btn.text', { onclick: () => dl.close() }, 'Cancel'), h('button.btn.filled', { onclick: parse }, 'Next'));
    dl.el.append(foot); dl.footer = foot;
  };
  const parse = async () => {
    let res;
    try { res = await api('/api/actions/openapi/parse', 'POST', { text: textIn.value }); } catch (e) { toastError(e); return; }
    const picked = new Set();
    const connSel = select(d.connections.map((c) => ({ value: c.id, label: `${c.name} — ${c.base_url}` })), d.connections[0]?.id);
    step.textContent = '';
    put(step,
      h('div.body-m', h('b', res.title), ` — ${res.operations.length} operations`, res.servers.length ? h('span.muted', ` · server: ${res.servers[0]}`) : null),
      field('Connection to use', connSel, 'Its base URL should match the API server above.'),
      res.operations.length ? h('div.col.gap4.act-ops', res.operations.slice(0, 300).map((o) => h('label.list-item.static.dense',
        h('input', { type: 'checkbox', onchange: (e) => { e.target.checked ? picked.add(o) : picked.delete(o); } }),
        h('span.chip.small.static.act-method', { 'data-m': o.method }, o.method),
        h('span.tx', h('div.h.mono', o.name), h('div.s.ellipsis', `${o.path}${o.summary ? ' — ' + o.summary : ''}`))))) : h('div.muted', 'No operations found.'));
    dl.footer?.remove();
    const foot = h('footer', h('button.btn.text', { onclick: first }, 'Back'), h('span.grow'),
      h('button.btn.filled', { onclick: async () => {
        if (!picked.size) { toast('Pick at least one operation'); return; }
        try {
          const r = await api(`/api/actions/agents/${A.id}/import`, 'POST', { connection_id: connSel.value, operations: [...picked] });
          toast(`${r.created.length} action(s) added${r.errors.length ? `, ${r.errors.length} skipped` : ''}`);
          if (r.errors.length) toastError(new Error(r.errors.slice(0, 3).join('; ')));
          dl.close(); draw(st);
        } catch (e) { toastError(e); }
      } }, 'Add actions'));
    dl.el.append(foot); dl.footer = foot;
  };
  first();
}

// ------------------------------------------------------------------ handoff
function handoffCard(st) {
  const { d, A } = st;
  const chosen = new Set(d.handoffs);
  const chips = d.candidates.map((c) => {
    const b = h('button.chip' + (chosen.has(c.id) ? '.on' : ''), { type: 'button', 'aria-pressed': String(chosen.has(c.id)), title: c.description || c.name,
      onclick: () => { chosen.has(c.id) ? chosen.delete(c.id) : chosen.add(c.id); b.classList.toggle('on'); b.setAttribute('aria-pressed', String(chosen.has(c.id))); } },
    icon('smart_toy'), c.name);
    return b;
  });
  return h('section.card.outlined.col.gap8',
    h('div.row', h('h3.title-m.grow', 'Ask other agents'),
      d.candidates.length ? h('button.btn.tonal', { onclick: async () => {
        try { await api(`/api/actions/agents/${A.id}/handoffs`, 'PUT', { targets: [...chosen] }); toast('Saved'); draw(st); } catch (e) { toastError(e); }
      } }, 'Save') : null),
    h('p.body-s.muted', 'This agent can hand a question to these agents (yours, or shared with you). They answer with their own instructions and tools; you see their work nested in the chat.'),
    chips.length ? h('div.row.wrap.gap8', chips) : h('div.muted.body-m', 'You have no other agents yet.'));
}

// ------------------------------------------------------------------ triggers
function triggersCard(st) {
  const { d } = st;
  const rows = d.triggers.map((t) => h('div.list-item.static.act-row',
    h('span.lead', icon(KIND_ICON[t.kind] || 'bolt')),
    h('span.tx', h('div.h', t.name),
      h('div.s.ellipsis', t.kind === 'schedule' ? `${t.schedule}${t.next_run && t.enabled ? ' · next ' + dateTime(t.next_run) : ''}`
        : t.kind === 'folder' ? t.folder : `Webhook${t.hmac ? ' · signed' : ''}`, t.last_run ? ` · last run ${ago(t.last_run)}` : ''),
      (t.tools || []).length ? h('div.s', icon('verified_user'), ` Pre-approved tools: ${t.tools.join(', ')}`) : null,
      t.paused ? h('div.s.act-paused', { role: 'status' }, icon('pause'), ` Paused: ${t.paused}`) : null),
    switchEl(t.enabled, async (on) => { try { await api(`/api/actions/triggers/${t.id}`, 'PUT', { enabled: on }); } catch (e) { toastError(e); } draw(st); }, { small: true, label: `Enable ${t.name}` }),
    h('button.icon-btn.small', { title: 'Run now', 'aria-label': `Run ${t.name} now`, onclick: async () => {
      try { await api(`/api/actions/triggers/${t.id}/run`, 'POST'); toast('Started'); } catch (e) { toastError(e); }
    } }, icon('play_arrow')),
    h('button.icon-btn.small', { title: 'History', 'aria-label': `History of ${t.name}`, onclick: () => runsDialog(t) }, icon('history')),
    t.kind === 'webhook' ? h('button.icon-btn.small', { title: 'New URL', 'aria-label': `New URL for ${t.name}`, onclick: async () => {
      if (!(await confirmDialog({ title: 'Make a new webhook URL?', message: 'The current URL stops working.', confirm: 'New URL' }))) return;
      try { showOnce(await api(`/api/actions/triggers/${t.id}/token`, 'POST', { hmac: t.hmac })); } catch (e) { toastError(e); }
    } }, icon('sync')) : null,
    h('button.icon-btn.small.danger', { title: 'Delete', 'aria-label': `Delete ${t.name}`, onclick: async () => {
      if (!(await confirmDialog({ title: `Delete ${t.name}?`, message: 'Its run history goes too.', confirm: 'Delete', danger: true }))) return;
      try { await api(`/api/actions/triggers/${t.id}`, 'DELETE'); draw(st); } catch (e) { toastError(e); }
    } }, icon('delete'))));
  return h('section.card.outlined.col.gap8',
    h('div.row', h('h3.title-m.grow', 'Triggers'), h('button.btn.tonal', { onclick: () => triggerDialog(st) }, icon('add'), 'New trigger')),
    h('p.body-s.muted', 'Run this agent with a prompt on a schedule, when a webhook is called, or when files change. Nobody watches a triggered run and its input may come from outside, so it gets no tools that touch this machine (no file reading, no commands) and never asks: only web search, the knowledge base, and the actions and tools you pre-approve for it.'),
    rows.length ? h('div.col.gap4', rows) : h('div.muted.body-m', 'No triggers yet.'));
}

function triggerDialog(st) {
  const { d, A } = st;
  const kinds = [{ value: 'schedule', label: 'Schedule', icon: 'schedule' }, { value: 'webhook', label: 'Webhook', icon: 'hub' }];
  if (d.admin) kinds.push({ value: 'folder', label: 'Folder', icon: 'folder_open' });
  let kind = 'schedule';
  let hmac = true;
  const pre = new Set();
  const nameIn = h('input', { type: 'text', placeholder: 'Morning summary' });
  const promptIn = h('textarea', { rows: 4, placeholder: 'What should the agent do each time?' });
  const extra = h('div.col');
  const drawExtra = () => {
    extra.textContent = '';
    if (kind === 'schedule') put(extra, field('When', st.schedIn ||= h('input', { type: 'text', value: '0 9 * * 1-5', spellcheck: 'false' }),
      'Cron (minute hour day month weekday), @daily, or "every 30 minutes". At most every 5 minutes; server time.'));
    if (kind === 'webhook') put(extra, switchRow('Require a signature', 'Callers send X-Astrala-Timestamp (unix seconds) and X-Astrala-Signature: sha256=HMAC(secret, timestamp + "." + body). Valid for 5 minutes, accepted once.', hmac, (x) => { hmac = x; }));
    if (kind === 'folder') put(extra, field('Folder on the server', st.folderIn ||= h('input', { type: 'text', placeholder: '/Users/me/Inbox' }), 'New or changed files (names only) are passed to the run.'));
  };
  drawExtra();
  const approvable = d.actions.filter((a) => a.needs_approval);
  const preTools = new Set();
  const offered = d.trigger_tools || [];
  const hostWarn = h('div.banner.warn', { hidden: true, role: 'alert' }, icon('warning'),
    h('div', 'You are giving this trigger tools that act on this machine. Its runs are unattended and read input from outside (a webhook body, file names, web pages): whoever writes that input may be able to make the agent use these tools. Pre-approve them only for input you fully control.'));
  const toolChip = (t) => {
    const b = h('button.chip', { type: 'button', 'aria-pressed': 'false', title: t.host ? 'Acts on this machine' : '', onclick: () => {
      preTools.has(t.name) ? preTools.delete(t.name) : preTools.add(t.name);
      b.classList.toggle('on'); b.setAttribute('aria-pressed', String(preTools.has(t.name)));
      hostWarn.hidden = !offered.some((x) => x.host && preTools.has(x.name));
    } }, t.host ? icon('dns') : null, t.label || t.name);
    return b;
  };
  dialog({
    title: 'New trigger', iconName: 'bolt', size: 'wide',
    body: h('div.col', h('div.act-seg', segmented(kinds, kind, (k) => { kind = k; drawExtra(); })), field('Name', nameIn), field('Prompt', promptIn), extra,
      approvable.length ? field('Pre-approve actions', h('div.row.wrap.gap8', approvable.map((a) => {
        const b = h('button.chip', { type: 'button', 'aria-pressed': 'false', onclick: () => { pre.has(a.name) ? pre.delete(a.name) : pre.add(a.name); b.classList.toggle('on'); b.setAttribute('aria-pressed', String(pre.has(a.name))); } }, a.name);
        return b;
      })), 'These may run without asking in this trigger\'s runs.') : null,
      offered.length ? field('Pre-approve tools', h('div.row.wrap.gap8', offered.map(toolChip)),
        d.can_grant_host ? 'Off by default. Tools marked with the server icon read or change files or run commands on this machine; only you (the owner / an admin) can pre-approve them, and only for your own trigger.'
          : 'Off by default. Tools that act on the server can be pre-approved by an admin only.') : null,
      hostWarn),
    actions: [{ label: 'Cancel' }, { label: 'Create', kind: 'filled', run: async (dl) => {
      const body = { kind, name: nameIn.value.trim(), prompt: promptIn.value.trim(), preapproved: [...pre], tools: [...preTools], hmac };
      if (kind === 'schedule') body.schedule = st.schedIn.value.trim();
      if (kind === 'folder') body.folder = st.folderIn.value.trim();
      try {
        const t = await api(`/api/actions/agents/${A.id}/triggers`, 'POST', body);
        st.schedIn = st.folderIn = null;
        dl.close(); draw(st);
        if (t.shown_once) showOnce(t);
      } catch (e) { toastError(e); }
    } }],
  });
}

function copyRow(label, value) {
  return field(label, h('div.row.gap8', h('input.mono.grow', { type: 'text', value, readonly: true, onfocus: (e) => e.target.select() }),
    h('button.icon-btn.small', { title: 'Copy', 'aria-label': `Copy ${label}`, onclick: async () => { try { await navigator.clipboard.writeText(value); toast('Copied'); } catch { toast('Select and copy it'); } } }, icon('content_copy'))));
}

function showOnce(t) {
  const url = location.origin + t.url;
  dialog({
    title: 'Webhook URL', iconName: 'webhook', size: 'wide',
    body: h('div.col', h('div.banner.warn', icon('visibility_off'), h('div', 'Copy these now: they are not shown again.')),
      copyRow('URL (POST)', url), t.hmac_secret ? copyRow('Signing secret', t.hmac_secret) : null,
      h('p.body-s.muted', 'POST JSON or text (up to 64 KB). The reply is 202 and the run happens in the background.'),
      BOOT.config?.mode !== 'server' ? h('p.body-s.muted', 'Astrala listens on this computer only unless you started it with --host.') : null),
    actions: [{ label: 'Done', kind: 'filled' }],
  });
}

async function runsDialog(t) {
  const list = h('div.col.gap8', h('div.muted', 'Loading…'));
  dialog({ title: `${t.name} — runs`, iconName: 'history', size: 'wide', body: list, actions: [{ label: 'Close' }] });
  try {
    const { runs } = await api(`/api/actions/triggers/${t.id}/runs`);
    list.textContent = '';
    if (!runs.length) { put(list, h('div.muted', 'No runs yet.')); return; }
    put(list, runs.map((r) => h('details.card.outlined.act-run',
      h('summary.row.gap8', h('span.chip.small.static' + (r.status === 'ok' ? '.ok' : r.status === 'error' ? '.err' : ''), r.status),
        h('span.grow', `${dateTime(r.started)} · ${r.source}`),
        r.session_id ? h('a.btn.text', { href: `#/chat/${r.session_id}` }, 'Open') : null),
      r.error ? h('div.banner.warn', icon('error'), h('div', r.error)) : null,
      r.output ? h('pre.act-pre', r.output) : null)));
  } catch (e) { toastError(e); }
}
