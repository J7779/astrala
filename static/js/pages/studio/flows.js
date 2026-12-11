// Agent Studio → Flows: Copilot-Studio-style topic flows with a visual editor (astrala/flows.py runs them).
// Canvas: hand-rolled DOM nodes + one SVG layer for connections; drag to arrange, drag a port onto a node to connect,
// wheel/ctrl-wheel or the buttons to pan/zoom. Every action also exists without a pointer: the side panel edits the
// selected node (connections are selects), arrow keys move it, Delete removes it, Ctrl+Z / Ctrl+Shift+Z undo/redo.
// Icons: only names in static/vendor/fonts/icons.txt exist in the font subset.
// Narrow screens (and the List view) show an outline + form instead of the canvas.
import { h, put, icon, api, uid, loadCss, debounce, S, refreshAgents } from '../../core.js';
import { toast, toastError, confirmDialog, field, switchEl, switchRow, segmented, select, emptyState } from '../../ui.js';

const TYPES = {
  message: { label: 'Message', icon: 'chat', hint: 'Say something to the user' },
  question: { label: 'Question', icon: 'help', hint: 'Ask, check the answer, store it in a variable' },
  condition: { label: 'Condition', icon: 'route', hint: 'Branch on an expression' },
  set: { label: 'Set variable', icon: 'code', hint: 'Compute a value' },
  tool: { label: 'Tool call', icon: 'build', hint: 'Call a tool this agent may use' },
  generate: { label: 'Generative answer', icon: 'auto_awesome', hint: 'Let the model answer with instructions' },
  goto_flow: { label: 'Go to flow', icon: 'subdirectory_arrow_right', hint: 'Hand off to another flow' },
  goto_agent: { label: 'Hand off to agent', icon: 'support_agent', hint: 'Another agent continues the conversation' },
  end: { label: 'End', icon: 'stop_circle', hint: 'End the flow or the conversation' },
};
const ENTITIES = [['text', 'Text'], ['number', 'Number'], ['yesno', 'Yes / no'], ['choice', 'Choice'], ['date', 'Date'], ['email', 'Email'], ['regex', 'Pattern']];
const SYSTEM = [['', 'Topic (triggered)'], ['greeting', 'Conversation start'], ['fallback', 'Fallback (nothing matched)'], ['escalate', 'Escalate'], ['error', 'On error']];
const NODE_W = 210; const HEAD = 30; const BODY = 38; const PORT = 22;

// Editor state survives the editor reload that follows a save (agents.js re-renders the whole agent).
const memo = { agent: null, flowId: null, nodeId: null, view: 'canvas', panel: 'node', zoom: 1, pan: { x: 0, y: 0 } };

export const tab = {
  id: 'flows', label: 'Flows', icon: 'account_tree',
  count: (A) => (A.flows || []).length || null,
  render: (el, A, ctx) => { loadCss('/static/css/flows.css'); return new Editor(el, A, ctx).start(); },
};

const edgesOf = (n) => {
  switch (n.type) {
    case 'message': case 'set': case 'generate': return [['next', 'Next']];
    case 'question': return [['next', 'Answered'], ['fail_next', 'Gave up']];
    case 'tool': return [['next', 'Next'], ['error_next', 'On error']];
    case 'condition': return [...(n.branches || []).map((b, i) => [`b${i}`, `If ${b.expr || '…'}`]), ['else_next', 'Else']];
    default: return [];
  }
};
const getEdge = (n, key) => (key.startsWith('b') && n.type === 'condition' && /^b\d+$/.test(key) ? (n.branches[+key.slice(1)] || {}).next : n[key]) || '';
const setEdge = (n, key, v) => { if (n.type === 'condition' && /^b\d+$/.test(key)) n.branches[+key.slice(1)].next = v; else n[key] = v; };
const summary = (n) => {
  switch (n.type) {
    case 'message': case 'end': return n.text || (n.type === 'end' ? (n.scope === 'conversation' ? 'End conversation' : 'End flow') : '');
    case 'question': return `${n.text || ''} → ${n.var || '?'} (${n.entity})`;
    case 'condition': return `${(n.branches || []).length} branch(es) + else`;
    case 'set': return `${n.var || '?'} = ${n.expr || ''}`;
    case 'tool': return `${n.tool || '?'}${n.var ? ' → ' + n.var : ''}`;
    case 'generate': return n.instructions || 'Model answers';
    case 'goto_flow': return `→ ${n.flow || '?'}`;
    case 'goto_agent': return `→ agent ${n.agent || '?'}`;
    default: return '';
  }
};
const nodeHeight = (n) => HEAD + BODY + Math.max(edgesOf(n).length, 0) * PORT + 6;
const svgEl = (tag, attrs = {}) => { const e = document.createElementNS('http://www.w3.org/2000/svg', tag); for (const [k, v] of Object.entries(attrs)) e.setAttribute(k, v); return e; };
const newNode = (type, x, y) => {
  const n = { id: 'n' + uid().slice(-7), type, x: Math.round(x), y: Math.round(y) };
  if (type === 'message') Object.assign(n, { text: 'Hello!', next: '' });
  if (type === 'question') Object.assign(n, { text: 'What is your name?', var: 'answer', entity: 'text', options: [], pattern: '', retry_text: '', max_retries: 2, skip_if_known: false, next: '', fail_next: '' });
  if (type === 'condition') Object.assign(n, { branches: [{ expr: 'answer == "yes"', next: '' }], else_next: '' });
  if (type === 'set') Object.assign(n, { var: 'value', expr: '1', next: '' });
  if (type === 'tool') Object.assign(n, { tool: '', args: {}, var: 'result', next: '', error_next: '' });
  if (type === 'generate') Object.assign(n, { instructions: '', knowledge: false, var: '', next: '' });
  if (type === 'goto_flow') Object.assign(n, { flow: '' });
  if (type === 'goto_agent') Object.assign(n, { agent: '', text: '' });
  if (type === 'end') Object.assign(n, { scope: 'flow', text: '' });
  return n;
};

