// Admin → Invitations: create a one-time link, see the open ones and revoke them.

import { h, icon, api, BOOT, put, ago, dateTime } from '../../core.js';
import { toast, toastError, confirmDialog, select, switchEl, field, emptyState } from '../../ui.js';
import { ROLES, linkBox } from './shared.js';

const TTLS = [{ value: '24', label: '1 day' }, { value: '72', label: '3 days' }, { value: '168', label: '7 days' }, { value: '720', label: '30 days' }];
const els = {};
let invites = []; let showUsed = false;

export function buildInvites() {
  els.invList = h('div.admin-list', { 'aria-live': 'polite' });
  const used = switchEl(showUsed, (v) => { showUsed = v; loadInvites(); }, { label: 'Show used and expired', small: true });
  const open = BOOT.config.registration !== 'closed';
  return h('div.col.gap16',
    open ? inviteForm() : h('div.card.outlined.body-m', 'Invitations are turned off on this server (auth.registration = "closed" in astrala.toml).'),
    h('div.row.gap8.wrap', h('h2.title-m.grow', 'Invitations'), h('label.row.gap8', h('span.body-s.muted', 'Show used and expired'), used)),
    els.invList);
}

function inviteForm() {
  const email = h('input.input', { type: 'email', autocomplete: 'off', placeholder: 'Anyone with the link', 'aria-label': 'Invitation email' });
  let role = 'user'; let ttl = '72';
  const roleSel = select(ROLES, role, (v) => { role = v; }); roleSel.setAttribute('aria-label', 'Invitation role');
  const ttlSel = select(TTLS, ttl, (v) => { ttl = v; }); ttlSel.setAttribute('aria-label', 'Invitation expires after');
  const go = async (btn) => {
    btn.disabled = true;
    try {
      const r = await api('/api/admin/invitations', 'POST', { email: email.value.trim() || null, role, ttl_hours: Number(ttl) });
      email.value = '';
      linkBox('Invitation link', r, r.invitation.email ? `Send this link to ${r.invitation.email}. It creates a ${r.invitation.role} account for that address.` : `Anyone who opens this link can create a ${r.invitation.role} account.`);
      loadInvites();
    } catch (e) { toastError(e); }
    btn.disabled = false;
  };
  const btn = h('button.btn.filled', { onclick: () => go(btn) }, icon('link'), 'Create invitation');
  return h('div.card.outlined.col.gap16.admin-invite-form',
    h('div.title-s', 'New invitation'),
    h('div.admin-invite-fields', field('Email (optional)', email, 'Pins the invitation to this address.'), field('Role', roleSel), field('Expires after', ttlSel)),
    h('div.row', btn));
}

export async function loadInvites() {
  try { invites = (await api('/api/admin/invitations' + (showUsed ? '?all=1' : ''))).invitations; } catch (e) { toastError(e); return; }
  const box = els.invList; box.textContent = '';
  if (!invites.length) { put(box, emptyState('alternate_email', 'No open invitations', 'Create one above; the link is shown once.')); return; }
  const now = Date.now() / 1000;
  for (const inv of invites) {
    const state = inv.used_at ? h('span.chip.small.static.ok', `Used ${ago(inv.used_at)}`)
      : inv.expires < now ? h('span.chip.small.static.err', 'Expired') : h('span.chip.small.static', `Expires ${dateTime(inv.expires)}`);
    put(box, h('div.card.outlined.admin-invite', { dataset: { invitationId: inv.id } },
      icon(inv.kind === 'reset' ? 'key' : 'alternate_email'),
      h('div.grow', h('div.title-s.ellipsis', inv.kind === 'reset' ? `Password reset${inv.email ? ` · ${inv.email}` : ''}` : (inv.email || 'Anyone with the link')),
        h('div.row.gap8.wrap.admin-chips', inv.kind === 'invite' ? h('span.chip.small.static', inv.role) : null, state, h('span.body-s.muted', `created ${ago(inv.created)}`))),
      inv.used_at ? null : h('button.btn.text.danger', { 'aria-label': 'Revoke invitation', onclick: () => revoke(inv) }, icon('block'), 'Revoke')));
  }
}

async function revoke(inv) {
  if (!(await confirmDialog({ title: 'Revoke this invitation?', danger: true, confirm: 'Revoke', message: 'The link stops working immediately.' }))) return;
  try { await api(`/api/admin/invitations/${encodeURIComponent(inv.id)}`, 'DELETE'); toast('Invitation revoked'); } catch (e) { toastError(e); }
  loadInvites();
}
