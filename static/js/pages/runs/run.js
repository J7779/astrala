// One run (#/runs/<run id>): its state and actions, and the live transcript over server-sent events.

import { h, icon, api, put, dateTime, shortModel, compact, debounce, copyText } from '../../core.js';
import { toast, toastError, confirmDialog, menu } from '../../ui.js';
import { isAdvanced } from '../../mode.js';
import { md } from '../../md.js';
import { go } from '../../app.js';
import { st, STATUS, ACTIVE, chip, agentName } from './state.js';
import { approvalCard } from './inbox.js';

let es = null; let resume = null;   // the open event stream, and how to pick it up again

export async function showRun(id) {
  st.current = id; st.frame = ''; st.redraw = null;
  clearTimeout(st.timer);
  st.els.tabs.textContent = '';
  let run;
  try { run = await api(`/api/runs/${id}`); } catch (e) { if (st.current === id) { toastError(e); go('/runs'); } return; }
  if (st.current !== id || !st.visible) return;
  const head = h('div.run-head');
  const pend = h('div');
  const log = h('div.run-log', { 'aria-live': 'polite' });
  st.els.body.textContent = '';
  put(st.els.body, h('button.btn.text', { onclick: () => go('/runs') }, icon('arrow_back'), 'All runs'), head, pend,
    h('div.card.outlined.run-prompt', h('div.lab.body-s.muted', 'Prompt'), h('div.body-m.pre', run.spec?.prompt || '')), log);
  const tr = transcript(log);
  const paint = (r) => {
    run = r;
    head.textContent = '';
    const adv = isAdvanced(); const active = ACTIVE.has(r.status);
    put(head, h('div.row.gap8.wrap', chip(r.status), h('h2.title-l.grow.min0.ellipsis', r.title || 'Run'),
      active ? h('button.btn.tonal', { onclick: () => cancel(r.id) }, icon('stop'), 'Cancel') : null,
      adv && !active ? h('button.btn.tonal', { onclick: () => retry(r.id) }, icon('restart_alt'), 'Retry') : null,
      r.session_id && !active ? h('button.btn.tonal', { onclick: () => go(`/chat/${r.session_id}`) }, icon('chat_bubble'), 'Continue in chat') : null,
      r.result ? h('button.icon-btn', { title: 'Copy the result', 'aria-label': 'Copy the result', onclick: () => copyText(r.result).then(() => toast('Copied')) }, icon('content_copy')) : null,
      active ? null : adv ? h('button.icon-btn', { title: 'Delete this run', 'aria-label': 'Delete this run', onclick: () => remove(r.id) }, icon('delete'))
        : h('button.icon-btn', { title: 'More options', 'aria-label': 'More options', 'aria-haspopup': 'menu', onclick: (e) => menu(e.currentTarget, [{ label: 'Run again', icon: 'restart_alt', run: () => retry(r.id) },
          'divider', { label: 'Delete…', icon: 'delete', danger: true, run: () => remove(r.id) }], { alignRight: true }) }, icon('more_vert'))),
    h('div.row.gap8.wrap.run-meta.body-s.muted', h('span', agentName(r.agent_id)), r.model ? h('span', shortModel(r.model)) : null,
      h('span', `mode ${r.mode}`), h('span', `started ${r.started ? dateTime(r.started) : '–'}`),
      r.finished ? h('span', `finished ${dateTime(r.finished)}`) : null,
      r.batch_id ? h('a', { href: `#/runs/batch/${r.batch_id}` }, 'batch') : null,
      adv ? h('span', `${compact(r.prompt_tokens || 0)} in · ${compact(r.output_tokens || 0)} out`) : null),
    r.error ? h('div.body-m.err-text', r.error) : null);
    const waits = r.status === 'waiting' ? r.pending : null;
    if (pend.dataset.call === (waits ? waits.id : '')) return;   // the card on screen is the right one
    pend.dataset.call = waits ? waits.id : '';
    pend.textContent = '';
    if (waits) put(pend, approvalCard({ ...waits, run_id: r.id, title: r.title }, () => {}));
  };
  paint(run);
  st.redraw = () => paint(run);
  const refresh = debounce(async () => { if (st.current !== id) return; try { const r = await api(`/api/runs/${id}`); if (st.current === id) paint(r); } catch {} }, 150);
  let last = 0;   // events are numbered: a stream opened again goes on after the last one shown
  resume = () => {
    pauseStream();
    const src = es = new EventSource(`/api/runs/${encodeURIComponent(id)}/events?after=${last}`);
    src.onmessage = (m) => {
      if (src !== es) return;
      last = Number(m.lastEventId) || last;
      let ev; try { ev = JSON.parse(m.data); } catch { return; }
      if (ev.type === 'end') { closeStream(); refresh(); return; }
      tr(ev);
      if (ev.type === 'run_status' || ev.type === 'permission') refresh();
    };
    src.onerror = () => { if (src === es && src.readyState === EventSource.CLOSED) closeStream(); };
  };
  if (!document.hidden) resume();
}
/** Stop listening for good (the run ended or its page was left). */
export function closeStream() { pauseStream(); resume = null; }
/** Stop listening while the browser tab is hidden; resumeStream() continues where it stopped. */
export function pauseStream() { if (es) { es.close(); es = null; } }
export function resumeStream() { if (resume && !es) resume(); }