class Editor {
  constructor(el, A, ctx) {
    this.el = el; this.A = A; this.ctx = ctx;
    this.flows = []; this.errors = []; this.meta = {}; this.tools = []; this.undo = []; this.redo = []; this.dirty = false;
    if (memo.agent !== A.id) Object.assign(memo, { agent: A.id, flowId: null, nodeId: null });
    this.validateSoon = debounce(() => this.validate(), 350);
  }

  async start() {
    const [data, tools] = await Promise.all([api(`/api/flows/${this.A.id}`), api('/api/tools').catch(() => ({ tools: [] }))]);
    if (!S.agents || !S.agents.length) await refreshAgents().catch(() => {});
    this.flows = data.flows; this.errors = data.errors; this.meta = data.meta || {};
    this.tools = (tools.tools || []).map((t) => t.name).filter(Boolean);
    if (!this.flow()) memo.flowId = this.flows[0]?.id || null;
    this.el.addEventListener('keydown', (e) => this.onKey(e));
    this.render();
  }

  flow() { return this.flows.find((f) => f.id === memo.flowId) || null; }
  node() { const f = this.flow(); return f ? f.nodes.find((n) => n.id === memo.nodeId) || null : null; }
  errs(flowId, nodeId) { return this.errors.filter((e) => e.flow === flowId && (nodeId === undefined || e.node === nodeId)); }

  // ------------------------------------------------------------ changes, undo
  snapshot() { return JSON.stringify(this.flows); }
  change(fn, { rerender = true } = {}) {
    this.undo.push(this.snapshot()); if (this.undo.length > 100) this.undo.shift();
    this.redo = [];
    fn();
    this.touched(rerender);
  }
  touched(rerender = true) { this.dirty = true; this.validateSoon(); if (rerender) this.render(); else this.updateBar(); }
  // text fields: one undo step per edit, not per keystroke
  editable(input, get, set) {
    let before = null;
    input.addEventListener('focus', () => { before = this.snapshot(); });
    input.addEventListener('input', () => { set(input.type === 'number' ? Number(input.value) : input.value); this.dirty = true; this.drawCanvas(); this.drawOutline(); this.updateBar(); this.validateSoon(); });
    input.addEventListener('change', () => { if (before && before !== this.snapshot()) { this.undo.push(before); this.redo = []; } before = this.snapshot(); });
    input.value = get() ?? '';
    return input;
  }
  doUndo() { if (!this.undo.length) return; this.redo.push(this.snapshot()); this.flows = JSON.parse(this.undo.pop()); this.touched(); }
  doRedo() { if (!this.redo.length) return; this.undo.push(this.snapshot()); this.flows = JSON.parse(this.redo.pop()); this.touched(); }

  async validate() {
    try { this.errors = (await api(`/api/flows/${this.A.id}/validate`, 'POST', { flows: this.flows })).errors; } catch { return; }
    this.drawCanvas(); this.drawOutline(); this.drawErrors(); this.drawList();
  }

  async save() {
    try {
      if (this.ctx.isDirty() && !(await this.ctx.save(true))) return;
      const r = await api(`/api/flows/${this.A.id}`, 'PUT', { flows: this.flows });
      this.flows = r.flows; this.errors = r.errors; this.dirty = false;
      const bad = this.errors.filter((e) => e.level === 'error');
      toast(bad.length ? `Flows saved. ${bad.length} problem(s): flows with errors do not run.` : 'Flows saved');
      this.ctx.reload();
    } catch (e) { toastError(e); }
  }

  onKey(e) {
    const typing = /^(INPUT|TEXTAREA|SELECT)$/.test(e.target.tagName);
    const mod = e.ctrlKey || e.metaKey;
    if (mod && e.key.toLowerCase() === 'z' && !typing) { e.preventDefault(); e.shiftKey ? this.doRedo() : this.doUndo(); return; }
    if (mod && e.key.toLowerCase() === 'y' && !typing) { e.preventDefault(); this.doRedo(); return; }
    if (mod && e.key.toLowerCase() === 's') { e.preventDefault(); this.save(); return; }
    const n = this.node();
    if (!n || typing || !e.target.closest('.fl-node, .fl-canvas')) return;
    const step = e.shiftKey ? 100 : 20;
    const moves = { ArrowLeft: [-step, 0], ArrowRight: [step, 0], ArrowUp: [0, -step], ArrowDown: [0, step] };
    if (moves[e.key]) { e.preventDefault(); this.change(() => { n.x += moves[e.key][0]; n.y += moves[e.key][1]; }, { rerender: false }); this.drawCanvas(); this.focusNode(n.id); }
    else if (e.key === 'Delete' || e.key === 'Backspace') { e.preventDefault(); this.deleteNode(n); }
  }

