// Create page: what the image, video and music forms share. In Simple mode the technical controls sit in one closed
// "More options" group, and those that differ from the model's defaults are named next to it; Advanced mode lays every
// control out. The controls exist in both modes and always apply: the mode only decides where they are.

import { h, icon, put } from '../../core.js';
import { isAdvanced } from '../../mode.js';
import { segmented } from '../../ui.js';

const valueOf = (el) => (el.type === 'checkbox' ? el.checked : el.value);
/** The values of the named controls, so that a redraw (a new mode, changed settings) keeps what was typed. */
export const readForm = (els, names) => Object.fromEntries(names.filter((n) => els[n]).map((n) => [n, valueOf(els[n])]));
export function writeForm(els, values) {
  for (const [n, v] of Object.entries(values)) {
    const el = els[n];
    if (!el) continue;
    if (el.type === 'checkbox') el.checked = v;
    else if (el.tagName !== 'SELECT' || [...el.options].some((o) => o.value === v && !o.disabled)) el.value = v;
  }
}
/** The model to select after a redraw: the one the person picked, else the server's default. */
export const keptModel = (kept, ready, before, now) => (kept && kept !== before && ready.some((m) => m.id === kept) ? kept : now);

export const numberInput = (label, attrs) => h('input.dense', { type: 'number', 'aria-label': label, ...attrs });
export const seedInput = () => numberInput('Seed (-1 = random)', { min: -1, max: 2147483647, value: -1 });
export const promptBox = (attrs, submit) => h('textarea.create-prompt', { rows: 3, 'aria-label': 'Prompt', ...attrs,
  onkeydown: (e) => { if (e.key === 'Enter' && (e.metaKey || e.ctrlKey)) submit(); } });
export const goButton = (submit) => h('button.btn.filled', { onclick: submit, title: '⌘/Ctrl + Enter' }, icon('auto_awesome'), isAdvanced() ? 'Generate' : 'Create');

/** The technical controls: laid out in Advanced mode, in one group with a summary of what was changed in Simple mode. */
export function moreOptions(wasOpen, ...kids) {
  if (isAdvanced()) return { el: h('div.create-options', kids), changed() {} };
  const said = h('span.create-changed.muted');
  const el = h('details.create-options', { open: !!wasOpen }, h('summary.body-m', h('span', 'More options'), said), h('div.create-options-body', kids));
  return { el, changed(list) { const on = list.filter(Boolean); said.textContent = on.length ? `Changed: ${on.join(' · ')}` : ''; } };
}
export const isOpen = (options) => options?.el.tagName === 'DETAILS' && options.el.open;

/** "Avoid: …" for the summary, shortened. */
export const avoiding = (text) => (text.trim() ? `Avoid: ${text.trim().length > 40 ? text.trim().slice(0, 40) + '…' : text.trim()}` : '');

// ---------------------------------------------------------------- shape
const SHAPES = [['square', 'Square'], ['portrait', 'Portrait'], ['landscape', 'Landscape']];
const orientation = ([w, hh]) => (w === hh ? 'square' : w < hh ? 'portrait' : 'landscape');

/** One of the model's own sizes per shape: about as large as its default (memory), and closest to 3:2 when not square. */
function shapeSizes(sizes, fallback) {
  const area = ([w, hh]) => w * hh; const parse = (s) => s.split('x').map(Number);
  const most = area(parse(fallback)) * 1.6; const out = {};
  for (const s of [fallback, ...sizes]) {
    const p = parse(s); const kind = orientation(p); const old = out[kind] && parse(out[kind]);
    if (area(p) > most) continue;
    const off = (q) => Math.abs(Math.max(...q) / Math.min(...q) - 1.5);
    if (!old || (out[kind] !== fallback && (kind === 'square' ? area(p) > area(old) : off(p) < off(old)))) out[kind] = s;
  }
  return out;
}

/** Square, portrait or landscape: picks an entry of the exact size list, which stays the value that is sent. */
export function shapePicker(size, onChange) {
  const el = h('div.create-shape');
  let map = {};
  return {
    el,
    setSizes(sizes, fallback) {
      map = shapeSizes(sizes, fallback);
      const seg = segmented(SHAPES.filter(([k]) => map[k]).map(([value, label]) => ({ value, label, title: map[value].replace('x', ' × ') })), '',
        (v) => { size.value = map[v]; onChange(); });
      seg.setAttribute('aria-label', 'Shape');
      el.hidden = Object.keys(map).length < 2;
      el.replaceChildren(h('span.create-lab', { 'aria-hidden': 'true' }, 'Shape'), seg);
      el.seg = seg;
    },
    sync() { el.seg?.set(Object.keys(map).find((k) => map[k] === size.value) || ''); },
    /** The exact size, when it is not one of the shapes. */
    other: () => (Object.values(map).includes(size.value) ? '' : size.value.replace('x', ' × ')),
  };
}

export function fillSizes(size, sizes) {
  size.textContent = '';
  put(size, sizes.map((s) => h('option', { value: s }, s.replace('x', ' × '))));
}

// ---------------------------------------------------------------- length
/** A list of lengths for a number control, which stays the value that is sent. Another value gets its own entry. */
export function lengthPicker(onPick) {
  // 'input', which comes before the form's own handler reads the number again
  const el = h('select.input.dense', { 'aria-label': 'Length', oninput: () => onPick(el.value) });
  let shown = '';
  return {
    el,
    sync(choices, value, label) {
      const all = choices.some((c) => String(c) === String(value)) ? choices : [...choices, value].sort((a, b) => a - b);
      const key = all.map((c) => `${c}=${label(c)}`).join();
      if (key !== shown) { shown = key; el.replaceChildren(...all.map((c) => h('option', { value: c }, label(c)))); }
      el.value = value;
    },
  };
}
