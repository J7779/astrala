// Activity map: for each user message, a top-to-bottom graph of what the agent did — message received, topic,
// flow steps, knowledge searches and the excerpts they returned (cited or not), tool calls (file tools with their
// paths, MCP tools with their server), approvals, guardrails, model calls and the reply. Built live from the same
// event objects the chat stream and the traced test stream carry; a turn's final `trace` (test panel only) fills in
// what the live events do not carry. Shows only what the events / trace contain: anything else reads "not recorded".
// Simple mode shows the same turns as short sentences (stepList) without filters, timings, tokens or raw arguments.
//
// Seam 3 (shared with the Code page):  default export { create(hostEl, opts?) → { reset(), push(ev), done(trace?), element, … } }
// The pure part (newTurn / reduce / finish / visibleNodes / plainSteps) is activity-model.js, which node can test.

import { h, icon, on } from '../../core.js';
import { isAdvanced } from '../../mode.js';
import { FILTERS, newTurn, reduce, finish, visibleNodes, plainSteps } from './activity-model.js';

export * from './activity-model.js';

const NR = 'not recorded';
const ICON = { message: 'chat', topic: 'topic', notopic: 'topic', flow: 'account_tree', kb_search: 'database_search', knowledge: 'menu_book', ktool: 'manage_search',
  tool: 'build', mcp: 'hub', file: 'description', subagent: 'smart_toy', guardrail: 'shield', model: 'neurology', reply: 'reply', notice: 'info', error: 'error' };
const STATE_LABEL = { running: 'running', waiting: 'waiting for approval', done: 'done', failed: 'failed', refused: 'refused', warn: 'flagged' };
const STATE_ICON = { failed: 'error', refused: 'block', waiting: 'pending', warn: 'warning' };

const clip = (s, n) => (s && s.length > n ? s.slice(0, n) + '…' : s || '');
const fmt = (v) => (typeof v === 'string' ? v : JSON.stringify(v, null, 2));

function valueEl(v) {
  const s = fmt(v);
  if (s && (s.length > 600 || s.split('\n').length > 14)) {
    return h('details.am-long', h('summary', `${s.length.toLocaleString()} characters — show`), h('pre.am-pre', s));
  }
  return h('pre.am-pre', s ?? '');
}

/** A turn as a readable list (Simple mode): what the agent did, one sentence per step. `skip` leaves out a kind that is
 *  shown elsewhere; null when nothing is left to say. */
export function stepList(turn, { skip = null } = {}) {
  const all = plainSteps(turn); const steps = all.filter((s) => s.kind !== skip);
  const busy = !turn.ended && !steps.some((s) => s.state === 'running' || s.state === 'waiting');
  if (!steps.length && turn.ended) return all.length ? null : h('p.am-direct', 'Answered directly, without tools or knowledge.');
  return h('ol.am-steps', steps.map((s) => h('li.am-step.s-' + s.state + (s.nested ? '.nested' : ''), { dataset: { kind: s.kind } },
    h('span.am-step-ico', s.state === 'running' ? h('span.am-spin', { 'aria-hidden': 'true' }) : icon(STATE_ICON[s.state] || ICON[s.kind] || 'check')),
    h('span.am-step-tx', h('span', s.text), s.note ? h('span.am-step-note', s.note) : null),
    s.state === 'done' ? null : h('span.sr', STATE_LABEL[s.state] || s.state))),
  busy ? h('li.am-step.s-running', h('span.am-step-ico', h('span.am-spin', { 'aria-hidden': 'true' })), h('span.am-step-tx', 'Working on the answer…')) : null);
}

// Every map follows the mode through one listener. Maps may be off the page for a while (the test panel keeps one per
// agent), so they are held weakly instead of being dropped when they are not connected.
const maps = new Set();
on('mode', () => { for (const ref of maps) { const m = ref.deref(); if (m) m.redraw(); else maps.delete(ref); } });