  // ------------------------------------------------------------ layout
  render() {
    this.el.textContent = '';
    const intro = h('p.body-m.muted', 'A flow is a trigger plus a graph of steps: messages, questions that wait for the answer, conditions, tools, model answers and handoffs. A matching flow takes over the turn; if nothing matches, the model answers as usual.');
    this.bar = h('div.fl-bar');
    this.listEl = h('div.fl-list', { role: 'list', 'aria-label': 'Flows' });
    this.mainEl = h('div.fl-main');
    this.sideEl = h('aside.fl-side', { 'aria-label': 'Selected item' });
    put(this.el, h('div.fl-root', intro, this.bar, h('div.fl-grid', h('div.fl-col', this.listEl), this.mainEl, this.sideEl)));
    this.updateBar(); this.drawList(); this.drawMain(); this.drawSide();
  }

  updateBar() {
    if (!this.bar) return;
    this.bar.textContent = '';
    const f = this.flow();
    const addSel = select([{ value: '', label: 'Add node…' }, ...Object.entries(TYPES).map(([k, t]) => ({ value: k, label: t.label }))], '', (v) => { if (v) this.addNode(v); addSel.value = ''; }, 'fl-add');
    addSel.setAttribute('aria-label', 'Add node'); addSel.disabled = !f;
    const nErr = this.errors.filter((e) => e.level === 'error').length;
    put(this.bar,
      addSel,
      h('button.icon-btn', { title: 'Undo (Ctrl+Z)', 'aria-label': 'Undo', disabled: !this.undo.length, onclick: () => this.doUndo() }, icon('undo')),
      h('button.icon-btn', { title: 'Redo (Ctrl+Shift+Z)', 'aria-label': 'Redo', disabled: !this.redo.length, onclick: () => this.doRedo() }, icon('undo', 'fl-mirror')),
      segmented([{ value: 'canvas', label: 'Canvas', icon: 'hub' }, { value: 'list', label: 'List', icon: 'checklist' }], memo.view, (v) => { memo.view = v; this.drawMain(); }, 'fl-viewseg'),
      h('span.grow'),
      h('span.chip.small.static' + (nErr ? '.fl-bad' : '.tonal'), { title: 'Validation' }, icon(nErr ? 'error' : 'check_circle'), nErr ? `${nErr} problem${nErr > 1 ? 's' : ''}` : 'Valid'),
      h('button.btn.filled#fl-save', { onclick: () => this.save(), disabled: !this.dirty }, icon('save'), this.dirty ? 'Save flows' : 'Saved'));
  }

  // ------------------------------------------------------------ flow list
  drawList() {
    const box = this.listEl; if (!box) return;
    box.textContent = '';
    put(box, h('div.row.gap8.fl-listhead', h('div.title-s.grow', 'Flows'),
      h('button.btn.tonal.fl-new', { onclick: () => this.addFlow() }, icon('add'), 'New flow')));
    if (!this.flows.length) put(box, emptyState('account_tree', 'No flows yet', 'Add a flow to script part of the conversation.'));
    for (const f of this.flows) {
      const nErr = this.errs(f.id).filter((e) => e.level === 'error').length;
      const sw = switchEl(f.enabled, (v) => this.change(() => { f.enabled = v; }, { rerender: false }), { small: true, label: `Enable ${f.name}` });
      put(box, h('div.fl-flow' + (f.id === memo.flowId ? '.on' : ''), { role: 'listitem' },
        h('button.fl-flowname', { onclick: () => { memo.flowId = f.id; memo.nodeId = null; memo.panel = 'flow'; this.render(); }, 'aria-current': f.id === memo.flowId ? 'true' : null },
          icon(f.system ? 'settings' : 'account_tree'), h('span.ellipsis', f.name),
          f.system ? h('span.chip.small.static', (SYSTEM.find((s) => s[0] === f.system) || [, f.system])[1]) : null,
          nErr ? h('span.chip.small.static.fl-bad', { title: `${nErr} problem(s)` }, String(nErr)) : null),
        sw,
        h('button.icon-btn', { title: 'Duplicate', 'aria-label': `Duplicate ${f.name}`, onclick: () => this.duplicate(f) }, icon('content_copy')),
        h('button.icon-btn', { title: 'Delete', 'aria-label': `Delete ${f.name}`, onclick: () => this.deleteFlow(f) }, icon('delete'))));
    }
  }

  addFlow() {
    const f = { id: 'f' + uid().slice(-9), name: 'New flow', description: '', enabled: true, system: '',
      trigger: { phrases: [], regex: '', intent: false, threshold: 0.6 }, start: '', variables: [], nodes: [] };
    const a = newNode('message', 60, 60);
    const b = newNode('end', 360, 60); a.next = b.id;
    f.nodes = [a, b]; f.start = a.id;
    this.change(() => { this.flows.push(f); memo.flowId = f.id; memo.nodeId = null; memo.panel = 'flow'; });
  }
  duplicate(f) {
    const c = JSON.parse(JSON.stringify(f)); c.id = 'f' + uid().slice(-9); c.name = `${f.name} copy`.slice(0, 80); c.enabled = false;
    this.change(() => { this.flows.splice(this.flows.indexOf(f) + 1, 0, c); memo.flowId = c.id; });
  }
  async deleteFlow(f) {
    if (!(await confirmDialog({ title: `Delete flow ${f.name}?`, message: 'It is removed when you save the flows.', danger: true, confirm: 'Delete' }))) return;
    this.change(() => { this.flows.splice(this.flows.indexOf(f), 1); if (memo.flowId === f.id) { memo.flowId = this.flows[0]?.id || null; memo.nodeId = null; } });
  }

