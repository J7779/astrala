// Activity model: turns the events of a chat or test stream into the steps of a turn. Pure: no DOM and no app imports,
// so node can import and test it. activity.js draws it (and re-exports everything here).
//   newTurn → reduce(turn, event) for each event → finish(turn, trace?); visibleNodes() filters the map,
//   plainSteps() says the same in words for Simple mode.

export const FILE_OPS = { read_file: 'read', write_file: 'write', edit_file: 'write', list_directory: 'list', glob: 'search', grep: 'search' };
export const FILTERS = [{ id: 'knowledge', label: 'Knowledge' }, { id: 'tools', label: 'Tools' }, { id: 'files', label: 'Files' }, { id: 'model', label: 'Model' }];
const NR = 'not recorded';

export function toolKind(name) {
  name = String(name || '');
  if (FILE_OPS[name]) return 'file';
  if (name.startsWith('mcp__')) return 'mcp';
  if (name === 'knowledge_search') return 'knowledge';
  if (name === 'delegate') return 'subagent';
  return 'tool';
}
/** Which filter a node kind belongs to (null: always shown). */
export function filterOf(kind) {
  return { knowledge: 'knowledge', kb_search: 'knowledge', ktool: 'knowledge', tool: 'tools', mcp: 'tools', subagent: 'tools', file: 'files', model: 'model' }[kind] || null;
}
const clip = (s, n = 160) => { s = typeof s === 'string' ? s : JSON.stringify(s); return s && s.length > n ? s.slice(0, n) + '…' : (s || ''); };
const secs = (v) => (v == null ? null : `${Number(v).toFixed(v < 10 ? 2 : 1)} s`);
const plural = (n, w) => `${n} ${w}${n === 1 ? '' : 's'}`;

function toolLabel(name, args) {
  const a = args && typeof args === 'object' ? args : {};
  const op = FILE_OPS[name];
  if (op) {
    const where = a.path || (name === 'glob' || name === 'grep' ? '' : '(working directory)');
    if (name === 'glob') return `Find files ${a.pattern || ''}${where ? ' in ' + where : ''}`;
    if (name === 'grep') return `Search files for ${a.pattern ? '“' + clip(a.pattern, 40) + '”' : '?'}${where ? ' in ' + where : ''}`;
    return `${{ read_file: 'Read file', write_file: 'Write file', edit_file: 'Edit file', list_directory: 'List folder' }[name]} ${where}`;
  }
  if (name && name.startsWith('mcp__')) { const [, server, tool] = name.split('__'); return `MCP ${server} · ${tool || name}`; }
  if (name === 'knowledge_search') return `Knowledge search${a.query ? ' “' + clip(a.query, 50) + '”' : ''}`;
  if (name === 'delegate') return `Delegate to ${a.subagent || a.name || 'subagent'}`;
  return `Tool ${name}`;
}

// ------------------------------------------------------------------ pure model
/** A new turn. `text` is the user's message (may be unknown for streams that do not carry it). */
export function newTurn(text, now = 0, index = 0) {
  const t = { index, text: text ?? null, t0: now, nodes: [], seq: 0, reply: '', ended: false, error: null, variables: null,
    trace: null, scripted: false, openModel: null, tools: {}, contextInfo: null };
  add(t, { kind: 'message', label: 'Message received', sub: text ? clip(text, 80) : null, state: 'done', detail: { message: text ?? NR } }, now);
  return t;
}
function add(turn, node, now) {
  node.id = `${turn.index}-${turn.seq++}`;
  node.t = Math.max(0, Math.round((now - turn.t0) || 0));
  node.state = node.state || 'running';
  node.filter = filterOf(node.kind);
  turn.nodes.push(node);
  return node;
}
function modelNode(turn, now) {
  if (turn.openModel) return turn.openModel;
  const n = add(turn, { kind: 'model', label: 'Model call', sub: null, detail: {} }, now);
  if (turn.contextInfo) Object.assign(n.detail, turn.contextInfo);
  turn.openModel = n;
  return n;
}
function replyNode(turn, now) {
  let n = turn.nodes.find((x) => x.kind === 'reply');
  if (!n) n = add(turn, { kind: 'reply', label: 'Reply', detail: {} }, now);
  return n;
}

