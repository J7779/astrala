// Settings → Backup & restore: full backups (admin), scheduled backups, restore with preview, and for every account
// "export my data" / "delete my data". Backend: astrala/features/dataops.py, archive logic astrala/dataops.py.

import { h, icon, api, BOOT, put, loadCss, downloadUrl, bytes, dateTime } from '../core.js';
import { toast, toastError, confirmDialog, promptDialog, dialog, switchRow, segmented, progress, field } from '../ui.js';
import { advancedPart, syncAdvanced } from './shell-parts.js';

const isServer = () => (BOOT.config || {}).mode === 'server';
const isAdmin = () => !isServer() || !!(BOOT.me && (BOOT.me.role === 'admin' || BOOT.me.is_admin));
const PART_LABELS = { knowledge: ['Knowledge-base files', 'Uploaded documents of knowledge bases (the search index is in the database and always included).'],
  uploads: ['Chat uploads', 'Images and files attached to conversations.'], images: ['Generated images', 'Pictures made with image generation.'],
  lora: ['LoRA adapters', 'Adapter weights copied into Astrala (can be large).'] };
const KIND = { manual: 'Manual', scheduled: 'Scheduled', safety: 'Safety', uploaded: 'Uploaded', migration: 'Migration', other: 'Other' };
let box = null; let poll = 0;

export const section = {
  id: 'dataops', label: 'Backup & restore', icon: 'save', onMode: syncAdvanced,
  render() {
    loadCss('/static/css/dataops.css');
    box = h('div.col.gap16.dops', h('div.muted', 'Loading…'));
    refresh();
    return box;
  },
};

async function refresh() {
  const el = box;
  let st = null;
  if (isAdmin()) {
    try { st = await api('/api/dataops/backups'); } catch (e) { if (e.status !== 403) toastError(e); }
  }
  if (el !== box || !el.isConnected) return;
  el.textContent = '';
  if (st) {
    if (st.restart && st.restart.required) put(el, restartBanner(st.restart));
    put(el, createCard(st), scheduleCard(st), listCard(st), restoreCard());
    if (st.job && st.job.state === 'running') watchJob();
  }
  put(el, myDataCard());
}

function restartBanner(r) {
  return h('div.dops-banner.warn', { role: 'status' }, icon('restart_alt'),
    h('div.grow', h('div.title-s', 'Restart Astrala to finish the restore'),
      h('div.body-s', `Restored from ${r.source || 'a backup'}. The data is in place; stop and start the server so every part reloads it.`)));
}

// ------------------------------------------------------------------ create
function createCard(st) {
  const inc = { knowledge: true, uploads: true, images: true, lora: true };
  let secrets = false;
  const pw = h('input', { type: 'password', autocomplete: 'new-password', placeholder: 'Optional', 'aria-label': 'Backup password' });
  const pw2 = h('input', { type: 'password', autocomplete: 'new-password', placeholder: 'Repeat', 'aria-label': 'Repeat backup password' });
  const bar = h('div.dops-progress', { hidden: true });
  const run = h('button.btn.filled', { onclick: () => startBackup() }, icon('save'), 'Back up now');
  const warn = h('div.dops-note.body-s', { hidden: true });
  const sync = () => {
    warn.hidden = !secrets;
    warn.textContent = pw.value ? 'Secrets are included and the archive is encrypted with your password. Without the password it cannot be restored.'
      : 'Secrets (password hashes, API keys, provider keys, signing keys) will be stored WITHOUT encryption. Set a password, or you will be asked to confirm.';
  };
  pw.addEventListener('input', sync);
  async function startBackup() {
    if (pw.value !== pw2.value) { toast('The passwords do not match.', { error: true }); return; }
    if (pw.value && pw.value.length < 8) { toast('Use a password of at least 8 characters.', { error: true }); return; }
    const body = { include: { ...inc }, include_secrets: secrets, password: pw.value };
    if (secrets && !pw.value) {
      const ok = await confirmDialog({ title: 'Store secrets without encryption?', danger: true, iconName: 'key', confirm: 'Store unencrypted',
        message: 'This backup will contain password hashes, API keys, provider keys and signing secrets in readable form. Anyone who gets the file can use them.\n\nSet a password instead unless you keep the file somewhere safe.' });
      if (!ok) return;
      body.confirm_plaintext_secrets = true;
    }
    try {
      await api('/api/dataops/backups', 'POST', body);
      pw.value = ''; pw2.value = '';
      watchJob(bar, run);
    } catch (e) { toastError(e); }
  }
  // Simple mode backs up everything; a part that was switched off stays in view
  const parts = advancedPart(h('div.col', ...Object.entries(PART_LABELS).map(([k, [label, sub]]) => switchRow(label, sub, inc[k], (v) => { inc[k] = v; }))), () => Object.values(inc).includes(false));
  return h('div.card.outlined.col.dops-card',
    h('div.row', icon('inventory_2'), h('div.grow', h('div.title-s', 'Full backup'),
      h('div.body-s.muted', 'One archive with the database, settings, model presets, agents, knowledge bases, uploads, icons, LoRA adapters and rules. Saved on this server; download it to keep a copy elsewhere.')),
    ),
    parts,
    switchRow('Include secrets', 'Password hashes, two-factor secrets, API and web keys, provider keys, signing keys. Without them, restoring keeps the secrets of the instance you restore into; the app-lock passphrase, environment values of MCP servers and credentials inside addresses are left out too. Hook commands and MCP arguments are copied as written apart from secrets Astrala recognises.', false, (v) => { secrets = v; sync(); }),
    h('div.dops-pw', field('Password (encrypts the archive)', pw), field('Repeat password', pw2)),
    warn,
    h('div.row.wrap', run, h('span.body-s.muted', `${(st.backups || []).length} stored · ${bytes(st.total_bytes || 0)}`)),
    bar);
}

