// API → Keys: personal keys with limits, expiry and usage, and the model name aliases.

import { h, icon, api, put, num, compact, ago, dateTime, copyText, defaultModel } from '../../core.js';
import { toast, toastError, confirmDialog, promptDialog, dialog, field, emptyState } from '../../ui.js';
import { SURFACES, isServer, page } from './shared.js';

function limitsText(k) {
  const out = [];
  if (k.rpm) out.push(`${num(k.rpm)} req/min`);
  if (k.tokens_day) out.push(`${compact(k.tokens_day)} tokens/day`);
  if (k.models && k.models.length) out.push('models: ' + k.models.join(', '));
  if (k.surfaces && k.surfaces.length) out.push('only ' + k.surfaces.join(', '));
  return out.length ? out.join(' · ') : 'No per-key limits';
}

const hasLimits = (k) => !!(k.rpm || k.tokens_day || (k.models && k.models.length) || (k.surfaces && k.surfaces.length));

/** The keys. The one-view layout of Simple mode leaves out usage and "no limits", never a limit or an expiry date. */
export async function renderKeys(pane) {
  const data = page.keys = await api('/api/apikeys');
  const list = h('div.api-keys');
  put(pane, h('div.row.gap8.api-toolbar', page.full ? h('span.grow.body-s.muted', `${data.keys.length} key${data.keys.length === 1 ? '' : 's'}`) : h('h2.title-m.grow', 'Your keys'),
    h('button.btn.filled', { onclick: () => keyDialog() }, icon('add'), 'Create key')), list);
  if (!data.keys.length) {
    const text = isServer() ? 'Create a key for each tool you connect; you can limit and revoke it at any time.' : 'Not needed on this computer, but useful to give a tool its own limits.';
    put(list, page.full ? emptyState('key', 'No API keys yet', text) : h('p.body-m.muted', 'No API keys yet. ', text));
  }
  for (const k of data.keys) put(list, keyCard(k));
  if (page.full) renderAliases(pane);
}

/** The model name aliases; in the one-view layout only when there are any, because they decide which model answers. */
export function renderAliases(pane) {
  const data = page.keys; const al = data.aliases || {};
  if (!page.full && !Object.keys(al).length) return;
  put(pane, h('section.card.outlined.api-aliases',
    h('div.row.gap8', h('div.grow', h('div.title-s', 'Model name aliases'),
      h('div.body-s.muted', 'A tool that hard-codes a model name (such as claude-… or gpt-…) gets: an exact Astrala model id first, then the first matching pattern here, then the default model.')),
    data.can_edit_aliases ? h('button.btn.tonal', { onclick: editAliases }, icon('edit'), 'Edit') : null),
    Object.keys(al).length ? h('div.api-alias-list', Object.entries(al).map(([p, m]) => h('div.body-s', h('code', p), ' → ', h('code', m))))
      : h('div.body-s.muted', 'No aliases: unknown names use the default model.')));
}

function keyCard(k) {
  const { full } = page;
  const expired = k.expires && k.expires * 1000 < Date.now();
  const limited = hasLimits(k);
  return h('div.card.outlined.api-key', { dataset: { id: k.id } },
    h('div.grow',
      h('div.row.gap8', h('span.title-s', k.name), h('code.api-prefix', k.prefix + '…'), expired ? h('span.api-badge.err', 'expired') : null),
      full || limited ? h('div.body-s.muted', limitsText(k)) : null,
      h('div.body-s.muted.row.gap8.wrap', full ? h('span', `created ${dateTime(k.created)}`) : null, h('span', k.last_used ? `used ${ago(k.last_used)}` : 'never used'),
        k.expires ? h('span', `${expired ? 'expired' : 'expires'} ${dateTime(k.expires)}`) : null,
        full ? [h('span', `${num(k.requests)} requests`), h('span', `${compact(k.tokens)} tokens`)] : null,
        full || k.tokens_day ? h('span', `${compact(k.tokens_24h)} tokens in 24 h`) : null)),
    full || limited ? h('button.btn.text', { onclick: () => keyDialog(k), 'aria-label': `Limits for ${k.name}` }, icon('tune'), 'Limits') : null,
    h('button.btn.text.danger', { onclick: () => revoke(k), 'aria-label': `Revoke ${k.name}` }, icon('delete'), 'Revoke'));
}

