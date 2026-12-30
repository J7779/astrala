// What the page says about the chat: title, chips, model state, live figures and the context meter.

import { h, icon, S, put, num, compact, duration, shortModel } from '../../core.js';
import { avatar } from '../../ui.js';
import { watchModel } from '../../app.js';
import { isAdvanced } from '../../mode.js';
import { C, contextInfo, currentAgent, describeState, effectiveModel, els, fixedModel, hasTool, hostOk, isCode, lastStats, reasoning } from './state.js';
import { advancedSummary } from './options.js';

/** Title, chips and hints. In Simple mode a control moves into the "More" menu unless what it shows differs from the
 *  default: tools off, advanced options set, a temporary chat, a context window of its own. */
export function renderChips() {
  if (!C.chat) return;
  const advanced = isAdvanced();
  const a = currentAgent();
  els.agentChip.textContent = '';
  els.agentChip.hidden = isCode();       // codetab: no agent picker; an embedded chat shows its agent
  if (a) put(els.agentChip, avatar(a, 'small'), h('span.ac-name', a.name), icon('open_in_new', 's18'));
  const title = C.chat.title || (C.chat.messages.length ? 'Untitled' : isCode() ? 'New task' : 'New conversation');
  els.title.textContent = title; els.title.title = title;
  els.wb.hidden = !hostOk() || !advanced;
  els.wb.href = C.chat.messages.length && !C.chat._temporary ? `#/workbench/review/${encodeURIComponent(C.chat.id)}` : '#/workbench';
  els.newBtn.title = isCode() ? 'New task' : 'New conversation'; els.newBtn.setAttribute('aria-label', els.newBtn.title);
  els.search.placeholder = isCode() ? 'Search tasks' : 'Search conversations'; els.search.setAttribute('aria-label', els.search.placeholder);
  els.env.refresh();
  els.mode.set(C.chat.mode);
  els.mode.classList.toggle('is-auto', C.chat.mode === 'auto');
  els.mode.classList.toggle('is-plan', C.chat.mode === 'plan');
  // reasoning: only what this chat's model can do
  const R = reasoning(); const fixed = R.kind === 'none' || R.kind === 'always';
  els.reason.textContent = ''; put(els.reason, icon('psychology'), h('span.t', R.kind === 'none' ? 'No reasoning' : `Reasoning: ${R.label(C.chat.reasoning)}`));
  els.reason.hidden = !advanced && R.kind === 'none';      // nothing to choose
  els.reason.classList.toggle('on', R.on(C.chat.reasoning));
  els.reason.classList.toggle('fixed', fixed); els.reason.classList.toggle('unsupported', R.kind === 'none');
  els.reason.setAttribute('aria-disabled', String(fixed));
  els.reason.title = R.kind === 'free' ? 'Reasoning effort' : R.kind === 'toggle' ? `Reasoning on or off. ${R.why}` : R.kind === 'effort' ? `Reasoning effort. ${R.why}` : R.why;
  els.toolsChip.textContent = ''; put(els.toolsChip, icon(C.chat.tools_enabled ? 'build' : 'block'), h('span.t', C.chat.tools_enabled ? 'Tools on' : 'Tools off'));
  els.toolsChip.classList.toggle('on', !!C.chat.tools_enabled); els.toolsChip.setAttribute('aria-pressed', String(!!C.chat.tools_enabled));
  els.toolsChip.hidden = !advanced && !!C.chat.tools_enabled;
  const temp = !!C.chat._temporary;
  els.temp.classList.toggle('on', temp); els.temp.setAttribute('aria-pressed', String(temp));
  els.temp.hidden = !temp && (!advanced || !!C.chat.messages.length);
  const adv = advancedSummary();
  els.adv.classList.toggle('on', !!adv); els.adv.lastChild.textContent = adv ? `Advanced: ${adv}` : 'Advanced';
  els.adv.hidden = !advanced && !adv;
  els.more.classList.toggle('cx-dot', !!adv);
  els.more.firstChild.textContent = advanced ? 'add' : 'more_horiz';      // next to the paperclip, + would read as a second "attach"
  els.banner.textContent = ''; els.banner.hidden = !temp;
  if (temp) put(els.banner, icon('visibility_off', 's18'), h('span', 'Temporary chat: nothing is saved, it does not appear in the sidebar and it is gone when you reload.'));
  els.prompts.hidden = !advanced || innerWidth < 600;
  els.input.placeholder = !advanced ? 'Message Astrala…' : hostOk() && hasTool('read_file') ? 'Message Astrala…   /  commands   @  files' : 'Message Astrala…   /  commands';
  const hint = els.root.querySelector('.composer-hint');
  hint.textContent = '';
  if (C.chat.mode === 'auto') put(hint, h('span.auto-warn', icon('bolt', 's16'), 'Auto mode: tools run without asking for approval.'));
  else if (C.chat.mode === 'plan') put(hint, h('span', icon('route', 's16'), 'Plan mode: read-only tools; the model proposes a plan instead of acting.'));
  renderStatus();
}
export function renderStatus() {
  if (!els.modelChip || !C.chat) return;
  const st = S.status || {};
  const model = effectiveModel(); const lock = fixedModel(); const a = currentAgent();
  watchModel(model);
  const mine = !!model && model === st.model;
  const L = C.streaming ? C.live : null;
  const state = st.offline ? 'Offline' : !mine || (L && (L.queued || L.loading)) ? '' : describeState(st);
  els.modelChip.querySelector('.dot').className = `dot ${!mine ? '' : st.state === 'idle' && st.sleeping ? 'asleep' : st.state || ''}`;
  els.modelChip.querySelector('.mc-name').textContent = model ? shortModel(model) : (st.offline ? 'Offline' : 'Choose a model');
  els.modelChip.querySelector('.mc-state').textContent = state;
  els.modelChip.lastChild.textContent = lock ? 'lock' : 'expand_more';
  els.modelChip.classList.toggle('locked', !!lock);
  els.modelChip.title = !model ? 'Choose a model for this chat'
    : `${lock ? `${a.name} always uses this model. Change it in Agent Studio.\n` : ''}${model}${mine && describeState(st) ? '\n' + describeState(st) : ''}${st.error && mine ? '\n' + st.error : ''}`;
  // the composer's model chip carries the state in Simple mode, where the one in the header is hidden
  els.modelChip.hidden = !isAdvanced();
  const busy = st.offline || (mine && ['downloading', 'loading', 'error'].includes(st.state));
  els.env.setModelState(isAdvanced() ? null : { dot: st.offline ? 'error' : mine ? st.state : '', text: busy ? state : '', locked: !!lock, title: els.modelChip.title });
  renderLive();
  renderCtx();
}
export function renderLive() {
  const box = els.liveStats; const st = S.status || {};
  box.textContent = '';
  const L = C.live; const advanced = isAdvanced();
  box.hidden = !advanced && !(C.streaming && L && (L.queued || L.loading));      // Simple mode: no figures, only what a reply waits for
  if (C.streaming && L) {
    box.classList.add('live');
    put(box, h('span.pulse'));
    if (L.queued) { put(box, h('span.stat.strong', { title: L.queued.reason || '' }, `Queued · position ${L.queued.position}`)); return; }
    if (L.loading) { put(box, h('span.stat.strong', `Loading ${shortModel(L.loading)}…`)); return; }
    put(box, h('span.stat.strong', L.tps ? `${L.tps} tok/s` : 'Starting…'));
    if (L.tokens) put(box, h('span.stat', `${num(L.tokens)} tok`));
    if (L.ttft != null) put(box, h('span.stat', { title: 'Time to first token' }, `first token ${duration(L.ttft)}`));
    put(box, h('span.stat', duration((performance.now() - L.t0) / 1000)));
    return;
  }
  box.classList.remove('live');
  const s = lastStats();
  if (s) {
    if (s.tps) put(box, h('span.stat.strong', { title: 'Speed of the last reply' }, `${s.tps} tok/s`));
    if (s.ttft != null) put(box, h('span.stat', { title: 'Time to first token' }, `first token ${duration(s.ttft)}`));
    if (s.output_tokens != null) put(box, h('span.stat', { title: 'Prompt / cached / output tokens' }, `${compact(s.prompt_tokens)} in${s.cached_tokens ? ` (${compact(s.cached_tokens)} cached)` : ''} · ${compact(s.output_tokens)} out`));
  }
  if (st.memory_gb && st.model === effectiveModel()) put(box, h('span.stat', { title: 'Memory used by this chat’s model' }, `${st.memory_gb} GB`));
  else if (st.system_memory && !s) put(box, h('span.stat', { title: 'System memory in use' }, `${st.system_memory.used_gb} / ${st.system_memory.total_gb} GB RAM`));
}
/** The context meter. Simple mode shows it once the context is filling up, or when this chat has a size of its own. */
export function renderCtx() {
  const { size, used, frac } = contextInfo();
  els.ctx.querySelector('.ctx-text').textContent = size ? `${frac && frac < 0.1 ? (frac * 100).toFixed(1) : Math.round(frac * 100)}%` : used ? compact(used) : '–';
  els.ctx.style.setProperty('--p', frac == null ? 0 : frac);
  els.ctx.classList.toggle('warn', frac != null && frac > 0.7);
  els.ctx.classList.toggle('full', frac != null && frac > 0.9);
  els.ctx.hidden = !isAdvanced() && !(frac != null && frac > 0.7) && !(C.chat && C.chat.context);
  els.ctx.title = size ? `Context: ${num(used)} of ${num(size)} tokens. Click for options.` : 'Context size is unknown for this model. Click for options.';
  els.ctx.setAttribute('aria-label', els.ctx.title);
}
