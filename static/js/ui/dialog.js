// Modal dialogs: a stack of them, each with its own scrim. Only the top one can be used: the page and the dialogs
// below are inert, Tab stays inside, and closing gives the focus back to where it was. Escape is handled in shell/shortcuts.js.

import { $, $$, h, icon, put } from '../core.js';
import { field } from './forms.js';
import { domId, refocus, tabbable } from './keys.js';

const dialogStack = [];
export const topDialog = () => dialogStack[dialogStack.length - 1];

function markInert() {
  const app = $('#app');
  if (app) app.inert = dialogStack.length > 0;
  dialogStack.forEach((d, i) => { d.scrim.inert = i < dialogStack.length - 1; });
}

function trapTab(e) {
  const d = topDialog();
  const at = document.activeElement;
  // Something opened above the dialog (a menu, the command palette, the tour) looks after its own focus.
  if (e.key !== 'Tab' || e.defaultPrevented || !d || (at && at !== document.body && !d.el.contains(at) && !at.closest('#snackbars'))) return;
  const stops = [...tabbable(d.el), ...$$('#snackbars').flatMap(tabbable)];
  if (!stops.length) { e.preventDefault(); return; }
  const first = stops[0]; const last = stops[stops.length - 1];
  if (at === last && !e.shiftKey) { e.preventDefault(); first.focus(); }
  else if (e.shiftKey && (at === first || at === d.body)) { e.preventDefault(); last.focus(); }
  else if (!at || at === document.body) { e.preventDefault(); (e.shiftKey ? last : first).focus(); }
}

/** `focus`: a selector inside the dialog to focus first (default: [autofocus], else the first field or button of the body). */
export function dialog({ title, iconName, body, actions = [], size = '', onClose, dismissable = true, className = '', focus = '' }) {
  const heading = h('h2', { id: domId('dialog') }, title || '');
  const scrim = h('div.scrim', { role: 'presentation' });
  const box = h('div.dialog' + (size ? '.' + size : '') + (className ? '.' + className : ''),
    { role: 'dialog', 'aria-modal': 'true', 'aria-labelledby': title ? heading.id : null, 'aria-label': title ? null : 'Dialog' });
  const api = {
    el: box, scrim,
    close(result) {
      if (!scrim.isConnected) return;
      scrim.remove();
      const i = dialogStack.indexOf(api);
      // A dialog opened from this one now returns the focus to where this one would have.
      const above = dialogStack[i + 1];
      if (above && box.contains(above.back)) above.back = api.back;
      dialogStack.splice(i, 1);
      if (!dialogStack.length) document.removeEventListener('keydown', trapTab);
      markInert();
      if (!above) refocus(api.back && api.back.isConnected ? api.back : topDialog()?.body);
      if (onClose) onClose(result);
    },
    dismissable,
    back: document.activeElement,
  };
  const head = h('header', iconName ? icon(iconName, 'hero') : null, heading,
    dismissable ? h('button.icon-btn', { type: 'button', title: 'Close', 'aria-label': 'Close', onclick: () => api.close() }, icon('close')) : null);
  const content = h('div.body', { tabindex: '-1' }, body);
  const foot = actions.length ? h('footer', actions.map((a) => {
    if (a === 'spacer') return h('span.grow');
    if (a instanceof Node) return a;
    return h('button.btn.' + (a.kind || 'text') + (a.danger ? '.danger' : ''), { type: 'button', onclick: () => a.run ? a.run(api) : api.close(a.value), disabled: a.disabled }, a.icon ? icon(a.icon) : null, a.label);
  })) : null;
  put(box, head, content, foot || '');
  api.body = content; api.footer = foot; api.header = head;
  put(scrim, box);
  scrim.addEventListener('mousedown', (e) => { if (e.target === scrim && dismissable) api.close(); });
  $('#overlays').append(scrim);
  if (!dialogStack.length) document.addEventListener('keydown', trapTab);
  dialogStack.push(api);
  markInert();
  requestAnimationFrame(() => {
    if (!scrim.isConnected || topDialog() !== api || box.contains(document.activeElement)) return;
    const first = (focus && box.querySelector(focus)) || box.querySelector('[autofocus]') || box.querySelector('input:not([type=hidden]), textarea, select, .body button');
    if (first) first.focus();
    if (!box.contains(document.activeElement)) content.focus({ preventScroll: true });   // text only: arrow keys scroll it
  });
  return api;
}

export function confirmDialog({ title, message, confirm = 'Confirm', danger = false, iconName, extra }) {
  return new Promise((resolve) => {
    let done = false;
    const d = dialog({
      title, iconName: iconName || (danger ? 'warning' : 'help'),
      body: h('div.col', typeof message === 'string' ? h('p.body-m', { style: { whiteSpace: 'pre-line' } }, message) : message, extra || null),
      actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: confirm, kind: 'filled', danger, run: (x) => { done = true; x.close(); resolve(true); } }],
      onClose: () => { if (!done) resolve(false); },
      focus: extra ? '' : danger ? 'footer .btn' : 'footer .btn.filled',   // the safe choice first when data can be lost
    });
    d.body.id = domId('dialog-text');
    d.el.setAttribute('aria-describedby', d.body.id);
    // Enter confirms from the text or a field (only from a field when data can be lost); on a button or link it does
    // what that control says.
    d.el.addEventListener('keydown', (e) => {
      if (e.key !== 'Enter' || e.shiftKey || e.repeat || e.isComposing || e.target.closest('textarea, button, a, summary, select')) return;
      if (danger && !e.target.closest('input')) return;
      e.preventDefault(); done = true; d.close(); resolve(true);
    });
  });
}

export function promptDialog({ title, label, value = '', placeholder = '', confirm = 'Save', multiline = false, help, iconName }) {
  return new Promise((resolve) => {
    let done = false;
    const input = multiline ? h('textarea', { rows: 8, placeholder }, value) : h('input', { type: 'text', value, placeholder });
    if (multiline) input.value = value;
    if (!label && title) input.setAttribute('aria-label', title);
    const ok = (x) => { done = true; x.close(); resolve(input.value); };
    const d = dialog({
      title, iconName, body: field(label, input, help),
      actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: confirm, kind: 'filled', run: ok }],
      onClose: () => { if (!done) resolve(null); },
    });
    if (!multiline) input.addEventListener('keydown', (e) => { if (e.key === 'Enter' && !e.isComposing) { e.preventDefault(); ok(d); } });
    setTimeout(() => { input.focus(); if (!multiline) input.select(); }, 30);
  });
}
