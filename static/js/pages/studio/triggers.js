// Agent Studio → Actions → triggers: run the agent on a schedule, when a webhook is called or when files change.
// `st` is the tab's state in actions.js: { A, ctx, el, d, redraw() }.

import { h, icon, api, put, ago, dateTime, BOOT } from '../../core.js';
import { toast, toastError, field, dialog, confirmDialog, switchRow, switchEl, segmented } from '../../ui.js';

const KIND_ICON = { schedule: 'schedule', webhook: 'hub', folder: 'folder' };

export function triggersCard(st) {
  const { d } = st;
  const rows = d.triggers.map((t) => h('div.list-item.static.act-row',
    h('span.lead', icon(KIND_ICON[t.kind] || 'bolt')),
    h('span.tx', h('div.h', t.name),
      h('div.s.ellipsis', t.kind === 'schedule' ? `${t.schedule}${t.next_run && t.enabled ? ' · next ' + dateTime(t.next_run) : ''}`
        : t.kind === 'folder' ? t.folder : `Webhook${t.hmac ? ' · signed' : ''}`, t.last_run ? ` · last run ${ago(t.last_run)}` : ''),
      (t.tools || []).length ? h('div.s', icon('verified_user'), ` Pre-approved tools: ${t.tools.join(', ')}`) : null,
      t.paused ? h('div.s.act-paused', { role: 'status' }, icon('pause'), ` Paused: ${t.paused}`) : null),
    switchEl(t.enabled, async (on) => { try { await api(`/api/actions/triggers/${t.id}`, 'PUT', { enabled: on }); } catch (e) { toastError(e); } st.redraw(); }, { small: true, label: `Enable ${t.name}` }),
    h('button.icon-btn.small', { title: 'Run now', 'aria-label': `Run ${t.name} now`, onclick: async () => {
      try { await api(`/api/actions/triggers/${t.id}/run`, 'POST'); toast('Started'); } catch (e) { toastError(e); }
    } }, icon('play_arrow')),
    h('button.icon-btn.small', { title: 'History', 'aria-label': `History of ${t.name}`, onclick: () => runsDialog(t) }, icon('history')),
    t.kind === 'webhook' ? h('button.icon-btn.small', { title: 'New URL', 'aria-label': `New URL for ${t.name}`, onclick: async () => {
      if (!(await confirmDialog({ title: 'Make a new webhook URL?', message: 'The current URL stops working.', confirm: 'New URL' }))) return;
      try { showOnce(await api(`/api/actions/triggers/${t.id}/token`, 'POST', { hmac: t.hmac })); } catch (e) { toastError(e); }
    } }, icon('sync')) : null,
    h('button.icon-btn.small.danger', { title: 'Delete', 'aria-label': `Delete ${t.name}`, onclick: async () => {
      if (!(await confirmDialog({ title: `Delete ${t.name}?`, message: 'Its run history goes too.', confirm: 'Delete', danger: true }))) return;
      try { await api(`/api/actions/triggers/${t.id}`, 'DELETE'); st.redraw(); } catch (e) { toastError(e); }
    } }, icon('delete'))));
  return h('section.card.outlined.col.gap8',
    h('div.row', h('h3.title-m.grow', 'Triggers'), h('button.btn.tonal', { onclick: () => triggerDialog(st) }, icon('add'), 'New trigger')),
    h('p.body-s.muted', 'Run this agent with a prompt on a schedule, when a webhook is called, or when files change. Nobody watches a triggered run and its input may come from outside, so it gets no tools that touch this machine (no file reading, no commands) and never asks: only web search, the knowledge base, and the actions and tools you pre-approve for it.'),
    rows.length ? h('div.col.gap4', rows) : h('div.muted.body-m', 'No triggers yet.'));
}

