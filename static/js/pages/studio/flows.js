// Agent Studio → Flows: Copilot-Studio-style topic flows with a visual editor (astrala/flows.py runs them).
// This file: the tab and the editor (state, undo, saving, keyboard, the flow list and the outline). The parts:
// flow-model.js (node types, connections, new flows), flow-canvas.js (the canvas) and flow-forms.js (the side panel).
// Every action also exists without a pointer: the side panel edits the selected node (connections are selects), arrow
// keys move it, Delete removes it, Ctrl+Z / Ctrl+Shift+Z undo/redo, Enter goes to its form and Escape back.
// Icons: only names in static/vendor/fonts/icons.txt exist in the font subset.
// Narrow screens (and the List view) show an outline + form instead of the canvas.

import { h, put, icon, api, uid, loadCss, debounce, S, refreshAgents } from '../../core.js';
import { toast, toastError, confirmDialog, switchEl, segmented, select, emptyState } from '../../ui.js';
import { TYPES, SYSTEM, STARTERS, NODE_W, edgesOf, getEdge, setEdge, summary, newNode, newFlow, readingOrder } from './flow-model.js';
import { FlowCanvas } from './flow-canvas.js';
import { nodeForm, flowForm, varsForm } from './flow-forms.js';
import { keepFocus } from './keep-focus.js';

// Editor state survives the editor reload that follows a save (agents.js re-renders the whole agent).
const memo = { agent: null, flowId: null, nodeId: null, view: 'canvas', panel: 'node', zoom: 1, pan: { x: 0, y: 0 } };

const KEYS = [['Tab', 'next node'], ['Arrow keys', 'move the node (Shift: further); in the list, previous / next step'], ['Enter', 'edit the node'], ['Escape', 'back to the node'],
  ['Delete', 'remove the node'], ['Ctrl+Z, Ctrl+Shift+Z', 'undo, redo'], ['Ctrl+S', 'save']];

export const tab = {
  id: 'flows', label: 'Flows', icon: 'account_tree',
  count: (A) => (A.flows || []).length || null,
  render: (el, A, ctx) => { loadCss('/static/css/flows.css'); return new Editor(el, A, ctx).start(); },
};

class Editor {
  constructor(el, A, ctx) {
    this.el = el; this.A = A; this.ctx = ctx; this.memo = memo;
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
    input.addEventListener('input', () => { set(input.type === 'number' ? Number(input.value) : input.value); this.dirty = true; this.canvas?.draw(); this.drawOutline(); this.updateBar(); this.validateSoon(); });
    input.addEventListener('change', () => { if (before && before !== this.snapshot()) { this.undo.push(before); this.redo = []; } before = this.snapshot(); });
    input.value = get() ?? '';
    return input;
  }
  doUndo() { if (!this.undo.length) return; this.redo.push(this.snapshot()); this.flows = JSON.parse(this.undo.pop()); this.touched(); }
  doRedo() { if (!this.redo.length) return; this.undo.push(this.snapshot()); this.flows = JSON.parse(this.redo.pop()); this.touched(); }