function watchJob(bar, btn) {
  bar = bar || box.querySelector('.dops-progress');
  btn = btn || null;
  if (!bar) return;
  bar.hidden = false; bar.textContent = '';
  const line = progress(null); const label = h('div.body-s.muted', 'Starting…');
  put(bar, line, label);
  if (btn) btn.disabled = true;
  clearTimeout(poll);
  const tick = async () => {
    let j;
    try { j = await api('/api/dataops/job'); } catch (e) { toastError(e); return; }
    if (!bar.isConnected) return;
    line.set(j.total ? j.done / j.total : null);
    label.textContent = `${j.stage || ''}${j.total ? ` · ${bytes(j.done)} of ${bytes(j.total)}` : ''}`;
    if (j.state === 'running') { poll = setTimeout(tick, 500); return; }
    if (btn) btn.disabled = false;
    if (j.state === 'error') { toast(`Backup failed: ${j.error}`, { error: true }); bar.hidden = true; return; }
    toast(`Backup saved: ${j.result ? j.result.name : ''}`);
    refresh();
  };
  tick();
}

// ------------------------------------------------------------------ schedule
function scheduleCard(st) {
  const s = st.schedule || {}; const ss = st.schedule_state || {};
  const keep = h('input', { type: 'number', min: 1, max: 60, value: s.keep || 7, 'aria-label': 'Backups to keep', class: 'dops-keep' });
  const save = async (patch) => {
    try { await api('/api/dataops/schedule', 'PUT', { ...s, ...patch, keep: Number(keep.value) || 7 }); Object.assign(s, patch); toast('Backup schedule saved.'); } catch (e) { toastError(e); }
  };
  keep.addEventListener('change', () => save({}));
  const status = ss.last_error
    ? h('div.dops-banner.error', { role: 'alert' }, icon('error'), h('div.grow', h('div.title-s', 'The last scheduled backup failed'),
      h('div.body-s', `${ss.last_error}${ss.last_error_at ? ` · ${dateTime(ss.last_error_at)}` : ''}`)))
    : h('div.body-s.muted', ss.last_ok ? `Last scheduled backup: ${dateTime(ss.last_ok)} (${ss.last_name})` : 'No scheduled backup yet.');
  return h('div.card.outlined.col.dops-card',
    h('div.row', icon('schedule'), h('div.grow', h('div.title-s', 'Scheduled backups'),
      h('div.body-s.muted', 'Runs with the daily housekeeping. Scheduled backups are never encrypted and never contain secrets; older ones beyond the number kept are deleted.'))),
    h('div.row.wrap.dops-sched', segmented([{ value: 'off', label: 'Off' }, { value: 'daily', label: 'Daily' }, { value: 'weekly', label: 'Weekly' }], s.frequency || 'off', (v) => save({ frequency: v })),
      h('label.row.dops-keep-l', h('span.body-m', 'Keep last'), keep)),
    h('div.row.wrap', ...['knowledge', 'uploads', 'images', 'lora'].map((k) => h('label.dops-check', h('input', { type: 'checkbox', checked: !!s[k], onchange: (e) => save({ [k]: e.target.checked }) }), PART_LABELS[k][0]))),
    status);
}

