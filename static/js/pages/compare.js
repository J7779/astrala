// Compare and council: one prompt, 2–4 chat models run one after another (only one large model fits in memory)
// through the streaming /v1/chat/completions endpoint, answers side by side with their speed. Council mode then
// gives the anonymised answers to a chair model for a synthesis and a verdict per answer. Runs are saved per user.
// Simple mode is: pick models, ask, compare. Its "More" menu has the rest: council, system prompt, prompts, saved runs
// and the blind arena. A council that is on, a system prompt or a vote that is set always shows.

import { h, icon, put, on, S, api, refreshModels, shortModel, providerOf, copyText, dateTime, num, loadCss } from '../core.js';
import { toast, toastError, dialog, confirmDialog, switchEl, menu, select, emptyState } from '../ui.js';
import { isAdvanced } from '../mode.js';
import { md } from '../md.js';
import { openPromptLibrary } from '../prompts.js';

const MAX = 4;
const LABELS = ['A', 'B', 'C', 'D'];
let root; const els = {};
const st = { more: false, picked: [], council: false, chair: '', running: false, ctrl: null, run: null };

const chatModels = () => S.models.filter((m) => !m.embedding && !m.missing);

export async function mount(el) {
  root = el;
  loadCss('/static/css/chatx.css');
  els.system = h('textarea.input.cx-system', { rows: 2, placeholder: 'Optional system prompt for every model', 'aria-label': 'System prompt' });
  els.prompt = h('textarea.input.cx-prompt-box', { rows: 4, placeholder: 'Ask something to compare the models on…', 'aria-label': 'Prompt',
    onkeydown: (e) => { if (e.key === 'Enter' && (e.metaKey || e.ctrlKey)) { e.preventDefault(); start(); } } });
  els.models = h('div.cx-models', { role: 'group', 'aria-label': 'Models to compare' });
  els.chair = h('span.cx-chair');
  els.councilSw = switchEl(false, (v) => { st.council = v; renderChair(); }, { label: 'Council mode' });
  els.run = h('button.btn.filled', { type: 'button', onclick: () => start() }, icon('play_arrow'), 'Run');
  els.stop = h('button.btn.tonal', { type: 'button', hidden: true, onclick: () => stop() }, icon('stop'), 'Stop');
  els.hint = h('span.body-s.muted');
  els.results = h('div.cx-results');
  els.sys = h('details.cx-sys', h('summary', 'System prompt'), els.system);
  els.councilRow = h('div.cx-row', h('label.cx-council', els.councilSw, h('span', 'Council')), els.chair);
  const prompts = () => openPromptLibrary({ onInsert: (t) => { els.prompt.value = t; els.prompt.focus(); } });
  const arena = () => import('../settings/modelsx.js').then((m) => m.openArena());
  const more = (e) => menu(e.currentTarget, [
    { label: 'Council and system prompt', icon: 'forum', on: st.more, run: () => { st.more = !st.more; syncMode(); } },
    { label: 'Prompts', icon: 'library_books', run: prompts }, { label: 'Saved runs', icon: 'history', run: history }, { label: 'Blind arena', icon: 'swap_horiz', run: arena },
  ], { alignRight: true });
  put(root, h('div.page-scroll', h('div.page-inner.wide',
    h('header.page-head', h('div.grow', h('div.row', h('h1.headline.grow', 'Compare'),
      h('button.icon-btn.simple-only', { type: 'button', title: 'More', 'aria-label': 'More', 'aria-haspopup': 'menu', onclick: more }, icon('more_vert'))),
      h('p.body-m.muted', 'Run one prompt on several models, one after another, and compare the answers. ', h('span.adv-only', 'Council mode lets a chair model weigh them.'))),
    h('button.btn.tonal.adv-only', { type: 'button', onclick: prompts }, icon('library_books'), 'Prompts'),
    h('button.btn.tonal.adv-only', { type: 'button', onclick: () => history() }, icon('history'), 'Saved runs'),
    h('button.btn.tonal.adv-only', { type: 'button', onclick: arena }, icon('swap_horiz'), 'Blind arena')),
    h('section.card.outlined.cx-form-card',
      els.sys,
      els.prompt,
      h('div.cx-row', h('span.cx-lab', 'Models'), els.models),
      els.councilRow,
      h('div.cx-row.cx-actions', els.run, els.stop, els.hint)),
    els.results)));
  syncMode();
  on('mode', syncMode);
  if (!S.models.length) { try { await refreshModels(); } catch (e) { toastError(e); } }
  renderModels();
}

const full = () => isAdvanced() || st.more;
/** Show the controls of the mode, and in Simple mode also those that are in use. */
function syncMode() {
  els.sys.hidden = !full() && !els.system.value.trim();
  els.councilRow.hidden = !full() && !st.council;
  if (st.run && els.cards) st.run.answers.forEach((_, i) => updateCard(i));
}

