// Building blocks shared by the Settings sections: server defaults, number inputs and controls that Simple mode hides.

import { S, h, patchSettings } from '../core.js';

/** Mirrors default_settings() in cpp/src/app/store.cpp, for the keys whose controls Simple mode can hide. */
const DEFAULTS = { temperature: 1, top_p: 0.95, top_k: 20, max_tokens: 8192, max_steps: 30, memory_budget_gb: 0, preload_on_open: true,
  auto_compact: true, compact_threshold: 0.85, download_dir: '', load_rules: true, subagents_enabled: true, subagent_parallel: 0, subagent_context: 0, offline: false,
  media_stt_model: '', media_image_model: '' };
/** Does this setting differ from the server's default? */
export const changed = (key) => S.settings[key] != null && S.settings[key] !== DEFAULTS[key];

const inUse = new WeakMap();
const sync = (node) => node.classList.toggle('adv-only', !(inUse.get(node) && inUse.get(node)()));
/** Show a control only in Advanced mode, unless `used()` says that its value matters now. CSS hides it, so what was
 *  typed survives a mode change; syncAdvanced() (a section's onMode) asks used() again. */
export function advancedPart(node, used = null) {
  inUse.set(node, used);
  node.dataset.advPart = '';
  sync(node);
  return node;
}
export function syncAdvanced(root) { for (const node of root.querySelectorAll('[data-adv-part]')) sync(node); }
/** advancedPart() for controls of server settings: they stay visible while one of `keys` is not at its default. */
export const advancedSetting = (node, ...keys) => advancedPart(node, () => keys.some(changed));

/** A number input that saves the setting `key` as it changes. */
export function numberSetting(key, attrs = {}, valid = () => true) {
  const el = h('input', { type: 'number', value: S.settings[key] ?? '', ...attrs });
  el.addEventListener('input', () => { if (el.value !== '' && !Number.isNaN(+el.value) && valid(+el.value)) patchSettings({ [key]: +el.value }); });
  return el;
}
/** Give a control that has no visible label element an accessible name. */
export function named(node, name) { node.setAttribute('aria-label', name); return node; }
