// Model tab: a fixed model, and the generation settings that override the model's preset for this agent.

import { h, S, put, capsOf, modelOf, reasoningFor, shortModel } from '../../core.js';
import { select, field } from '../../ui.js';
import { mark } from './draft.js';

/** The agent's model picker. A model that is not installed any more stays listed, so the form never misreports it. */
export function modelSelect(A, onChange) {
  const options = [{ value: '', label: 'Not fixed: each chat chooses its model' }, ...S.models.filter((m) => !m.embedding).map((m) => ({ value: m.id, label: `${m.provider_label} · ${m.label}` }))];
  if (A.model && !options.some((o) => o.value === A.model)) options.push({ value: A.model, label: `${shortModel(A.model)} (${modelOf(A.model) ? 'an embedding model' : 'not available'})` });
  return select(options, A.model, (v) => { A.model = v; mark(); if (onChange) onChange(); });
}

/** Reasoning choices for the chosen model (core.js reasoningFor), always including what is stored. */
function reasoningField(A) {
  const s = A.settings;
  const r = reasoningFor(capsOf(A.model));
  const options = [{ value: '', label: `Default (${r.label(S.settings.reasoning)})` }, ...r.options.filter((o) => !o.disabled).map((o) => ({ value: o.value, label: o.label }))];
  if (s.reasoning && !options.some((o) => o.value === s.reasoning)) options.push({ value: s.reasoning, label: `${reasoningFor(null).label(s.reasoning)} (this model uses: ${r.label(s.reasoning)})` });
  return field('Reasoning effort', select(options, s.reasoning || '', (v) => { if (v) s.reasoning = v; else delete s.reasoning; mark(); }), r.why || null);
}

export const tab = {
  id: 'model', label: 'Model', icon: 'tune', shown: (A) => Object.keys(A.settings || {}).length > 0,
  render(A) {
    const s = A.settings;
    const numField = (key, label, attrs, help) => {
      const el = h('input', { type: 'number', value: s[key] ?? '', placeholder: `Default (${S.settings[key]})`, ...attrs });
      el.addEventListener('input', () => { if (el.value === '') delete s[key]; else s[key] = +el.value; mark(); });
      return field(label, el, help);
    };
    const reasoning = h('div');
    const drawReasoning = () => { reasoning.textContent = ''; put(reasoning, reasoningField(A)); };
    drawReasoning();
    return h('div.col.gap16', h('div.card.outlined.col', field('Model', modelSelect(A, drawReasoning), 'A fixed model is always used in chats with this agent, and the model picker is locked there. It loads automatically, on whichever backend it lives.')),
      h('div.card.outlined.col', h('div.title-s', 'Generation settings'), h('div.body-s.muted', 'Leave a field empty to inherit from the model’s preset or the global settings.'),
        h('div.grid3', numField('temperature', 'Temperature', { step: 0.05, min: 0, max: 2 }), numField('top_p', 'Top P', { step: 0.01, min: 0, max: 1 }), numField('top_k', 'Top K', { step: 1, min: 0 }),
          numField('max_tokens', 'Max output tokens', { step: 256, min: 16 }), numField('max_steps', 'Max tool steps per reply', { step: 1, min: 1 }), reasoning)));
  },
};
