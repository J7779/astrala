// Agent Studio → Test → Guardrails: what is blocked, hidden or checked, a box to try it, and what triggered lately.

import { h, icon, api, put, ago } from '../../core.js';
import { toast, toastError, select, field, switchRow, segmented } from '../../ui.js';
import { onMode, advPart, refreshParts } from './mode-view.js';
import { API, testMeta, lines, pre, chip, card, modelOptions } from './testing-common.js';

export async function guard(root, A) {
  const meta = await testMeta();
  const { config: c } = await api(`${API}/agents/${A.id}/guardrails`);
  const ta = (v, rows = 3, label) => h('textarea', { rows, value: v, 'aria-label': label });
  const enabled = { v: c.enabled };
  const phrases = ta(c.blocked.phrases.join('\n'), 3, 'Blocked phrases');
  const patterns = ta(c.blocked.patterns.join('\n'), 2, 'Blocked patterns');
  const topics = ta(c.blocked.topics.map((t) => `${t.name}: ${t.keywords.join(', ')}`).join('\n'), 3, 'Blocked topics');
  const refusal = h('input', { type: 'text', value: c.blocked.refusal, 'aria-label': 'Refusal message' });
  const checkOut = { v: c.blocked.check_output };
  const pin = segmented([{ value: 'off', label: 'Off' }, { value: 'redact', label: 'Redact' }, { value: 'block', label: 'Block' }], c.pii.input);
  const pout = segmented([{ value: 'off', label: 'Off' }, { value: 'redact', label: 'Redact' }], c.pii.output);
  const types = new Set(c.pii.types);
  const typeBox = h('div.st-row', (meta.pii_types || []).map((t) => h('label.check', h('input.cb', { type: 'checkbox', checked: types.has(t), onchange: (e) => (e.target.checked ? types.add(t) : types.delete(t)) }), t.replace('_', ' '))));
  const custom = ta(c.pii.custom.map((x) => `${x.name}: ${x.pattern}`).join('\n'), 2, 'Custom PII patterns');
  const maxIn = h('input', { type: 'number', min: 0, value: c.max_input_chars, 'aria-label': 'Maximum input length' });
  const schema = ta(c.output.json_schema ? JSON.stringify(c.output.json_schema, null, 1) : '', 3, 'Output JSON schema');
  const forbid = ta(c.output.forbid_patterns.join('\n'), 2, 'Forbidden output patterns');
  const cite = { v: c.output.require_citation };
  const action = segmented([{ value: 'block', label: 'Withhold the reply' }, { value: 'flag', label: 'Only record it' }], c.output.action);
  const outMsg = h('input', { type: 'text', value: c.output.message, 'aria-label': 'Message when a reply is withheld' });
  const mod = { v: c.moderation.enabled };
  const policy = ta(c.moderation.policy, 3, 'Moderation policy');
  const modModel = select(modelOptions('Agent’s model'), c.moderation.model);
  const inj = { v: c.injection.enabled };
  const read = () => ({
    enabled: enabled.v,
    blocked: { phrases: lines(phrases.value), patterns: lines(patterns.value), refusal: refusal.value, check_output: checkOut.v,
      topics: lines(topics.value).map((l) => { const [n, k] = l.includes(':') ? [l.slice(0, l.indexOf(':')), l.slice(l.indexOf(':') + 1)] : [l, l]; return { name: n.trim(), keywords: k.split(',').map((x) => x.trim()).filter(Boolean) }; }) },
    pii: { input: pin.value, output: pout.value, types: [...types], custom: lines(custom.value).map((l) => ({ name: l.split(':')[0].trim(), pattern: l.slice(l.indexOf(':') + 1).trim() })) },
    max_input_chars: Number(maxIn.value || 0),
    output: { json_schema: schema.value.trim() || null, forbid_patterns: lines(forbid.value), require_citation: cite.v, action: action.value, message: outMsg.value },
    moderation: { enabled: mod.v, policy: policy.value, model: modModel.value }, injection: { enabled: inj.v } });
  const save = async () => { try { await api(`${API}/agents/${A.id}/guardrails`, 'PUT', { config: read() }); toast('Guardrails saved'); } catch (e) { toastError(e); } };
  const tryText = ta('', 2, 'Text to try'); tryText.classList.add('input');
  const tryOut = h('div');
  const tryIt = async () => {
    try {
      const r = await api(`${API}/agents/${A.id}/guardrails/check`, 'POST', { text: tryText.value, config: read() });
      tryOut.textContent = '';
      put(tryOut, field('As a user message', pre(r.input.action === 'block' ? `Refused: ${r.input.refusal}` : r.input.text)), field('As a reply', pre(r.output.text)),
        h('div.st-row', [...r.input.events, ...r.output.events].map((e) => chip(`${e.kind}: ${e.action}`, e.action === 'block' ? 'bad' : 'warn'))), r.injection.length ? chip(`injection: ${r.injection.join(', ')}`, 'warn') : null);
    } catch (e) { toastError(e); }
  };
  const events = await api(`${API}/agents/${A.id}/guardrails/events`).catch(() => ({ counts: [], recent: [], total: 0 }));
  // Simple mode: the switch, phrases, personal data and "Try it". The rest shows while it is set.
  const cfg = (test) => () => test(read());
  const moderation = () => mod.v || !inj.v;   // injection flagging is on by default: show it when it was turned off
  const replyRules = cfg((x) => !!x.output.json_schema || x.output.forbid_patterns.length > 0 || x.output.require_citation);
  const grid = h('div.st-grid',
    card('Guardrails', 'shield', switchRow('Guardrails on', 'Enforced for every channel: chat, test pane, suites, published page, widget and API.', enabled.v, (v) => { enabled.v = v; }),
      h('p.body-s.muted', 'Replies are checked before anyone sees them, so with reply checks on, replies appear when complete instead of word by word.')),
    card('Blocked content', 'block', field('Phrases (one per line, whole words)', phrases),
      advPart(field('Topics (Name: keyword, keyword)', topics), cfg((x) => x.blocked.topics.length > 0)), advPart(field('Patterns (one regular expression per line)', patterns), cfg((x) => x.blocked.patterns.length > 0)),
      field('Refusal message', refusal), switchRow('Also check replies', '', checkOut.v, (v) => { checkOut.v = v; })),
    card('Personal data', 'badge', field('In user messages', pin), field('In replies', pout), field('Detect', typeBox), advPart(field('Custom patterns (name: pattern)', custom), cfg((x) => x.pii.custom.length > 0)),
      advPart(field('Maximum message length (characters, 0 = no limit)', maxIn), cfg((x) => x.max_input_chars > 0))),
    advPart(card('Reply rules', 'checklist', field('Must match JSON schema (optional)', schema), field('Must not contain (patterns)', forbid), switchRow('Must cite a source when knowledge is used', '', cite.v, (v) => { cite.v = v; }),
      field('When a rule is broken', action), field('Message shown instead', outMsg)), replyRules),
    advPart(card('Moderation and injection', 'verified_user', switchRow('Moderate user messages with a model', 'A refusal or an unclear answer blocks the message.', mod.v, (v) => { mod.v = v; }), field('Policy', policy), field('Moderation model', modModel),
      switchRow('Flag prompt injection in tool results and knowledge', 'Suspicious content is labelled and wrapped as data, never dropped.', inj.v, (v) => { inj.v = v; })), moderation),
    h('div.st-row', h('span.grow'), h('button.btn.filled', { onclick: save }, icon('save'), 'Save guardrails')),
    card('Try it', 'science', tryText, h('div.st-row', h('span.grow'), h('button.btn.small.tonal', { onclick: tryIt }, 'Check')), tryOut),
    card(`Triggered in the last 28 days (${events.total})`, 'monitoring', events.counts.length ? h('div.st-row', events.counts.map((x) => chip(`${x.kind} · ${x.action}: ${x.n}`, x.action === 'block' ? 'bad' : 'warn'))) : h('p.muted', 'Nothing yet (test sessions are not counted).'),
      events.recent.length ? h('div.st-list', events.recent.slice(0, 20).map((e) => h('div.st-row.body-s', h('span.muted', ago(e.ts)), h('b', e.kind), h('span', e.detail || ''), e.channel ? chip('published', 'muted') : null))) : null));
  put(root, grid);
  onMode('guardrails', grid, () => refreshParts(grid));
}
