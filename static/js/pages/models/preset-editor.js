// Startup settings of one model (or '*', the defaults for every llama.cpp model): a form over its section of models.ini,
// and the raw section. Simple mode shows the few fields people change, plus every field that has a value of its own, so
// nothing acts unseen; "All settings" (or Advanced mode) shows the whole form and the raw view.

import { h, icon, put, on, S, api, shortModel, refreshModels } from '../../core.js';
import { toast, toastError, dialog, tabs, select } from '../../ui.js';
import { loadModel, pollStatus } from '../../app.js';
import { isAdvanced } from '../../mode.js';
import { pollMemory } from './memory.js';

const IDLE = 'astrala-idle-unload';   // when this model leaves memory, overriding Settings → Memory
const IDLE_OPTIONS = [['', 'Use global setting'], ['5', 'Right after each reply'], ['60', 'After 1 minute'], ['300', 'After 5 minutes'], ['900', 'After 15 minutes'], ['3600', 'After 60 minutes'], ['never', 'Never']];
/** The Simple form, in order: key → plainer label and help. astrala-context is for models without ctx-size. */
const SIMPLE = {
  'ctx-size': ['How much it remembers (tokens)', 'A longer memory for each chat uses more of the computer’s memory. 0 = as much as the model supports.'],
  'astrala-context': ['How much it remembers (tokens)', 'The longest conversation the model takes in at once.'],
  'astrala-reasoning': ['Thinking', 'How long it thinks before it answers, when a chat does not say.'],
  temp: ['Creativity (temperature)', 'Lower is more predictable, higher is more varied.'],
  [IDLE]: ['Unload from memory', 'When to free the memory it uses.'],
  'astrala-system-prompt': ['Standing instructions', 'Used when a chat or agent does not set its own.'],
};
const FILES = ['model', 'mmproj'];     // filled in by Astrala when it finds a model: shown as a line, not as fields
const LEVELS = { off: 'Off', low: 'Low', medium: 'Medium', high: 'High', xhigh: 'Max' };   // as in a chat's reasoning menu
const isSet = (v) => v != null && v !== '';
const truthy = (v) => ['1', 'true', 'on'].includes(String(v).toLowerCase());

/** The control for one field. `cur`: its value now; `inherited`: the value from the defaults for all models, if any. */
function control(f, cur, inherited, set) {
  const ph = inherited != null ? `${inherited} (from defaults)` : f.placeholder || '';
  if (f.key === IDLE) {
    const now = ['0', 'off'].includes(String(cur).toLowerCase()) ? 'never' : String(cur).toLowerCase();
    const opts = IDLE_OPTIONS.some(([v]) => v === now) ? IDLE_OPTIONS : [...IDLE_OPTIONS, [now, `After ${now} seconds`]];
    return select(opts.map(([value, label]) => ({ value, label })), now, set);
  }
  if (f.type === 'bool') return select([{ value: '', label: inherited != null ? `Default (${inherited === '1' ? 'on' : 'off'})` : 'Default' }, { value: '1', label: 'On' }, { value: '0', label: 'Off' }], truthy(cur) ? '1' : cur === '' ? '' : '0', set);
  if (f.type === 'select') {
    const values = f.options.includes(cur) ? f.options : [...f.options, cur];   // a hand-written value stays selected
    return select(values.map((o) => ({ value: o, label: (f.key === 'astrala-reasoning' && LEVELS[o]) || o || (inherited != null ? `Default (${inherited})` : 'Default') })), cur, set);
  }
  if (f.type === 'textarea') { const t = h('textarea', { rows: 4, placeholder: ph, oninput: (e) => set(e.target.value) }); t.value = cur; return t; }
  return h('input' + (f.type === 'path' || f.type === 'json' ? '.mono' : ''), { type: f.type === 'int' || f.type === 'float' ? 'number' : 'text', value: cur, placeholder: ph,
    step: f.step || (f.type === 'float' ? 'any' : null), min: f.min, max: f.max, spellcheck: 'false', oninput: (e) => set(e.target.value) });
}

