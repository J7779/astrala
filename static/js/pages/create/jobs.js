// Create page: one generation job at a time per tab. Shared by image, video and music: starting, polling, cancelling,
// and the progress card. Polling runs only while the tab is on screen; the server runs one heavy generation at a time.

import { h, icon, api, put } from '../../core.js';
import { toast, toastError, progress } from '../../ui.js';

export const isActive = (job) => !!job && (job.status === 'queued' || job.status === 'running');
const isOver = (job) => ['done', 'error', 'cancelled'].includes(job.status);
/** True while a job that ended well (or was cancelled) should still show its last line. */
export const isFresh = (job) => Date.now() / 1000 - (job.finished || 0) <= 4;

const PHASES = { queued: 'Waiting', waiting: 'Waiting for another generation to finish', loading: 'Loading the model', encoding: 'Reading the prompt',
  sampling: 'Generating', decoding: 'Finishing', saving: 'Saving' };
export const phaseLabel = (phase, own = {}) => own[phase] || PHASES[phase] || phase;

/**
 * base: '/api/imagegen' (jobs live at base/jobs); every: poll interval in ms; draw(job): show it; onDone(job): reload
 * the gallery; failText: the message when the server gives none; forget: drop the job as soon as it ends.
 */
export function jobRunner({ base, every, draw, onDone, failText, forget = false }) {
  let job = null; let timer = 0; let turn = 0; let hidden = true;
  const stop = () => { clearInterval(timer); timer = 0; turn += 1; };

  async function settle() {
    stop();
    const ended = job;
    if (ended.status === 'error') toast(ended.error || failText, { error: true });
    if (ended.status === 'done') await onDone(ended);
    if (job !== ended) return;                       // another one was started meanwhile
    if (forget) { job = null; draw(job); } else setTimeout(() => { if (job === ended) draw(job); }, 4500);
  }
  function start() {
    stop();
    if (hidden) return;
    const mine = turn;
    timer = setInterval(async () => {
      let next;
      try { next = await api(`${base}/jobs/${job.id}`); } catch {
        if (mine !== turn) return;
        stop();
        if (forget) { job = null; draw(job); }
        return;
      }
      if (mine !== turn) return;                     // hidden, cancelled or replaced while the answer was on its way
      job = next;
      draw(job);
      if (isOver(job)) await settle();
    }, every);
  }
  return {
    get job() { return job; },
    draw: () => draw(job),
    async submit(body) { job = await api(`${base}/jobs`, 'POST', body); start(); draw(job); },
    async cancel() { if (job) try { await api(`${base}/jobs/${job.id}/cancel`, 'POST', {}); } catch (e) { toastError(e); } },
    /** The tab is on screen: find a job that is still going, or report how the last one ended while it was hidden. */
    async show() {
      hidden = false; stop();
      const mine = turn;
      const all = (await api(`${base}/jobs`).catch(() => ({}))).jobs || [];
      if (mine !== turn) return;
      const live = all.find(isActive);
      if (live) { job = live; start(); } else if (isActive(job)) {
        job = all.find((j) => j.id === job.id) || null;
        if (job?.status === 'error') toast(job.error || failText, { error: true });
        if (forget) job = null;
      }
    },
    hide() { hidden = true; stop(); },
  };
}

/**
 * The progress card. It is built once and updated in place, so the Cancel button keeps the keyboard focus between
 * polls, and only a new phase (not every step) is read out by a screen reader.
 * update(null) hides it; update({ label, phase, prompt, meta, note, fraction, preview, active }) shows it.
 */
export function jobCard(onCancel) {
  const label = h('div.title-s.create-job-label'); const prompt = h('div.body-s.muted.ellipsis');
  const meta = h('div.body-s.muted'); const note = h('p.body-s.muted.create-job-note');
  const bar = progress(null); const said = h('span.create-sr', { role: 'status', 'aria-live': 'polite' });
  const img = h('img.create-preview', { alt: 'Preview', hidden: true, onerror: () => { img.hidden = true; }, onload: () => { img.hidden = false; } });
  const cancel = h('button.btn.text', { onclick: onCancel }, icon('stop'), 'Cancel');
  const card = h('div.card.filled.create-job', img, h('div.grow', label, prompt, meta, bar, note), cancel);
  const el = h('div.create-progress', said);
  const text = (node, value) => { node.textContent = value || ''; node.hidden = !value; };
  return {
    el,
    update(v) {
      if (!v) { card.remove(); said.textContent = ''; return; }
      text(label, v.label); text(prompt, v.prompt); text(meta, v.meta); text(note, v.note);
      if (said.textContent !== v.phase) said.textContent = v.phase;
      bar.set(v.fraction);
      if (v.preview) img.src = v.preview; else { img.hidden = true; img.removeAttribute('src'); }
      cancel.hidden = !v.active;
      if (!card.isConnected) put(el, card);
    },
  };
}
