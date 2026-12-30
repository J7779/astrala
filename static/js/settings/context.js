// Settings → Context: when a long chat is summarised to make room.

import { h, S, patchSettings } from '../core.js';
import { switchRow } from '../ui.js';
import { named } from './shell-parts.js';

export const section = {
  id: 'context', label: 'Context', icon: 'compress', onMode() {},   // the same in both modes
  render() {
    const now = Math.round((S.settings.compact_threshold || 0.85) * 100);
    const pct = h('span.label-l', `${now}%`);
    const slider = named(h('input', { type: 'range', min: 50, max: 95, step: 5, value: now, oninput: (e) => { pct.textContent = `${e.target.value}%`; patchSettings({ compact_threshold: +e.target.value / 100 }); } }), 'Compact when the context is this full (percent)');
    return h('div.col.gap16', h('div.card.outlined.col',
      switchRow('Auto-compact', 'When a chat fills its context window past the threshold, summarize the earlier messages and continue from the summary.', S.settings.auto_compact !== false, (v) => patchSettings({ auto_compact: v })),
      h('div.row', h('span.grow', 'Compact when the context is this full'), pct), slider,
      h('div.body-s.muted', 'You can compact any chat by hand from the context meter next to the send button, or with /compact.')));
  },
};