  // ------------------------------------------------------------ nodes
  addNode(type) {
    const f = this.flow(); if (!f) return;
    const sel = this.node();
    const x = sel ? sel.x + NODE_W + 60 : (-memo.pan.x + 80) / memo.zoom;
    const y = sel ? sel.y : (-memo.pan.y + 80) / memo.zoom + f.nodes.length * 12;
    const n = newNode(type, x, y);
    this.change(() => {
      f.nodes.push(n);
      if (!f.start) f.start = n.id;
      if (sel) { const free = edgesOf(sel).find(([k]) => !getEdge(sel, k)); if (free) setEdge(sel, free[0], n.id); }
      memo.nodeId = n.id; memo.panel = 'node';
    });
    this.focusNode(n.id);
  }
  async deleteNode(n) {
    const f = this.flow();
    this.change(() => {
      f.nodes = f.nodes.filter((x) => x !== n);
      for (const o of f.nodes) for (const [k] of edgesOf(o)) if (getEdge(o, k) === n.id) setEdge(o, k, '');
      if (f.start === n.id) f.start = f.nodes[0]?.id || '';
      memo.nodeId = null;
    });
  }
  connect(from, key, to) { this.change(() => setEdge(from, key, to)); }
  // keep a node that was added or reached with the keyboard inside the visible part of the canvas
  reveal(n) {
    if (!this.canvas || !this.canvas.offsetParent) return;
    const r = this.canvas.getBoundingClientRect(); const z = memo.zoom;
    const sx = n.x * z + memo.pan.x; const sy = n.y * z + memo.pan.y; const w = NODE_W * z; const ht = nodeHeight(n) * z;
    const dx = sx < 16 ? 16 - sx : (sx + w > r.width - 16 ? Math.max(16 - sx, r.width - 16 - sx - w) : 0);
    const dy = sy < 16 ? 16 - sy : (sy + ht > r.height - 16 ? Math.max(16 - sy, r.height - 16 - sy - ht) : 0);
    if (dx || dy) { memo.pan = { x: Math.round(memo.pan.x + dx), y: Math.round(memo.pan.y + dy) }; this.applyView(); }
  }
  focusNode(id) { requestAnimationFrame(() => { const el = this.el.querySelector(`.fl-node[data-id="${id}"]`); if (el && el.offsetParent) el.focus(); }); }
  select(id) { memo.nodeId = id; memo.panel = 'node'; this.drawCanvas(); this.drawOutline(); this.drawSide(); }

  // ------------------------------------------------------------ canvas
  drawMain() {
    const box = this.mainEl; box.textContent = '';
    const f = this.flow();
    box.classList.toggle('list-view', memo.view === 'list');
    if (!f) { put(box, emptyState('account_tree', 'Pick or add a flow', 'Flows are listed on the left.')); return; }
    this.errEl = h('div.fl-errors', { role: 'status', 'aria-live': 'polite' });
    this.canvas = h('div.fl-canvas', { tabindex: '0', 'aria-label': `Canvas of flow ${f.name}. Select a node with Tab, move it with the arrow keys.` });
    this.layer = h('div.fl-layer');
    this.svg = svgEl('svg', { class: 'fl-edges', width: '1', height: '1' });
    this.layer.append(this.svg);
    this.canvas.append(this.layer);
    const zoom = (d) => { memo.zoom = Math.min(2, Math.max(0.3, +(memo.zoom * d).toFixed(2))); this.applyView(); };
    const tools = h('div.fl-zoom',
      h('button.icon-btn', { title: 'Zoom out', 'aria-label': 'Zoom out', onclick: () => zoom(1 / 1.2) }, icon('remove')),
      h('button.icon-btn', { title: 'Zoom in', 'aria-label': 'Zoom in', onclick: () => zoom(1.2) }, icon('add')),
      h('button.icon-btn', { title: 'Fit to view', 'aria-label': 'Fit to view', onclick: () => this.fit() }, icon('fullscreen')));
    this.outline = h('ol.fl-outline', { 'aria-label': `Steps of flow ${f.name}` });
    put(box, this.errEl, h('div.fl-canvas-wrap', this.canvas, tools), this.outline);
    this.bindCanvas();
    this.drawCanvas(); this.drawOutline(); this.drawErrors(); this.applyView();
  }
  applyView() { if (this.layer) this.layer.style.transform = `translate(${memo.pan.x}px, ${memo.pan.y}px) scale(${memo.zoom})`; }
  fit() {
    const f = this.flow(); if (!f || !f.nodes.length || !this.canvas) return;
    const xs = f.nodes.map((n) => n.x); const ys = f.nodes.map((n) => n.y);
    const w = Math.max(...xs) + NODE_W - Math.min(...xs) + 80; const hgt = Math.max(...f.nodes.map((n) => n.y + nodeHeight(n))) - Math.min(...ys) + 80;
    const r = this.canvas.getBoundingClientRect();
    memo.zoom = Math.min(1.2, Math.max(0.3, Math.min(r.width / w, r.height / hgt)));
    memo.pan = { x: (-Math.min(...xs) + 40) * memo.zoom, y: (-Math.min(...ys) + 40) * memo.zoom };
    this.applyView();
  }
  toWorld(ev) { const r = this.canvas.getBoundingClientRect(); return { x: (ev.clientX - r.left - memo.pan.x) / memo.zoom, y: (ev.clientY - r.top - memo.pan.y) / memo.zoom }; }

