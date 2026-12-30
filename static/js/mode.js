// Simple and Advanced mode. Simple (the default) shows what most people need; Advanced (Settings → Advanced mode)
// shows every control Astrala has. The rules every page follows:
//   - the mode only decides what is SHOWN: it never changes, resets or ignores a stored setting;
//   - a hidden control whose value differs from its default stays visible (`force`), so nothing acts unseen;
//   - permission modes, approvals, security and data-loss notices are never hidden;
//   - links, commands and shortcuts to an advanced page or section keep working in Simple mode.

import { emit } from './core.js';
import { P, savePrefs } from './prefs.js';

export const isAdvanced = () => P.advanced === true;

/** Show the mode on <html data-mode>, which css/tokens.css uses for `.adv-only` and `.simple-only`. */
export function applyMode() { document.documentElement.dataset.mode = isAdvanced() ? 'advanced' : 'simple'; }

/** Switch modes. Open views redraw on the 'mode' event: on('mode', (advanced) => …). */
export function setAdvanced(value) {
  if (isAdvanced() === !!value) return;
  savePrefs({ advanced: !!value });
  applyMode();
  emit('mode', isAdvanced());
}

/** Build something only in Advanced mode: advancedOnly(() => h('div', …)). `force` shows it in Simple mode too. */
export const advancedOnly = (build, force = false) => (isAdvanced() || force ? build() : null);