export async function show() { if (!st.running) renderModels(); }

function renderModels() {
  const ms = chatModels();
  st.picked = st.picked.filter((id) => ms.some((m) => m.id === id));
  els.models.textContent = '';
  if (!ms.length) { put(els.models, h('span.body-s.muted', 'No chat models are available.')); return; }
  for (const m of ms) {
    const on = st.picked.includes(m.id);
    put(els.models, h('button.chip.cx-model' + (on ? '.on' : ''), { type: 'button', 'aria-pressed': String(on), title: m.id, 'data-model': m.id,
      disabled: st.running,
      onclick: () => {
        if (on) st.picked = st.picked.filter((x) => x !== m.id);
        else if (st.picked.length >= MAX) { toast(`Pick at most ${MAX} models.`); return; } else st.picked.push(m.id);
        renderModels();
      } }, on ? icon('check') : null, m.name || shortModel(m.id), providerOf(m.id) ? h('span.cx-prov', providerOf(m.id)) : null));
  }
  els.hint.textContent = st.picked.length < 2 ? 'Pick 2 to 4 models.' : `${st.picked.length} models, one after another.`;
  renderChair();
}

function renderChair() {
  els.chair.textContent = '';
  if (!st.council) return;
  const ms = chatModels();
  if (!st.chair || !ms.some((m) => m.id === st.chair)) st.chair = st.picked[0] || (ms[0] || {}).id || '';
  put(els.chair, h('span.body-s.muted', 'Chair'), select(ms.map((m) => ({ value: m.id, label: `${m.name || shortModel(m.id)}${providerOf(m.id) ? ` (${providerOf(m.id)})` : ''}` })), st.chair, (v) => { st.chair = v; }, 'input.dense'));
}

// ------------------------------------------------------------------ running
async function complete(model, messages, onUpdate, signal) {
  const res = { model, text: '', reasoning: '', error: null, stopped: false, stats: {} };
  const t0 = performance.now(); let first = null; let usage = null;
  try {
    const r = await fetch('/v1/chat/completions', { method: 'POST', headers: { 'Content-Type': 'application/json' }, signal,
      body: JSON.stringify({ model, messages, stream: true }) });
    if (!r.ok) {
      let msg = `Server returned ${r.status}`;
      try { const j = await r.json(); msg = (j.error && (j.error.message || j.error)) || j.detail || msg; } catch {}
      throw new Error(typeof msg === 'string' ? msg : JSON.stringify(msg));
    }
    const reader = r.body.getReader(); const dec = new TextDecoder(); let buf = '';
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      buf += dec.decode(value, { stream: true });
      let i;
      while ((i = buf.indexOf('\n\n')) >= 0) {
        const line = buf.slice(0, i).trim(); buf = buf.slice(i + 2);
        if (!line.startsWith('data: ') || line === 'data: [DONE]') continue;
        let j; try { j = JSON.parse(line.slice(6)); } catch { continue; }
        if (j.error) throw new Error(j.error.message || 'The model failed.');
        const delta = (j.choices && j.choices[0] && j.choices[0].delta) || {};
        if (delta.content || delta.reasoning_content) {
          if (first === null) first = performance.now();
          if (delta.content) res.text += delta.content;
          if (delta.reasoning_content) res.reasoning += delta.reasoning_content;
          onUpdate(res);
        }
        if (j.usage) usage = j.usage;
      }
    }
  } catch (e) {
    if (e.name === 'AbortError') res.stopped = true; else res.error = e.message || String(e);
  }
  const t1 = performance.now();
  const tokens = usage ? usage.completion_tokens : null;
  const gen = first !== null ? (t1 - first) / 1000 : 0;
  res.stats = { time: +((t1 - t0) / 1000).toFixed(2) };
  if (first !== null) res.stats.ttft = +((first - t0) / 1000).toFixed(2);
  if (tokens != null) { res.stats.tokens = tokens; if (gen > 0.05) res.stats.tps = +(tokens / gen).toFixed(1); }
  if (usage && usage.prompt_tokens != null) res.stats.prompt_tokens = usage.prompt_tokens;
  onUpdate(res);
  return res;
}

function messagesFor(prompt, system) {
  return [...(system.trim() ? [{ role: 'system', content: system }] : []), { role: 'user', content: prompt }];
}

function councilMessages(run) {
  const ok = run.answers.map((a, i) => ({ a, label: LABELS[i] })).filter(({ a }) => !a.error && a.text.trim());
  const body = ok.map(({ a, label }) => `### Answer ${label}\n\n${a.text.trim()}`).join('\n\n');
  return { labels: ok.map((x) => x.label), messages: [
    { role: 'system', content: 'You chair a council that reviews anonymous answers from different AI assistants to the same question. Judge correctness, completeness and clarity. Do not guess who wrote which answer.' },
    { role: 'user', content: `Question:\n\n${run.prompt}\n\n${body}\n\nWrite:\n1. **Synthesis**: the best possible answer to the question, combining what the answers got right and fixing what they got wrong.\n2. **Verdicts**: one short line per answer, as "Answer A: …".` }] };
}