  bindCanvas() {
    const c = this.canvas;
    c.addEventListener('wheel', (e) => {
      e.preventDefault();
      if (e.ctrlKey || e.metaKey) {
        const before = this.toWorld(e); memo.zoom = Math.min(2, Math.max(0.3, memo.zoom * (e.deltaY < 0 ? 1.1 : 1 / 1.1)));
        const r = c.getBoundingClientRect(); memo.pan = { x: e.clientX - r.left - before.x * memo.zoom, y: e.clientY - r.top - before.y * memo.zoom };
      } else { memo.pan = { x: memo.pan.x - e.deltaX, y: memo.pan.y - e.deltaY }; }
      this.applyView();
    }, { passive: false });
    c.addEventListener('pointerdown', (e) => {
      const port = e.target.closest('.fl-port'); const nodeEl = e.target.closest('.fl-node');
      if (port) return this.dragConnect(e, port);
      if (nodeEl) return this.dragNode(e, nodeEl);
      if (e.button !== 0) return;
      const start = { x: e.clientX, y: e.clientY, pan: { ...memo.pan } };
      c.setPointerCapture(e.pointerId); c.classList.add('panning');
      const move = (m) => { memo.pan = { x: start.pan.x + m.clientX - start.x, y: start.pan.y + m.clientY - start.y }; this.applyView(); };
      const up = () => { c.classList.remove('panning'); c.removeEventListener('pointermove', move); c.removeEventListener('pointerup', up); };
      c.addEventListener('pointermove', move); c.addEventListener('pointerup', up);
    });
  }
  dragNode(e, el) {
    if (e.button !== 0 || e.target.closest('button, input, select')) return;
    const n = this.flow().nodes.find((x) => x.id === el.dataset.id); if (!n) return;
    const start = this.toWorld(e); const orig = { x: n.x, y: n.y }; const snap = this.snapshot(); let moved = false;
    el.setPointerCapture(e.pointerId);
    const move = (m) => { const p = this.toWorld(m); n.x = Math.round(orig.x + p.x - start.x); n.y = Math.round(orig.y + p.y - start.y); moved = true; el.style.left = n.x + 'px'; el.style.top = n.y + 'px'; this.drawEdges(); };
    const up = () => {
      el.removeEventListener('pointermove', move); el.removeEventListener('pointerup', up);
      if (moved && (n.x !== orig.x || n.y !== orig.y)) { this.undo.push(snap); this.redo = []; this.dirty = true; this.updateBar(); }
      this.select(n.id); this.focusNode(n.id);
    };
    el.addEventListener('pointermove', move); el.addEventListener('pointerup', up);
  }
  dragConnect(e, port) {
    e.preventDefault(); e.stopPropagation();
    const f = this.flow(); const from = f.nodes.find((x) => x.id === port.dataset.node); const key = port.dataset.key;
    const a = this.portPos(from, key);
    const line = svgEl('path', { class: 'fl-edge temp' }); this.svg.append(line);
    this.canvas.setPointerCapture(e.pointerId);
    const move = (m) => { const p = this.toWorld(m); line.setAttribute('d', this.curve(a, p)); };
    const up = (u) => {
      this.canvas.removeEventListener('pointermove', move); this.canvas.removeEventListener('pointerup', up); line.remove();
      const target = document.elementsFromPoint(u.clientX, u.clientY).map((x) => x.closest && x.closest('.fl-node')).find(Boolean);
      if (target && target.dataset.id !== from.id) this.connect(from, key, target.dataset.id);
      else if (!target && getEdge(from, key)) this.connect(from, key, '');
    };
    this.canvas.addEventListener('pointermove', move); this.canvas.addEventListener('pointerup', up);
  }
  portPos(n, key) { const i = edgesOf(n).findIndex(([k]) => k === key); return { x: n.x + NODE_W, y: n.y + HEAD + BODY + i * PORT + PORT / 2 }; }
  curve(a, b) { const dx = Math.max(40, Math.abs(b.x - a.x) / 2); return `M${a.x},${a.y} C${a.x + dx},${a.y} ${b.x - dx},${b.y} ${b.x},${b.y}`; }