/** Apply one event to a turn (mutates it). Returns the node that changed, if any. */
export function reduce(turn, ev, now = 0) {
  if (!ev || typeof ev !== 'object') return null;
  const type = ev.type || '';
  const sub = !!ev.parent;
  switch (type) {
    case 'topic': {
      if (sub) return null;
      const i = turn.nodes.findIndex((n) => n.kind === 'notopic');
      if (i >= 0) turn.nodes.splice(i, 1);
      return add(turn, { kind: 'topic', label: `Topic: ${ev.name || ev.id}`, sub: ev.trigger ? `trigger “${ev.trigger}”` : (ev.kind || null), state: 'done',
        detail: { topic: ev.name, kind: ev.kind, trigger: ev.trigger ?? NR, why: ev.trigger ? `The message matched the trigger “${ev.trigger}”.` : NR, score: NR } }, now);
    }
    case 'topic_state': {
      if (sub || !ev.state || typeof ev.state !== 'object') return null;
      if (ev.state.vars && typeof ev.state.vars === 'object') turn.variables = ev.state.vars;
      return add(turn, { kind: 'flow', label: `Topic step ${ev.state.step ?? '?'}`, sub: ev.state.topic || null, state: 'done', detail: { state: ev.state } }, now);
    }
    case 'assistant_start':
      if (ev.topic) { turn.scripted = true; return add(turn, { kind: 'flow', label: `Scripted step`, sub: String(ev.topic), state: 'done', detail: { topic: ev.topic } }, now); }
      return null;
    case 'context':
      if (sub) return null;
      turn.contextInfo = { model: ev.model, mode: ev.mode, 'system prompt source': ev.system ?? NR, rules: ev.rules ?? NR, 'tools offered': ev.tools };
      if (turn.openModel) Object.assign(turn.openModel.detail, turn.contextInfo);
      return null;
    case 'kb_search': {
      const n = add(turn, { kind: 'kb_search', label: `Searched ${ev.kb || 'knowledge base'}`, sub: `${plural(ev.count ?? (ev.results || []).length, 'result')}${ev.method ? ' · ' + ev.method : ''}`,
        state: ev.error ? 'failed' : 'done', detail: { 'knowledge base': ev.kb, query: ev.query, method: ev.method ?? NR, duration: secs(ev.duration) ?? NR, note: ev.note || undefined, error: ev.error || undefined, results: ev.results || [] } }, now);
      return n;
    }
    case 'sources': {
      if (sub) return null;
      const chunks = (ev.sources || []).filter((s) => s && typeof s === 'object');
      return add(turn, { kind: 'knowledge', label: `Knowledge: ${plural(chunks.length, 'excerpt')}`, sub: [...new Set(chunks.map((c) => c.title).filter(Boolean))].slice(0, 2).join(', ') || null,
        state: 'done', chunks: chunks.map((c) => ({ ...c, kb: c.kb ?? null, cited: null })), detail: {} }, now);
    }
    case 'tool_call': {
      if (!sub && !turn.scripted && !ev._synthetic) modelNode(turn, now);   // a tool call comes out of a model step
      const kind0 = toolKind(ev.name);
      const kind = kind0 === 'knowledge' ? 'ktool' : kind0;
      const n = add(turn, { kind, label: toolLabel(ev.name, ev.arguments), sub: sub ? 'inside a subagent' : null, name: ev.name, callId: ev.id, nested: sub,
        server: kind0 === 'mcp' ? String(ev.name).split('__')[1] : undefined, started: now,
        detail: { tool: ev.name, ...(kind0 === 'mcp' ? { 'MCP server': String(ev.name).split('__')[1] } : {}), arguments: ev.arguments ?? {}, approval: 'not required' } }, now);
      if (ev.id) turn.tools[ev.id] = n;
      return n;
    }
    case 'permission': {
      const n = turn.tools[ev.id];
      if (!n) return null;
      n.state = 'waiting'; n.detail.approval = 'asked'; n.badge = 'approval asked';
      return n;
    }
    case 'auto_allow': {
      const n = turn.tools[ev.id];
      if (n) { n.detail.approval = 'allowed automatically'; }
      return n || null;
    }
    case 'tool_running': {
      const n = turn.tools[ev.id];
      if (!n) return null;
      if (n.detail.approval === 'asked') { n.detail.approval = 'allowed'; n.badge = 'allowed'; }
      n.state = 'running'; n.started = now;
      return n;
    }
    case 'tool_result': {
      let n = turn.tools[ev.id];
      if (!n) n = reduce(turn, { type: 'tool_call', id: ev.id, name: ev.name, parent: ev.parent, _synthetic: true }, now);
      const ran = n.state === 'running' && n.detail.approval !== 'asked';
      if (n.detail.approval === 'asked') { n.detail.approval = 'denied'; n.badge = 'denied'; }
      n.state = ev.is_error ? 'failed' : 'done';
      n.detail.result = ev.content ?? '';
      n.detail.error = ev.is_error ? true : undefined;
      n.detail.duration = ran ? secs((now - n.started) / 1000) + ' (measured in the browser)' : n.detail.duration;
      n.sub = [n.sub, ev.is_error ? 'error' : clip(String(ev.content || '').split('\n')[0], 60)].filter(Boolean).join(' · ');
      return n;
    }
    case 'guardrail':
      return add(turn, { kind: 'guardrail', label: `Guardrail: ${ev.kind || 'check'}${ev.action ? ' (' + ev.action + ')' : ''}`, sub: ev.stage || ev.rule || null,
        state: ev.action === 'block' ? 'failed' : 'warn', detail: { kind: ev.kind, rule: ev.rule ?? NR, action: ev.action, stage: ev.stage ?? NR, detail: ev.detail ?? NR } }, now);
    case 'text':
    case 'thinking':
    case 'progress': {
      if (sub) return null;
      if (type === 'text') turn.reply += ev.text || '';
      if (turn.scripted && type === 'text') { const r = replyNode(turn, now); r.detail.length = `${turn.reply.length} characters`; return r; }
      const m = modelNode(turn, now);
      if (type === 'text') { const r = replyNode(turn, now); r.detail.length = `${turn.reply.length} characters`; }
      return m;
    }
    case 'stats': {
      if (sub) return null;
      const m = modelNode(turn, now);
      m.state = 'done';
      m.label = `Model call · ${ev.model || 'model'}`;
      m.sub = `${ev.prompt_tokens ?? '?'} in · ${ev.output_tokens ?? '?'} out${ev.elapsed != null ? ' · ' + secs(ev.elapsed) : ''}`;
      Object.assign(m.detail, { model: ev.model ?? NR, 'tokens in': ev.prompt_tokens ?? NR, 'cached tokens': ev.cached_tokens ?? undefined,
        'tokens out': ev.output_tokens ?? NR, time: secs(ev.elapsed) ?? NR, 'first token after': secs(ev.ttft) ?? NR, 'finish reason': ev.finish_reason ?? NR });
      turn.openModel = null; turn.scripted = false;
      return m;
    }
    case 'subagent_start':
      return add(turn, { kind: 'subagent', label: `Subagent ${ev.name || ''}`, sub: ev.model || null, state: 'running', detail: { model: ev.model ?? NR, tools: ev.tools ?? NR }, sname: ev.name, sparent: ev.parent }, now);
    case 'subagent_end': {
      const n = [...turn.nodes].reverse().find((x) => x.kind === 'subagent' && x.sname === ev.name && x.sparent === ev.parent && x.state === 'running');
      if (n) n.state = 'done';
      return n || null;
    }
    case 'notice':
      if (sub) return null;
      return add(turn, { kind: 'notice', label: 'Notice', sub: clip(ev.message, 80), state: 'warn', detail: { message: ev.message } }, now);
    case 'error':
      if (sub) return null;
      turn.error = ev.message || 'error';
      return add(turn, { kind: 'error', label: 'Error', sub: clip(ev.message, 80), state: 'failed', detail: { message: ev.message } }, now);
    case 'done':
      if (sub) return null;
      return finish(turn, null, now);
    default:
      return null;
  }
}

