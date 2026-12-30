// The events of a running reply, applied to the conversation (and to the screen while it is the open one).

import { put, uid, shortModel } from '../../core.js';
import { pollStatus } from '../../app.js';
import { noticeEl } from '../chat-view.js';
import { applyAudioEvent } from '../../audio-input.js';
import { C, els, hub } from './state.js';
import { saveChat } from './chats.js';
import { renderLive, renderStatus } from './status.js';
import { elFor, findCall, findOwner, stick, touch } from './messages.js';

export function makeReducer(chat, shown, { continuing = false } = {}) {
  const scopes = new Map([[undefined, { list: chat.messages, current: null }]]);
  let resume = continuing ? chat.messages[chat.messages.length - 1] : null;   // `continue`: the first reply appends here
  let pendingSources = null;
  const scope = (parent) => {
    const key = parent || undefined;
    if (!scopes.has(key)) {
      const found = findCall(parent, chat.messages);
      const sub = found ? (found.call.sub = found.call.sub || []) : [];
      scopes.set(key, { list: sub, current: null, ownerCall: found });
    }
    return scopes.get(key);
  };
  const rootOf = (callId) => chat.messages.find((m) => m.role === 'assistant' && findCall(callId, [m]));
  const upd = (m, parent) => { if (shown()) touch(parent ? rootOf(parent) : m); };
  return (ev) => {
    const sc = scope(ev.parent);
    const cur = sc.current;
    const live = C.live;
    switch (ev.type) {
      case 'context': C.lastContext = ev; if (ev.model && live) live.model = ev.model; break;
      case 'queued': case 'loading': {      // waiting for a turn, or for the model to load
        const queued = ev.type === 'queued';
        if (live) { live.queued = queued ? ev : null; live.loading = queued ? null : ev.model; }
        if (cur) { cur._wait = queued ? `Queued · position ${ev.position}${ev.reason ? ` · ${ev.reason}` : ''}` : `Loading ${shortModel(ev.model)}…`; upd(cur, ev.parent); }
        if (shown()) renderStatus();
        if (!queued) pollStatus();
        break;
      }
      case 'ready':                         // now generating
        if (live) { if (live.queued || live.loading) live.t0 = performance.now(); live.queued = live.loading = null; }
        if (cur) { cur._wait = null; upd(cur, ev.parent); }
        if (shown()) renderStatus();
        pollStatus();
        break;
      case 'assistant_start': {
        if (cur) { cur._live = false; upd(cur, ev.parent); }
        if (resume && !ev.parent) {
          const m = resume; resume = null;
          Object.assign(m, { _live: true, _perm: {}, _running: {}, reasoning_content: m.reasoning_content || '', tool_calls: m.tool_calls || [] });
          delete m.stopped;
          sc.current = m; upd(m); break;
        }
        const m = { id: ev.parent ? undefined : uid(), role: 'assistant', content: '', reasoning_content: '', tool_calls: [], _live: true, _perm: {}, _running: {}, _root: !ev.parent };
        if (ev.parent) delete m.id;
        if (ev.topic) m.topic = ev.topic;
        if (pendingSources && !ev.parent) { m.sources = pendingSources; pendingSources = null; }
        sc.list.push(m); sc.current = m;
        if (live) { live.loading = live.queued = null; if (!ev.parent) { live.tokens = 0; live.tps = 0; } }
        if (!ev.parent && shown()) { const node = elFor(m, chat.messages.length - 1); m._el = node; els.messages.querySelector('.welcome')?.remove(); els.messages.querySelector('.plan-next')?.remove(); put(els.messages, node); stick(); }
        else upd(m, ev.parent);
        if (!ev.parent && cur) saveChat(chat);   // keep progress if the tab closes
        break;
      }
      case 'thinking': if (cur) { if (!cur._thinkStart) cur._thinkStart = performance.now(); cur.reasoning_content += ev.text; upd(cur, ev.parent); } break;
      case 'text': if (cur) { if (cur._thinkStart && cur.think_seconds == null) cur.think_seconds = +((performance.now() - cur._thinkStart) / 1000).toFixed(1); cur.content += ev.text; upd(cur, ev.parent); } break;
      case 'tool_call': if (cur) { if (cur._thinkStart && cur.think_seconds == null) cur.think_seconds = +((performance.now() - cur._thinkStart) / 1000).toFixed(1);
        cur.tool_calls.push({ id: ev.id, name: ev.name, arguments: ev.arguments }); upd(cur, ev.parent); } break;
      case 'permission': { const m = findOwner(ev.id, chat.messages); if (m) { m._perm = m._perm || {}; m._perm[ev.id] = Array.isArray(ev.suggest) && ev.suggest.length ? ev.suggest : true; if (ev.every_time) { m._permOnce = m._permOnce || {}; m._permOnce[ev.id] = true; } upd(m, ev.parent); if (shown()) stick(); if (document.hidden) notify('Approval needed', `Allow ${ev.name}?`); } break; }
      case 'tool_running': { const m = findOwner(ev.id, chat.messages); if (m) { m._running = m._running || {}; m._running[ev.id] = true; upd(m, ev.parent); } break; }
      case 'tool_result': {
        const msg = { role: 'tool', tool_call_id: ev.id, name: ev.name, content: ev.content, is_error: ev.is_error };
        if (!ev.parent) msg.id = uid();
        if (ev.meta) msg.meta = ev.meta;
        sc.list.push(msg);
        if (!ev.parent) C.results.set(ev.id, msg);
        const m = findOwner(ev.id, chat.messages);
        upd(m, ev.parent);
        break;
      }
      case 'subagent_start': case 'subagent_end': upd(null, ev.parent); break;
      case 'auto_allow': if (!chat.auto_allow.includes(ev.name)) chat.auto_allow.push(ev.name); break;
      case 'progress': if (live && !ev.parent) { live.tokens = ev.tokens; live.tps = ev.tps; if (ev.ttft != null) live.ttft = ev.ttft; if (shown()) renderLive(); } else if (live && shown()) renderLive(); break;
      case 'stats': if (cur) { const { type, parent, ...s } = ev; cur.stats = s; cur._live = false; upd(cur, ev.parent); }
        if (!ev.parent) { delete chat.context_changed; if (shown()) { renderStatus(); hub.renderInspector(); } }
        break;
      case 'sources': if (cur && !ev.parent) { cur.sources = (cur.sources || []).concat(ev.sources); upd(cur); } else pendingSources = (pendingSources || []).concat(ev.sources); break;
      case 'todos': chat.todos = ev.todos; if (shown()) hub.renderInspector(); break;
      case 'topic': chat._topic = ev; break;
      case 'topic_state': chat.topic_state = ev.state; break;
      case 'audio_input': if (!ev.parent) applyAudioEvent(chat, ev); break;   // audioin: heard or read as a transcript
      case 'notice': case 'error': {
        if (ev.parent) break;
        const m = { id: uid(), role: 'notice', content: ev.message || ev.content || '', error: ev.type === 'error', _root: true };
        chat.messages.push(m);
        if (shown()) { const node = noticeEl(m); m._el = node; put(els.messages, node); stick(); }
        break;
      }
    }
  };
}
export function notify(title, body) {
  try { if ('Notification' in window && Notification.permission === 'granted') new Notification(title, { body, icon: '/static/brand/icon-192.png' }); } catch {}
}
