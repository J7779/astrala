// The "Providers" tab: which backends answer, custom endpoints, and the llama.cpp settings file. Also the notice the
// library shows, in both modes, when a provider that is needed does not answer.

import { h, icon, put, S, api } from '../../core.js';
import { toast, toastError, dialog, confirmDialog, field, switchEl } from '../../ui.js';
import { openSettings } from '../../app.js';
import { M, refresh } from './state.js';
import { openPreset } from './preset-editor.js';

const PROVIDER_ICON = { mlx: 'memory', llamacpp: 'terminal', ollama: 'dns', lmstudio: 'dns' };
// what was typed into a card and not saved yet: the tab is redrawn whenever the model list changes
const drafts = new Map();

function providerCard(p) {
  const remote = !p.managed;
  const draft = drafts.get(p.id) || {};
  const keep = (patch) => drafts.set(p.id, { ...drafts.get(p.id), ...patch });
  const url = remote ? h('input.input.dense', { type: 'url', value: draft.url ?? (p.url || ''), placeholder: 'http://127.0.0.1:8000', spellcheck: 'false', oninput: (e) => keep({ url: e.target.value }) }) : null;
  const key = remote ? h('input.input.dense', { type: 'password', value: draft.key || '', placeholder: p.has_key ? 'API key saved (leave empty to keep)' : 'API key (optional)', autocomplete: 'off', oninput: (e) => keep({ key: e.target.value }) }) : null;
  const save = async () => {
    try {
      const body = { url: url.value };
      if (key.value) body.api_key = key.value;
      await api(`/api/providers/${p.id}`, 'PUT', body);
      drafts.delete(p.id);
      toast('Saved'); refresh(true);
    } catch (e) { toastError(e); }
  };
  const toggle = async (v) => { try { await api(`/api/providers/${p.id}`, 'PUT', { enabled: v }); refresh(true); } catch (e) { toastError(e); } };
  const remove = async () => {
    if (!(await confirmDialog({ title: `Remove ${p.label}?`, confirm: 'Remove', danger: true, message: 'The endpoint is removed from Astrala. Nothing changes on the server itself.' }))) return;
    try { await api(`/api/providers/${p.id}`, 'DELETE'); drafts.delete(p.id); refresh(true); } catch (e) { toastError(e); }
  };
  return h('div.card.outlined.provider-card',
    h('div.row', h('span.avatar', { style: { background: p.available ? 'var(--primary)' : 'var(--outline)' } }, icon(PROVIDER_ICON[p.kind] || 'link')),
      h('div.grow', h('div.title-s', p.label), h('div.body-s.muted', p.managed ? (p.kind === 'mlx' ? 'Runs in this process' : 'Server started and stopped by Astrala') : p.kind === 'custom' ? 'OpenAI-compatible endpoint' : 'Detected automatically when it is running')),
      h('span.chip.small.static' + (p.available ? '.ok' : ''), h('span.dot' + (p.available ? '.ok' : '')), p.available ? 'available' : 'not running'),
      remote ? switchEl(p.enabled, toggle, { label: `Use ${p.label}` }) : null),
    h('div.body-s.muted', p.detail || ''),
    remote ? h('div.col.gap8', h('div.grid2', field('Address', url), field('API key', key)),
      h('div.row', h('span.body-s.muted.grow', `${p.models || 0} model${p.models === 1 ? '' : 's'} listed`),
        p.kind === 'custom' ? h('button.btn.small.text.danger', { onclick: remove }, 'Remove') : null,
        h('button.btn.small.tonal', { onclick: save }, 'Save'))) : null);
}
function addEndpoint() {
  const name = h('input', { type: 'text', placeholder: 'e.g. vLLM on the Mac mini' });
  const url = h('input', { type: 'url', placeholder: 'http://127.0.0.1:8000', spellcheck: 'false' });
  const key = h('input', { type: 'password', placeholder: 'Only if the server needs one', autocomplete: 'off' });
  dialog({ title: 'Add an OpenAI-compatible endpoint', iconName: 'link',
    body: h('div.col', h('p.body-m.muted', 'Any local server that speaks the OpenAI chat API: llama-server, vLLM, mlx_lm.server, text-generation-webui, and so on. Astrala lists its models and uses native tool calls and reasoning when the server provides them.'),
      field('Name', name), field('Address', url, 'With or without /v1.'), field('API key', key)),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Add endpoint', kind: 'filled', run: async (x) => {
      try { const p = await api('/api/providers', 'POST', { name: name.value, url: url.value, api_key: key.value }); x.close(); toast(p.available ? `${p.label} is reachable` : `${p.label} added, but it is not answering yet`); refresh(true); } catch (e) { toastError(e); }
    } }] });
}
async function openRawFile() {
  let data;
  try { data = await api('/api/presets'); } catch (e) { toastError(e); return; }
  const ta = h('textarea.input.mono.preset-raw', { spellcheck: 'false', rows: 24, 'aria-label': 'models.ini' });
  ta.value = data.text;
  dialog({ title: 'models.ini', iconName: 'code', size: 'wide', body: h('div.col.gap8', h('div.body-s.muted.mono', data.path), ta),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Save file', kind: 'filled', run: async (x) => { try { await api('/api/presets', 'PUT', { text: ta.value }); toast('Saved'); x.close(); refresh(true); } catch (e) { toastError(e); } } }] });
}
function importBanner() {
  const { migration } = M;
  if (!migration || !(migration.available || migration.imported)) return null;
  const run = async () => {
    try { const r = await api('/api/migrate/llama', 'POST', {}); toast(`Imported: ${r.added.length} added, ${r.updated.length} updated`); refresh(true); } catch (e) { toastError(e); }
  };
  return h('div.banner', icon('swap_horiz'),
    h('div.grow', h('div', migration.imported ? `Models and settings from the Llama app were imported on ${migration.imported}.` : 'A Llama app configuration was found on this Mac.'),
      h('div.body-s.muted', 'Imports models.ini and your models.user.ini (your overrides win) and copies LoRA files into Astrala’s data folder. The originals are only read.')),
    migration.available ? h('button.btn.small.text', { onclick: run }, migration.imported ? 'Import again' : 'Import') : null);
}
export function renderProviders() {
  const st = S.status || {};
  return h('div.col.gap16',
    h('div.row.wrap', h('p.body-m.muted.grow', 'Astrala checks which backends are running each time the model list is refreshed.'),
      h('button.btn.tonal', { onclick: () => refresh(true) }, icon('sync'), 'Detect again'), h('button.btn.filled', { onclick: addEndpoint }, icon('add'), 'Add endpoint')),
    h('div.provider-grid', S.providers.map(providerCard)),
    h('div.section-title', 'llama.cpp presets'),
    h('div.card.outlined.col',
      h('div.row.wrap', h('div.grow', h('div.title-s', 'Startup settings file'), h('div.body-s.muted.mono', 'data/models.ini'), h('div.body-s.muted', `Runtime: ${st.llama_runtime || 'not found'}`)),
        h('button.btn.small.tonal', { onclick: () => openPreset('*') }, icon('tune'), 'Defaults for all llama.cpp models'),
        h('button.btn.small.tonal', { onclick: openRawFile }, icon('code'), 'Edit the whole file')),
      importBanner()));
}

/** Providers that should answer and do not: the built-in engine, an endpoint that was added by hand, or the one the
 *  default model lives on. Ollama or LM Studio simply not running is normal and gets no notice. */
const failing = () => S.providers.filter((p) => !p.available && p.enabled !== false
  && (p.managed || p.kind === 'custom' || String(S.settings.default_model || '').startsWith(`${p.id}::`)));

export function providerNotices(showProviders) {
  const box = h('div.col.gap8');
  for (const p of failing()) {
    put(box, h('div.banner.warn', { role: 'status' }, icon('warning'),
      h('div.grow', h('b', p.managed ? 'The engine that runs models is missing' : `${p.label} is not answering`),
        h('div.body-s', p.managed ? `${p.label}: ${p.detail || 'not available'}. Downloaded models cannot run until it is installed.` : p.detail || 'Check that it is running and that its address is right.')),
      p.managed ? h('button.btn.small.text', { onclick: () => openSettings('engines') }, 'Install') : h('button.btn.small.text', { onclick: showProviders }, 'Check')));
  }
  return box.childElementCount ? box : null;
}
