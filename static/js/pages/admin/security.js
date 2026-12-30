// Admin → Security: the server's self-check, and the warning banner shown above every tab while something needs doing.

import { h, icon, api, put } from '../../core.js';
import { toastError } from '../../ui.js';

const LEVEL_LABEL = { critical: 'Critical', warning: 'Warning', info: 'Note', ok: 'OK' };
const URGENT = ['critical', 'warning'];

/** Fill `box` with what needs attention. A check that could not run is said so: silence would look like "all fine". */
export async function loadBanner(box, openDetails) {
  let text; let level = 'warning';
  try {
    const found = (await api('/api/admin/security')).checks.filter((c) => URGENT.includes(c.level));
    if (found.some((c) => c.level === 'critical')) level = 'critical';
    text = found.length ? found.map((c) => h('li', h('strong', `${LEVEL_LABEL[c.level]}: `), c.title)) : null;
  } catch (e) { text = [h('li', `The security check could not run: ${e.message}`)]; }
  box.textContent = '';
  box.hidden = !text;
  if (!text) return;
  box.dataset.level = level;
  put(box, icon('gpp_maybe'), h('div.grow', h('div.title-s', 'Security needs attention'), h('ul.body-m', text)),
    h('button.btn.text', { onclick: openDetails }, 'What to do'));
}

export async function loadSecurity(body) {
  const pane = h('div.col.gap12.admin-security');
  put(body, pane);
  let r;
  try { r = await api('/api/admin/security'); } catch (e) { toastError(e); return; }
  pane.append(h('p.body-m.muted', 'Checked now against the configuration and the data folder. Critical items stop the server from starting.'));
  for (const c of r.checks) {
    const card = h('div.card.outlined.col.gap4');
    card.dataset.level = c.level;
    card.append(h('div.row.gap8', h('span.label-m', LEVEL_LABEL[c.level] || c.level), h('strong.body-m', c.title)));
    if (c.detail) card.append(h('p.body-s.muted', c.detail));
    if (c.fix) card.append(h('p.body-s', 'What to do: ' + c.fix));
    pane.append(card);
  }
}
