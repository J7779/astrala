// Telling the user that a background run finished, wherever they are in the app.

import { api } from '../../core.js';
import { toast } from '../../ui.js';
import { go } from '../../app.js';
import { st, STATUS } from './state.js';

let watching = false; let since = 0; let before = '';
/** Poll for runs that finished and tell the user (toast, and a system notification when the tab is hidden). One poll for
 *  the whole app, and slower while the tab is hidden; an open list is refreshed when runs start, wait or finish. */
export function watch() {
  if (watching) return;
  watching = true;
  since = Date.now() / 1000;
  const tick = async () => {
    try {
      const r = await api(`/api/runs/updates?since=${since}`);
      since = r.now - 1;
      for (const x of r.finished) notify(x);
      const now = `${r.active}:${r.pending}`;
      if ((r.finished.length || now !== before) && st.visible && !st.current && !document.hidden) st.refresh();
      before = now;
    } catch {}
    setTimeout(tick, document.hidden ? 20000 : 6000);
  };
  setTimeout(tick, 4000);
}
const told = new Set();
function notify(x) {
  if (told.has(x.id)) return;
  told.add(x.id);
  const label = `${x.title || 'Run'}: ${(STATUS[x.status] || {}).label || x.status}`;
  if (!(st.visible && st.current === x.id)) toast(label, { error: x.status === 'failed', action: { label: 'Open', run: () => go(`/runs/${x.id}`) } });
  if ('Notification' in window && Notification.permission === 'granted' && document.hidden) {
    try { const n = new Notification('Astrala run finished', { body: label, tag: x.id, icon: '/static/brand/icon.svg' }); n.onclick = () => { window.focus(); go(`/runs/${x.id}`); }; } catch {}
  }
}