export async function openPreset(modelId) {
  let data;
  try { data = await api(`/api/preset?model=${encodeURIComponent(modelId)}`); } catch (e) { toastError(e); return; }
  const isGlobal = modelId === '*';
  const inMemory = () => (S.loaded || []).some((l) => l.model === modelId);
  let mode = 'form'; let all = isGlobal;
  const full = () => isAdvanced() || all;
  const changes = {};                   // edits that are not saved yet; every redraw starts from them
  const formBox = h('div.preset-form');
  const raw = h('textarea.input.mono.preset-raw', { spellcheck: 'false', rows: 18, 'aria-label': 'Raw settings' });
  const warnBox = h('div.col.gap8');
  const view = h('div');

  const valueOf = (key) => (key in changes ? changes[key] : data.values[key] ?? '');
  const fieldEl = (f, plain) => {
    const [label, help] = (plain && SIMPLE[f.key]) || (f.key === IDLE ? ['Unload from memory', 'Overrides Settings → Generation → Memory for this model.'] : [f.label, f.help]);
    return h('label.field' + (f.wide ? '.wide' : ''), h('span.lab', label, plain ? null : h('span.mono.muted.key', f.key)),
      control(f, valueOf(f.key), data.inherited && data.inherited[f.key], (v) => { changes[f.key] = v; }), help ? h('span.help', help) : null);
  };
  const drawAll = (fields) => {
    for (const g of data.form) put(formBox, h('div.section-title', g.title), h('div.grid2', g.fields.map((f) => fieldEl(f, false))));
    const known = new Set(fields.map((f) => f.key));
    const extra = Object.entries(data.values).filter(([k]) => !known.has(k));
    if (extra.length) put(formBox, h('div.section-title', 'Other keys in this section'), h('div.kv.mono', extra.map(([k, v]) => [h('span', k), h('b.ellipsis', { title: v }, v)])), h('div.body-s.muted', 'Edit these in the raw view.'));
  };
  const drawSimple = (fields) => {
    const byKey = Object.fromEntries(fields.map((f) => [f.key, f]));
    const usual = Object.keys(SIMPLE).filter((k) => byKey[k] && !(k === 'astrala-context' && byKey['ctx-size']));
    const own = fields.filter((f) => !usual.includes(f.key) && !FILES.includes(f.key) && (f.key in changes || isSet(data.values[f.key])));
    const extra = Object.entries(data.values).filter(([k, v]) => !byKey[k] && isSet(v));
    const files = FILES.map((k) => valueOf(k)).filter(isSet).map((p) => String(p).split('/').pop());
    const fromDefaults = Object.entries(data.inherited || {}).filter(([k, v]) => isSet(v) && !isSet(valueOf(k)) && !usual.includes(k));
    put(formBox, h('div.grid2', usual.map((k) => fieldEl(byKey[k], true))),
      own.length ? [h('div.section-title', 'Also set for this model'), h('div.grid2', own.map((f) => fieldEl(f, false)))] : null,
      files.length ? h('div.body-s.muted.mp-line', `Files: ${files.join(', ')}`) : null,
      extra.length ? h('div.body-s.muted.mp-line', `Other keys: ${extra.map(([k, v]) => `${k} = ${v}`).join(', ')}`) : null,
      fromDefaults.length ? h('div.body-s.muted.mp-line', `From the defaults for all models: ${fromDefaults.map(([k, v]) => `${k} = ${v}`).join(', ')}`) : null,
      h('div', h('button.btn.small.text', { type: 'button', onclick: () => { all = true; draw(); } }, icon('tune'), 'All settings')));
  };
  const drawForm = () => {
    formBox.textContent = '';
    const fields = data.form.flatMap((g) => g.fields);
    if (full()) drawAll(fields); else drawSimple(fields);
  };
  const drawWarnings = () => {
    warnBox.textContent = '';
    for (const w of data.warnings || []) put(warnBox, h('div.banner.warn', icon('warning'), w));
  };
  const draw = () => {
    drawForm();
    bar.hidden = !full() && mode === 'form';     // someone in the raw view keeps it when the mode changes
    view.textContent = '';
    put(view, mode === 'form' ? formBox : h('div.col.gap8', h('div.body-s.muted', `Section [${data.section}] of data/models.ini. Keys are llama serve options without the leading dashes; keys starting with astrala- are Astrala's own.`), raw));
  };
  const save = async (reload, x) => {
    try {
      const body = { model: modelId, reload };
      if (mode === 'raw') body.raw = raw.value; else body.values = { ...changes };
      const willLoad = reload && !isGlobal && !inMemory();
      data = await api('/api/preset', 'PUT', body);
      for (const k of Object.keys(changes)) delete changes[k];
      raw.value = data.raw; drawForm(); drawWarnings();
      if (willLoad) await loadModel(modelId);
      toast(reload ? (data.reloaded || willLoad ? 'Saved. Reloading the model with the new settings…' : 'Saved.') : 'Saved. Applies the next time the model loads.');
      pollStatus(); refreshModels(true).catch(() => {}); pollMemory();
      if (reload) x.close();
    } catch (e) { toastError(e); }
  };
  const bar = tabs([{ id: 'form', label: 'Options', icon: 'tune' }, { id: 'raw', label: 'Raw ini', icon: 'code' }], mode, async (id) => {
    if (id === 'raw' && Object.keys(changes).length) { await save(false); }
    if (id === 'form' && raw.value !== data.raw) { mode = 'raw'; await save(false); }
    mode = id; draw();
  });
  raw.value = data.raw; drawWarnings(); draw();
  const off = on('mode', draw);
  dialog({ title: isGlobal ? 'Defaults for all llama.cpp models' : `Startup settings · ${shortModel(modelId)}`, iconName: 'tune', size: 'wide', onClose: off,
    body: h('div.col', isGlobal ? h('p.body-m.muted', 'The [*] section applies to every llama.cpp model unless the model sets its own value.') : h('div.body-s.muted.mono', modelId), warnBox, bar, view),
    actions: [{ label: 'Close', run: (x) => x.close() }, 'spacer', { label: 'Save', kind: 'tonal', run: (x) => save(false, x) },
      { label: isGlobal || inMemory() ? 'Save & Reload' : 'Save & Load', kind: 'filled', icon: 'restart_alt', run: (x) => save(true, x) }] });
}