// ------------------------------------------------------------------ list
function listCard(st) {
  const items = st.backups || [];
  const list = h('div.col.dops-list');
  if (!items.length) put(list, h('div.body-s.muted', 'No backups yet.'));
  for (const b of items.slice(0, 100)) {
    put(list, h('div.dops-row',
      h('div.grow.dops-meta', h('div.dops-name', { title: b.name }, b.name),
        h('div.row.wrap.dops-tags', h('span.dops-chip.' + (b.kind || 'other'), KIND[b.kind] || b.kind),
          b.encrypted ? h('span.dops-chip', { title: 'Encrypted with a password' }, icon('lock', 's16'), 'Encrypted') : null,
          b.secrets ? h('span.dops-chip.secret', { title: 'Contains secrets' }, icon('key', 's16'), 'Secrets') : null,
          h('span.body-s.muted', `${dateTime(b.created_at)} · ${bytes(b.size)}`))),
      h('div.row.dops-actions',
        h('button.icon-btn', { title: 'Download', 'aria-label': `Download ${b.name}`, onclick: () => downloadUrl(`/api/dataops/backups/${encodeURIComponent(b.name)}`) }, icon('download')),
        b.restorable ? h('button.icon-btn', { title: 'Restore…', 'aria-label': `Restore ${b.name}`, onclick: () => inspect(b.name, b.encrypted) }, icon('history')) : null,
        h('button.icon-btn', { title: 'Delete', 'aria-label': `Delete ${b.name}`, onclick: async () => {
          if (!(await confirmDialog({ title: 'Delete this backup?', message: `${b.name} (${bytes(b.size)}) is removed from this server for good.`, confirm: 'Delete', danger: true }))) return;
          try { await api(`/api/dataops/backups/${encodeURIComponent(b.name)}`, 'DELETE'); refresh(); } catch (e) { toastError(e); }
        } }, icon('delete')))));
  }
  return h('div.card.outlined.col.dops-card', h('div.row', icon('folder'), h('div.grow.title-s', 'Stored backups')), list);
}

// ------------------------------------------------------------------ restore
function restoreCard() {
  const file = h('input', { type: 'file', accept: '.zip,.enc', hidden: true, onchange: () => { if (file.files[0]) upload(file.files[0]); file.value = ''; } });
  const bar = h('div.dops-upload', { hidden: true });
  async function upload(f) {
    bar.hidden = false; bar.textContent = '';
    const line = progress(0); const label = h('div.body-s.muted', `Uploading ${f.name}…`);
    put(bar, line, label);
    try {
      const res = await new Promise((resolve, reject) => {
        const x = new XMLHttpRequest();
        x.open('POST', '/api/dataops/restore/upload');
        x.setRequestHeader('Content-Type', 'application/octet-stream');
        if (BOOT.me && BOOT.me.csrf) x.setRequestHeader('X-CSRF-Token', BOOT.me.csrf);
        x.upload.onprogress = (e) => { if (e.lengthComputable) line.set(e.loaded / e.total); };
        x.onload = () => { let j = {}; try { j = JSON.parse(x.responseText); } catch {} if (x.status === 200) resolve(j); else reject(new Error(j.detail || `Upload failed (HTTP ${x.status})`)); };
        x.onerror = () => reject(new Error('Upload failed.'));
        x.send(f);
      });
      bar.hidden = true;
      inspect(res.name, res.name.endsWith('.enc'));
    } catch (e) { bar.hidden = true; toastError(e); }
  }
  return h('div.card.outlined.col.dops-card',
    h('div.row', icon('history'), h('div.grow', h('div.title-s', 'Restore'),
      h('div.body-s.muted', 'Upload an archive or pick one above. It is checked (manifest, checksums, versions, unsafe paths) and you see what will change before anything happens. A safety backup of the current state is made first.'))),
    h('div.row.wrap', h('button.btn.tonal', { onclick: () => file.click() }, icon('file_upload'), 'Upload a backup…'), file),
    bar);
}

async function inspect(name, encrypted) {
  let password = '';
  if (encrypted) {
    password = await promptDialog({ title: 'Backup password', label: `Password for ${name}`, confirm: 'Unlock', iconName: 'lock' });
    if (password == null) return;
  }
  const wait = dialog({ title: 'Checking the backup…', iconName: 'check_circle', body: h('div.col', progress(null), h('div.body-s.muted', 'Validating the archive and preparing a preview.')), dismissable: false });
  let pv;
  try { pv = await api('/api/dataops/restore/inspect', 'POST', { name, password }); } catch (e) { wait.close(); toastError(e); return; }
  wait.close();
  previewDialog(pv);
}