async function start() {
  if (st.running) return;
  const prompt = els.prompt.value;
  if (!prompt.trim()) { toast('Write a prompt first.'); els.prompt.focus(); return; }
  if (st.picked.length < 2) { toast('Pick at least 2 models.'); return; }
  const system = els.system.value;
  st.run = { id: null, prompt, system, answers: st.picked.map((m) => ({ model: m, text: '', reasoning: '', error: null, stopped: false, stats: {}, pending: true })), council: null, votes: {} };
  st.running = true; st.ctrl = new AbortController();
  els.run.hidden = true; els.stop.hidden = false; renderModels();
  renderRun();
  const msgs = messagesFor(prompt, system);
  for (let i = 0; i < st.run.answers.length; i++) {
    if (st.ctrl.signal.aborted) { st.run.answers[i] = { ...st.run.answers[i], pending: false, stopped: true }; updateCard(i); continue; }
    st.run.answers[i].running = true; updateCard(i);
    const r = await complete(st.run.answers[i].model, msgs, (x) => { Object.assign(st.run.answers[i], x); scheduleCard(i); }, st.ctrl.signal);
    Object.assign(st.run.answers[i], r, { pending: false, running: false }); updateCard(i);
  }
  try {
    const saved = await api('/api/compare/runs', 'POST', { prompt, system, answers: st.run.answers.map(clean) });
    st.run.id = saved.id;
  } catch (e) { toastError(e); }
  if (st.council && !st.ctrl.signal.aborted && st.chair) {
    const { labels, messages } = councilMessages(st.run);
    if (labels.length >= 2) {
      st.run.council = { chair: st.chair, labels, text: '', error: null, stats: {}, running: true };
      renderCouncil();
      const r = await complete(st.chair, messages, (x) => { Object.assign(st.run.council, { text: x.text, error: x.error }); scheduleCouncil(); }, st.ctrl.signal);
      Object.assign(st.run.council, { text: r.text, error: r.stopped ? 'Stopped.' : r.error, stats: r.stats, running: false });
      renderCouncil();
      if (st.run.id) api(`/api/compare/runs/${st.run.id}`, 'PUT', { council: st.run.council }).catch(toastError);
    } else toast('The council needs at least two answers.');
  }
  st.running = false; st.ctrl = null;
  els.run.hidden = false; els.stop.hidden = true; renderModels();
  renderRun();
}

function stop() { if (st.ctrl) st.ctrl.abort(); }
const clean = (a) => ({ model: a.model, text: a.text, reasoning: a.reasoning, error: a.error, stopped: a.stopped, stats: a.stats });

// ------------------------------------------------------------------ results
const pending = new Set(); let raf = 0;
function scheduleCard(i) { pending.add(i); if (!raf) raf = requestAnimationFrame(() => { raf = 0; for (const j of pending) updateCard(j); pending.clear(); }); }
let rafC = 0;
function scheduleCouncil() { if (!rafC) rafC = requestAnimationFrame(() => { rafC = 0; renderCouncil(); }); }

function statsLine(s) {
  if (!full()) return s.time != null ? `${s.time} s` : '';
  const bits = [];
  if (s.tokens != null) bits.push(`${num(s.tokens)} tokens`);
  if (s.tps != null) bits.push(`${s.tps} tok/s`);
  if (s.time != null) bits.push(`${s.time} s`);
  if (s.ttft != null) bits.push(`first token ${s.ttft} s`);
  return bits.join(' · ');
}

function renderRun() {
  els.results.textContent = '';
  if (!st.run) return;
  els.grid = h('div.cx-grid', { 'data-count': String(st.run.answers.length) });
  els.cards = st.run.answers.map((_, i) => h('article.card.outlined.cx-answer', { 'data-index': String(i) }));
  put(els.grid, els.cards);
  els.councilBox = h('div.cx-council-box');
  put(els.results, els.grid, els.councilBox);
  st.run.answers.forEach((_, i) => updateCard(i));
  renderCouncil();
}

