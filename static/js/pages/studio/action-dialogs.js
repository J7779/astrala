// Agent Studio → Actions → dialogs: edit an action, test it, import operations from an OpenAPI document.
// `st` is the tab's state in actions.js: { A, ctx, el, d, redraw() }.

import { h, icon, api, put } from '../../core.js';
import { toast, toastError, field, select, dialog, switchRow, segmented } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { advPart } from './mode-view.js';

const METHODS = ['GET', 'POST', 'PUT', 'PATCH', 'DELETE'];
/** How a connection signs in, naming the secrets it uses (never their values). */
export function credentials(c) {
  const auth = c.auth || {};
  const names = [...new Set([...JSON.stringify([auth, c.headers || {}]).matchAll(/\{\{\s*secret:([A-Za-z0-9_]+)\s*\}\}/g)].map((m) => m[1]))];
  const how = names.length ? `signs in with ${names.join(', ')}` : !auth.type || auth.type === 'none' ? 'no sign-in' : 'sign-in without a secret';
  return how + (c.allow_local ? ' · local address allowed' : '');
}
const pretty = (v) => { try { return JSON.stringify(v, null, 2); } catch { return String(v); } };

/** `a`: the action to edit, or null for a new one (for the connection `connId`, if given). */
export function actionDialog(st, a, connId = null) {
  const { d, A } = st;
  const v = a || { name: '', description: '', method: 'GET', path: '/', connection_id: connId || d.connections[0]?.id, extract: '', max_chars: 4000,
    params: { type: 'object', properties: {}, required: [] }, needs_approval: null, enabled: true };
  const nameIn = h('input', { type: 'text', value: v.name, placeholder: 'search_issues', spellcheck: 'false' });
  const descIn = h('input', { type: 'text', value: v.description, placeholder: 'What it does, for the model' });
  const connSel = select(d.connections.map((c) => ({ value: c.id, label: `${c.name} — ${c.base_url}` })), v.connection_id, () => drawCredentials());
  const credentialsLine = h('div.body-s.muted.act-cred');
  const drawCredentials = () => { credentialsLine.textContent = ''; const c = d.connections.find((x) => x.id === connSel.value); if (c) put(credentialsLine, icon('key'), `${c.base_url} · ${credentials(c)}`); };
  drawCredentials();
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
  const inputs = inputsEditor(paramsIn, () => method);
  pathIn.addEventListener('change', () => inputs.fromPath(pathIn.value));
  const extractIn = h('input', { type: 'text', value: v.extract, placeholder: '$.items[*].title', spellcheck: 'false' });
  const maxIn = h('input', { type: 'number', min: 200, max: 50000, value: v.max_chars });
  dialog({
    title: a ? `Edit ${a.name}` : 'New action', iconName: 'bolt', size: 'wide',
    body: h('div.col',
      h('div.grid2', field('Name', nameIn, 'Lower case letters, digits and _.'), field('Connection', connSel)),
      credentialsLine,
      field('Description', descIn),
      field('Method', h('div.act-seg', methodSeg)),
      field('Path', pathIn, 'Appended to the connection\'s base URL. {name} placeholders come from path parameters.'),
      inputs,
      advPart(field('Parameters (JSON schema)', paramsIn, 'Each property has a type and "x-in": path, query, header or body.'), () => !inputs.valid()),
      advPart(h('div.grid2', field('Pick from the response', extractIn, 'Optional, e.g. $.data[*].name'), field('Result limit (characters)', maxIn)), () => !!v.extract || v.max_chars !== 4000),
      approvalRow,
      advPart(h('div', switchRow('Enabled', null, enabled, (x) => { enabled = x; })), () => !v.enabled)),
    actions: [{ label: 'Cancel' }, { label: 'Save', kind: 'filled', run: async (dl) => {
      let params;
      try { params = JSON.parse(paramsIn.value || '{}'); } catch { toastError(new Error('The parameters are not valid JSON.')); return; }
      const body = { name: nameIn.value.trim(), description: descIn.value.trim(), connection_id: connSel.value, method, path: pathIn.value.trim(),
        params, extract: extractIn.value.trim(), max_chars: Number(maxIn.value) || 4000, needs_approval: approval, enabled };
      try {
        await api(a ? `/api/actions/items/${a.id}` : `/api/actions/agents/${A.id}/actions`, a ? 'PUT' : 'POST', body);
        dl.close(); toast('Saved'); st.redraw();
      } catch (e) { toastError(e); }
    } }],
  });
}