  async validate() {
    try { this.errors = (await api(`/api/flows/${this.A.id}/validate`, 'POST', { flows: this.flows })).errors; } catch { return; }
    keepFocus(this.el, () => { this.canvas?.draw(); this.drawOutline(); this.drawErrors(); this.drawList(); this.drawVerdict(); });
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

  // ------------------------------------------------------------ keyboard
  onKey(e) {
    const typing = /^(INPUT|TEXTAREA|SELECT)$/.test(e.target.tagName);
    const mod = e.ctrlKey || e.metaKey;
    if (mod && e.key.toLowerCase() === 'z' && !typing) { e.preventDefault(); e.shiftKey ? this.doRedo() : this.doUndo(); return; }
    if (mod && e.key.toLowerCase() === 'y' && !typing) { e.preventDefault(); this.doRedo(); return; }
    if (mod && e.key.toLowerCase() === 's') { e.preventDefault(); this.save(); return; }
    const n = this.node();
    if (!n || mod) return;
    if (e.key === 'Escape' && e.target.closest('.fl-side')) { e.preventDefault(); e.stopPropagation(); this.focusNode(n.id); return; }
    const step = e.target.closest('.fl-step');
    if (step) { this.onStepKey(e, step); return; }
    if (typing || !e.target.closest('.fl-node, .fl-canvas')) return;
    const by = e.shiftKey ? 100 : 20;
    const moves = { ArrowLeft: [-by, 0], ArrowRight: [by, 0], ArrowUp: [0, -by], ArrowDown: [0, by] };
    if (moves[e.key]) { e.preventDefault(); this.change(() => { n.x += moves[e.key][0]; n.y += moves[e.key][1]; }, { rerender: false }); this.canvas.draw(); this.focusNode(n.id); }
    else if (e.key === 'Delete' || e.key === 'Backspace') { e.preventDefault(); this.deleteNode(n); }
  }
  // the outline: arrows walk through the steps, Delete removes the one with focus
  onStepKey(e, step) {
    const steps = [...this.outline.querySelectorAll('.fl-step')]; const i = steps.indexOf(step);
    const to = { ArrowUp: i - 1, ArrowDown: i + 1, Home: 0, End: steps.length - 1 }[e.key];
    if (to !== undefined) { e.preventDefault(); steps[to]?.focus(); } else if (e.key === 'Delete') {
      const n = this.flow().nodes.find((x) => x.id === step.dataset.id);
      if (n) { e.preventDefault(); this.deleteNode(n); }
    }
  }
  /** Focus a node where it is on screen: on the canvas, or in the outline. */
  focusNode(id) { requestAnimationFrame(() => { [...this.el.querySelectorAll(`.fl-node[data-id="${id}"], .fl-step[data-id="${id}"]`)].find((x) => x.offsetParent)?.focus(); }); }

  // ------------------------------------------------------------ layout
  render() {
    keepFocus(this.el, () => {
      const top = this.sideEl ? this.sideEl.scrollTop : 0;
      this.el.textContent = '';
      const intro = h('p.body-m.muted', 'A flow scripts part of the conversation: messages, questions that wait for the answer, conditions, tools, model answers and handoffs. It takes over when a message matches its trigger; otherwise the model answers as usual.');
      this.bar = h('div.fl-bar');
      this.listEl = h('div.fl-list', { role: 'list', 'aria-label': 'Flows' });
      this.mainEl = h('div.fl-main');
      this.sideEl = h('aside.fl-side', { 'aria-label': 'Selected item', hidden: !this.flow() });
      put(this.el, h('div.fl-root', intro, this.bar, h('div.fl-grid' + (this.flows.length ? '' : '.first'), h('div.fl-col', this.listEl), this.mainEl, this.sideEl)));
      this.updateBar(); this.drawList(); this.drawMain(); this.drawSide();
      this.sideEl.scrollTop = top;
    }, () => this.canvas?.canvas);
  }

  updateBar() {
    if (!this.bar) return;
    this.bar.textContent = '';
    const f = this.flow();
    const addSel = select([{ value: '', label: 'Add node…' }, ...Object.entries(TYPES).map(([k, t]) => ({ value: k, label: t.label }))], '', (v) => { if (v) this.addNode(v); addSel.value = ''; }, 'fl-add');
    addSel.setAttribute('aria-label', 'Add node'); addSel.disabled = !f;
    this.verdict = h('span', { role: 'status' });
    this.drawVerdict();
    put(this.bar,
      addSel,
      h('button.icon-btn', { title: 'Undo (Ctrl+Z)', 'aria-label': 'Undo', disabled: !this.undo.length, onclick: () => this.doUndo() }, icon('undo')),
      h('button.icon-btn', { title: 'Redo (Ctrl+Shift+Z)', 'aria-label': 'Redo', disabled: !this.redo.length, onclick: () => this.doRedo() }, icon('undo', 'fl-mirror')),
      segmented([{ value: 'canvas', label: 'Canvas', icon: 'hub' }, { value: 'list', label: 'List', icon: 'checklist' }], memo.view, (v) => { memo.view = v; this.drawMain(); }, 'fl-viewseg'),
      h('span.grow'),
      this.verdict,
      h('button.btn.filled#fl-save', { onclick: () => this.save(), disabled: !this.dirty }, icon('save'), this.dirty ? 'Save flows' : 'Saved'));
  }

  // on its own: a check that comes back must not replace a button somebody is about to press
  drawVerdict() {
    const nErr = this.errors.filter((e) => e.level === 'error').length;
    this.verdict.textContent = '';
    put(this.verdict, h('span.chip.small.static' + (nErr ? '.fl-bad' : '.tonal'), { title: 'Validation' }, icon(nErr ? 'error' : 'check_circle'), nErr ? `${nErr} problem${nErr > 1 ? 's' : ''}` : 'Valid'));
  }

  // ------------------------------------------------------------ flow list
  drawList() {
    const box = this.listEl; if (!box) return;
    box.textContent = '';
    put(box, h('div.row.gap8.fl-listhead', h('div.title-s.grow', 'Flows'),
      h('button.btn.tonal.fl-new', { onclick: () => this.addFlow() }, icon('add'), 'New flow')));
    for (const f of this.flows) {
      const nErr = this.errs(f.id).filter((e) => e.level === 'error').length;
      const sw = switchEl(f.enabled, (v) => this.change(() => { f.enabled = v; }, { rerender: false }), { small: true, label: `Enable ${f.name}` });
      put(box, h('div.fl-flow' + (f.id === memo.flowId ? '.on' : ''), { role: 'listitem' },
        h('button.fl-flowname', { dataset: { id: f.id }, onclick: () => { memo.flowId = f.id; memo.nodeId = null; memo.panel = 'flow'; this.render(); }, 'aria-current': f.id === memo.flowId ? 'true' : null },
          icon(f.system ? 'settings' : 'account_tree'), h('span.ellipsis', f.name),
          f.system ? h('span.chip.small.static', (SYSTEM.find((s) => s[0] === f.system) || [, f.system])[1]) : null,
          nErr ? h('span.chip.small.static.fl-bad', { title: `${nErr} problem(s)` }, String(nErr)) : null),
        sw,
        h('button.icon-btn', { title: 'Duplicate', 'aria-label': `Duplicate ${f.name}`, onclick: () => this.duplicate(f) }, icon('content_copy')),
        h('button.icon-btn', { title: 'Delete', 'aria-label': `Delete ${f.name}`, onclick: () => this.deleteFlow(f) }, icon('delete'))));
    }
  }

  addFlow(f = newFlow()) {
    this.change(() => { this.flows.push(f); memo.flowId = f.id; memo.nodeId = null; memo.panel = 'flow'; });
    this.sideEl.querySelector('input')?.focus({ preventScroll: true });   // its name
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
  deleteNode(n) {
    const f = this.flow(); const i = f.nodes.indexOf(n);
    this.change(() => {
      f.nodes = f.nodes.filter((x) => x !== n);
      for (const o of f.nodes) for (const [k] of edgesOf(o)) if (getEdge(o, k) === n.id) setEdge(o, k, '');
      if (f.start === n.id) f.start = f.nodes[0]?.id || '';
      memo.nodeId = null;
    });
    const next = f.nodes[Math.min(i, f.nodes.length - 1)]; if (next) this.focusNode(next.id);
  }
  connect(from, key, to) { this.change(() => setEdge(from, key, to)); }
  select(id) { memo.nodeId = id; memo.panel = 'node'; keepFocus(this.el, () => { this.canvas?.draw(); this.drawOutline(); this.drawSide(); }); }
  markSelected() { this.canvas?.markSelected(); this.outline?.querySelectorAll('.fl-step').forEach((x) => x.classList.toggle('on', x.dataset.id === memo.nodeId)); }

  // ------------------------------------------------------------ middle: canvas or outline, problems, first run
  drawMain() {
    const box = this.mainEl; box.textContent = '';
    const f = this.flow();
    this.canvas = this.outline = this.errEl = null;
    box.classList.toggle('list-view', memo.view === 'list');
    if (!f) { put(box, this.flows.length ? emptyState('account_tree', 'Pick or add a flow', 'Flows are listed on the left.') : this.firstRun()); return; }
    this.errEl = h('div.fl-errors', { role: 'status', 'aria-live': 'polite' });
    this.canvas = new FlowCanvas(this, f);
    this.outline = h('ol.fl-outline', { 'aria-label': `Steps of flow ${f.name}` });
    put(box, this.errEl, this.canvas.element, this.outline,
      h('details.fl-keys', h('summary', icon('keyboard'), 'Keyboard shortcuts'), h('dl', KEYS.map(([k, what]) => [h('dt', k), h('dd', what)]))));
    this.canvas.draw(); this.drawOutline(); this.drawErrors(); this.canvas.applyView();
  }
  firstRun() {
    return emptyState('account_tree', 'No flows yet', 'The agent already answers on its own. Add a flow where the conversation should go the same way every time. Start from one of these and change it:',
      h('div.fl-starters', STARTERS.map((s) => h('button.card.outlined.action.fl-starter', { type: 'button', onclick: () => this.addFlow(s.make()) },
        icon(s.icon), h('span.title-s', s.label), h('span.body-s.muted', s.hint)))));
  }

  drawOutline() {
    const f = this.flow(); const box = this.outline; if (!f || !box) return;
    box.textContent = '';
    const byId = Object.fromEntries(f.nodes.map((n) => [n.id, n]));
    for (const n of readingOrder(f)) {
      const t = TYPES[n.type]; const bad = this.errs(f.id, n.id).some((e) => e.level === 'error');
      put(box, h('li', h('button.fl-step' + (n.id === memo.nodeId ? '.on' : '') + (bad ? '.bad' : ''), { dataset: { id: n.id }, 'aria-current': n.id === memo.nodeId ? 'true' : null, onclick: () => { this.select(n.id); const s = this.sideEl.querySelector('input, textarea, select'); if (s && window.innerWidth <= 760) this.sideEl.scrollIntoView({ block: 'start' }); } },
        icon(t.icon), h('span.fl-steptx', h('span.title-s', t.label + (f.start === n.id ? ' · start' : '')), h('span.body-s.muted', summary(n).slice(0, 120)),
          edgesOf(n).filter(([k]) => getEdge(n, k)).map(([k, label]) => h('span.body-s.fl-to', `${label} → ${TYPES[byId[getEdge(n, k)]?.type]?.label || '?'}`))),
        bad ? [icon('error', 'fl-erricon'), h('span.fl-sr', 'Has problems.')] : null)));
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
    const f = this.flow(); box.hidden = !f; if (!f) return;
    const seg = segmented([{ value: 'node', label: 'Node' }, { value: 'flow', label: 'Flow' }, { value: 'vars', label: 'Variables' }], memo.panel, (v) => { memo.panel = v; keepFocus(this.el, () => this.drawSide()); }, 'fl-sideseg');
    const body = h('div.fl-form');
    put(box, seg, body);
    if (memo.panel === 'flow') flowForm(this, body, f);
    else if (memo.panel === 'vars') varsForm(this, body, f);
    else nodeForm(this, body, f, this.node());
  }
}