function updateCard(i) {
  const a = st.run.answers[i]; const card = els.cards && els.cards[i];
  if (!card) return;
  const voted = !!st.run.votes && st.run.votes.best != null;
  const best = voted && st.run.votes.best === i;
  card.classList.toggle('best', best);
  card.textContent = '';
  const status = a.running ? h('span.cx-status.live', icon('pending'), 'Answering…') : a.pending ? h('span.cx-status', 'Waiting') :
    a.error ? h('span.cx-status.err', icon('error'), 'Failed') : a.stopped ? h('span.cx-status', icon('stop_circle'), 'Stopped') : null;
  const body = h('div.cx-answer-body.md');
  if (a.error) put(body, h('p.cx-error', a.error)); else body.innerHTML = md(a.text || '', { streaming: !!a.running });
  put(card,
    h('header.cx-answer-head', h('span.cx-label', LABELS[i]), h('span.cx-model', { title: a.model }, shortModel(a.model)), status),
    a.reasoning ? h('details.cx-reasoning', h('summary', 'Reasoning'), h('div.cx-reasoning-text', a.reasoning)) : null,
    body,
    h('footer.cx-answer-foot', h('span.cx-stats', statsLine(a.stats || {})), h('span.grow'),
      h('button.icon-btn', { type: 'button', title: 'Copy answer', 'aria-label': `Copy answer ${LABELS[i]}`, disabled: !a.text, onclick: async () => toast((await copyText(a.text)) ? 'Copied' : 'Could not copy') }, icon('content_copy')),
      !full() && !voted ? null : h('button.btn.small' + (best ? '.filled' : '.text'), { type: 'button', 'aria-pressed': String(best), disabled: st.running || !st.run.id || !a.text, title: 'Mark as the best answer', onclick: () => vote(i) }, icon('star'), best ? 'Best' : 'Best?')));
}

function renderCouncil() {
  if (!els.councilBox) return;
  els.councilBox.textContent = '';
  const c = st.run && st.run.council;
  if (!c) return;
  const body = h('div.cx-answer-body.md');
  if (c.error) put(body, h('p.cx-error', c.error));
  if (c.text) body.insertAdjacentHTML('beforeend', md(c.text, { streaming: !!c.running }));
  put(els.councilBox, h('article.card.filled.cx-council-card',
    h('header.cx-answer-head', icon('forum'), h('span.cx-model', 'Council synthesis'), h('span.body-s.muted', `chair: ${shortModel(c.chair)}`),
      c.running ? h('span.cx-status.live', icon('pending'), 'Weighing…') : null),
    body, h('footer.cx-answer-foot', h('span.cx-stats', statsLine(c.stats || {})))));
}

async function vote(i) {
  if (!st.run || !st.run.id) return;
  const best = st.run.votes && st.run.votes.best === i ? null : i;
  try {
    const r = await api(`/api/compare/runs/${st.run.id}`, 'PUT', { votes: { best } });
    st.run.votes = r.votes;
    st.run.answers.forEach((_, j) => updateCard(j));
  } catch (e) { toastError(e); }
}

// ------------------------------------------------------------------ saved runs
async function history() {
  let runs = [];
  const list = h('div.cx-run-list', { role: 'list' });
  const d = dialog({ title: 'Saved runs', iconName: 'history', size: 'wide', body: h('div', h('p.body-s.muted', 'Runs are kept for 28 days.'), list), actions: ['spacer', { label: 'Close' }] });
  async function load() {
    try { runs = (await api('/api/compare/runs')).runs; } catch (e) { toastError(e); return; }
    list.textContent = '';
    if (!runs.length) { put(list, emptyState('history', 'No saved runs', 'Runs appear here after they finish.')); return; }
    for (const r of runs) {
      put(list, h('div.cx-run', { role: 'listitem' },
        h('button.cx-run-main', { type: 'button', onclick: () => { d.close(); reopen(r.id); } },
          h('div.cx-run-prompt', r.prompt.slice(0, 160)),
          h('div.body-s.muted', `${dateTime(r.created)} · ${r.models.map(shortModel).join(', ')}${r.council ? ' · council' : ''}${r.votes && r.votes.best != null ? ` · best: ${LABELS[r.votes.best]}` : ''}`)),
        h('button.icon-btn', { type: 'button', title: 'Delete run', 'aria-label': 'Delete run', onclick: async () => {
          if (!(await confirmDialog({ title: 'Delete this run?', message: 'The saved answers are removed.', confirm: 'Delete', danger: true }))) return;
          try { await api(`/api/compare/runs/${r.id}`, 'DELETE'); if (st.run && st.run.id === r.id) { st.run = null; renderRun(); } load(); } catch (e) { toastError(e); }
        } }, icon('delete'))));
    }
  }
  load();
}

async function reopen(id) {
  if (st.running) { toast('Wait for the current run to finish.'); return; }
  try {
    const r = await api(`/api/compare/runs/${id}`);
    st.run = { id: r.id, prompt: r.prompt, system: r.system, answers: r.answers, council: r.council, votes: r.votes || {} };
    els.prompt.value = r.prompt; els.system.value = r.system || '';
    st.picked = r.models.filter((m) => chatModels().some((x) => x.id === m));
    renderModels(); renderRun(); syncMode();
  } catch (e) { toastError(e); }
}
