// Server and model status: polling, and loading or unloading a model.
// S.status describes one model: the open chat's (S.statusModel, set by the chat page through watchModel).

import { $, S, api, emit, on, refreshModels } from '../core.js';
import { toastError } from '../ui.js';

let statusTimer = 0; let statusSeq = 0;
export async function pollStatus() {
  clearTimeout(statusTimer);
  const my = ++statusSeq; const want = S.statusModel;
  let st;
  try { st = await api('/api/status' + (want ? `?model=${encodeURIComponent(want)}` : '')); } catch { st = { state: 'error', model: null, error: 'Server unreachable', offline: true }; }
  if (my !== statusSeq) return;      // a newer poll (perhaps for another chat's model) is already on its way
  const prev = S.status;
  S.status = st;
  if (!st.offline) S.loaded = st.loaded || [];
  emit('status', prev);
  const badge = $('#dl-badge');
  if (badge) badge.hidden = !st.downloads_active;
  const mem = (x) => (x.loaded || []).map((l) => `${l.model}:${l.state}`).join(',');
  if (prev && !st.offline && ((prev.model === st.model && prev.state !== st.state) || mem(prev) !== mem(st))) refreshModels().catch(() => {});
  const busy = st.state === 'loading' || st.state === 'downloading' || st.generating || st.downloads_active || st.queue
    || (st.loaded || []).some((l) => l.state !== 'ready' || l.generating || l.unload_in != null);
  statusTimer = setTimeout(pollStatus, busy ? 1000 : 4000);
}
on('status', () => { document.body.classList.toggle('offline', !!S.status.offline); });

/** Make status polling follow this model (the open chat's). */
export function watchModel(id) {
  if ((id || null) === S.statusModel) return;
  S.statusModel = id || null;
  pollStatus();
}
/** Start loading a model. `opts.polite` (a chat was merely opened): the server skips it when another model is in use. */
export async function loadModel(id, opts = {}) {
  try {
    await api('/api/models/load', 'POST', { model: id, ...opts });
    if (!opts.polite && id === S.status.model && S.status.state !== 'ready') { S.status = { ...S.status, state: 'loading', error: null }; emit('status'); }
    pollStatus();
    return true;
  } catch (e) { if (!opts.quiet) toastError(e); return false; }
}
/** Unload one model, or everything when no id is given. */
export async function unloadModel(id) {
  try { await api('/api/models/unload', 'POST', typeof id === 'string' && id ? { model: id } : {}); pollStatus(); refreshModels().catch(() => {}); } catch (e) { toastError(e); }
}
