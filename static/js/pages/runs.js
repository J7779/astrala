// Runs page (#/runs): background runs that keep going when the tab closes, the approvals they wait for, batches and
// schedules. Routes: #/runs, #/runs/<run id>, #/runs/batch/<batch id>. The parts live in ./runs/.
// Simple mode is one page: what waits for an answer, what is running, what finished, and any schedules there are.
// Advanced mode has a tab for each, with every filter.
// `watch()` polls for finished runs and notifies (toast + browser notification when allowed); the page starts it on
// mount, the shell may start it at boot.

import { h, icon, S, api, on, put, loadCss, refreshModels, refreshAgents } from '../core.js';
import { toastError, tabs, emptyState, menu } from '../ui.js';
import { isAdvanced } from '../mode.js';
import { st, ACTIVE, pollSoon, repaint } from './runs/state.js';
import { filterBar, filtered, runsQuery, runRows } from './runs/list.js';
import { approvalCard } from './runs/inbox.js';
import { scheduleRow, editSchedule } from './runs/schedules.js';
import { newBatch, showBatch } from './runs/batches.js';
import { newRun } from './runs/form.js';
import { showRun, closeStream, pauseStream, resumeStream } from './runs/run.js';
import { watch } from './runs/notify.js';

export { watch };

const { els } = st;

export async function mount(el) {
  loadCss('/static/css/runs.css');
  els.head = h('header.page-head'); els.tabs = h('div'); els.body = h('div.runs-body');
  put(el, h('div.page-scroll', h('div.page-inner.runs', els.head, els.tabs, els.body)));
  st.refresh = refresh;
  drawHead();
  on('mode', () => { drawHead(); st.frame = ''; if (!st.visible) return; if (st.current) st.redraw?.(); else refresh(); });
  document.addEventListener('visibilitychange', () => {
    if (!st.visible) return;
    if (document.hidden) { clearTimeout(st.timer); pauseStream(); } else if (!st.current) refresh(); else { resumeStream(); st.resume?.(); }
  });
  if (!S.models.length) refreshModels().catch(() => {});
  if (!S.agents.length) refreshAgents().catch(() => {});
  watch();
}

export async function show(params = []) {
  leave();
  st.visible = true;
  if (params[0] === 'batch' && params[1]) return showBatch(params[1]);
  if (params[0]) return showRun(params[0]);
  st.current = null;
  await refresh();
}
export function hide() { st.visible = false; leave(); }
function leave() { closeStream(); clearTimeout(st.timer); st.resume = null; }

function drawHead() {
  const adv = isAdvanced();
  const ask = 'Notification' in window && Notification.permission === 'default';
  els.head.textContent = '';
  put(els.head, h('div.grow', h('h1.headline', 'Runs'),
    h('p.body-m.muted', adv ? 'Background runs keep going when you close the tab. Approvals they need wait here; schedules start runs on their own.'
      : 'Give a model a task that keeps going after you close this tab.')),
  h('div.row.gap8.wrap',
    ask ? h('button.btn.text', { onclick: async () => { try { await Notification.requestPermission(); } catch {} drawHead(); } }, 'Notify me') : null,
    adv ? [h('button.btn.tonal', { onclick: newBatch }, icon('playlist_add'), 'Batch'),
      h('button.btn.tonal', { onclick: () => editSchedule(null) }, icon('timer'), 'Schedule')] : null,
    h('button.btn.filled', { onclick: newRun }, icon('play_arrow'), 'New run'),
    adv ? null : h('button.icon-btn', { title: 'More options', 'aria-label': 'More options', 'aria-haspopup': 'menu', onclick: (e) => menu(e.currentTarget, [
      { label: 'New schedule', sub: 'Run a prompt every day, week or hour', icon: 'timer', run: () => editSchedule(null) },
      { label: 'New batch', sub: 'Run many prompts, one after another', icon: 'playlist_add', run: newBatch }], { alignRight: true, width: 300 }) }, icon('more_vert'))));
}

