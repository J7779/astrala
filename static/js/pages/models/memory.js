// The "In memory" card: what is loaded, when it unloads, and what happened recently. Simple mode shows only what needs
// attention (warnings, failed loads, memory that was not given back); the library rows already say what is loaded.

import { h, icon, put, S, api, bytes, duration, ago, shortModel, refreshModels, ctxShort } from '../../core.js';
import { unloadModel, openSettings } from '../../app.js';
import { isAdvanced } from '../../mode.js';
import { M } from './state.js';

let mem = null; let memAt = 0; let pollTimer = 0; let tickTimer = 0; let drawn = ''; let counts = [];

/** Follow memory while the page is on screen. */
export function startMemory() { pollMemory(); clearInterval(tickTimer); tickTimer = setInterval(tick, 500); }
export function stopMemory() { clearTimeout(pollTimer); clearInterval(tickTimer); }

/** What is loaded right now. Polled every 2 s, and only while this page is on screen. */
export async function pollMemory() {
  clearTimeout(pollTimer);
  if (S.page !== 'models' || document.hidden) return;
  try { mem = await api('/api/models/loaded'); memAt = performance.now(); } catch {}
  const sig = mem ? mem.loaded.map((l) => `${l.model}:${l.state}`).join(',') : '';
  if (sig !== (M.els.memory.dataset.models || '')) { M.els.memory.dataset.models = sig; refreshModels().catch(() => {}); }
  renderMemory();
  pollTimer = setTimeout(pollMemory, 2000);
}

const UNLOAD_REASONS = { idle: 'idle', evicted: 'made room for another model', requested: 'unloaded by hand', manual: 'unloaded by hand', sleep: 'put to sleep', stray: 'left over from an earlier run', shutdown: 'Astrala stopped' };
const policyText = () => {
  const secs = +(S.settings.idle_unload_seconds ?? 5);
  return secs <= 0 ? 'stays loaded until you unload it' : secs <= 5 ? 'is unloaded right after its reply' : `is unloaded after ${duration(secs)} without use`;
};
const warningsOf = (l) => (S.status.model === l.model ? S.status.warnings || [] : []);
const isProblem = (e) => e.action === 'load_failed' || (e.action === 'unload' && e.verified === false);

function memoryRow(l) {
  const p = S.providers.find((x) => x.id === l.provider);
  const facts = [p ? p.label : l.provider, l.memory_gb ? `${l.memory_gb} GB` : null, l.context ? `${ctxShort(l.context)} context` : null].filter(Boolean).join(' · ');
  const count = h('span.body-s.mem-count');
  counts.push([count, l]);
  return h('div.model-row.mem-row',
    h('span.dot.' + (l.state === 'ready' ? 'ready' : 'loading')),
    h('div.grow', h('div.row.gap8.wrap', h('span.title-s.ellipsis', { title: l.model }, shortModel(l.model)),
      l.generating ? h('span.chip.small.static.ok', h('span.spinner.small'), l.generating > 1 ? `generating × ${l.generating}` : 'generating') : null),
      h('div.body-s.muted', facts), warningsOf(l).map((w) => h('div.body-s.mem-warn', icon('warning', 's16'), w))),
    count,
    h('button.btn.small.tonal', { disabled: l.state === 'unloading', onclick: async () => { await unloadModel(l.model); pollMemory(); } }, icon('eject'), 'Unload'));
}
function memoryEvent(e) {
  const failed = e.action === 'load_failed'; const unsure = e.action === 'unload' && e.verified === false;
  return h('div.mem-event' + (failed ? '.err' : unsure ? '.warn' : ''), { title: e.note || e.error || '' },
    icon(failed ? 'error' : unsure ? 'warning' : 'eject', 's18'),
    h('div.grow', h('b', shortModel(e.model)), failed ? ` could not be loaded: ${e.error || 'unknown error'}`
      : ` unloaded · ${UNLOAD_REASONS[e.reason] || e.reason || 'unloaded'}${e.freed_bytes ? ` · ${bytes(e.freed_bytes)} freed` : ''}`,
      unsure ? h('div.mem-note', e.note || 'Astrala could not confirm that the memory was released.') : null),
    h('span.muted.mem-when', ago(e.t)));
}

