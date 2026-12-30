// Settings → Generation: the model and reasoning new chats start with, the default system prompt, sampling defaults
// and how long models stay in memory.

import { h, S, patchSettings, defaultModel, shortModel } from '../core.js';
import { select, field, switchRow } from '../ui.js';
import { advancedSetting, numberSetting, syncAdvanced } from './shell-parts.js';

const EFFORTS = [{ value: 'off', label: 'Off' }, { value: 'low', label: 'Low' }, { value: 'medium', label: 'Medium' }, { value: 'high', label: 'High' }, { value: 'xhigh', label: 'Extra high' }, { value: 'max', label: 'Max' }];
const UNLOAD = [{ value: '5', label: 'Right after each reply (default)' }, { value: '60', label: 'After 1 minute' }, { value: '300', label: 'After 5 minutes' }, { value: '900', label: 'After 15 minutes' }, { value: '3600', label: 'After 60 minutes' }, { value: '0', label: 'Never' }];

function modelCard() {
  // model for new chats: every conversation keeps its own afterwards
  const models = S.models.filter((m) => !m.embedding && !m.missing);
  const saved = S.settings.default_model || '';
  const auto = defaultModel();
  const options = [{ value: '', label: `No preference${!saved && auto ? ` (now ${shortModel(auto)})` : ''}` }, ...models.map((m) => ({ value: m.id, label: `${m.provider_label} · ${m.label}` }))];
  if (saved && !models.some((m) => m.id === saved)) options.push({ value: saved, label: `${shortModel(saved)} (not available now)` });
  return h('div.card.outlined.col.gap16',
    field('Default model for new chats', select(options, saved, (v) => patchSettings({ default_model: v })),
      'A new conversation starts with this model. Each conversation then keeps its own: change it from the model picker in the chat.'),
    field('Reasoning effort', select(EFFORTS, S.settings.reasoning, (v) => patchSettings({ reasoning: v })),
      'How long a model thinks before it answers. Each model gets the nearest thing it supports.'));
}

function promptCard() {
  const text = h('textarea', { rows: 7 });
  text.value = S.settings.system_prompt || '';
  text.addEventListener('input', () => patchSettings({ system_prompt: text.value }));
  return h('div.card.outlined.col', field('Default system prompt', text, 'Used by ordinary chat. A model preset, an agent, or a single chat can each override it.'));
}

function samplingCard() {
  const number = (label, key, attrs) => advancedSetting(field(label, numberSetting(key, attrs)), key);
  return advancedSetting(h('div.card.outlined.col', h('div.title-s', 'Sampling defaults'), h('div.body-s.muted', 'A model’s startup settings and an agent’s settings take precedence over these.'),
    h('div.grid3', number('Temperature', 'temperature', { step: 0.05, min: 0, max: 2 }), number('Top P', 'top_p', { step: 0.01, min: 0, max: 1 }), number('Top K', 'top_k', { step: 1, min: 0 }),
      number('Max output tokens', 'max_tokens', { step: 256, min: 64 }), number('Max tool steps per reply', 'max_steps', { step: 1, min: 1 }))),
  'temperature', 'top_p', 'top_k', 'max_tokens', 'max_steps');
}

function memoryCard() {
  return h('div.card.outlined.col', h('div.title-s', 'Memory'),
    h('div.body-s.muted', 'Astrala loads the model a conversation needs and frees its memory afterwards, so several conversations can use different models.'),
    h('div.grid2',
      field('Unload models', select(UNLOAD, String(S.settings.idle_unload_seconds ?? 5), (v) => patchSettings({ idle_unload_seconds: +v })),
        'How long a model stays in memory after its last reply. It loads again on your next message. A model’s startup settings can override this.'),
      advancedSetting(field('Memory budget (GB)', numberSetting('memory_budget_gb', { min: 0, step: 1 }, (v) => v >= 0),
        '0 keeps one local model in memory at a time. With a budget, several local models can stay loaded together while their combined size fits; the least recently used leaves first.'), 'memory_budget_gb')),
    advancedSetting(switchRow('Load a chat’s model when I open the chat', 'Opening a conversation starts loading its model so the first reply comes sooner. It is skipped while another model is busy. Off: the model loads when you send a message.',
      S.settings.preload_on_open !== false, (v) => patchSettings({ preload_on_open: v })), 'preload_on_open'));
}

export const section = {
  id: 'generation', label: 'Generation', icon: 'tune', onMode: syncAdvanced,
  render: () => h('div.col.gap16', modelCard(), promptCard(), samplingCard(), memoryCard()),
};
