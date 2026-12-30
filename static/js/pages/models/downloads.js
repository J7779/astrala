// Downloads: start one, follow them all, pause and resume. The list appears on the Models page and in the search window.

import { $, h, icon, put, S, api, bytes, duration } from '../../core.js';
import { toast, toastError, progress } from '../../ui.js';
import { M, refresh } from './state.js';

let timer = 0;
const isActive = (j) => j.status === 'downloading' || j.status === 'queued';
/** Whether files from this repo are on their way. */
export const downloading = (repo) => M.jobs.some((j) => j.repo === repo && isActive(j));
export const downloadingKind = (kind) => M.jobs.some((j) => j.kind === kind && isActive(j));

export async function pollJobs() {
  clearTimeout(timer);
  if (S.page !== 'models' && !$('.hub-window')) return;
  let r;
  try { r = await api('/api/hub/downloads'); } catch { timer = setTimeout(pollJobs, 3000); return; }
  const wasActive = M.jobs.some(isActive);
  const doneBefore = new Set(M.jobs.filter((j) => j.status === 'done').map((j) => j.id));
  M.jobs = r.downloads;
  renderDownloads();
  for (const j of M.jobs) if (j.status === 'done' && !doneBefore.has(j.id) && wasActive) { toast(`Downloaded ${j.repo}`); refresh(true); }
  timer = setTimeout(pollJobs, M.jobs.some(isActive) ? 500 : 4000);
}
export const stopJobs = () => clearTimeout(timer);

/** Start a download the person asked for: { repo, files? }. Returns the job, or null when it could not start. */
export async function startDownload(body) {
  try {
    const j = await api('/api/hub/download', 'POST', body);
    toast(`Downloading ${j.repo} (${bytes(j.total)})`);
    pollJobs();
    return j;
  } catch (e) { toastError(e); return null; }
}

function jobLine(j) {
  if (j.status === 'downloading') return `${bytes(j.done)} of ${bytes(j.total)} · ${bytes(j.speed)}/s${j.eta != null ? ` · ${duration(j.eta)} left` : ''}${j.files > 1 ? ` · file ${j.file_index + 1} of ${j.files}` : ''}`;
  if (j.status === 'done') return `Finished · ${bytes(j.total)}`;
  if (j.status === 'cancelled') return `Paused at ${bytes(j.done)} of ${bytes(j.total)}${j.resumable ? ' · can be resumed' : ''}`;
  return j.status === 'error' ? j.error : 'Waiting…';
}
function jobCard(j) {
  const frac = j.total ? j.done / j.total : null;
  const active = isActive(j);
  const act = (name, path, method) => ({ dataset: { act: `${name}:${j.id}` }, onclick: async () => { try { await api(path, method, method === 'POST' ? {} : undefined); } catch (e) { toastError(e); } pollJobs(); } });
  const dismiss = j.status === 'done' ? 'Dismiss' : 'Dismiss and discard the partial file';
  return h('div.card.outlined.job.' + j.status,
    h('div.row', icon(j.status === 'done' ? 'check_circle' : j.status === 'error' ? 'error' : j.status === 'cancelled' ? 'pause' : 'cloud_download', j.status === 'done' ? 'fill' : ''),
      h('div.grow', h('div.title-s.ellipsis', j.repo), h('div.body-s.muted.ellipsis', { title: j.current }, jobLine(j))),
      frac != null && active ? h('span.label-l.mono', `${Math.floor(frac * 100)}%`) : null,
      active ? h('button.btn.small.text', act('cancel', `/api/hub/downloads/${j.id}/cancel`, 'POST'), icon('pause'), 'Cancel') : null,
      j.status === 'cancelled' || j.status === 'error' ? h('button.btn.small.tonal', act('resume', `/api/hub/downloads/${j.id}/resume`, 'POST'), icon('play_arrow'), j.resumable && j.done ? 'Resume' : 'Retry') : null,
      !active ? h('button.icon-btn.small', { title: dismiss, 'aria-label': dismiss, ...act('dismiss', `/api/hub/downloads/${j.id}?discard=${j.status === 'done' ? 0 : 1}`, 'DELETE') }, icon('close')) : null),
    j.status !== 'done' ? progress(active && !j.total ? null : frac || 0, 'thick' + (j.status === 'error' ? '.err' : j.status === 'cancelled' ? '.warn' : '')) : null);
}
export function renderDownloads() {
  for (const box of [M.els.downloads, $('.hub-window .hub-jobs')]) {
    if (!box) continue;
    const focused = box.contains(document.activeElement) ? document.activeElement.dataset.act : null;   // redrawn twice a second
    box.textContent = '';
    if (!M.jobs.length) continue;
    put(box, h('div.section-title', icon('cloud_download', 's16'), 'Downloads'), h('div.col.gap8', M.jobs.map(jobCard)));
    if (focused) [...box.querySelectorAll('[data-act]')].find((b) => b.dataset.act === focused)?.focus();
  }
}
