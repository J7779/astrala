// The canvas of a flow: DOM nodes and one SVG layer for the connections. Drag to arrange, drag a port onto a node to
// connect it, wheel / ctrl-wheel or the buttons to pan and zoom. The editor (flows.js) owns the flow, the selection and
// the undo history; this class only shows them and turns pointer gestures into editor calls.

import { h, icon } from '../../core.js';
import { TYPES, NODE_W, HEAD, BODY, PORT, edgesOf, getEdge, summary, nodeHeight } from './flow-model.js';

const svgEl = (tag, attrs = {}) => { const e = document.createElementNS('http://www.w3.org/2000/svg', tag); for (const [k, v] of Object.entries(attrs)) e.setAttribute(k, v); return e; };

export class FlowCanvas {
  /** `ed`: the editor. `element` is the canvas with its zoom buttons. */
  constructor(ed, f) {
    this.ed = ed; this.memo = ed.memo;
    this.canvas = h('div.fl-canvas', { tabindex: '0', 'aria-label': `Canvas of flow ${f.name}. Select a node with Tab, move it with the arrow keys.` });
    this.layer = h('div.fl-layer');
    this.svg = svgEl('svg', { class: 'fl-edges', width: '1', height: '1' });
    this.layer.append(this.svg);
    this.canvas.append(this.layer);
    this.element = h('div.fl-canvas-wrap', this.canvas, h('div.fl-zoom',
      h('button.icon-btn', { title: 'Zoom out', 'aria-label': 'Zoom out', onclick: () => this.zoom(1 / 1.2) }, icon('remove')),
      h('button.icon-btn', { title: 'Zoom in', 'aria-label': 'Zoom in', onclick: () => this.zoom(1.2) }, icon('add')),
      h('button.icon-btn', { title: 'Fit to view', 'aria-label': 'Fit to view', onclick: () => this.fit() }, icon('fullscreen'))));
    this.bind();
  }

  // ------------------------------------------------------------ view
  zoom(d) { this.memo.zoom = Math.min(2, Math.max(0.3, +(this.memo.zoom * d).toFixed(2))); this.applyView(); }
  // keep a node that was added or reached with the keyboard inside the visible part of the canvas
  reveal(n) {
    if (!this.canvas || !this.canvas.offsetParent) return;
    const r = this.canvas.getBoundingClientRect(); const z = this.memo.zoom;
    const sx = n.x * z + this.memo.pan.x; const sy = n.y * z + this.memo.pan.y; const w = NODE_W * z; const ht = nodeHeight(n) * z;
    const dx = sx < 16 ? 16 - sx : (sx + w > r.width - 16 ? Math.max(16 - sx, r.width - 16 - sx - w) : 0);
    const dy = sy < 16 ? 16 - sy : (sy + ht > r.height - 16 ? Math.max(16 - sy, r.height - 16 - sy - ht) : 0);
    if (dx || dy) { this.memo.pan = { x: Math.round(this.memo.pan.x + dx), y: Math.round(this.memo.pan.y + dy) }; this.applyView(); }
  }

  applyView() { if (this.layer) this.layer.style.transform = `translate(${this.memo.pan.x}px, ${this.memo.pan.y}px) scale(${this.memo.zoom})`; }
  fit() {
    const f = this.ed.flow(); if (!f || !f.nodes.length || !this.canvas) return;
    const xs = f.nodes.map((n) => n.x); const ys = f.nodes.map((n) => n.y);
    const w = Math.max(...xs) + NODE_W - Math.min(...xs) + 80; const hgt = Math.max(...f.nodes.map((n) => n.y + nodeHeight(n))) - Math.min(...ys) + 80;
    const r = this.canvas.getBoundingClientRect();
    this.memo.zoom = Math.min(1.2, Math.max(0.3, Math.min(r.width / w, r.height / hgt)));
    this.memo.pan = { x: (-Math.min(...xs) + 40) * this.memo.zoom, y: (-Math.min(...ys) + 40) * this.memo.zoom };
    this.applyView();
  }
  toWorld(ev) { const r = this.canvas.getBoundingClientRect(); return { x: (ev.clientX - r.left - this.memo.pan.x) / this.memo.zoom, y: (ev.clientY - r.top - this.memo.pan.y) / this.memo.zoom }; }

