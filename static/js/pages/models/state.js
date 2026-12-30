// What the Models page and its windows share: the data they show and the one function that fetches it again.
// After a refresh the bus event 'models-page' tells the page to draw; no module here imports the page itself.

import { S, api, emit, refreshModels } from '../../core.js';
import { toastError } from '../../ui.js';

export const M = {
  els: {},              // the page's fixed boxes (see models.js)
  tab: 'library',       // library | providers | embeddings
  taskFilter: 'all',    // which kind of model the library shows
  jobs: [],             // downloads
  local: null, embeds: null, migration: null, imgStatus: null,
  tooLarge: new Set(),  // ids of models that do not fit in this computer's memory
};

export async function refresh(force) {
  try {
    await refreshModels(force);
    [M.local, M.embeds, M.migration, M.imgStatus] = await Promise.all([api('/api/hub/local' + (force ? '?refresh=1' : '')), api('/api/embeddings'),
      api('/api/migrate/llama'), api('/api/imagegen/status').catch(() => null), checkFit()]);
  } catch (e) { toastError(e); }
  emit('models-page');
}

/** Which of the models Astrala runs itself are too large for this computer (an estimate; no answer = no warning). */
async function checkFit() {
  const items = S.models.filter((m) => m.managed && m.size && !m.missing).slice(0, 100).map((m) => ({ id: m.id, size: m.size, context: m.context }));
  if (!items.length) { M.tooLarge = new Set(); return; }
  try {
    const r = await api('/api/modelsx/fit/sizes', 'POST', { items });
    M.tooLarge = new Set(r.items.filter((i) => i.verdict === 'too-large').map((i) => i.id));
  } catch {}
}