export function renderMemory(force = false) {
  const box = M.els.memory;
  if (!box) return;
  const full = isAdvanced();
  const recent = mem ? mem.events.filter((e) => e.action !== 'load').slice(-4).reverse() : [];
  const events = full ? recent : recent.filter(isProblem);
  const all = mem ? mem.loaded : S.loaded || [];
  // Simple: only models with a warning, or that the list below does not show
  const loaded = full ? all : all.filter((l) => warningsOf(l).length || (S.models.length && !S.models.some((m) => m.id === l.model)));
  const now = Date.now() / 1000;
  const sig = JSON.stringify([full, loaded.map((l) => [l.model, l.state, l.memory_gb, l.context, l.generating, l.unload_in == null]), events.map((e) => [e.t, Math.floor((now - e.t) / 60)]),
    mem && mem.queue, S.settings.idle_unload_seconds, S.status.model, (S.status.warnings || []).length]);
  if (force || sig !== drawn) {
    drawn = sig; counts = [];
    box.textContent = '';
    if (full) put(box, fullCard(loaded, events));
    else if (loaded.length || events.length) {
      put(box, h('div.card.filled.mem-card', h('div.title-s', 'Needs attention'),
        loaded.length ? h('div.mem-list', loaded.map(memoryRow)) : null, events.length ? h('div.mem-events', events.map(memoryEvent)) : null));
    }
  }
  if (full) {
    const sys = S.status.system_memory;
    M.els.sysMem.textContent = sys ? `${sys.used_gb} / ${sys.total_gb} GB` : '–';
  }
  tick();
}
function fullCard(loaded, events) {
  const total = loaded.reduce((t, l) => t + (l.memory_gb || 0), 0);
  const queue = (mem && mem.queue) || 0;
  M.els.sysMem = h('b');
  return h('div.card.filled.mem-card',
    h('div.row.wrap',
      h('span.status-orb' + (loaded.length ? '.ready' : ''), icon('memory')),
      h('div.grow', h('div.title-m', 'In memory'),
        h('div.body-s.muted', loaded.length ? `${loaded.length} model${loaded.length === 1 ? '' : 's'} loaded${total ? ` · ${total.toFixed(1)} GB` : ''}${queue ? ` · ${queue} request${queue === 1 ? '' : 's'} waiting` : ''}`
          : `Nothing is loaded right now. A model loads when a chat needs it and ${policyText()}.`)),
      h('div.status-facts', h('div', M.els.sysMem, h('span', 'system memory'))),
      h('button.btn.small.text', { onclick: () => openSettings('generation') }, icon('settings'), 'Memory settings'),
      h('button.btn.tonal', { disabled: !loaded.length, onclick: async () => { await unloadModel(); pollMemory(); } }, icon('eject'), 'Unload all')),
    loaded.length ? h('div.mem-list', loaded.map(memoryRow)) : null,
    events.length ? h('div.mem-events', h('div.label-s.muted', 'RECENTLY'), events.map(memoryEvent)) : null);
}
/** Count the "unloads in N s" labels down between polls. */
function tick() {
  const since = (performance.now() - memAt) / 1000;
  for (const [el, l] of counts) {
    const left = l.unload_in == null ? null : Math.max(0, l.unload_in - since);
    el.textContent = l.state === 'unloading' ? 'Unloading…' : l.state === 'downloading' ? 'Downloading…' : l.state !== 'ready' ? 'Loading…'
      : l.generating ? 'In use' : left == null ? 'Stays loaded' : left < 1 ? 'Unloading…' : `Unloads in ${left < 60 ? `${Math.ceil(left)} s` : duration(left)}`;
  }
}