  bind() {
    const c = this.canvas;
    c.addEventListener('wheel', (e) => {
      e.preventDefault();
      if (e.ctrlKey || e.metaKey) {
        const before = this.toWorld(e); this.memo.zoom = Math.min(2, Math.max(0.3, this.memo.zoom * (e.deltaY < 0 ? 1.1 : 1 / 1.1)));
        const r = c.getBoundingClientRect(); this.memo.pan = { x: e.clientX - r.left - before.x * this.memo.zoom, y: e.clientY - r.top - before.y * this.memo.zoom };
      } else { this.memo.pan = { x: this.memo.pan.x - e.deltaX, y: this.memo.pan.y - e.deltaY }; }
      this.applyView();
    }, { passive: false });
    c.addEventListener('pointerdown', (e) => {
      const port = e.target.closest('.fl-port'); const nodeEl = e.target.closest('.fl-node');
      if (port) return this.dragConnect(e, port);
      if (nodeEl) return this.dragNode(e, nodeEl);
      if (e.button !== 0) return;
      const start = { x: e.clientX, y: e.clientY, pan: { ...this.memo.pan } };
      c.setPointerCapture(e.pointerId); c.classList.add('panning');
      const move = (m) => { this.memo.pan = { x: start.pan.x + m.clientX - start.x, y: start.pan.y + m.clientY - start.y }; this.applyView(); };
      const up = () => { c.classList.remove('panning'); c.removeEventListener('pointermove', move); c.removeEventListener('pointerup', up); };
      c.addEventListener('pointermove', move); c.addEventListener('pointerup', up);
    });
  }
  dragNode(e, el) {
    if (e.button !== 0 || e.target.closest('button, input, select')) return;
    const n = this.ed.flow().nodes.find((x) => x.id === el.dataset.id); if (!n) return;
    const start = this.toWorld(e); const orig = { x: n.x, y: n.y }; const snap = this.ed.snapshot(); let moved = false;
    el.setPointerCapture(e.pointerId);
    const move = (m) => { const p = this.toWorld(m); n.x = Math.round(orig.x + p.x - start.x); n.y = Math.round(orig.y + p.y - start.y); moved = true; el.style.left = n.x + 'px'; el.style.top = n.y + 'px'; this.drawEdges(); };
    const up = () => {
      el.removeEventListener('pointermove', move); el.removeEventListener('pointerup', up);
      if (moved && (n.x !== orig.x || n.y !== orig.y)) { this.ed.undo.push(snap); this.ed.redo = []; this.ed.dirty = true; this.ed.updateBar(); }
      this.ed.select(n.id); this.ed.focusNode(n.id);
    };
    el.addEventListener('pointermove', move); el.addEventListener('pointerup', up);
  }
  dragConnect(e, port) {
    e.preventDefault(); e.stopPropagation();
    const f = this.ed.flow(); const from = f.nodes.find((x) => x.id === port.dataset.node); const key = port.dataset.key;
    const a = this.portPos(from, key);
    const line = svgEl('path', { class: 'fl-edge temp' }); this.svg.append(line);
    this.canvas.setPointerCapture(e.pointerId);
    const move = (m) => { const p = this.toWorld(m); line.setAttribute('d', this.curve(a, p)); };
    const up = (u) => {
      this.canvas.removeEventListener('pointermove', move); this.canvas.removeEventListener('pointerup', up); line.remove();
      const target = document.elementsFromPoint(u.clientX, u.clientY).map((x) => x.closest && x.closest('.fl-node')).find(Boolean);
      if (target && target.dataset.id !== from.id) this.ed.connect(from, key, target.dataset.id);
      else if (!target && getEdge(from, key)) this.ed.connect(from, key, '');
    };
    this.canvas.addEventListener('pointermove', move); this.canvas.addEventListener('pointerup', up);
  }
  portPos(n, key) { const i = edgesOf(n).findIndex(([k]) => k === key); return { x: n.x + NODE_W, y: n.y + HEAD + BODY + i * PORT + PORT / 2 }; }
  curve(a, b) { const dx = Math.max(40, Math.abs(b.x - a.x) / 2); return `M${a.x},${a.y} C${a.x + dx},${a.y} ${b.x - dx},${b.y} ${b.x},${b.y}`; }

  draw() {
    const f = this.ed.flow(); if (!f || !this.layer) return;
    [...this.layer.querySelectorAll('.fl-node')].forEach((x) => x.remove());
    for (const n of f.nodes) {
      const t = TYPES[n.type] || { label: n.type, icon: 'radio_button_unchecked' };
      const errs = this.ed.errs(f.id, n.id);
      const bad = errs.some((e) => e.level === 'error');
      const el = h('div.fl-node.t-' + n.type + (n.id === this.memo.nodeId ? '.on' : '') + (bad ? '.bad' : '') + (f.start === n.id ? '.start' : ''),
        { tabindex: '0', role: 'button', dataset: { id: n.id }, style: { left: n.x + 'px', top: n.y + 'px', width: NODE_W + 'px' },
          'aria-label': `${t.label} node${f.start === n.id ? ', start' : ''}: ${summary(n)}${bad ? '. Has problems.' : ''}`, title: errs.map((e) => e.message).join('\n') || null,
          onfocus: () => { this.reveal(n); if (this.memo.nodeId !== n.id) { this.memo.nodeId = n.id; this.memo.panel = 'node'; this.ed.markSelected(); this.ed.drawSide(); } },
          onkeydown: (e) => { if (e.key === 'Enter') { e.preventDefault(); const first = this.ed.sideEl.querySelector('input, textarea, select'); if (first) first.focus(); } } },
        h('div.fl-head', icon(t.icon), h('span.grow.ellipsis', t.label), f.start === n.id ? h('span.fl-start', 'Start') : null, bad ? icon('error', 'fl-erricon') : null),
        h('div.fl-body', summary(n).slice(0, 90)),
        edgesOf(n).map(([k, label]) => h('div.fl-portrow', h('span.ellipsis', label), h('span.fl-port' + (getEdge(n, k) ? '.linked' : ''), { dataset: { node: n.id, key: k }, title: 'Drag onto a node to connect' }))));
      this.layer.append(el);
    }
    this.drawEdges();
  }
  markSelected() { this.layer.querySelectorAll('.fl-node').forEach((x) => x.classList.toggle('on', x.dataset.id === this.memo.nodeId)); }
  drawEdges() {
    const f = this.ed.flow(); if (!f || !this.svg) return;
    this.svg.textContent = '';
    const byId = Object.fromEntries(f.nodes.map((n) => [n.id, n]));
    for (const n of f.nodes) for (const [k] of edgesOf(n)) {
      const t = byId[getEdge(n, k)]; if (!t) continue;
      this.svg.append(svgEl('path', { class: 'fl-edge' + (k === 'else_next' || k === 'fail_next' || k === 'error_next' ? ' alt' : ''), d: this.curve(this.portPos(n, k), { x: t.x, y: t.y + HEAD / 2 }) }));
    }
  }
}