function keyDialog(k) {
  const name = h('input', { type: 'text', value: k ? k.name : '', placeholder: 'e.g. Claude Code on laptop', maxlength: 80 });
  const days = h('input', { type: 'number', min: 1, max: 3650, placeholder: 'never' });
  const rpm = h('input', { type: 'number', min: 1, placeholder: 'no limit', value: k && k.rpm ? k.rpm : '' });
  const tokens = h('input', { type: 'number', min: 1, placeholder: 'no limit', value: k && k.tokens_day ? k.tokens_day : '' });
  const models = h('input', { type: 'text', placeholder: 'any model (e.g. ollama::*, *qwen*)', value: k && k.models ? k.models.join(', ') : '' });
  const surf = new Set(k && k.surfaces && k.surfaces.length ? k.surfaces : SURFACES);
  const boxes = SURFACES.map((s) => h('label.api-check', h('input', { type: 'checkbox', checked: surf.has(s), onchange: (e) => (e.target.checked ? surf.add(s) : surf.delete(s)) }), s));
  const intOrNull = (el) => (el.value.trim() ? parseInt(el.value, 10) : null);
  const submit = async (d) => {
    const payload = { name: name.value.trim(), rpm: intOrNull(rpm), tokens_day: intOrNull(tokens),
      models: models.value.split(',').map((x) => x.trim()).filter(Boolean), surfaces: surf.size === SURFACES.length ? [] : [...surf] };
    if (!surf.size) { toast('Choose at least one API.', { error: true }); return; }
    try {
      if (k) { await api(`/api/apikeys/${k.id}`, 'PATCH', payload); d.close(); toast('Limits saved'); page.redraw(); return; }
      if (days.value.trim()) payload.expires_days = parseInt(days.value, 10);
      const r = await api('/api/apikeys', 'POST', payload);
      d.close();
      showSecret(r);
      page.redraw();
    } catch (e) { toastError(e); }
  };
  const options = [k ? null : field('Expires after (days)', days, 'Empty = never.'),
    h('div.api-grid2', field('Requests per minute', rpm), field('Tokens per day', tokens, 'Prompt + output, rolling 24 h.')),
    field('Allowed models', models, 'Comma-separated patterns with * wildcards. Empty = any model.'),
    h('div.field', { role: 'group', 'aria-label': 'Allowed APIs' }, h('span.lab', 'Allowed APIs'), h('div.row.gap12.wrap', boxes))];
  dialog({ title: k ? `Limits for ${k.name}` : 'Create API key', iconName: 'key',
    body: h('div.col.gap12.api-form', field('Name', name), k || page.full ? options : h('details.api-more', h('summary', 'Expiry and limits (optional)'), h('div.col.gap12', options)),
      h('p.body-s.muted', 'Your account’s own limits apply on top of these.')),
    actions: [{ label: 'Cancel', run: (d) => d.close() }, { label: k ? 'Save' : 'Create', kind: 'filled', run: submit }] });
}

function showSecret(r) {
  const code = h('code.api-secret', { 'data-secret': '' }, r.key);
  dialog({ title: 'Your new API key', iconName: 'key', dismissable: true,
    body: h('div.col.gap12', h('p.body-m', 'Copy it now: it is shown only this once. Astrala keeps only a fingerprint of it.'), code,
      h('p.body-s.muted', `Name: ${r.name} · ${limitsText(r)}`)),
    actions: [{ label: 'Copy', icon: 'content_copy', run: async () => toast((await copyText(r.key)) ? 'Copied' : 'Copy failed') },
      { label: 'Done', kind: 'filled', run: (d) => d.close() }] });
}

async function revoke(k) {
  if (!(await confirmDialog({ title: `Revoke ${k.name}?`, message: 'Tools using this key stop working immediately. This cannot be undone.', confirm: 'Revoke', danger: true }))) return;
  try { await api(`/api/apikeys/${k.id}`, 'DELETE'); toast('Key revoked'); page.redraw(); } catch (e) { toastError(e); }
}

async function editAliases() {
  const cur = Object.entries(page.keys.aliases || {}).map(([p, m]) => `${p} = ${m}`).join('\n');
  const v = await promptDialog({ title: 'Model name aliases', label: 'One per line: pattern = model id', value: cur, multiline: true,
    placeholder: `claude-* = ${defaultModel() || 'provider::model-id'}`, help: 'Patterns use * wildcards and are tried in order.' });
  if (v == null) return;
  const aliases = {};
  for (const line of v.split('\n')) { const [p, ...rest] = line.split('='); if (p.trim() && rest.join('=').trim()) aliases[p.trim()] = rest.join('=').trim(); }
  try { await api('/api/apikeys/aliases', 'PUT', { aliases }); toast('Aliases saved'); page.redraw(); } catch (e) { toastError(e); }
}
