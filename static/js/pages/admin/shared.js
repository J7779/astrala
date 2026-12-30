// Shared by the Admin page modules: roles, and the dialog that shows a one-time link.

import { h, icon, dateTime, copyText } from '../../core.js';
import { toast, dialog } from '../../ui.js';

export const ROLES = [{ value: 'user', label: 'User' }, { value: 'builder', label: 'Builder' }, { value: 'admin', label: 'Admin' }];
const fullUrl = (u) => (u && u.startsWith('/') ? location.origin + u : u);

export function linkBox(title, info, text) {
  const url = fullUrl(info.url);
  const inp = h('input.input.mono', { type: 'text', readonly: true, value: url, 'aria-label': 'One-time link', onfocus: (e) => e.target.select() });
  dialog({
    title, iconName: 'link',
    body: h('div.col.gap16', h('p.body-m', text),
      h('div.admin-copy', inp, h('button.btn.tonal', { onclick: async () => toast((await copyText(url)) ? 'Link copied' : 'Could not copy; select the link and copy it') }, icon('content_copy'), 'Copy')),
      h('p.body-s.muted', `This link is shown only now. It works once and expires ${dateTime(info.expires)}.`)),
    actions: [{ label: 'Done', kind: 'filled' }],
  });
}
