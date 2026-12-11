// Activity map: for each user message, a top-to-bottom graph of what the agent did — message received, topic,
// flow steps, knowledge searches and the excerpts they returned (cited or not), tool calls (file tools with their
// paths, MCP tools with their server), approvals, guardrails, model calls and the reply. Built live from the same
// event objects the chat stream and the traced test stream carry; a turn's final `trace` (test panel only) fills in
// what the live events do not carry. Shows only what the events / trace contain: anything else reads "not recorded".
//
// Seam 3 (shared with the Code page):  default export { create(hostEl, opts?) → { reset(), push(ev), done(trace?), element, … } }
// The pure part (newTurn / reduce / finish / visibleNodes) has no DOM or app imports so it can be tested with node.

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
      const n = add(turn, { kind, label: toolLabel(ev.name, ev.arguments), sub: sub ? 'inside a subagent' : null, name: ev.name, callId: ev.id,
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
      return add(turn, { kind: 'subagent', label: `Subagent ${ev.name || ''}`, sub: ev.model || null, state: 'running', detail: { model: ev.model ?? NR, tools: ev.tools ?? NR }, sname: ev.name }, now);
    case 'subagent_end': {
      const n = [...turn.nodes].reverse().find((x) => x.kind === 'subagent' && x.sname === ev.name && x.state === 'running');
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

// ------------------------------------------------------------------ DOM
const ICON = { message: 'chat', topic: 'topic', notopic: 'topic', flow: 'account_tree', kb_search: 'database_search', knowledge: 'menu_book', ktool: 'manage_search',
  tool: 'build', mcp: 'hub', file: 'description', subagent: 'smart_toy', guardrail: 'shield', model: 'neurology', reply: 'reply', notice: 'info', error: 'error' };
const STATE_LABEL = { running: 'running', waiting: 'waiting for approval', done: 'done', failed: 'failed', warn: 'flagged' };

function el(tag, attrs, ...kids) {
  const [name, ...cls] = tag.split('.');
  const e = document.createElement(name || 'div');
  if (cls.length) e.className = cls.join(' ');
  for (const [k, v] of Object.entries(attrs || {})) {
    if (v == null || v === false) continue;
    if (k.startsWith('on')) e.addEventListener(k.slice(2), v);
    else if (k === 'dataset') Object.assign(e.dataset, v);
    else e.setAttribute(k, v === true ? '' : v);
  }
  for (const k of kids.flat()) if (k != null && k !== false) e.append(k instanceof Node ? k : String(k));
  return e;
}
const ms = (name) => el('span.ms', { 'aria-hidden': 'true' }, name);
const fmt = (v) => (typeof v === 'string' ? v : JSON.stringify(v, null, 2));

function valueEl(v) {
  const s = fmt(v);
  if (s && (s.length > 600 || s.split('\n').length > 14)) {
    return el('details.am-long', {}, el('summary', {}, `${s.length.toLocaleString()} characters — show`), el('pre.am-pre', {}, s));
  }
  return el('pre.am-pre', {}, s ?? '');
}

function create(host, opts = {}) {
  const S = { turns: [], filters: new Set(), view: opts.view || 'map', selected: null, open: null };
  const filterBar = el('div.am-filters', { role: 'group', 'aria-label': 'Show only' });
  const viewBar = el('div.am-views', { role: 'group', 'aria-label': 'View' });
  const body = el('div.am-body');
  const drawer = el('aside.am-drawer', { hidden: true, 'aria-label': 'Step details' });
  const empty = el('div.am-empty', {}, ms('account_tree'), el('div', {}, opts.emptyText || 'Send a message: each step the agent takes appears here as it happens.'));
  const element = el('div.am', {}, el('div.am-bar', {}, viewBar, filterBar), body, drawer);
  host.append(element);

  const drawBars = () => {
    viewBar.textContent = '';
    for (const v of [{ id: 'map', label: 'Map', icon: 'account_tree' }, { id: 'list', label: 'List', icon: 'checklist' }]) {
      viewBar.append(el('button.am-seg' + (S.view === v.id ? '.on' : ''), { type: 'button', 'aria-pressed': String(S.view === v.id), onclick: () => { S.view = v.id; drawBars(); render(); } }, ms(v.icon), v.label));
    }
    filterBar.textContent = '';
    filterBar.append(el('span.am-flab', {}, ms('filter_list'), 'Show'));
    for (const f of FILTERS) {
      const on = S.filters.has(f.id);
      filterBar.append(el('button.am-chip' + (on ? '.on' : ''), { type: 'button', 'aria-pressed': String(on), dataset: { filter: f.id }, onclick: () => { if (on) S.filters.delete(f.id); else S.filters.add(f.id); drawBars(); render(); } }, f.label));
    }
  };

  const nodeEl = (turn, n) => el('li.am-node.k-' + n.kind + '.s-' + n.state + (S.open === n.id ? '.open' : ''), { dataset: { node: n.id, kind: n.kind } },
    el('button.am-card', { type: 'button', 'aria-label': `${n.label}, ${STATE_LABEL[n.state] || n.state}. Show details`, onclick: () => openNode(turn, n) },
      el('span.am-ico', {}, ms(ICON[n.kind] || 'radio_button_unchecked')),
      el('span.am-main', {}, el('span.am-label', {}, n.label), n.sub ? el('span.am-sub', {}, n.sub) : null),
      n.badge ? el('span.am-badge', {}, n.badge) : null,
      el('span.am-state', { title: STATE_LABEL[n.state] || n.state }, n.state === 'running' ? el('span.am-spin', { 'aria-hidden': 'true' }) : ms({ done: 'check_circle', failed: 'error', waiting: 'pending', warn: 'warning' }[n.state] || 'radio_button_unchecked'), el('span.sr', {}, STATE_LABEL[n.state] || n.state))));

  const listRow = (turn, n) => el('li.am-row.s-' + n.state, { dataset: { node: n.id, kind: n.kind } },
    el('span.am-t', {}, `${(n.t / 1000).toFixed(2)} s`), el('span.am-ico', {}, ms(ICON[n.kind] || 'radio_button_unchecked')),
    el('button.am-link', { type: 'button', onclick: () => openNode(turn, n) }, n.label), el('span.am-sub', {}, n.sub || ''), el('span.am-st', {}, STATE_LABEL[n.state] || n.state));

  const turnEl = (turn) => {
    const nodes = visibleNodes(turn, S.filters);
    const head = el('button.am-turn-head', { type: 'button', onclick: () => { highlight(turn.index); if (opts.onSelectTurn) opts.onSelectTurn(turn.index); } },
      el('span.am-turn-n', {}, `Message ${turn.index + 1}`), el('span.am-turn-text', {}, turn.text ? clip(turn.text, 90) : ''),
      el('span.am-turn-st', {}, turn.ended ? (turn.error ? 'failed' : 'done') : 'running'));
    let content;
    if (S.view === 'list' && opts.listRenderer && turn.trace) content = el('div.am-listx', {}, opts.listRenderer(turn.trace, turn));
    else if (S.view === 'list') content = el('ol.am-list', {}, nodes.map((n) => listRow(turn, n)));
    else content = el('ol.am-flow', {}, nodes.map((n) => nodeEl(turn, n)));
    const vars = turn.variables && Object.keys(turn.variables).length ? el('details.am-vars', { open: true }, el('summary', {}, ms('data_usage'), 'Variables'),
      el('dl', {}, Object.entries(turn.variables).flatMap(([k, v]) => [el('dt', {}, k), el('dd', {}, fmt(v))]))) : null;
    const hidden = turn.nodes.length - nodes.length;
    return el('section.am-turn' + (S.selected === turn.index ? '.sel' : ''), { dataset: { turn: String(turn.index) } }, head, content,
      hidden && S.view === 'map' ? el('div.am-hidden', {}, `${hidden} step${hidden === 1 ? '' : 's'} hidden by the filter`) : null, vars);
  };

  function render() {
    const keep = body.scrollTop; const atEnd = body.scrollHeight - body.clientHeight - body.scrollTop < 40;
    body.textContent = '';
    if (!S.turns.length) { body.append(empty); return; }
    for (const t of S.turns) body.append(turnEl(t));
    body.scrollTop = atEnd ? body.scrollHeight : keep;
  }

  function openNode(turn, n) {
    S.open = n.id;
    drawer.textContent = '';
    const rows = [];
    for (const [k, v] of Object.entries(n.detail || {})) { if (v === undefined) continue; rows.push(el('div.am-kv', {}, el('div.am-k', {}, k), valueEl(v))); }
    if (n.chunks) {
      rows.push(el('div.am-k', {}, 'Excerpts'));
      for (const c of n.chunks) {
        rows.push(el('div.am-chunk' + (c.cited ? '.cited' : ''), {},
          el('div.am-chunk-h', {}, el('b', {}, `[${c.n}] ${c.title || ''}`), c.cited ? el('span.am-badge.ok', {}, 'cited') : el('span.am-badge', {}, c.cited === false ? 'not cited' : 'citation unknown')),
          el('div.am-meta', {}, [`score ${c.score != null ? Number(c.score).toFixed(3) : NR}`, `base ${c.kb || NR}`, c.locator || null, c.page != null ? `page ${c.page}` : null,
            c.url ? c.url : (c.kind === 'url' ? c.ref : null), c.doc ? `document ${c.doc}` : (c.ref && c.kind !== 'url' ? c.ref : null)].filter(Boolean).join(' · ')),
          c.snippet ? el('div.am-snip', {}, c.snippet) : null));
      }
    }
    const copy = el('button.btn.small.text', { type: 'button', onclick: async () => {
      const text = JSON.stringify({ step: n.label, ...n.detail, ...(n.chunks ? { excerpts: n.chunks } : {}) }, null, 2);
      try { await navigator.clipboard.writeText(text); copy.lastChild.textContent = 'Copied'; } catch { copy.lastChild.textContent = 'Copy failed'; }
    } }, ms('content_copy'), el('span', {}, 'Copy'));
    const close = el('button.icon-btn', { type: 'button', title: 'Close details', 'aria-label': 'Close details', onclick: closeDrawer }, ms('close'));
    drawer.append(el('div.am-dh', {}, el('span.am-ico', {}, ms(ICON[n.kind] || 'radio_button_unchecked')), el('div.am-dt', {}, el('b', {}, n.label), el('span', {}, `${STATE_LABEL[n.state] || n.state} · at ${(n.t / 1000).toFixed(2)} s · message ${turn.index + 1}`)), copy, close),
      el('div.am-db', {}, rows.length ? rows : el('p', {}, 'Nothing else was recorded for this step.')));
    drawer.hidden = false;
    element.classList.add('drawer-open');
    render();
    close.focus();
  }
  function closeDrawer() {
    const id = S.open; S.open = null; drawer.hidden = true; element.classList.remove('drawer-open'); render();
    const back = body.querySelector(`[data-node="${id}"] button`); if (back) back.focus();
  }
  drawer.addEventListener('keydown', (e) => { if (e.key === 'Escape') { e.stopPropagation(); closeDrawer(); } });

  function current(now) { if (!S.turns.length || S.turns[S.turns.length - 1].ended) begin(null, now); return S.turns[S.turns.length - 1]; }
  function begin(text, now = performance.now()) { S.turns.push(newTurn(text, now, S.turns.length)); render(); return S.turns.length - 1; }
  let raf = 0;
  const later = () => { if (!raf) raf = requestAnimationFrame(() => { raf = 0; render(); if (S.open) { const t = S.turns.find((x) => x.nodes.some((n) => n.id === S.open)); const n = t && t.nodes.find((x) => x.id === S.open); if (n) openNode(t, n); } }); };
  function highlight(i) {
    S.selected = i; render();
    const sec = body.querySelector(`[data-turn="${i}"]`); if (sec) sec.scrollIntoView({ block: 'nearest' });
  }

  drawBars(); render();
  return {
    element,
    /** Clear every turn. */
    reset() { S.turns = []; S.selected = null; S.open = null; drawer.hidden = true; element.classList.remove('drawer-open'); render(); },
    /** Start a turn for a user message (optional: an event without a turn starts one). */
    begin,
    /** One event of the run (chat stream / traced test stream / run-event bus). */
    push(ev) { const now = performance.now(); if (ev && ev.type === 'done' && !ev.parent && (!S.turns.length || S.turns[S.turns.length - 1].ended)) return; if (ev && ev.type === 'user_message') { begin(ev.text, now); return; } if (ev && ev.type === 'trace') { this.done(ev.trace); return; } reduce(current(now), ev, now); later(); },
    /** The turn ended; `trace` (test panel) fills in the details. */
    done(trace) { const now = performance.now(); if (!S.turns.length) begin(null, now); finish(S.turns[S.turns.length - 1], trace || null, now); render(); },
    highlight, setView(v) { S.view = v; drawBars(); render(); },
    get turns() { return S.turns; },
  };
}

export default { create };
