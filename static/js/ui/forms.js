// Form bits: labelled fields, switches, selects and the "More options" disclosure.

import { h, icon, put } from '../core.js';
import { domId } from './keys.js';

const CONTROLS = 'input:not([type=hidden]), select, textarea';
const OURS = /^ui-(lab|help)-\d+$/;
/** A control can move to a new field(): forget the texts of the old one, keep what a caller set. */
function forget(node) {
  for (const a of ['aria-labelledby', 'aria-describedby']) if (OURS.test(node.getAttribute(a) || '')) node.removeAttribute(a);
}
/** A label, its control and an optional help text, tied together for assistive technology. */
export function field(label, control, help) {
  const lab = label ? h('span.lab', { id: domId('ui-lab') }, label) : null;
  const note = help ? h('span.help', { id: domId('ui-help') }, help) : null;
  const el = control instanceof Element ? control : null;
  const group = el && (el.matches('[role=radiogroup]') ? el : el.querySelector('[role=radiogroup]'));
  const choices = el && !group && el.querySelector('label');
  const inner = !el || group || choices ? null : el.matches(CONTROLS) ? el : el.querySelector(CONTROLS);
  const describe = (n) => { if (note && !n.hasAttribute('aria-describedby')) n.setAttribute('aria-describedby', note.id); };
  if (group || choices || inner) forget(group || (choices ? el : inner));
  // A <label> around a set of choices would pass a click on its text to the first of them, so those get a <div>.
  if (group || choices) {
    const box = group || el;
    if (!group && !box.hasAttribute('role')) box.setAttribute('role', 'group');
    if (lab && !box.hasAttribute('aria-label')) box.setAttribute('aria-labelledby', lab.id);
    describe(box);
    return h('div.field', lab, control, note);
  }
  if (inner) {
    describe(inner);
    // The help text sits inside the <label>: keep it out of the name, as it is already the description.
    if (note && lab && !inner.hasAttribute('aria-label')) inner.setAttribute('aria-labelledby', lab.id);
  }
  return h('label.field', lab, control, note);
}

export function switchEl(checked, onChange, opts = {}) {
  const input = h('input', { type: 'checkbox', role: 'switch', checked: !!checked, disabled: opts.disabled, 'aria-label': opts.label || null, onchange: (e) => onChange && onChange(e.target.checked, e) });
  const el = h('span.switch' + (opts.small ? '.small' : ''), input, h('span.track'), h('span.thumb'));
  el.input = input;
  return el;
}
export function switchRow(label, sub, checked, onChange, opts) {
  const sw = switchEl(checked, onChange, opts);
  const name = h('div.h', { id: domId('ui-lab'), style: { whiteSpace: 'normal' } }, label);
  const note = sub ? h('div.s', { id: domId('ui-help'), style: { whiteSpace: 'normal' } }, sub) : null;
  if (!sw.input.hasAttribute('aria-label')) sw.input.setAttribute('aria-labelledby', name.id);
  if (note) sw.input.setAttribute('aria-describedby', note.id);
  return h('label.list-item.static', { style: { cursor: 'pointer', paddingLeft: '4px', paddingRight: '4px' } }, h('span.tx', name, note), sw);
}

export function select(options, value, onChange, cls = '') {
  const el = h('select' + (cls ? '.' + cls : ''), { onchange: (e) => onChange && onChange(e.target.value) });
  for (const o of options) {
    const opt = typeof o === 'string' ? { value: o, label: o || '(default)' } : o;
    put(el, h('option', { value: opt.value, selected: String(opt.value) === String(value ?? '') }, opt.label));
  }
  return el;
}

/** A "More options" section. `build` runs once, the first time it opens, and returns what goes inside (a node, or an
 *  array of them). The returned <details> has `.body` and `.expand()`, which opens it and returns the filled body. */
export function disclosure(label, build, { open = false, id } = {}) {
  const body = h('div.disclosure-body');
  const summary = h('summary', icon('expand_more', 's20'), h('span', label));
  const el = h('details.disclosure', { id: id || null }, summary, body);
  let built = false;
  const fill = () => { if (!built) { built = true; put(body, build()); } return body; };
  summary.addEventListener('click', () => { if (!el.open) fill(); });   // before it opens, so it never flashes empty
  el.addEventListener('toggle', () => { if (el.open) fill(); });        // opened by a script or by find-in-page
  el.body = body;
  el.expand = () => { fill(); el.open = true; return body; };
  if (open) el.expand();
  return el;
}