// What the backup installs that can run something or grants power (server: dataops.installs). Text only.
function installsBlock(ins) {
  if (!ins) return null;
  const tag = (x) => (x.new ? ' (new)' : '');
  const items = [];
  const group = (title, list) => { if (list.length) items.push(h('div.col', h('div.label-l', title), h('ul.body-s', ...list.map((t) => h('li', t))))); };
  group('Administrator accounts', (ins.admins || []).map((a) => `${a.email || a.name || a.id}${tag(a)} · password: ${a.password_from === 'backup' ? 'from the backup' : a.password_from === 'none' ? 'none, must be set' : 'kept from this instance'}${a.disabled ? ' · disabled' : ''}`));
  group('Hooks (commands run on chat events)', (ins.hooks || []).map((x) => `${x.event}: ${x.command}${x.shell ? ' [shell]' : ''}${x.enabled ? '' : ' [off]'}${tag(x)}`));
  group('Stdio MCP servers (programs started by Astrala)', (ins.stdio_servers || []).map((x) => `${x.name}: ${x.command}${x.env && x.env.length ? ` · env: ${x.env.join(', ')}` : ''}${x.enabled ? '' : ' [off]'}${tag(x)}`));
  group('MCP servers in settings', (ins.mcp_servers || []).map((x) => `${x.name}: ${x.command || x.url}${tag(x)}`));
  group('Custom tools (Python code in agents)', (ins.custom_tools || []).map((x) => `${x.agent}: ${x.tools.join(', ')}${tag(x)}`));
  group('Model providers', (ins.providers || []).filter((x) => x.new).map((x) => `${x.id}: ${x.url || 'no address'} (new)`));
  const other = [];
  const c = ins.connections || {}; const t = ins.triggers || {};
  if (c.backup || c.current) other.push(`Connections: ${c.current || 0} now, ${c.backup || 0} after restore`);
  if ((t.backup && t.backup.total) || (t.current && t.current.total)) other.push(`Triggers: ${(t.current || {}).total || 0} now, ${(t.backup || {}).total || 0} after restore (${(t.backup || {}).enabled || 0} switched on)`);
  const lock = ins.app_lock || {};
  if (lock.changes) other.push(`App lock: ${lock.after && lock.after.enabled ? 'ON with the passphrase from the backup' : 'switched OFF'} after restore`);
  else if (lock.current || lock.after) other.push('App lock: stays as it is');
  if (ins.llama_runtime) other.push(`llama.cpp runtime: ${ins.llama_runtime.selected} · ${ins.llama_runtime.note}`);
  group('Also', other);
  if (!items.length) return null;
  return h('div.col.gap8.dops-installs',
    h('div.dops-banner.warn', icon('terminal'), h('div.grow.body-s', ins.runs_commands
      ? 'This backup installs commands and code that run on this computer, and the accounts below. Restore only a backup you trust as much as an administrator. Recognised secrets are masked in this list; commands are otherwise shown as stored.'
      : 'A backup is as trusted as an administrator: it brings these accounts and settings.')),
    ...items);
}

