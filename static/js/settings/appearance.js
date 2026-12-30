// Settings → Appearance: theme and accent, and in Simple mode also text size, motion and language, which Advanced
// mode lists under App & appearance extras together with presets, density and the startup animation.

import { h, icon, S, patchSettings, put } from '../core.js';
import { segmented } from '../ui.js';
import { t } from '../i18n.js';
import { P } from '../prefs.js';
import { applyTheme } from '../app.js';
import { openSettings } from '../settings.js';
import { textSize, languageSelect, motionRow, replaySplash } from './looks.js';
import { advancedPart, named, syncAdvanced } from './shell-parts.js';

const ACCENTS = [['aurora', 'Aurora', 'linear-gradient(135deg, #7a66f0 20%, #27c2ae)'], ['nebula', 'Nebula', 'linear-gradient(135deg, #12a594 20%, #3d7fe0)'], ['ember', 'Ember', 'linear-gradient(135deg, #d0552a 20%, #f2a93b)']];

function accents() {
  const row = h('div.accent-row', { role: 'group', 'aria-label': 'Accent' });
  const mark = (id) => [...row.children].forEach((b) => { b.classList.toggle('on', b.dataset.accent === id); b.setAttribute('aria-pressed', String(b.dataset.accent === id)); });
  for (const [id, label, color] of ACCENTS) put(row, h('button.accent', { type: 'button', dataset: { accent: id }, onclick: () => { applyTheme(null, id); patchSettings({ accent: id }); mark(id); } }, h('i', { style: { background: color } }), label));
  mark(document.documentElement.dataset.accent || 'aurora');
  return row;
}

/** What App & appearance extras changes about the look: it can override the theme and accent chosen here. */
function extrasInUse() {
  const used = [P.preset !== 'default' ? `${t('appx.preset')}: ${t('preset.' + P.preset)}` : null, P.accent_hex ? t('appx.accent') : null, P.density === 'compact' ? `${t('appx.density')}: ${t('density.compact')}` : null].filter(Boolean);
  if (!used.length) return null;
  return h('div.card.filled.row.settings-note', icon('palette'), h('div.grow', h('div.title-s', 'Also in use'), h('div.body-s.muted', used.join(' · '))),
    h('button.btn.small.text', { type: 'button', onclick: () => openSettings('appx') }, 'Change'));
}

export const section = {
  id: 'appearance', label: 'Appearance', icon: 'palette', onMode: syncAdvanced,
  render() {
    const theme = localStorage.getItem('astrala.theme') || S.settings.theme || 'auto';
    return h('div.col.gap16',
      extrasInUse(),
      h('div.card.outlined.col', h('div.title-s', 'Theme'),
        named(segmented([{ value: 'auto', label: 'System', icon: 'contrast' }, { value: 'light', label: 'Light', icon: 'light_mode' }, { value: 'dark', label: 'Dark', icon: 'dark_mode' }], theme, (v) => { applyTheme(v); patchSettings({ theme: v }); }), 'Theme'),
        h('div.title-s', 'Accent'), accents()),
      h('div.card.outlined.col.simple-only', h('div.title-s', t('appx.font_size')), textSize(), motionRow()),
      h('div.card.outlined.col.simple-only', h('div.title-s', t('appx.language')), languageSelect('settings-lang')),
      advancedPart(h('div.card.outlined.col', h('div.row', h('div.grow', h('div.title-s', 'Startup animation'), h('div.body-s.muted', 'Plays once per browser session, never with “reduce motion” on, and any click or key skips it.')),
        h('button.btn.small.tonal', { type: 'button', onclick: replaySplash }, icon('play_arrow'), 'Replay')))));
  },
};