// ---- Simple mode: the parameters as rows. The JSON field stays the one source of truth; rows only edit it.
const WHERE = [{ value: 'path', label: 'In the path' }, { value: 'query', label: 'As ?name=value' }, { value: 'header', label: 'In a header' }, { value: 'body', label: 'In the body' }];

function inputsEditor(paramsIn, method) {
  const rows = h('div.col.gap8');
  const read = () => {
    try {
      const s = JSON.parse(paramsIn.value || '{}');
      if (!s || typeof s !== 'object' || Array.isArray(s) || (s.properties != null && (typeof s.properties !== 'object' || Array.isArray(s.properties)))) return null;
      const props = s.properties || {};
      if (Object.values(props).some((p) => !p || typeof p !== 'object')) return null;
      return { ...s, properties: props, required: Array.isArray(s.required) ? s.required : [] };
    } catch { return null; }
  };
  const update = (fn) => { const s = read(); if (s) { fn(s); paramsIn.value = pretty(s); } };
  const need = (s, name, on) => { s.required = s.required.filter((x) => x !== name); if (on) s.required.push(name); };
  const add = (name, where) => update((s) => { s.properties[name] = { type: 'string', 'x-in': where }; if (where === 'path') need(s, name, true); });
  const rename = (from, to) => update((s) => {
    s.properties = Object.fromEntries(Object.entries(s.properties).map(([k, p]) => [k === from ? to : k, p]));
    s.required = s.required.map((x) => (x === from ? to : x));
  });
  const draw = () => {
    rows.textContent = '';
    const s = read(); el.hidden = !s; if (!s) return;
    for (const [name, p] of Object.entries(s.properties)) {
      const nameIn = h('input.input.dense', { type: 'text', value: name, spellcheck: 'false', 'aria-label': 'Input name', onchange: () => {
        const to = nameIn.value.trim(); const now = read();
        if (!to || (to !== name && now && to in now.properties)) { nameIn.value = name; toast(to ? 'There is already an input with that name.' : 'An input needs a name.'); return; }
        if (to !== name) { rename(name, to); draw(); }
      } });
      const desc = h('input.input.dense', { type: 'text', value: p.description || '', placeholder: 'What it is, for the model', 'aria-label': `Description of ${name}`, onchange: () => update((x) => { if (desc.value.trim()) x.properties[name].description = desc.value.trim(); else delete x.properties[name].description; }) });
      const where = select(WHERE, p['x-in'] || 'query', (v) => { update((x) => { x.properties[name]['x-in'] = v; if (v === 'path') need(x, name, true); }); draw(); }, 'input.dense');
      where.setAttribute('aria-label', `Where ${name} goes`);
      const required = h('input.cb', { type: 'checkbox', checked: s.required.includes(name), disabled: p['x-in'] === 'path', onchange: (e) => update((x) => need(x, name, e.target.checked)) });
      put(rows, h('div.act-in', nameIn, where, desc, h('label.check', required, 'Required'),
        h('button.icon-btn.small', { type: 'button', title: `Remove ${name}`, 'aria-label': `Remove input ${name}`, onclick: () => { update((x) => { delete x.properties[name]; need(x, name, false); }); draw(); addBtn.focus(); } }, icon('close'))));
    }
  };
  const addBtn = h('button.btn.small.text', { type: 'button', onclick: () => {
    const have = read().properties; let i = 1; while (`input${i}` in have) i++;
    add(`input${i}`, method() === 'GET' || method() === 'DELETE' ? 'query' : 'body'); draw();
    const last = rows.lastElementChild?.querySelector('input'); if (last) { last.focus(); last.select(); }
  } }, icon('add'), 'Add input');
  const el = h('div.col.gap8.simple-only', h('div.lab.label-m', 'What the agent fills in'), rows, h('div', addBtn));
  paramsIn.addEventListener('input', draw);
  el.valid = () => !!read();
  // a {name} typed in the path needs an input: add the missing ones (Simple mode only shows rows, so they are seen)
  el.fromPath = (path) => {
    if (isAdvanced()) return;
    const s = read(); if (!s) return;
    for (const [, name] of String(path).split('?')[0].matchAll(/\{([^{}]+)\}/g)) if (!(name in s.properties)) add(name, 'path');
    draw();
  };
  draw();
  return el;
}

