// Arena (package modelsx): one prompt to two models picked at random from the user's pool, answered one after the
// other (sequential loading), names hidden until the vote (left / right / tie / both bad), personal Elo leaderboard
// and history. The server picks the pair and streams the answers without model ids (astrala/features/modelsx.py).
// Mounted by Settings → Memory & performance → Arena (a dialog) until the lead links it from the Compare page.

import { h, icon, api, stream, put, loadCss, dateTime } from '../core.js';
import { toast, toastError, emptyState } from '../ui.js';
import { md } from '../md.js';

let root = null;
const st = { pool: [], available: [], running: false, ctrl: null, battle: null };
const els = {};

export async function mount(el) {
  root = el;
  loadCss('/static/css/modelsx.css');
  els.pool = h('div.mx-pool', { role: 'group', 'aria-label': 'Arena pool' });
  els.prompt = h('textarea.mx-arena-prompt', { rows: 3, placeholder: 'Ask both models something…', 'aria-label': 'Arena prompt',
    onkeydown: (e) => { if (e.key === 'Enter' && (e.metaKey || e.ctrlKey)) { e.preventDefault(); start(); } } });
  els.go = h('button.btn.filled', { type: 'button', onclick: () => start() }, icon('play_arrow'), 'Battle');
  els.stop = h('button.btn.tonal', { type: 'button', hidden: true, onclick: () => st.ctrl && st.ctrl.abort() }, icon('stop'), 'Stop');
  els.sides = h('div.mx-sides');
  els.votes = h('div.mx-votes');
  els.board = h('div.mx-board');
  els.history = h('div.mx-history');
  put(root, h('div.col.gap12.mx-arena',
    h('details.mx-pool-box', h('summary', 'Pool (pick at least two models)'), els.pool),
    els.prompt, h('div.row.gap8', els.go, els.stop),
    els.sides, els.votes,
    h('div.mx-arena-foot', h('section', h('h4.title-s', 'Your leaderboard'), els.board), h('section', h('h4.title-s', 'History'), els.history))));
  await loadPool();
  await refresh();
}

export function show() {}
export function hide() { if (st.ctrl) st.ctrl.abort(); }

async function loadPool() {
  try { Object.assign(st, await api('/api/modelsx/arena/pool')); } catch (e) { toastError(e); return; }
  drawPool();
  if (st.pool.length < 2) els.pool.closest('details').open = true;
}

function drawPool() {
  els.pool.textContent = '';
  if (!st.available.length) { put(els.pool, h('span.body-s.muted', 'No chat models are available.')); return; }
  for (const m of st.available) {
    const on = st.pool.includes(m.id);
    put(els.pool, h('button.chip' + (on ? '.on' : ''), { type: 'button', 'aria-pressed': String(on), 'data-model': m.id, title: m.id, onclick: async () => {
      const next = on ? st.pool.filter((x) => x !== m.id) : [...st.pool, m.id];
      try { st.pool = (await api('/api/modelsx/arena/pool', 'PUT', { pool: next })).pool; } catch (e) { toastError(e); }
      drawPool();
    } }, m.label + (m.id.includes('::') ? ` · ${m.id.split('::')[0]}` : '')));
  }
}

function sideBox(side) {
  const body = h('div.mx-answer', { 'aria-live': 'polite' });
  const head = h('div.mx-side-head', h('b', side === 'left' ? 'Model A' : 'Model B'), h('span.mx-who'));
  const el = h('section.mx-side', { 'data-side': side }, head, body);
  el.body = body; el.who = head.lastChild;
  return el;
}