/** Renders run events into `box` (assistant text as Markdown, reasoning and tool calls folded). */
function transcript(box) {
  let msg = null; let text = ''; let body = null; const calls = {};
  const newMsg = () => { text = ''; body = h('div.md'); msg = h('div.run-msg', body); put(box, msg); };
  return (ev) => {
    if (ev.parent) { if (ev.type === 'tool_call' || ev.type === 'tool_result') { /* subagent steps: summarised by its delegate call */ } return; }
    switch (ev.type) {
      case 'assistant_start': newMsg(); break;
      case 'text': if (!msg) newMsg(); text += ev.text || ''; body.innerHTML = md(text); break;
      case 'reasoning': if (!msg) newMsg(); { let d = msg.querySelector('details.reason'); if (!d) { d = h('details.reason', h('summary', 'Thinking'), h('div.pre.body-s')); msg.prepend(d); } d.lastChild.textContent += ev.text || ''; } break;
      case 'tool_call': { const d = h('details.tool', h('summary', icon('build'), ev.name), h('pre', JSON.stringify(ev.arguments, null, 2).slice(0, 8000))); calls[ev.id] = d; put(box, d); msg = null; break; }
      case 'tool_result': { const d = calls[ev.id]; const out = h('pre.result' + (ev.is_error ? '.err-text' : ''), String(ev.content ?? '').slice(0, 8000)); if (d) put(d, out); else put(box, out); break; }
      case 'permission': put(box, h('div.run-note.warn-text', icon('shield'), `Asked to use ${ev.name}`)); break;
      case 'notice': put(box, h('div.run-note', icon('info'), ev.message)); break;
      case 'error': put(box, h('div.run-note.err-text', icon('error'), ev.message)); break;
      case 'run_status': put(box, h('div.run-note.muted', icon((STATUS[ev.status] || {}).icon || 'info'), (STATUS[ev.status] || {}).label || ev.status)); break;
      default: break;
    }
  };
}

async function cancel(id) { try { await api(`/api/runs/${id}/cancel`, 'POST', {}); toast('Cancelling'); } catch (e) { toastError(e); } }
async function retry(id) { try { const r = await api(`/api/runs/${id}/retry`, 'POST', {}); go(`/runs/${r.id}`); } catch (e) { toastError(e); } }
async function remove(id) {
  if (!(await confirmDialog({ title: 'Delete this run?', message: 'Its transcript in Runs is removed. The chat it wrote stays in Sessions.', confirm: 'Delete', danger: true }))) return;
  try { await api(`/api/runs/${id}`, 'DELETE'); go('/runs'); } catch (e) { toastError(e); }
}