  drawCanvas() {
    const f = this.flow(); if (!f || !this.layer) return;
    [...this.layer.querySelectorAll('.fl-node')].forEach((x) => x.remove());
    for (const n of f.nodes) {
      const t = TYPES[n.type] || { label: n.type, icon: 'radio_button_unchecked' };
      const errs = this.errs(f.id, n.id);
      const bad = errs.some((e) => e.level === 'error');
      const el = h('div.fl-node.t-' + n.type + (n.id === memo.nodeId ? '.on' : '') + (bad ? '.bad' : '') + (f.start === n.id ? '.start' : ''),
        { tabindex: '0', role: 'button', dataset: { id: n.id }, style: { left: n.x + 'px', top: n.y + 'px', width: NODE_W + 'px' },
          'aria-label': `${t.label} node${f.start === n.id ? ', start' : ''}: ${summary(n)}${bad ? '. Has problems.' : ''}`, title: errs.map((e) => e.message).join('\n') || null,
          onfocus: () => { this.reveal(n); if (memo.nodeId !== n.id) { memo.nodeId = n.id; memo.panel = 'node'; this.markSelected(); this.drawSide(); } },
          onkeydown: (e) => { if (e.key === 'Enter') { e.preventDefault(); const first = this.sideEl.querySelector('input, textarea, select'); if (first) first.focus(); } } },
        h('div.fl-head', icon(t.icon), h('span.grow.ellipsis', t.label), f.start === n.id ? h('span.fl-start', 'Start') : null, bad ? icon('error', 'fl-erricon') : null),
        h('div.fl-body', summary(n).slice(0, 90)),
        edgesOf(n).map(([k, label]) => h('div.fl-portrow', h('span.ellipsis', label), h('span.fl-port' + (getEdge(n, k) ? '.linked' : ''), { dataset: { node: n.id, key: k }, title: 'Drag onto a node to connect' }))));
      this.layer.append(el);
    }
    this.drawEdges();
  }
  markSelected() { this.layer?.querySelectorAll('.fl-node').forEach((x) => x.classList.toggle('on', x.dataset.id === memo.nodeId)); this.outline?.querySelectorAll('.fl-step').forEach((x) => x.classList.toggle('on', x.dataset.id === memo.nodeId)); }
  drawEdges() {
    const f = this.flow(); if (!f || !this.svg) return;
    this.svg.textContent = '';
    const byId = Object.fromEntries(f.nodes.map((n) => [n.id, n]));
    for (const n of f.nodes) for (const [k] of edgesOf(n)) {
      const t = byId[getEdge(n, k)]; if (!t) continue;
      this.svg.append(svgEl('path', { class: 'fl-edge' + (k === 'else_next' || k === 'fail_next' || k === 'error_next' ? ' alt' : ''), d: this.curve(this.portPos(n, k), { x: t.x, y: t.y + HEAD / 2 }) }));
    }
  }

  // ------------------------------------------------------------ outline (list view and narrow screens)
  drawOutline() {
    const f = this.flow(); const box = this.outline; if (!f || !box) return;
    box.textContent = '';
    const order = []; const seen = new Set(); const byId = Object.fromEntries(f.nodes.map((n) => [n.id, n]));
    const walk = (id) => { if (!id || seen.has(id) || !byId[id]) return; seen.add(id); order.push(byId[id]); for (const [k] of edgesOf(byId[id])) walk(getEdge(byId[id], k)); };
    walk(f.start); f.nodes.forEach((n) => walk(n.id));
    for (const n of order) {
      const t = TYPES[n.type]; const bad = this.errs(f.id, n.id).some((e) => e.level === 'error');
      put(box, h('li', h('button.fl-step' + (n.id === memo.nodeId ? '.on' : '') + (bad ? '.bad' : ''), { dataset: { id: n.id }, onclick: () => { this.select(n.id); const s = this.sideEl.querySelector('input, textarea, select'); if (s && window.innerWidth <= 760) this.sideEl.scrollIntoView({ block: 'start' }); } },
        icon(t.icon), h('span.fl-steptx', h('span.title-s', t.label + (f.start === n.id ? ' · start' : '')), h('span.body-s.muted', summary(n).slice(0, 120)),
          edgesOf(n).filter(([k]) => getEdge(n, k)).map(([k, label]) => h('span.body-s.fl-to', `${label} → ${TYPES[byId[getEdge(n, k)]?.type]?.label || '?'}`))),
        bad ? icon('error', 'fl-erricon') : null)));
    }
  }

  drawErrors() {
    const f = this.flow(); const box = this.errEl; if (!f || !box) return;
    box.textContent = '';
    const list = this.errs(f.id).concat(this.errors.filter((e) => !e.flow));
    if (!list.length) return;
    put(box, h('ul', list.slice(0, 12).map((e) => h('li.' + (e.level === 'error' ? 'err' : 'warn'),
      icon(e.level === 'error' ? 'error' : 'warning'), e.node ? h('button.linkish', { onclick: () => { this.select(e.node); this.focusNode(e.node); } }, e.message) : h('span', e.message)))));
  }

  // ------------------------------------------------------------ side panel
  drawSide() {
    const box = this.sideEl; if (!box) return;
    box.textContent = '';
    const f = this.flow(); if (!f) return;
    const seg = segmented([{ value: 'node', label: 'Node' }, { value: 'flow', label: 'Flow' }, { value: 'vars', label: 'Variables' }], memo.panel, (v) => { memo.panel = v; this.drawSide(); }, 'fl-sideseg');
    const body = h('div.fl-form');
    put(box, seg, body);
    if (memo.panel === 'flow') this.flowForm(body, f);
    else if (memo.panel === 'vars') this.varsForm(body, f);
    else this.nodeForm(body, f, this.node());
  }

