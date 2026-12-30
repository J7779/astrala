// Shared by the Test tab, its sub-views and the "Test your agent" panel: the API root, small text helpers, the version
// and model pickers.

import { h, icon, api, S } from '../../core.js';
import { toastError } from '../../ui.js';

export const API = '/api/studiotest';

let metaCall = null;
/** What the server can check (expectation kinds, kinds of personal data). Asked once; asked again after a failure. */
export function testMeta() {
  metaCall = metaCall || api(`${API}/status`).catch(() => { metaCall = null; return { expect_kinds: [], pii_types: [] }; });
  return metaCall;
}

export const lines = (s) => String(s || '').split('\n').map((x) => x.trim()).filter(Boolean);
export const pre = (text, cls = '') => h('pre.st-pre' + (cls ? '.' + cls : ''), typeof text === 'string' ? text : JSON.stringify(text, null, 2));
export const chip = (text, cls = '') => h('span.st-chip' + (cls ? '.' + cls : ''), text);
export const fmtS = (s) => (s == null ? '–' : `${Number(s).toFixed(s < 10 ? 2 : 1)} s`);
export const card = (title, ic, ...kids) => h('section.st-card', h('h3', icon(ic), title), ...kids);

export function modelOptions(first) {
  return [{ value: '', label: first }, ...(S.models || []).filter((m) => !m.embedding).map((m) => ({ value: m.id, label: `${m.provider_label || ''} · ${m.label || m.id}` }))];
}
export async function targets(A) {
  const env = await api(`${API}/agents/${A.id}/environments`).catch(() => ({ versions: [], environments: [] }));
  return [{ value: 'draft', label: 'Draft (saved)' },
    ...env.environments.filter((e) => e.version != null).map((e) => ({ value: `env:${e.env}`, label: `${e.env} · version ${e.version}` })),
    ...env.versions.map((v) => ({ value: `version:${v.version}`, label: `Version ${v.version}${v.note ? ` · ${v.note}` : ''}` }))];
}

/** Let somebody choose a JSON file and pass its content on. */
export function pickJson(onData) {
  const input = h('input', { type: 'file', accept: '.json,application/json', hidden: true, onchange: async () => {
    const f = input.files[0]; if (!f) return;
    try { await onData(JSON.parse(await f.text())); } catch (e) { toastError(e.message.includes('JSON') ? new Error('That file is not valid JSON.') : e); }
  } });
  document.body.append(input); input.click(); setTimeout(() => input.remove(), 60000);
}