/** End a turn; with the final `trace` fill in what the live events did not carry. */
export function finish(turn, trace, now = 0) {
  if (!turn.ended) {
    turn.ended = true;
    if (!turn.nodes.some((n) => n.kind === 'topic' || n.kind === 'notopic')) {
      const node = { kind: 'notopic', label: 'No topic: general answer', sub: 'no trigger phrase matched', state: 'done', detail: { topic: 'none', why: 'No topic’s trigger matched the message, so the model answered with the agent instructions.' } };
      add(turn, node, now);
      turn.nodes.splice(turn.nodes.indexOf(node), 1);
      turn.nodes.splice(1, 0, node);
    }
    for (const n of turn.nodes) if (n.state === 'running' || n.state === 'waiting') n.state = turn.error ? 'failed' : 'done';
    if (turn.openModel && !turn.openModel.detail.model) turn.openModel.sub = 'no statistics reported';
    turn.openModel = null;
    const r = turn.nodes.find((n) => n.kind === 'reply');
    if (r || turn.reply) {
      const rn = r || add(turn, { kind: 'reply', label: 'Reply', detail: {} }, now);
      rn.state = turn.error ? 'failed' : 'done';
      rn.detail.reply = turn.reply;
      rn.detail.length = `${turn.reply.length} characters`;
      const cites = citedNumbers(turn.reply);
      rn.detail.citations = cites.length ? cites.map((c) => `[${c}]`).join(' ') : 'none';
      rn.sub = `${turn.reply.length} characters${cites.length ? ' · cites ' + cites.map((c) => `[${c}]`).join('') : ''}`;
      turn.nodes.splice(turn.nodes.indexOf(rn), 1); turn.nodes.push(rn);
    }
  }
  if (trace && typeof trace === 'object') applyTrace(turn, trace, now);
  markCited(turn);
  return null;
}