  input(get, set, attrs = {}) { return this.editable(h(attrs.multiline ? 'textarea' : 'input', { type: attrs.type || (attrs.multiline ? null : 'text'), rows: attrs.rows || null, placeholder: attrs.placeholder || null, min: attrs.min, max: attrs.max, step: attrs.step, class: 'input' }), get, set); }

  targetSelect(f, n, key, label) {
    const opts = [{ value: '', label: '— not connected —' }, ...f.nodes.filter((o) => o.id !== n.id).map((o) => ({ value: o.id, label: `${TYPES[o.type].label}: ${summary(o).slice(0, 40)}` }))];
    const s = select(opts, getEdge(n, key), (v) => this.connect(n, key, v));
    s.setAttribute('aria-label', `${label} connection`);
    return field(label, s);
  }

  nodeForm(body, f, n) {
    if (!n) { put(body, h('p.body-m.muted', 'Select a node on the canvas (or in the list) to edit it. Add nodes with “Add node…”; with a node selected, a new node is connected to its first free output.')); return; }
    const t = TYPES[n.type];
    const errs = this.errs(f.id, n.id);
    put(body, h('div.row.gap8', icon(t.icon), h('div.title-m.grow', t.label)), h('div.body-s.muted', t.hint));
    if (errs.length) put(body, h('ul.fl-nodeerrs', errs.map((e) => h('li.' + (e.level === 'error' ? 'err' : 'warn'), e.message))));
    const text = (k, label, help, rows = 3) => put(body, field(label, this.input(() => n[k], (v) => { n[k] = v; }, { multiline: true, rows }), help));
    const line = (k, label, help, ph) => put(body, field(label, this.input(() => n[k], (v) => { n[k] = v; }, { placeholder: ph }), help));
    const sw = (k, label, sub) => put(body, switchRow(label, sub, n[k], (v) => this.change(() => { n[k] = v; }, { rerender: false })));
    const VARHELP = 'name = this flow only; global.name = the whole conversation. Use it in text as {name}.';
    switch (n.type) {
      case 'message': text('text', 'Message', 'Insert variables with {name}, {global.name}, {sys.date}.', 4); break;
      case 'question':
        text('text', 'Question'); line('var', 'Store the answer in', VARHELP, 'answer');
        put(body, field('Expected answer', select(ENTITIES.map(([v, l]) => ({ value: v, label: l })), n.entity, (v) => this.change(() => { n.entity = v; }))));
        if (n.entity === 'choice') put(body, field('Options (one per line)', this.input(() => (n.options || []).join('\n'), (v) => { n.options = v.split('\n').map((s) => s.trim()).filter(Boolean); }, { multiline: true, rows: 3 })));
        if (n.entity === 'regex') line('pattern', 'Pattern', 'A bounded regular expression; the matched text is stored.', 'ORD-\\d{4}');
        line('retry_text', 'Re-prompt when the answer does not fit', 'Empty: “Sorry, I didn’t get that.” + the question.');
        put(body, field('Retries', this.input(() => n.max_retries, (v) => { n.max_retries = v; }, { type: 'number', min: 0, max: 5 })));
        sw('skip_if_known', 'Skip if already known', 'Do not ask when the variable already has a value.');
        break;
      case 'condition':
        (n.branches || []).forEach((b, i) => put(body, h('div.fl-branch',
          field(`Branch ${i + 1}: if`, this.input(() => b.expr, (v) => { b.expr = v; }, { placeholder: 'age >= 18 and country == "NL"' })),
          h('button.btn.text', { onclick: () => this.change(() => n.branches.splice(i, 1)), 'aria-label': `Remove branch ${i + 1}` }, icon('remove'), 'Remove'))));
        put(body, h('button.btn.tonal', { onclick: () => this.change(() => n.branches.push({ expr: '', next: '' })), disabled: (n.branches || []).length >= 10 }, icon('add'), 'Add branch'),
          h('div.body-s.muted', `Expressions: == != < <= > >= and or not, contains, in, + - * / %, ${(this.meta.functions || []).join('(), ')}(). The first branch that is true wins.`));
        break;
      case 'set': line('var', 'Variable', VARHELP, 'total'); line('expr', 'Value (expression)', 'Text in quotes: "hello". Example: number(qty) * 2', '"hello"'); break;
      case 'tool': {
        const dl = h('datalist', { id: 'fl-tools-' + n.id }, this.tools.map((x) => h('option', { value: x })));
        const ti = this.input(() => n.tool, (v) => { n.tool = v; }, { placeholder: 'tool name' }); ti.setAttribute('list', dl.id);
        put(body, field('Tool', ti, 'Any tool this agent may use. Approvals and the permission mode still apply.'), dl);
        put(body, field('Arguments (JSON)', this.editable(h('textarea.input', { rows: 4 }), () => JSON.stringify(n.args || {}, null, 1), (v) => { try { n.args = JSON.parse(v || '{}'); } catch { /* keep the last valid value */ } }), 'Values may use {name}; a value that is exactly "{name}" keeps the variable’s type.'));
        line('var', 'Store the result in', VARHELP, 'result');
        break;
      }
      case 'generate':
        text('instructions', 'Instructions for the model', 'Added to the agent’s instructions for this reply. Variables allowed.', 4); line('var', 'Store the answer in (optional)', VARHELP);
        sw('knowledge', 'Use the agent’s knowledge', 'Retrieve from its knowledge bases and cite them.');
        break;
      case 'goto_flow': put(body, field('Flow', select([{ value: '', label: 'Choose…' }, ...this.flows.filter((x) => x.id !== f.id).map((x) => ({ value: x.id, label: x.name }))], n.flow, (v) => this.change(() => { n.flow = v; })), 'The other flow starts; this one ends.')); break;
      case 'goto_agent': {
        const agents = (S.agents || []).filter((a) => a.id !== this.A.id);
        put(body, field('Agent', select([{ value: '', label: 'Choose…' }, ...agents.map((a) => ({ value: a.id, label: a.name }))], n.agent, (v) => this.change(() => { n.agent = v; })), 'The rest of the conversation is answered by that agent. In a published agent it must be published too.'));
        text('text', 'Message before handing off (optional)', null, 2);
        break;
      }
      case 'end':
        put(body, field('End', select([{ value: 'flow', label: 'End this flow' }, { value: 'conversation', label: 'End the conversation (clears global variables)' }], n.scope, (v) => this.change(() => { n.scope = v; }))));
        text('text', 'Last message (optional)', null, 2);
        break;
    }
    for (const [k, label] of edgesOf(n)) put(body, this.targetSelect(f, n, k, label));
    put(body, h('div.row.gap8.wrap.fl-nodeacts',
      f.start !== n.id ? h('button.btn.tonal', { onclick: () => this.change(() => { f.start = n.id; }) }, icon('flag'), 'Make start') : h('span.chip.small.static.tonal', icon('flag'), 'Start node'),
      h('span.grow'),
      h('button.btn.text.danger', { onclick: () => this.deleteNode(n) }, icon('delete'), 'Delete node')));
  }