function previewDialog(pv) {
  const b = pv.backup || {};
  let automations = pv.automations_default === 'off' ? 'off' : 'keep';
  const ins = pv.installs;
  const hasAutomations = !!(ins && ((ins.hooks || []).some((x) => x.new) || (ins.stdio_servers || []).some((x) => x.new)));
  const rows = (pv.tables || []).map((t) => h('tr', h('td', t.table), h('td.num', t.current ?? '–'), h('td.num', t.backup ?? '–')));
  const folders = (pv.folders || []).map((f) => h('tr', h('td', `${f.folder}/`), h('td.num', f.current ? `${f.current.files} · ${bytes(f.current.bytes)}` : '–'),
    h('td.num', f.action === 'keep' ? 'kept as is' : (f.backup ? `${f.backup.files} · ${bytes(f.backup.bytes)}` : '–'))));
  const body = h('div.col.gap12.dops-preview',
    h('div.body-m', `Backup from ${b.created_at ? new Date(b.created_at * 1000).toLocaleString() : '?'} · Astrala ${b.app_version} · schema ${b.schema_version}${pv.migrate ? ' (will be upgraded to ' + pv.current.schema_version + ')' : ''}`),
    h('div.dops-banner.warn', icon('warning'), h('div.grow.body-s', 'Everything below is REPLACED by the backup. Conversations, accounts, agents and settings made since then are lost (they stay in the automatic safety backup). ',
      isServer() ? 'Every signed-in user, you included, is signed out.' : '')),
    pv.secrets_note ? h('div.dops-note.body-s', pv.secrets_note) : null,
    installsBlock(ins),
    hasAutomations ? switchRow('Restore new hooks and stdio MCP servers switched off', 'They are restored but do not run until you review and enable them. On by default for uploaded backups.', automations === 'off', (v) => { automations = v ? 'off' : 'keep'; }) : null,
    h('div.dops-table-wrap', h('table.dops-table', h('thead', h('tr', h('th', 'Data'), h('th', 'Now'), h('th', 'After restore'))), h('tbody', ...rows, ...folders))));
  const d = dialog({ title: 'Restore this backup?', iconName: 'history', size: 'wide', body,
    onClose: () => { if (!d.applied) api('/api/dataops/restore/cancel', 'POST', {}).catch(() => {}); },
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Restore', kind: 'filled', danger: true, run: async (x) => {
      const typed = await promptDialog({ title: 'Type RESTORE to confirm', label: 'This replaces the current data.', confirm: 'Restore now', iconName: 'warning' });
      if (typed !== 'RESTORE') { if (typed != null) toast('Not restored: type RESTORE exactly.', { error: true }); return; }
      d.applied = true;
      x.close();
      const wait = dialog({ title: 'Restoring…', iconName: 'history', dismissable: false, body: h('div.col', progress(null), h('div.body-s.muted', 'Saving a safety backup, then restoring. Do not close this page.')) });
      try {
        const r = await api('/api/dataops/restore/apply', 'POST', { token: pv.token, confirm: 'RESTORE', automations });
        wait.close();
        dialog({ title: 'Restored', iconName: 'task_alt', body: h('div.col.gap12',
          h('div.body-m', `Safety backup of the previous state: ${r.safety_backup}.`),
          h('ul.body-s', ...(r.steps || []).map((s) => h('li', s))),
          h('div.dops-banner.warn', icon('restart_alt'), h('div.grow.body-s', 'Restart Astrala (stop and start the server) so every part reloads the restored data.', isServer() ? ' You have been signed out: sign in again after the restart.' : ''))),
          actions: [{ label: isServer() ? 'Sign in' : 'Reload', kind: 'filled', run: () => location.reload() }] });
      } catch (e) { wait.close(); toastError(e); }
    } }] });
}

// ------------------------------------------------------------------ my data
function myDataCard() {
  let redact = true;
  return h('div.card.outlined.col.dops-card',
    h('div.row', icon('badge'), h('div.grow', h('div.title-s', 'Your data'),
      h('div.body-s.muted', isServer() ? 'Everything your account owns: conversations, their metrics, prompts, agents, rules, saved comparisons and the list of files your chats use.'
        : 'Everything the local account owns: conversations, metrics, prompts, agents, rules and the list of files your chats use.'))),
    switchRow('Redact secrets in the export', 'API keys, tokens and passwords found in conversations are replaced by [REDACTED].', true, (v) => { redact = v; }),
    h('div.row.wrap',
      h('button.btn.tonal', { onclick: () => downloadUrl(`/api/dataops/me/export?redact=${redact ? 1 : 0}`) }, icon('download'), 'Export my data (ZIP)'),
      h('button.btn.outlined.danger', { onclick: deleteMine }, icon('delete'), 'Delete my data…')));
}

async function deleteMine() {
  const typed = await promptDialog({ title: 'Delete all your data?', iconName: 'delete', confirm: 'Delete',
    label: 'Type DELETE to confirm', help: `Your conversations, metrics, prompts, agents (and their published links), rules and comparisons are deleted for good.${isServer() ? ' Your account stays; ask an administrator to remove it.' : ''} Secrets in your vault are deleted too. Audit records, the request log and your usage counted against quotas are kept: they belong to the deployment.` });
  if (typed == null) return;
  if (typed !== 'DELETE') { toast('Nothing deleted: type DELETE exactly.', { error: true }); return; }
  try {
    const r = await api('/api/dataops/me/delete', 'POST', { confirm: 'DELETE' });
    toast(`Deleted ${r.deleted.sessions || 0} conversations and ${r.deleted.agents || 0} agents.`);
  } catch (e) { toastError(e); }
}