function triggerDialog(st) {
  const { d, A } = st;
  const kinds = [{ value: 'schedule', label: 'Schedule', icon: 'schedule' }, { value: 'webhook', label: 'Webhook', icon: 'hub' }];
  if (d.admin) kinds.push({ value: 'folder', label: 'Folder', icon: 'folder_open' });
  let kind = 'schedule';
  let hmac = true;
  const pre = new Set();
  const nameIn = h('input', { type: 'text', placeholder: 'Morning summary' });
  const promptIn = h('textarea', { rows: 4, placeholder: 'What should the agent do each time?' });
  const extra = h('div.col');
  const drawExtra = () => {
    extra.textContent = '';
    if (kind === 'schedule') put(extra, field('When', st.schedIn ||= h('input', { type: 'text', value: '0 9 * * 1-5', spellcheck: 'false' }),
      'Cron (minute hour day month weekday), @daily, or "every 30 minutes". At most every 5 minutes; server time.'));
    if (kind === 'webhook') put(extra, switchRow('Require a signature', 'Callers send X-Astrala-Timestamp (unix seconds) and X-Astrala-Signature: sha256=HMAC(secret, timestamp + "." + body). Valid for 5 minutes, accepted once.', hmac, (x) => { hmac = x; }));
    if (kind === 'folder') put(extra, field('Folder on the server', st.folderIn ||= h('input', { type: 'text', placeholder: '/Users/me/Inbox' }), 'New or changed files (names only) are passed to the run.'));
  };
  drawExtra();
  const approvable = d.actions.filter((a) => a.needs_approval);
  const preTools = new Set();
  const offered = d.trigger_tools || [];
  const hostWarn = h('div.banner.warn', { hidden: true, role: 'alert' }, icon('warning'),
    h('div', 'You are giving this trigger tools that act on this machine. Its runs are unattended and read input from outside (a webhook body, file names, web pages): whoever writes that input may be able to make the agent use these tools. Pre-approve them only for input you fully control.'));
  const toolChip = (t) => {
    const b = h('button.chip', { type: 'button', 'aria-pressed': 'false', title: t.host ? 'Acts on this machine' : '', onclick: () => {
      preTools.has(t.name) ? preTools.delete(t.name) : preTools.add(t.name);
      b.classList.toggle('on'); b.setAttribute('aria-pressed', String(preTools.has(t.name)));
      hostWarn.hidden = !offered.some((x) => x.host && preTools.has(x.name));
    } }, t.host ? icon('dns') : null, t.label || t.name);
    return b;
  };
  dialog({
    title: 'New trigger', iconName: 'bolt', size: 'wide',
    body: h('div.col', h('div.act-seg', segmented(kinds, kind, (k) => { kind = k; drawExtra(); })), field('Name', nameIn), field('Prompt', promptIn), extra,
      approvable.length ? field('Pre-approve actions', h('div.row.wrap.gap8', approvable.map((a) => {
        const b = h('button.chip', { type: 'button', 'aria-pressed': 'false', onclick: () => { pre.has(a.name) ? pre.delete(a.name) : pre.add(a.name); b.classList.toggle('on'); b.setAttribute('aria-pressed', String(pre.has(a.name))); } }, a.name);
        return b;
      })), 'These may run without asking in this trigger\'s runs.') : null,
      offered.length ? field('Pre-approve tools', h('div.row.wrap.gap8', offered.map(toolChip)),
        d.can_grant_host ? 'Off by default. Tools marked with the server icon read or change files or run commands on this machine; only you (the owner / an admin) can pre-approve them, and only for your own trigger.'
          : 'Off by default. Tools that act on the server can be pre-approved by an admin only.') : null,
      hostWarn),
    actions: [{ label: 'Cancel' }, { label: 'Create', kind: 'filled', run: async (dl) => {
      const body = { kind, name: nameIn.value.trim(), prompt: promptIn.value.trim(), preapproved: [...pre], tools: [...preTools], hmac };
      if (kind === 'schedule') body.schedule = st.schedIn.value.trim();
      if (kind === 'folder') body.folder = st.folderIn.value.trim();
      try {
        const t = await api(`/api/actions/agents/${A.id}/triggers`, 'POST', body);
        st.schedIn = st.folderIn = null;
        dl.close(); st.redraw();
        if (t.shown_once) showOnce(t);
      } catch (e) { toastError(e); }
    } }],
  });
}

function copyRow(label, value) {
  return field(label, h('div.row.gap8', h('input.mono.grow', { type: 'text', value, readonly: true, onfocus: (e) => e.target.select() }),
    h('button.icon-btn.small', { title: 'Copy', 'aria-label': `Copy ${label}`, onclick: async () => { try { await navigator.clipboard.writeText(value); toast('Copied'); } catch { toast('Select and copy it'); } } }, icon('content_copy'))));
}

function showOnce(t) {
  const url = location.origin + t.url;
  dialog({
    title: 'Webhook URL', iconName: 'hub', size: 'wide',
    body: h('div.col', h('div.banner.warn', icon('visibility_off'), h('div', 'Copy these now: they are not shown again.')),
      copyRow('URL (POST)', url), t.hmac_secret ? copyRow('Signing secret', t.hmac_secret) : null,
      h('p.body-s.muted', 'POST JSON or text (up to 64 KB). The reply is 202 and the run happens in the background.'),
      BOOT.config?.mode !== 'server' ? h('p.body-s.muted', 'Astrala listens on this computer only unless you started it with --host.') : null),
    actions: [{ label: 'Done', kind: 'filled' }],
  });
}

async function runsDialog(t) {
  const list = h('div.col.gap8', h('div.muted', 'Loading…'));
  dialog({ title: `${t.name} — runs`, iconName: 'history', size: 'wide', body: list, actions: [{ label: 'Close' }] });
  try {
    const { runs } = await api(`/api/actions/triggers/${t.id}/runs`);
    list.textContent = '';
    if (!runs.length) { put(list, h('div.muted', 'No runs yet.')); return; }
    put(list, runs.map((r) => h('details.card.outlined.act-run',
      h('summary.row.gap8', h('span.chip.small.static' + (r.status === 'ok' ? '.ok' : r.status === 'error' ? '.err' : ''), r.status),
        h('span.grow', `${dateTime(r.started)} · ${r.source}`),
        r.session_id ? h('a.btn.text', { href: `#/chat/${r.session_id}` }, 'Open') : null),
      r.error ? h('div.banner.warn', icon('error'), h('div', r.error)) : null,
      r.output ? h('pre.act-pre', r.output) : null)));
  } catch (e) { toastError(e); }
}