  flowForm(body, f) {
    const tr = f.trigger;
    put(body,
      field('Name', this.input(() => f.name, (v) => { f.name = v; })),
      field('Description', this.input(() => f.description, (v) => { f.description = v; }, { multiline: true, rows: 2 }), 'What the flow is for. Intent recognition reads it.'),
      switchRow('Enabled', 'Disabled flows never run.', f.enabled, (v) => this.change(() => { f.enabled = v; }, { rerender: false })),
      field('Kind', select(SYSTEM.map(([v, l]) => ({ value: v, label: l })), f.system, (v) => this.change(() => { f.system = v; })),
        'System flows replace the defaults: conversation start (greeting), fallback when nothing matches, escalate (“talk to a human”), and on error.'));
    if (!f.system || f.system === 'escalate') {
      put(body,
        field('Trigger phrases (one per line)', this.input(() => tr.phrases.join('\n'), (v) => { tr.phrases = v.split('\n').map((s) => s.trim()).filter(Boolean); }, { multiline: true, rows: 3 }), 'Matches when the phrase, or all its key words, appear in the message.'),
        field('Pattern (regular expression)', this.input(() => tr.regex, (v) => { tr.regex = v; }, { placeholder: 'ORD-\\d+' }), 'Optional. Repeated groups, back-references and look-around are refused.'));
      if (!f.system) put(body, switchRow('Intent recognition', 'When no phrase matches, the model picks the flow from its description (one short call per message, cached).', tr.intent, (v) => this.change(() => { tr.intent = v; })),
        tr.intent ? field('Minimum confidence', this.input(() => tr.threshold, (v) => { tr.threshold = v; }, { type: 'number', min: 0.3, max: 0.95, step: 0.05 })) : null);
    }
    const startSel = select(f.nodes.map((n) => ({ value: n.id, label: `${TYPES[n.type].label}: ${summary(n).slice(0, 40)}` })), f.start, (v) => this.change(() => { f.start = v; }));
    put(body, field('Start node', startSel));
  }

  varsForm(body, f) {
    put(body, h('div.body-s.muted', 'Declare variables to give them a default value. Variables set by questions, set-variable, tool and generative nodes exist without declaring them.'));
    (f.variables || []).forEach((v, i) => put(body, h('div.fl-var',
      field('Name', this.input(() => v.name, (x) => { v.name = x; })),
      field('Scope', select([{ value: 'flow', label: 'This flow' }, { value: 'global', label: 'Conversation (global.)' }], v.scope, (x) => this.change(() => { v.scope = x; }))),
      field('Default', this.input(() => v.default, (x) => { v.default = x; })),
      h('button.icon-btn', { title: 'Remove variable', 'aria-label': `Remove variable ${v.name}`, onclick: () => this.change(() => f.variables.splice(i, 1)) }, icon('delete')))));
    put(body, h('button.btn.tonal', { onclick: () => this.change(() => { f.variables = f.variables || []; f.variables.push({ name: 'var' + ((f.variables.length || 0) + 1), scope: 'flow', default: '', description: '' }); }) }, icon('add'), 'Add variable'));
    const set = [...new Set(f.nodes.map((n) => n.var).filter(Boolean))];
    put(body, h('div.title-s', 'Set in this flow'), set.length ? h('div.row.wrap.gap8', set.map((v) => h('code.fl-chipcode', v))) : h('div.body-s.muted', 'None yet.'),
      h('div.title-s', 'System (read-only)'), h('div.row.wrap.gap8', (this.meta.system_vars || []).map((v) => h('code.fl-chipcode', v))));
  }
}