export function citedNumbers(text) {
  const out = new Set();
  for (const m of String(text || '').matchAll(/\[(\d{1,3}(?:\s*,\s*\d{1,3})*)\]/g)) for (const d of m[1].match(/\d+/g)) out.add(+d);
  return [...out].sort((a, b) => a - b);
}
function markCited(turn) {
  const cites = new Set(citedNumbers(turn.reply));
  for (const n of turn.nodes) {
    if (n.kind !== 'knowledge') continue;
    for (const c of n.chunks || []) c.cited = cites.has(c.n);
    const used = (n.chunks || []).filter((c) => c.cited).length;
    n.badge = (n.chunks || []).length ? `${used} cited` : null;
  }
}

function applyTrace(turn, tr, now) {
  turn.trace = tr;
  if (tr.variables && typeof tr.variables === 'object') turn.variables = tr.variables;
  const topic = turn.nodes.find((n) => n.kind === 'topic');
  if (topic && tr.topic) Object.assign(topic.detail, { why: tr.topic.why || topic.detail.why });
  // tools: the server's durations, approvals and results are authoritative
  const files = tr.files || [];
  for (const c of tr.tools || []) {
    let n = c.id ? turn.tools[c.id] : null;
    if (!n) { n = reduce(turn, { type: 'tool_call', id: c.id, name: c.name, arguments: c.arguments, parent: c.parent, _synthetic: true }, now); n.state = c.is_error ? 'failed' : 'done'; }
    Object.assign(n.detail, { arguments: c.arguments ?? n.detail.arguments, approval: c.approval || n.detail.approval, result: c.result ?? n.detail.result ?? NR,
      duration: secs(c.duration) ?? NR, error: c.is_error ? true : undefined });
    if (c.approval && c.approval !== 'not required') n.badge = c.approval;
    const touched = files.filter((f) => f.call === c.id);
    if (touched.length) n.detail.files = touched.map((f) => ({ op: f.op, path: f.path ?? '(working directory)', ...(f.pattern ? { pattern: f.pattern } : {}), ...(f.found ? { 'paths in the result': f.found } : {}) }));
  }
  // knowledge: base per excerpt, per-base searches (when the live stream did not carry them), cited flags
  const k = tr.knowledge || {};
  const chunksByN = new Map((k.chunks || []).map((c) => [c.n, c]));
  for (const n of turn.nodes) {
    if (n.kind !== 'knowledge') continue;
    n.chunks = (n.chunks || []).map((c) => ({ ...c, ...(chunksByN.get(c.n) || {}) }));
  }
  if (!turn.nodes.some((n) => n.kind === 'kb_search') && (k.searches || []).length) {
    const at = turn.nodes.findIndex((n) => n.kind === 'knowledge');
    const added = k.searches.map((s) => reduce(turn, { type: 'kb_search', ...s, count: (s.results || []).length }, now));
    if (at >= 0) { for (const a of added) turn.nodes.splice(turn.nodes.indexOf(a), 1); turn.nodes.splice(at, 0, ...added); }
  }
  // model calls: the exact system prompt of the last call, tokens per step
  const models = turn.nodes.filter((n) => n.kind === 'model');
  const steps = (tr.timing || {}).steps || [];
  models.forEach((m, i) => {
    const s = steps[i];
    if (s && !m.detail['tokens in']) Object.assign(m.detail, { model: s.model ?? NR, 'tokens in': s.prompt_tokens ?? NR, 'tokens out': s.output_tokens ?? NR, time: secs(s.elapsed) ?? NR });
  });
  const last = models[models.length - 1];
  if (last) last.detail['system prompt'] = tr.system_prompt || NR;
  const reply = turn.nodes.find((n) => n.kind === 'reply');
  if (reply && tr.tokens) reply.detail['tokens (whole turn)'] = `${tr.tokens.prompt} in · ${tr.tokens.output} out`;
  if (reply && tr.timing) reply.detail['total time'] = secs(tr.timing.total) ?? NR;
}

