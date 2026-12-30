// The context window of a chat: the model's limits, and the control that sets another size.

import { h, icon, num, bytes, api, shortModel, refreshModels } from '../../core.js';
import { toast, toastError } from '../../ui.js';
import { C, effectiveModel, els, hub } from './state.js';
import { preload, saveChat } from './chats.js';
import { renderCtx } from './status.js';

/** Read the model's context limits and memory cost (once per chat and model; `force` after a change). */
export async function loadInfo(force) {
  const chat = C.chat; const model = effectiveModel();
  if (!chat || !model || els.insp.hidden) return;
  const key = `${model}|${chat.id}`;
  if (!force && C.infoKey === key) return;
  C.infoKey = key;
  if (!C.info || C.info.model !== model) C.info = null;
  try {
    const r = await api(`/api/models/info?model=${encodeURIComponent(model)}`);
    if (C.chat !== chat || effectiveModel() !== model) return;
    C.info = r;
  } catch { C.infoKey = ''; return; }
  renderCtx(); hub.renderInspector();
}
/** Log-ish slider stops between the model's minimum and maximum, plus the values that matter now. */
function ctxSteps(c, cur) {
  const max = c.max || 262144; const set = new Set([cur, c.default, max].filter((v) => v && v <= max));
  for (let v = 1024; v < max; v *= 2) for (const x of [v, v * 1.5]) if (x >= c.min && x < max) set.add(x);
  return [...set].sort((a, b) => a - b);
}
export function ctxControl() {
  const model = effectiveModel();
  if (!model) return null;
  const c = C.info && C.info.model === model ? C.info.context : null;
  if (!c) return h('div.ctx-ctl.body-s.muted', 'Reading this model’s context window…');
  const cur = C.chat.context || c.default || c.current;       // in effect for this chat
  const steps = ctxSteps(c, cur);
  let v = C.ctxDraft != null ? C.ctxDraft : cur;
  const slider = h('input', { type: 'range', min: 0, max: steps.length - 1, step: 1, 'aria-label': 'Context window' });
  const input = h('input.input.dense.ctx-num', { type: 'number', min: c.min, max: c.max || null, step: 1024, 'aria-label': 'Context window in tokens' });
  const est = h('div.body-s.muted.ctx-est');
  const err = h('div.body-s.ctx-err', { role: 'alert' });
  const apply = h('button.btn.small.filled', { onclick: () => applyContext(v) }, 'Apply');
  const save = h('button.btn.small.text', { title: `Every chat with ${shortModel(model)} starts with this size unless it sets its own`, onclick: () => saveContextDefault(v) }, icon('save'), 'Save as this model’s default');
  const sync = (from) => {
    const bad = v == null ? '' /* size unknown, nothing entered */ : !Number.isFinite(v) || v < c.min ? `The context window must be at least ${num(c.min)} tokens.`
      : c.max && v > c.max ? `${num(v)} tokens is more than this model’s maximum of ${num(c.max)}.` : '';
    if (from !== 'slider') slider.value = steps.reduce((best, x, i) => (Math.abs(x - v) < Math.abs(steps[best] - v) ? i : best), 0);
    if (from !== 'input') input.value = Number.isFinite(v) ? v : '';
    err.textContent = bad || C.ctxError; err.hidden = !err.textContent;
    input.classList.toggle('err', !!bad);
    est.hidden = c.bytes_per_1k == null || v == null || !!bad;
    if (!est.hidden) {
      const d = ((v - cur) * c.bytes_per_1k) / 1000;
      est.textContent = `≈ ${bytes((v * c.bytes_per_1k) / 1000)} of memory${d ? ` · ${d > 0 ? '+' : '−'}${bytes(Math.abs(d))} vs now` : ''}`;
    }
    apply.disabled = !!bad || v === cur || C.streaming;
    save.disabled = !!bad || v == null || v === c.default;
    C.ctxDraft = v === cur ? null : v;
  };
  slider.addEventListener('input', () => { v = steps[+slider.value]; C.ctxError = ''; sync('slider'); });
  input.addEventListener('input', () => { v = input.value === '' ? NaN : Math.round(+input.value); C.ctxError = ''; sync('input'); });
  input.addEventListener('keydown', (e) => { if (e.key === 'Enter' && !apply.disabled) applyContext(v); });
  sync();
  return h('div.ctx-ctl',
    h('div.row.gap8.body-s', h('span.grow', 'Context window'), C.chat.context ? h('span.chip.small.static.tonal', { title: 'Set for this chat only' }, 'this chat') : null,
      h('b.ctx-now', { title: 'In effect for this chat' }, num(cur)), h('span.muted', c.max ? `of ${num(c.max)} max` : 'tokens')),
    slider,
    h('div.row.gap8', input, h('span.body-s.muted', 'tokens'), h('span.grow'), est),
    err,
    h('div.body-s.muted', c.note),
    h('div.row.wrap.gap8', apply,
      h('button.btn.small.text', { disabled: !C.chat.context || C.streaming, title: `Back to the model’s default (${num(c.default)} tokens)`, onclick: () => applyContext(null) }, icon('restart_alt'), 'Reset to default'), save));
}
/** Set (or with null, clear) this chat's context window. A chat that is not saved yet keeps it for its first message. */
async function applyContext(v) {
  const chat = C.chat; const model = effectiveModel();
  const c = C.info && C.info.model === model ? C.info.context : null;
  if (v != null && c && c.max && v > c.max) { C.ctxError = `${num(v)} tokens is more than this model’s maximum of ${num(c.max)}.`; hub.renderInspector(); return; }
  try {
    let r = null;
    if (chat.messages.length) { try { r = await api(`/api/chats/${chat.id}/context`, 'PUT', { context: v, model }); } catch (e) { if (e.status !== 404) throw e; } }
    if (r) { C.info = r; chat.context = r.context.override; } else chat.context = v || null;
  } catch (e) { C.ctxError = e.message; toastError(e); hub.renderInspector(); return; }      // e.g. HTTP 400: above the model's maximum
  chat.context_changed = true; C.ctxDraft = null; C.ctxError = '';
  renderCtx(); hub.renderInspector();
  if (chat.messages.length && !C.streaming) saveChat(chat);
  toast(v ? `This chat now has a context window of ${num(v)} tokens${chat.messages.length ? '' : ' from its first message'}.` : 'This chat is back to the model’s default context window.');
  preload();
}
async function saveContextDefault(v) {
  const model = effectiveModel();
  try {
    C.info = await api('/api/models/context', 'PUT', { model, context: v });
    if (!C.chat.context) C.chat.context_changed = true;
    C.ctxDraft = null; C.ctxError = '';
    toast(`${shortModel(model)} now starts with ${num(v)} tokens of context.`);
    refreshModels().catch(() => {});
  } catch (e) { C.ctxError = e.message; toastError(e); }
  renderCtx(); hub.renderInspector();
}
