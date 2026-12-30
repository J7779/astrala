// Per-chat request options: prefill, seed, stop sequences and structured output.

import { h } from '../../core.js';
import { dialog, field, segmented } from '../../ui.js';
import { C, hub } from './state.js';
import { saveChat } from './chats.js';

/** Request options for this chat (`chat.options`), or null when none is set. */
export function chatOptions(chat) {
  const o = chat.options || {}; const out = {};
  if (Number.isInteger(o.seed)) out.seed = o.seed;
  if ((o.stop || []).length) out.stop = o.stop.slice(0, 4);
  if (o.format === 'json') out.response_format = { type: 'json_object' };
  else if (o.format === 'schema' && o.schema) {
    try {
      const s = JSON.parse(o.schema);
      out.response_format = { type: 'json_schema', json_schema: s && s.schema && typeof s.schema === 'object' ? { name: s.name || 'response', schema: s.schema } : { name: 'response', schema: s } };
    } catch {}
  } else if (o.format === 'grammar' && o.grammar) out.grammar = o.grammar;
  return Object.keys(out).length ? out : null;
}
export function advancedSummary() {
  const c = C.chat; if (!c) return '';
  const o = chatOptions(c) || {};
  return [c._prefill ? 'prefill' : null, o.seed != null ? `seed ${o.seed}` : null, o.stop ? 'stop' : null,
    o.response_format ? (o.response_format.type === 'json_object' ? 'JSON' : 'schema') : null, o.grammar ? 'grammar' : null].filter(Boolean).join(', ');
}
export function openAdvanced() {
  const chat = C.chat; const o = { ...(chat.options || {}) };
  const prefill = h('textarea.input.dense', { rows: 2, placeholder: 'The reply starts with this text (next message only)' }); prefill.value = chat._prefill || '';
  const seed = h('input.input.dense', { type: 'number', step: 1, placeholder: 'Random', 'aria-label': 'Seed' }); seed.value = Number.isInteger(o.seed) ? o.seed : '';
  const stop = h('textarea.input.dense', { rows: 2, placeholder: 'One per line, up to 4' }); stop.value = (o.stop || []).join('\n');
  let format = o.format || 'none';
  const schema = h('textarea.input.dense.mono', { rows: 6, placeholder: '{"type": "object", "properties": {"name": {"type": "string"}}, "required": ["name"]}' }); schema.value = o.schema || '';
  const grammar = h('textarea.input.dense.mono', { rows: 5, placeholder: 'root ::= "yes" | "no"' }); grammar.value = o.grammar || '';
  const err = h('div.body-s.cx-adv-err', { role: 'alert' });
  const sync = () => { schema.closest('.cx-adv-schema').hidden = format !== 'schema'; grammar.closest('.cx-adv-grammar').hidden = format !== 'grammar'; };
  const seg = segmented([{ value: 'none', label: 'Text' }, { value: 'json', label: 'JSON object' }, { value: 'schema', label: 'JSON schema' }, { value: 'grammar', label: 'Grammar' }], format, (v) => { format = v; sync(); });
  const body = h('div.col.cx-adv',
    field('Prefill', prefill, 'One-shot: used for your next message only.'),
    field('Seed', seed, 'The same seed and prompt give the same reply where the backend supports it.'),
    field('Stop sequences', stop),
    h('div.label-m', 'Structured output'), seg,
    h('div.cx-adv-schema', field('JSON schema', schema, 'A JSON Schema, or {"name", "schema"}.')),
    h('div.cx-adv-grammar', field('Grammar (GBNF)', grammar, 'Only backends that support grammars use it; others report it as unsupported.')),
    err);
  const d = dialog({ title: 'Advanced options for this chat', iconName: 'tune', body,
    actions: [{ label: 'Clear all', run: (x) => { chat.options = {}; chat._prefill = ''; x.close(); hub.renderChips(); if (chat.messages.length) saveChat(chat); } },
      { label: 'Cancel', run: (x) => x.close() },
      { label: 'Apply', kind: 'filled', run: (x) => {
        const n = seed.value.trim() === '' ? null : Number(seed.value);
        const stops = stop.value.split('\n').map((s) => s.replace(/\\n/g, '\n')).filter((s) => s.trim());
        let e = '';
        if (n != null && !Number.isInteger(n)) e = 'The seed must be a whole number.';
        else if (stops.length > 4) e = 'Use at most 4 stop sequences.';
        else if (format === 'schema') { try { const s = JSON.parse(schema.value); if (!s || typeof s !== 'object' || Array.isArray(s)) e = 'The schema must be a JSON object.'; } catch (ex) { e = `The schema is not valid JSON: ${ex.message}`; } }
        else if (format === 'grammar' && !grammar.value.trim()) e = 'Write a grammar or pick another output format.';
        err.textContent = e; schema.classList.toggle('err', !!e && format === 'schema');
        if (e) return;
        chat.options = { seed: n ?? undefined, stop: stops.length ? stops : undefined, format: format === 'none' ? undefined : format,
          schema: format === 'schema' ? schema.value : undefined, grammar: format === 'grammar' ? grammar.value : undefined };
        chat._prefill = prefill.value;
        x.close(); hub.renderChips();
        if (chat.messages.length && !C.streaming) saveChat(chat);
      } }] });
  sync();
  return d;
}