/** Nodes of a turn that pass the filter (a Set of filter ids; empty = all). */
export function visibleNodes(turn, filters) {
  if (!filters || !filters.size) return turn.nodes;
  return turn.nodes.filter((n) => !n.filter || filters.has(n.filter));
}

// ------------------------------------------------------------------ in words (Simple mode)
// [while running, when done, infinitive] + what it acts on
const VERBS = { read_file: ['Reading', 'Read', 'read'], write_file: ['Writing', 'Wrote', 'write'], edit_file: ['Editing', 'Edited', 'edit'],
  list_directory: ['Looking in', 'Looked in', 'look in'], glob: ['Looking for', 'Looked for', 'look for'], grep: ['Searching files for', 'Searched files for', 'search files for'],
  run_command: ['Running', 'Ran', 'run'], web_search: ['Searching the web for', 'Searched the web for', 'search the web for'], web_fetch: ['Opening', 'Opened', 'open'],
  knowledge_search: ['Searching the knowledge for', 'Searched the knowledge for', 'search the knowledge for'], todo_write: ['Updating', 'Updated', 'update'],
  delegate: ['Asking', 'Asked', 'ask'], ask_agent: ['Asking', 'Asked', 'ask'], call_action: ['Calling', 'Called', 'call'] };

function toolObject(name, args) {
  const a = args && typeof args === 'object' ? args : {};
  const quote = (s, none) => (s ? `“${clip(s, 60)}”` : none);
  switch (name) {
    case 'read_file': case 'write_file': case 'edit_file': return a.path || 'a file';
    case 'list_directory': return a.path && a.path !== '.' ? `the folder ${a.path}` : 'the working folder';
    case 'glob': return a.pattern ? `files named ${clip(a.pattern, 60)}` : 'files';
    case 'grep': return quote(a.pattern, 'some text');
    case 'run_command': return a.command ? `the command ${quote(a.command)}` : 'a command';
    case 'web_search': case 'knowledge_search': return quote(a.query, 'an answer');
    case 'web_fetch': return a.url ? clip(a.url, 80) : 'a web page';
    case 'todo_write': return 'its to-do list';
    case 'delegate': return `the helper ${a.subagent || a.name || ''}`.trim();
    case 'ask_agent': return a.agent ? `the agent ${clip(a.agent, 60)}` : 'another agent';
    case 'call_action': return a.name || a.action ? `the action ${clip(a.name || a.action, 60)}` : 'an action';
    default: return '';
  }
}
/** What a tool call does, in words, for its state: 'running' | 'done' | 'failed' | 'waiting' | 'refused'. */
export function toolSentence(name, args, state) {
  name = String(name || 'a tool');
  let verbs = VERBS[name]; let object = toolObject(name, args);
  if (!verbs) {
    const [, server, tool] = name.startsWith('mcp__') ? name.split('__') : [];
    verbs = ['Using', 'Used', 'use'];
    object = server ? `${tool || 'a tool'} from ${server}` : name;
  }
  if (state === 'running') return `${verbs[0]} ${object}`;
  if (state === 'waiting') return `Waits for your approval to ${verbs[2]} ${object}`;
  if (state === 'refused') return `Was not allowed to ${verbs[2]} ${object}`;
  if (state === 'failed') return `Could not ${verbs[2]} ${object}`;
  return `${verbs[1]} ${object}`;
}
const firstLine = (s) => clip(String(s || '').trim().split('\n')[0], 200);