/** Simple mode: one field per argument of a test call. Null when an argument is a list or an object (JSON is needed). */
function argumentFields(a, argsIn) {
  const props = Object.entries(a.params.properties || {});
  if (props.some(([, p]) => p.type === 'object' || p.type === 'array')) return null;
  if (!props.length) return h('div.body-m.muted', 'This action needs no input.');
  const set = (k, v) => { let args; try { args = JSON.parse(argsIn.value || '{}'); } catch { args = {}; } args[k] = v; argsIn.value = pretty(args); };
  const start = JSON.parse(argsIn.value);
  return props.map(([k, p]) => {
    if (p.type === 'boolean') return switchRow(k, p.description || null, !!start[k], (v) => set(k, v));
    const number = p.type === 'integer' || p.type === 'number';
    return field(k, h('input', { type: number ? 'number' : 'text', step: p.type === 'number' ? 'any' : null, value: start[k] ?? '', oninput: (e) => set(k, number ? Number(e.target.value) : e.target.value) }), p.description);
  });
}

export function testDialog(a) {
  const skeleton = {};
  for (const [k, p] of Object.entries(a.params.properties || {})) skeleton[k] = p.default ?? (p.type === 'integer' || p.type === 'number' ? 0 : p.type === 'boolean' ? false : '');
  const argsIn = h('textarea.mono', { rows: 6, spellcheck: 'false', 'aria-label': 'Arguments' });
  argsIn.value = pretty(skeleton);
  const out = h('div.col.gap8.act-test-out');
  const note = a.method !== 'GET' ? 'This sends a real ' + a.method + ' request.' : null;
  const form = argumentFields(a, argsIn);
  dialog({
    title: `Test ${a.name}`, iconName: 'play_arrow', size: 'wide',
    body: h('div.col', form ? h('div.col.gap8.simple-only', form, note ? h('div.banner.warn', icon('warning'), note) : null) : null, advPart(field('Arguments', argsIn, note), () => !form), out),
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
          advPart(h('div.label-m', 'Request (secrets masked)'), () => !r.ok),
          advPart(h('pre.act-pre', `${r.request.method} ${r.request.url}\n${Object.entries(r.request.headers).map(([k, v]) => `${k}: ${v}`).join('\n')}${r.request.body ? '\n\n' + r.request.body : ''}`), () => !r.ok),
          h('div.label-m', 'What the agent sees'),
          h('pre.act-pre', r.text),
          advPart(h('details', h('summary.label-m', 'Raw response'), h('pre.act-pre', r.response.body)), () => !r.ok));
      } catch (e) { out.textContent = ''; toastError(e); }
    } }],
  });
}

export function importDialog(st) {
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
  const dl = dialog({ title: 'Import from OpenAPI', iconName: 'file_upload', size: 'wide', body: step, actions: [] });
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
          dl.close(); st.redraw();
        } catch (e) { toastError(e); }
      } }, 'Add actions'));
    dl.el.append(foot); dl.footer = foot;
  };
  first();
}
