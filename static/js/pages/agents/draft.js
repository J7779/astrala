// The agent open in the editor and its unsaved changes. Each agent keeps its own draft until it is saved or discarded,
// so switching tabs, agents, pages or modes never drops an edit. The agent object keeps its identity: a save or a
// refresh from the server is merged into it, because the open tabs' controls write to that very object.

import { api, refreshAgents } from '../../core.js';
import { toast, toastError } from '../../ui.js';

const drafts = new Map();   // agent id -> { agent, base: as the server last had it, saving, kept: elements the editor keeps }
let D = null;
let changed = () => {};

const isMap = (v) => !!v && typeof v === 'object' && !Array.isArray(v);
const clone = (v) => (v === undefined ? undefined : JSON.parse(JSON.stringify(v)));
/** Deep equality for JSON values; a missing key equals null. */
export function same(a, b) {
  if (a === b || (a == null && b == null)) return true;
  if (!a || !b || typeof a !== 'object' || typeof b !== 'object' || Array.isArray(a) !== Array.isArray(b)) return false;
  if (Array.isArray(a)) return a.length === b.length && a.every((v, i) => same(v, b[i]));
  return [...new Set([...Object.keys(a), ...Object.keys(b)])].every((k) => same(a[k], b[k]));
}
/** Two lists of objects that describe the same items in the same order, so they can be merged item by item. */
const paired = (a, b) => Array.isArray(a) && Array.isArray(b) && a.length === b.length && a.length > 0
  && a.every((v, i) => isMap(v) && isMap(b[i]) && v.id === b[i].id);
/** Bring `local` up to date with `server` in place, keeping what was changed here since `was`. */
function adopt(local, was, server) {
  for (const k of new Set([...Object.keys(local), ...Object.keys(server)])) {
    const l = local[k]; const w = was ? was[k] : undefined; const s = server[k];
    if ((isMap(l) && isMap(s)) || paired(l, s)) adopt(l, w, s);
    else if (!same(l, w)) continue;
    else if (s === undefined) delete local[k];
    else local[k] = clone(s);
  }
}

export const agent = () => D && D.agent;
/** Elements the editor keeps for the open agent while another tab is in front (see editor.js). */
export const kept = () => D.kept;
const differs = (d) => !!d && !same(d.agent, d.base);
export const isDirty = () => differs(D);
/** Tell the draft that a control changed it. */
export const mark = () => changed();
/** Keep obj[key] in step with a text control. */
export function bind(obj, key, el, parse) { el.addEventListener('input', () => { obj[key] = parse ? parse(el.value) : el.value; mark(); }); return el; }
/** fn(saved): called after every change, with true when the draft has just been saved. */
export const onChange = (fn) => { changed = fn; };

/** Open an agent as the server has it now. Returns true when unsaved changes from earlier were put back. */
export function open(server) {
  const d = drafts.get(server.id);
  if (d) { adopt(d.agent, d.base, server); d.base = server; D = d; } else { D = { agent: clone(server), base: server, saving: null, kept: new Map() }; drafts.set(server.id, D); }
  return differs(D);
}
export function close() {
  // A kept element is only worth holding on to while it has something to save (the flow editor's own Save button says so).
  if (D) for (const [id, k] of D.kept) if (k.el.querySelector('#fl-save')?.disabled) D.kept.delete(id);
  if (D && !differs(D) && !D.kept.size) drafts.delete(D.agent.id);
  D = null;
}
export function discard(id) { drafts.delete(id); if (D && D.agent.id === id) D = null; }

export async function save(quiet) {
  const d = D;
  if (!d) return false;
  if (d.saving) { await d.saving; if (!differs(d)) return true; }
  const sent = clone(d.agent);
  const run = (async () => {
    try {
      const r = await api(`/api/agents/${sent.id}`, 'PUT', sent);
      adopt(d.agent, sent, r); d.base = r;
    } catch (e) { toastError(e); return false; }
    return true;
  })();
  d.saving = run;
  const ok = await run;
  if (d.saving === run) d.saving = null;
  if (!ok) return false;
  await refreshAgents().catch((e) => console.error(e));
  if (!quiet) toast('Agent saved');
  changed(true);
  return true;
}
/** Take in what the server changed by itself (a finished index, say) without touching unsaved edits. */
export async function sync() {
  const d = D;
  if (!d) return;
  const r = await api(`/api/agents/${d.agent.id}`);
  adopt(d.agent, d.base, r); d.base = r;
  changed();
}
/** Record a field that another endpoint has already stored, so that it does not count as an unsaved change. */
export function stored(id, patch) {
  const d = drafts.get(id);
  if (d) { Object.assign(d.agent, patch); Object.assign(d.base, clone(patch)); changed(); }
}

window.addEventListener('beforeunload', (e) => { if ([...drafts.values()].some(differs)) e.preventDefault(); });