/** The steps of a turn as short sentences: [{ id, kind, state, text, note, nested }]. Problems, refusals, guardrails
 *  and waiting approvals are always included; token counts, timings, model calls and raw arguments never are. */
export function plainSteps(turn) {
  const out = [];
  const delegated = turn.nodes.some((n) => n.name === 'delegate');
  const push = (n, text, note = null, state = n.state) => out.push({ id: n.id, kind: n.kind, state, text, note, nested: !!n.nested });
  for (const n of turn.nodes) {
    const d = n.detail || {};
    switch (n.kind) {
      case 'topic': push(n, `Followed the topic “${d.topic || 'unnamed'}”`); break;
      case 'flow': if (!out.some((s) => s.kind === 'flow')) push(n, 'Followed a scripted flow'); break;
      case 'kb_search': push(n, n.state === 'failed' ? `Could not search ${d['knowledge base'] || 'the knowledge base'}` : `Searched ${d['knowledge base'] || 'the knowledge base'}`, d.error || d.note || null); break;
      case 'knowledge': push(n, (n.chunks || []).length ? `Found ${plural(n.chunks.length, 'passage')} to answer from` : 'Found nothing to answer from',
        [...new Set((n.chunks || []).map((c) => c.title).filter(Boolean))].slice(0, 4).join(', ') || null); break;
      case 'subagent':
        if (n.sname != null) { if (!delegated) push(n, `${n.state === 'running' ? 'Asking' : 'Asked'} the helper ${n.sname}`.trim()); break; }
        // falls through: a delegate call is a tool call
      case 'tool': case 'mcp': case 'file': case 'ktool': {
        const state = d.approval === 'denied' || d.approval === 'refused' ? 'refused' : n.state;
        push(n, toolSentence(n.name, d.arguments, state), state === 'failed' || state === 'refused' ? firstLine(d.result) || null : null, state);
        break;
      }
      case 'guardrail': push(n, d.action === 'block' ? 'Blocked by a guardrail' : 'Flagged by a guardrail', [d.kind, d.action, d.detail].filter((x) => x && x !== NR).join(' · ') || null); break;
      case 'notice': push(n, d.message || 'Notice'); break;
      case 'error': push(n, d.message || 'Something went wrong'); break;
      default: break;   // message, no topic, model calls and the reply are not steps a reader needs
    }
  }
  return out;
}
