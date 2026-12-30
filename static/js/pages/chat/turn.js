// Running a reply: sending, streaming, stopping, saving, compacting and picking queued messages up afterwards.

import { h, S, api, stream, emit, uid, strip, put } from '../../core.js';
import { toast } from '../../ui.js';
import { pollStatus } from '../../app.js';
import { C, contextInfo, effectiveModel, els, ensureIds, hostOk, hub, media, notifyKey, reasoning, routeBase } from './state.js';
import { renderQueue, updateSend } from './input.js';
import { saveChat } from './chats.js';
import { chatOptions } from './options.js';
import { renderChips, renderLive, renderStatus } from './status.js';
import { renderChat, stick } from './messages.js';
import { makeReducer, notify } from './events.js';

function setStreaming(v) {
  C.streaming = v;
  els.root.classList.toggle('streaming', v);
  els.page.classList.toggle('streaming', v);     // tests and styles look for #page-chat.streaming
  updateSend();
}
export async function sendMessage(msg) {
  const chat = C.chat;
  chat.messages.push(msg);
  if (!chat.title) chat.title = (msg.content || '').replace(/\s+/g, ' ').slice(0, 60) || (msg.files ? msg.files[0].name : msg.audio ? 'Voice message' : 'Image');
  await runTurn();
}
export async function runTurn(path = '/api/chat', extra = {}) {
  const chat = C.chat;
  const shown = () => C.chat === chat;
  const continuing = !!extra.continue;
  ensureIds(chat.messages);
  setStreaming(true);
  renderChat();
  C.requestId = uid(); C.userStopped = false;
  C.abort = new AbortController();
  C.live = { t0: performance.now(), tokens: 0, tps: 0, ttft: null };
  const t0 = performance.now();
  renderLive();
  const ticker = setInterval(() => { if (shown()) renderLive(); }, 500);
  const reduce0 = makeReducer(chat, shown, { continuing });
  // seam 3: every event of a run goes on the core bus (agententry's activity map listens), and to our own map
  const tag = { chatId: chat.id, agentId: chat.agent_id || 'default' };
  const lastUser = [...chat.messages].reverse().find((m) => m.role === 'user');
  const text = lastUser ? lastUser.content || null : null;
  if (C.act && shown()) { if (typeof C.act.begin === 'function') C.act.begin(text); else C.act.reset(); }
  emit('run-start', { ...tag, text });
  let unfinished = null;   // the "done" event says when the turn stopped before the model finished
  const reduce = (ev) => { if (ev.type === 'done' && !ev.parent) unfinished = ev.unfinished || null; reduce0(ev); if (C.act && shown()) { try { C.act.push(ev); } catch (e) { console.warn(e); } } emit('run-event', { ...tag, ev }); };
  const options = chatOptions(chat);
  const body = {
    request_id: C.requestId, session_id: chat.id, agent_id: chat.agent_id === 'default' ? undefined : chat.agent_id,
    model: effectiveModel() || undefined, context: chat.context || undefined,
    messages: strip(chat.messages), auto_allow: chat.auto_allow, system_prompt: chat.system_prompt || undefined,
    settings: { permission_mode: chat.mode, reasoning: chat.reasoning, tools_enabled: chat.tools_enabled },
    todos: chat.todos, topic_state: chat.topic_state || undefined,
    chat: { title: chat.title, created: chat.created, mode: chat.mode, reasoning: chat.reasoning, tools_enabled: chat.tools_enabled, system_prompt: chat.system_prompt || '',
      tree: chat.tree || undefined, options: chat.options || undefined, cwd: chat.cwd || undefined },
  };
  if (options) body.options = options;
  if (chat._temporary) body.temporary = true;
  if (chat.cwd && hostOk()) body.cwd = chat.cwd;
  if (continuing) body.continue = true;
  else if (chat._prefill) { body.prefill = chat._prefill; chat._prefill = ''; renderChips(); }      // one-shot
  try {
    await stream(path, body, reduce, C.abort.signal);
  } catch (e) {
    if (e.name !== 'AbortError') { chat.messages.push({ id: uid(), role: 'notice', content: e.status ? e.message : `Connection problem: ${e.message}`, error: true }); }
  } finally {
    clearInterval(ticker);
    const clean = (list) => { for (const m of list) { delete m._live; delete m._perm; delete m._running; delete m._thinkStart; delete m._wait; for (const c of m.tool_calls || []) if (c.sub) clean(c.sub); } };
    clean(chat.messages);
    chat.messages = chat.messages.filter((m) => m.role !== 'assistant' || m.content || m.reasoning_content || (m.tool_calls || []).length);
    if (C.userStopped) { const last = chat.messages[chat.messages.length - 1]; if (last && last.role === 'assistant' && last.content) last.stopped = true; }
    setStreaming(false);
    C.requestId = C.abort = null; C.live = null;
    if (C.act && shown()) { try { C.act.done(); } catch (e) { console.warn(e); } }
    emit('run-end', tag);
    if (shown()) { renderChat(); renderStatus(); hub.renderInspector(); }
    await saveChat(chat);
    // a new task (or conversation) gets its own address once it is stored, so a reload reopens it
    if (shown() && !chat._temporary && chat.messages.length && location.hash === routeBase()) history.replaceState(null, '', `${routeBase()}/${encodeURIComponent(chat.id)}`);
    pollStatus();
    const secs = (performance.now() - t0) / 1000;
    if (secs > 15 && document.hidden && localStorage.getItem(notifyKey) === '1') { beep(); notify('Reply finished', chat.title || 'Astrala'); }
    if (shown()) await afterTurn({ unfinished: C.userStopped ? null : unfinished });
  }
}
/** What the model is told when a task is picked up again after compaction. */
const RESUME_TEXT = 'Continue the task from where you stopped. The summary above covers the earlier conversation; do not start over or repeat finished work.';
/** After a reply: compact when the context is nearly full (or no longer fits), and when the turn had stopped before
 *  the model finished (cut off by the output limit, or the conversation outgrew the context window), pick the task
 *  up again from the compacted conversation instead of leaving it for the user to say "continue". */