async function start() {
  const prompt = els.prompt.value.trim();
  if (!prompt || st.running) return;
  if (st.pool.length < 2) { toast('Pick at least two models for the pool.'); els.pool.closest('details').open = true; return; }
  st.running = true; els.go.disabled = true; els.stop.hidden = false;
  els.sides.textContent = ''; els.votes.textContent = '';
  const sides = { left: sideBox('left'), right: sideBox('right') };
  const text = { left: '', right: '' };
  put(els.sides, sides.left, sides.right);
  st.battle = null;
  st.ctrl = new AbortController();
  try {
    await stream('/api/modelsx/arena/battles', { prompt }, (ev) => {
      if (ev.type === 'battle') st.battle = ev.id;
      else if (ev.type === 'side_start' || ev.type === 'wait') sides[ev.side].who.textContent = ev.type === 'wait' ? 'loading…' : 'answering…';
      else if (ev.type === 'text') { text[ev.side] += ev.text; sides[ev.side].body.classList.add('streaming'); sides[ev.side].body.textContent = text[ev.side]; }
      else if (ev.type === 'error') put(sides[ev.side].body, h('div.mx-err', ev.message));
      else if (ev.type === 'side_done') {
        sides[ev.side].who.textContent = ev.stats && ev.stats.tps ? `${Number(ev.stats.tps).toFixed(1)} tok/s` : '';
        sides[ev.side].body.classList.remove('streaming');
        if (text[ev.side]) sides[ev.side].body.innerHTML = md(text[ev.side]);
      }
    }, st.ctrl.signal);
  } catch (e) { if (e.name !== 'AbortError') toastError(e); }
  st.running = false; els.go.disabled = false; els.stop.hidden = true;
  if (st.battle) drawVote(st.battle, sides);
}

function drawVote(id, sides) {
  els.votes.textContent = '';
  const vote = async (v) => {
    try {
      const r = await api(`/api/modelsx/arena/battles/${id}/vote`, 'POST', { vote: v });
      sides.left.who.textContent = r.left.model; sides.right.who.textContent = r.right.model;
      els.votes.textContent = '';
      put(els.votes, h('span.body-m', `A was ${r.left.model.split('::').pop()}, B was ${r.right.model.split('::').pop()}.`));
      refresh();
    } catch (e) { toastError(e); }
  };
  put(els.votes, h('span.body-m', 'Which answer is better?'),
    h('button.btn.tonal', { type: 'button', onclick: () => vote('left') }, icon('arrow_back'), 'A is better'),
    h('button.btn.tonal', { type: 'button', onclick: () => vote('right') }, 'B is better', icon('arrow_forward')),
    h('button.btn.text', { type: 'button', onclick: () => vote('tie') }, 'Tie'),
    h('button.btn.text', { type: 'button', onclick: () => vote('bad') }, 'Both bad'));
}

async function refresh() {
  let board, hist;
  try { [board, hist] = await Promise.all([api('/api/modelsx/arena/leaderboard'), api('/api/modelsx/arena/battles?limit=20')]); } catch (e) { toastError(e); return; }
  els.board.textContent = '';
  if (!board.leaderboard.length) put(els.board, emptyState('bar_chart', 'No votes yet', 'Vote on a battle to start your leaderboard.'));
  else put(els.board, h('table.mx-table', h('thead', h('tr', ['#', 'Model', 'Rating', 'W', 'L', 'T', 'Bad'].map((t) => h('th', t)))),
    h('tbody', board.leaderboard.map((r, i) => h('tr', h('td', String(i + 1)), h('td', r.model.split('::').pop()), h('td', String(r.rating)),
      h('td', String(r.win)), h('td', String(r.loss)), h('td', String(r.tie)), h('td', String(r.bad)))))));
  els.history.textContent = '';
  for (const b of hist.battles) {
    const who = b.vote ? `${b.left.model.split('::').pop()} vs ${b.right.model.split('::').pop()} — ${{ left: 'A won', right: 'B won', tie: 'tie', bad: 'both bad' }[b.vote]}` : 'not voted';
    put(els.history, h('div.mx-hist', h('span.muted', dateTime(b.ts)), h('span.grow', (b.prompt || '').slice(0, 80)), h('span.body-s', who),
      h('button.icon-btn.small', { type: 'button', title: 'Delete', 'aria-label': 'Delete battle', onclick: async () => {
        try { await api(`/api/modelsx/arena/battles/${b.id}`, 'DELETE'); refresh(); } catch (e) { toastError(e); }
      } }, icon('delete'))));
  }
}