// ------------------------------------------------------------------ the list page
let seq = 0;
/** Fetch what the open layout shows and draw what changed; polls while something is running. */
async function refresh() {
  clearTimeout(st.timer);
  const mine = ++seq; const adv = isAdvanced(); const wants = (id) => !adv || st.tab === id;
  let failed = null;
  const get = (path) => api(path).catch((e) => { failed = e; return null; });
  const [inbox, runs, sched] = await Promise.all([get('/api/runs/inbox'), wants('runs') ? get('/api/runs?' + runsQuery()) : null, wants('schedules') ? get('/api/runs/schedules') : null]);
  if (mine !== seq || !st.visible || st.current) return;
  if (failed) toastError(failed);
  const approvals = inbox ? inbox.approvals : [];
  const frame = adv ? 'tab:' + st.tab : 'simple';
  if (st.frame !== frame) { st.frame = frame; els.body.textContent = ''; els.tabs.textContent = ''; els.tabBar = h('div'); els.parts = parts(adv); put(els.tabs, adv ? els.tabBar : null); put(els.body, els.parts.all); }
  if (adv) {
    repaint(els.tabBar, [st.tab, approvals.length], () => [tabs([{ id: 'runs', label: 'Runs', icon: 'task_alt' }, { id: 'inbox', label: 'Approvals', icon: 'shield', count: approvals.length || null },
      { id: 'schedules', label: 'Schedules', icon: 'timer' }], st.tab, (id) => { st.tab = id; refresh(); })]);
    drawAdvanced(approvals, runs, sched);
  } else drawSimple(approvals, runs, sched);
  if (runs && !failed && runs.runs.some((x) => ACTIVE.has(x.status))) pollSoon(refresh);
}

/** The boxes of a layout; each is redrawn on its own. */
function parts(adv) {
  const list = () => h('div.run-list', { role: 'list' });
  const section = (title) => { const box = list(); const el = h('section.run-section', { 'aria-label': title, hidden: true }, h('h2.title-s.muted', title), box); return { el, box }; };
  if (adv) {
    const one = st.tab === 'runs' ? list() : h('div.run-list'); const bar = st.tab === 'runs' ? filterBar() : null;
    return { bar, one, all: [bar, one] };
  }
  const p = { bar: filterBar(), waiting: section('Waiting for you'), running: section('Running now'), finished: section('Finished'), schedules: section('Schedules'), empty: h('div') };
  p.bar.hidden = true;
  return { ...p, all: [p.waiting.el, p.bar, p.running.el, p.finished.el, p.empty, p.schedules.el] };
}
const minute = () => Math.floor(Date.now() / 60000);   // rows say “3 min ago”
const cards = (items) => items.map((a) => approvalCard(a, refresh));

function drawAdvanced(approvals, runs, sched) {
  const { one, bar } = els.parts;
  if (st.tab === 'inbox') {
    repaint(one, approvals.map((a) => a.id), () => (approvals.length ? cards(approvals)
      : [emptyState('shield', 'Nothing to approve', 'When a background run wants to use a tool that needs your approval, it waits here.')]));
  } else if (st.tab === 'schedules') {
    if (sched) repaint(one, [sched.schedules, minute()], () => (sched.schedules.length ? sched.schedules.map(scheduleRow)
      : [emptyState('timer', 'No schedules', 'Run a saved prompt every few hours, daily, on weekdays or with a cron line.', h('button.btn.filled', { onclick: () => editSchedule(null) }, icon('add'), 'New schedule'))]));
  } else if (runs) {
    bar.update(runs.counts);
    repaint(one, [runs.runs, runs.total, S.agents.length, minute()], () => (runs.runs.length ? runRows(runs.runs, runs.total - runs.runs.length)
      : [emptyState('schedule', filtered() ? 'No runs match' : 'No runs yet', filtered() ? 'Try other words or filters.' : 'Start a run, a batch or a schedule. Runs keep going after you close this tab.')]));
  }
}

function drawSimple(approvals, runs, sched) {
  const p = els.parts;
  const fill = (part, data, nodes, some) => { part.el.hidden = !some; repaint(part.box, data, nodes); };
  fill(p.waiting, approvals.map((a) => a.id), () => cards(approvals), approvals.length);
  if (sched) fill(p.schedules, [sched.schedules, minute()], () => sched.schedules.map(scheduleRow), sched.schedules.length);
  if (!runs) return;
  const asked = new Set(approvals.map((a) => a.run_id));   // these have a card above
  const active = runs.runs.filter((x) => ACTIVE.has(x.status) && !asked.has(x.id));
  const ended = runs.runs.filter((x) => !ACTIVE.has(x.status));
  const more = runs.total - runs.runs.length;
  fill(p.running, [active, S.agents.length, minute()], () => runRows(active, 0), active.length);
  fill(p.finished, [ended, more, S.agents.length, minute()], () => runRows(ended, more), ended.length || more > 0);
  p.bar.update(runs.counts);
  if (filtered() || runs.total > 5) p.bar.hidden = false;
  const none = !runs.runs.length;
  repaint(p.empty, [none, filtered()], () => (none ? [emptyState('schedule', filtered() ? 'No runs match' : 'No runs yet', filtered() ? 'Try other words.' : 'Start one and close the tab if you like: the result waits here.')] : []));
}
