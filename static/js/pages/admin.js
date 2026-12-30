// Admin page (server mode, administrators only): accounts, invitations and the security self-check, one module per tab
// in ./admin/. Backend: /api/admin/users, /api/admin/invitations, /api/admin/security. Security warnings stay on top in
// both modes; Simple mode keeps an account's quotas in its menu unless one is set.

import { h, BOOT, put, loadCss, on } from '../core.js';
import { tabs, emptyState } from '../ui.js';
import { buildUsers, loadUsers, renderUsers } from './admin/users.js';
import { buildInvites, loadInvites } from './admin/invites.js';
import { loadSecurity, loadBanner } from './admin/security.js';

const isServer = () => !!(BOOT.config && BOOT.config.mode === 'server');
const isAdmin = () => !!(BOOT.me && BOOT.me.is_admin);
const els = {}; let tab = 'users';

export async function mount(root) {
  loadCss('/static/css/admin.css');
  if (!isServer()) {
    put(root, h('div.page-scroll', h('div.page-inner',
      h('header.page-head', h('div.grow', h('h1.headline', 'Admin'))),
      emptyState('shield', 'Accounts are a server-mode feature',
        'Astrala is running in local mode for a single person, so there are no accounts to manage. To run it for several people with sign-in, roles, invitations and quotas, see docs/DEPLOYMENT.md in the Astrala folder.'))));
    return;
  }
  if (!isAdmin()) {
    put(root, h('div.page-scroll', h('div.page-inner', emptyState('lock', 'Administrators only', 'Ask an administrator if you need access.'))));
    return;
  }
  els.tabs = tabs([{ id: 'users', label: 'Users', icon: 'badge' }, { id: 'invites', label: 'Invitations', icon: 'alternate_email' }, { id: 'security', label: 'Security', icon: 'lock' }], tab, (id) => { tab = id; draw(); });
  els.banner = h('section.admin-banner', { hidden: true, 'aria-label': 'Security warnings' });
  els.body = h('div.admin-body');
  put(root, h('div.page-scroll', h('div.page-inner.admin-page',
    h('header.page-head', h('div.grow', h('h1.headline', 'Admin'), h('p.body-m.muted', 'Accounts, roles, quotas and invitations for this server.'))),
    els.banner, els.tabs, els.body)));
  els.usersPane = buildUsers(); els.invitesPane = buildInvites();
  draw(false);
  on('mode', () => renderUsers());
}

export async function show() {
  if (!isServer() || !isAdmin()) return;
  loadBanner(els.banner, () => { tab = 'security'; els.tabs.set(tab); draw(); });
  if (tab === 'users') await loadUsers(); else if (tab === 'invites') await loadInvites(); else draw();
}

function draw(load = true) {
  els.body.textContent = '';
  if (tab === 'security') { loadSecurity(els.body); return; }
  put(els.body, tab === 'users' ? els.usersPane : els.invitesPane);
  if (!load) return;
  if (tab === 'users') loadUsers(); else loadInvites();
}