function create(host, opts = {}) {
  const S = { turns: [], filters: new Set(), view: opts.view || 'map', selected: null, open: null };
  const filterBar = h('div.am-filters', { role: 'group', 'aria-label': 'Show only' });
  const viewBar = h('div.am-views', { role: 'group', 'aria-label': 'View' });
  const body = h('div.am-body');
  const drawer = h('aside.am-drawer', { hidden: true, 'aria-label': 'Step details' });
  const empty = h('div.am-empty', icon('account_tree'), h('div', opts.emptyText || 'Send a message: each step the agent takes appears here as it happens.'));
  const bar = h('div.am-bar', viewBar, filterBar);
  const element = h('div.am', bar, body, drawer);
  host.append(element);

  const drawBars = () => {
    bar.hidden = !isAdvanced();
    viewBar.textContent = '';
    for (const v of [{ id: 'map', label: 'Map', icon: 'account_tree' }, { id: 'list', label: 'List', icon: 'checklist' }]) {
      viewBar.append(h('button.am-seg' + (S.view === v.id ? '.on' : ''), { type: 'button', 'aria-pressed': String(S.view === v.id), onclick: () => { S.view = v.id; drawBars(); render(); } }, icon(v.icon), v.label));
    }
    filterBar.textContent = '';
    filterBar.append(h('span.am-flab', icon('filter_list'), 'Show'));
    for (const f of FILTERS) {
      const active = S.filters.has(f.id);
      filterBar.append(h('button.am-chip' + (active ? '.on' : ''), { type: 'button', 'aria-pressed': String(active), dataset: { filter: f.id }, onclick: () => { if (active) S.filters.delete(f.id); else S.filters.add(f.id); drawBars(); render(); } }, f.label));
    }
  };

  const nodeEl = (turn, n) => h('li.am-node.k-' + n.kind + '.s-' + n.state + (S.open === n.id ? '.open' : ''), { dataset: { node: n.id, kind: n.kind } },
    h('button.am-card', { type: 'button', 'aria-label': `${n.label}, ${STATE_LABEL[n.state] || n.state}. Show details`, onclick: () => openNode(turn, n) },
      h('span.am-ico', icon(ICON[n.kind] || 'radio_button_unchecked')),
      h('span.am-main', h('span.am-label', n.label), n.sub ? h('span.am-sub', n.sub) : null),
      n.badge ? h('span.am-badge', n.badge) : null,
      h('span.am-state', { title: STATE_LABEL[n.state] || n.state }, n.state === 'running' ? h('span.am-spin', { 'aria-hidden': 'true' }) : icon({ done: 'check_circle', failed: 'error', waiting: 'pending', warn: 'warning' }[n.state] || 'radio_button_unchecked'), h('span.sr', STATE_LABEL[n.state] || n.state))));

  const listRow = (turn, n) => h('li.am-row.s-' + n.state, { dataset: { node: n.id, kind: n.kind } },
    h('span.am-t', `${(n.t / 1000).toFixed(2)} s`), h('span.am-ico', icon(ICON[n.kind] || 'radio_button_unchecked')),
    h('button.am-link', { type: 'button', onclick: () => openNode(turn, n) }, n.label), h('span.am-sub', n.sub || ''), h('span.am-st', STATE_LABEL[n.state] || n.state));

  const turnEl = (turn) => {
    const nodes = visibleNodes(turn, S.filters);
    const head = h('button.am-turn-head', { type: 'button', onclick: () => { highlight(turn.index); if (opts.onSelectTurn) opts.onSelectTurn(turn.index); } },
      h('span.am-turn-n', `Message ${turn.index + 1}`), h('span.am-turn-text', turn.text ? clip(turn.text, 90) : ''),
      h('span.am-turn-st', turn.ended ? (turn.error ? 'failed' : 'done') : 'running'));
    if (!isAdvanced()) return h('section.am-turn' + (S.selected === turn.index ? '.sel' : ''), { dataset: { turn: String(turn.index) } }, head, stepList(turn));
    let content;
    if (S.view === 'list' && opts.listRenderer && turn.trace) content = h('div.am-listx', opts.listRenderer(turn.trace, turn));
    else if (S.view === 'list') content = h('ol.am-list', nodes.map((n) => listRow(turn, n)));
    else content = h('ol.am-flow', nodes.map((n) => nodeEl(turn, n)));
    const vars = turn.variables && Object.keys(turn.variables).length ? h('details.am-vars', { open: true }, h('summary', icon('data_usage'), 'Variables'),
      h('dl', Object.entries(turn.variables).flatMap(([k, v]) => [h('dt', k), h('dd', fmt(v))]))) : null;
    const hidden = turn.nodes.length - nodes.length;
    return h('section.am-turn' + (S.selected === turn.index ? '.sel' : ''), { dataset: { turn: String(turn.index) } }, head, content,
      hidden && S.view === 'map' ? h('div.am-hidden', `${hidden} step${hidden === 1 ? '' : 's'} hidden by the filter`) : null, vars);
  };

  function render() {
    const focused = body.contains(document.activeElement) ? document.activeElement.closest('[data-node]')?.dataset.node : null;
    const keep = body.scrollTop; const atEnd = body.scrollHeight - body.clientHeight - body.scrollTop < 40;
    body.textContent = '';
    if (!S.turns.length) { body.append(empty); return; }
    for (const t of S.turns) body.append(turnEl(t));
    body.scrollTop = atEnd ? body.scrollHeight : keep;
    if (focused) body.querySelector(`[data-node="${focused}"] button`)?.focus({ preventScroll: true });
  }

  // `focus` is false when a live event refreshes open details: that must not take the keyboard away from the composer
  function openNode(turn, n, focus = true) {
    focus = focus || drawer.contains(document.activeElement);
    S.open = n.id;
    drawer.textContent = '';
    const rows = [];
    for (const [k, v] of Object.entries(n.detail || {})) { if (v === undefined) continue; rows.push(h('div.am-kv', h('div.am-k', k), valueEl(v))); }
    if (n.chunks) {
      rows.push(h('div.am-k', 'Excerpts'));
      for (const c of n.chunks) {
        rows.push(h('div.am-chunk' + (c.cited ? '.cited' : ''), {},
          h('div.am-chunk-h', h('b', `[${c.n}] ${c.title || ''}`), c.cited ? h('span.am-badge.ok', 'cited') : h('span.am-badge', c.cited === false ? 'not cited' : 'citation unknown')),
          h('div.am-meta', [`score ${c.score != null ? Number(c.score).toFixed(3) : NR}`, `base ${c.kb || NR}`, c.locator || null, c.page != null ? `page ${c.page}` : null,
            c.url ? c.url : (c.kind === 'url' ? c.ref : null), c.doc ? `document ${c.doc}` : (c.ref && c.kind !== 'url' ? c.ref : null)].filter(Boolean).join(' · ')),
          c.snippet ? h('div.am-snip', c.snippet) : null));
      }
    }
    const copy = h('button.btn.small.text', { type: 'button', onclick: async () => {
      const text = JSON.stringify({ step: n.label, ...n.detail, ...(n.chunks ? { excerpts: n.chunks } : {}) }, null, 2);
      try { await navigator.clipboard.writeText(text); copy.lastChild.textContent = 'Copied'; } catch { copy.lastChild.textContent = 'Copy failed'; }
    } }, icon('content_copy'), h('span', 'Copy'));
    const close = h('button.icon-btn', { type: 'button', title: 'Close details', 'aria-label': 'Close details', onclick: () => closeDrawer() }, icon('close'));
    drawer.append(h('div.am-dh', h('span.am-ico', icon(ICON[n.kind] || 'radio_button_unchecked')), h('div.am-dt', h('b', n.label), h('span', `${STATE_LABEL[n.state] || n.state} · at ${(n.t / 1000).toFixed(2)} s · message ${turn.index + 1}`)), copy, close),
      h('div.am-db', rows.length ? rows : h('p', 'Nothing else was recorded for this step.')));
    drawer.hidden = false;
    element.classList.add('drawer-open');
    render();
    if (focus) close.focus();
  }
  function closeDrawer(refocus = true) {
    const id = S.open; S.open = null; drawer.hidden = true; element.classList.remove('drawer-open');
    if (!refocus) return;
    render();
    const back = body.querySelector(`[data-node="${id}"] button`); if (back) back.focus();
  }
  drawer.addEventListener('keydown', (e) => { if (e.key === 'Escape') { e.stopPropagation(); closeDrawer(); } });

  function current(now) { if (!S.turns.length || S.turns[S.turns.length - 1].ended) begin(null, now); return S.turns[S.turns.length - 1]; }
  function begin(text, now = performance.now()) { S.turns.push(newTurn(text, now, S.turns.length)); render(); return S.turns.length - 1; }
  let raf = 0;
  const later = () => { if (!raf) raf = requestAnimationFrame(() => { raf = 0; render(); if (S.open) { const t = S.turns.find((x) => x.nodes.some((n) => n.id === S.open)); const n = t && t.nodes.find((x) => x.id === S.open); if (n) openNode(t, n, false); } }); };
  function highlight(i) {
    S.selected = i; render();
    const sec = body.querySelector(`[data-turn="${i}"]`); if (sec) sec.scrollIntoView({ block: 'nearest' });
  }

  const map = { redraw() { closeDrawer(false); drawBars(); render(); } };
  element._map = map;   // keeps the weakly held entry alive exactly as long as the element
  maps.add(new WeakRef(map));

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
