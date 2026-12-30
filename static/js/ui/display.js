// Things that only show something: progress bars, avatars, capability chips and empty states.

import { h, icon, clamp, num, ctxShort } from '../core.js';

/** `fraction` 0 to 1, or null while the end is unknown. `label` names the bar for screen readers. */
export function progress(fraction, cls = '', label = 'Progress') {
  const bar = h('div.linear' + (cls ? '.' + cls : '') + (fraction == null ? '.indeterminate' : ''), { role: 'progressbar', 'aria-label': label, 'aria-valuemin': '0', 'aria-valuemax': '100' }, h('i'));
  bar.set = (f) => {
    const pct = f == null ? null : clamp(f, 0, 1) * 100;
    bar.classList.toggle('indeterminate', f == null); bar.firstChild.style.width = pct == null ? '' : `${pct}%`;
    if (Number.isFinite(pct)) bar.setAttribute('aria-valuenow', String(Math.round(pct))); else bar.removeAttribute('aria-valuenow');
  };
  bar.set(fraction);
  return bar;
}
export function avatar(agent, size = '') {
  const a = agent || {};
  return h('span.avatar' + (size ? '.' + size : ''), { style: { background: a.color || 'var(--primary)' } }, icon(a.icon || 'smart_toy', 'fill'));
}
/** Small chips for what a model can do, from its `capabilities`. Unknown (null) and missing abilities get no chip. */
export function capChips(caps) {
  if (!caps) return [];
  const r = caps.reasoning || {};
  const chip = (ic, label, title) => h('span.chip.small.static.cap', { title }, ic ? icon(ic) : null, label);
  const levels = (r.levels || []).map((lv) => (lv === 'none' ? 'off' : lv)).join(', ');
  const think = !r.supported ? null : r.mode === 'always' ? 'Thinking: always on, it cannot be switched off' : r.mode === 'effort' ? `Thinking: levels ${levels || 'low, medium, high'}` : 'Thinking: can be switched on or off';
  return [think ? chip('psychology', 'Thinking', think) : null,
    caps.tools === true ? chip('build', 'Tools', 'Can call tools') : null,
    caps.vision === true ? chip('visibility', 'Vision', 'Can read images') : null,
    caps.audio === true ? chip('mic', 'Audio', 'Can listen to audio') : null,
    caps.context_max ? chip('', ctxShort(caps.context_max), `Context window: up to ${num(caps.context_max)} tokens${caps.context_default && caps.context_default !== caps.context_max ? ` (${num(caps.context_default)} by default)` : ''}`) : null,
  ].filter(Boolean);
}
export function emptyState(iconName, title, text, action) {
  return h('div.empty', icon(iconName), h('div.title-m', { style: { color: 'var(--on-surface)' } }, title), text ? h('div.body-m', { style: { maxWidth: '46ch' } }, text) : null, action || null);
}