async function afterTurn({ unfinished = null } = {}) {
  const chat = C.chat;
  const { frac } = contextInfo();
  const full = unfinished === 'context';
  let compacted = false;
  if (S.settings.auto_compact && chat.messages.length > 4 && (full || (frac != null && frac >= (S.settings.compact_threshold || 0.85)))) {
    toast(full ? 'The conversation no longer fits the context window: compacting it.' : 'Context is nearly full: compacting the conversation.');
    compacted = await compactChat(true);
  }
  if (compacted && (unfinished === 'length' || unfinished === 'context') && C.chat === chat && !C.streaming && !C.queue.length) {
    chat.messages.push({ id: uid(), role: 'notice', content: 'Conversation compacted. Continuing the task where it stopped.' });
    await sendMessage({ id: uid(), role: 'user', content: RESUME_TEXT, auto_resume: true });
    return;
  }
  if (C.queue.length && !C.streaming) {
    const next = C.queue.shift();
    renderQueue();
    await sendMessage(next);
  }
}
export async function stop() {
  const ctrl = C.abort;
  C.userStopped = true;
  try { await api('/api/stop', 'POST', { request_id: C.requestId }); } catch {}
  setTimeout(() => { if (ctrl && C.abort === ctrl) ctrl.abort(); }, 1500);
}
export async function compactChat(auto = false) {
  const chat = C.chat;
  if (C.streaming || chat.messages.filter((m) => m.role === 'user').length < 2) { if (!auto) toast('Not enough conversation to compact yet.'); return false; }
  setStreaming(true);
  C.requestId = uid(); C.abort = new AbortController();
  C.live = { t0: performance.now(), tokens: 0, tps: 0, ttft: null };
  let text = ''; let failed = null;
  const note = h('div.msg.notice', h('span.spinner.small'), h('span', 'Compacting the conversation…'));
  put(els.messages, note); stick(true);
  try {
    await stream('/api/compact', { request_id: C.requestId, session_id: chat.id, agent_id: chat.agent_id === 'default' ? undefined : chat.agent_id, model: effectiveModel() || undefined, context: chat.context || undefined, messages: strip(chat.messages) },
      (ev) => { if (ev.type === 'text') text += ev.text; else if (ev.type === 'error') failed = ev.message; else if (ev.type === 'progress') { C.live.tokens = ev.tokens; C.live.tps = ev.tps; renderLive(); } }, C.abort.signal);
  } catch (e) { if (e.name !== 'AbortError') failed = e.message; }
  setStreaming(false); C.requestId = C.abort = null; C.live = null;
  if (failed || !text.trim()) { note.remove(); toast(failed || 'Compaction was cancelled.', { error: !!failed }); return false; }
  // Keep the last exchange verbatim; everything before it is represented by the summary.
  const msgs = chat.messages;
  let keepFrom = msgs.length;
  let users = 0;
  for (let i = msgs.length - 1; i >= 0; i--) { if (msgs[i].role === 'user') { users++; keepFrom = i; if (users >= 1) break; } }
  chat.messages = [...msgs.slice(0, keepFrom), { role: 'summary', content: text.trim() }, ...msgs.slice(keepFrom)];
  for (let i = chat.messages.length - 1; i >= 0; i--) if (chat.messages[i].stats) { chat.messages[i].stats.context_used = null; break; }
  renderChat(); renderStatus(); hub.renderInspector();
  await saveChat(chat);
  if (!auto) toast('Conversation compacted. Earlier messages stay visible but are no longer sent to the model.');
  return true;
}
function beep() {
  try {
    const Ctx = window.AudioContext || window.webkitAudioContext; const ac = new Ctx();
    const o = ac.createOscillator(); const g = ac.createGain();
    o.frequency.value = 880; g.gain.setValueAtTime(0.0001, ac.currentTime);
    g.gain.exponentialRampToValueAtTime(0.2, ac.currentTime + 0.02); g.gain.exponentialRampToValueAtTime(0.0001, ac.currentTime + 0.25);
    o.connect(g).connect(ac.destination); o.start(); o.stop(ac.currentTime + 0.3);
    o.onended = () => ac.close();
  } catch {}
}
export async function generatePicture(prompt) {
  if (!media('image')) { toast('No image model is available. Set one up in Settings → Media.'); return false; }
  if (C.streaming) { toast('Wait for the current reply to finish first.'); return false; }
  const chat = C.chat;
  const user = { id: uid(), role: 'user', content: `Generate an image: ${prompt}` };
  const reply = { id: uid(), role: 'assistant', content: '', _live: true, _wait: 'Generating the image…' };
  chat.messages.push(user, reply);
  if (!chat.title) chat.title = prompt.slice(0, 60);
  setStreaming(true); renderChat();
  try {
    const r = await C.mediaMod.generateImage(prompt);
    reply.content = `Generated an image for: ${prompt}`;
    reply.pictures = [{ url: r.url, prompt }];
  } catch (e) {
    chat.messages.pop();
    chat.messages.push({ id: uid(), role: 'notice', content: `Image generation failed: ${e.message}`, error: true });
  }
  delete reply._live; delete reply._wait;
  setStreaming(false);
  if (C.chat === chat) renderChat();
  await saveChat(chat);
}
