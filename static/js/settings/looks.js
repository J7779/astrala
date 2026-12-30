// Appearance controls used by two Settings sections: Appearance (Simple mode) and App & appearance extras.

import { h, icon, loadCss } from '../core.js';
import { select, switchRow } from '../ui.js';
import { t, LANGS, setLanguage, browserLanguage } from '../i18n.js';
import { P, savePrefs, flushPrefs } from '../prefs.js';
import { applyAppearance } from '../app.js';

export function textSize() {
  loadCss('/static/css/appx.css');
  const out = h('span.mono', `${Math.round((P.font_scale || 1) * 100)}%`);
  const r = h('input', { type: 'range', min: '85', max: '130', step: '5', value: String(Math.round((P.font_scale || 1) * 100)), 'aria-label': t('appx.font_size') });
  r.addEventListener('input', () => { out.textContent = `${r.value}%`; savePrefs({ font_scale: +r.value / 100 }); applyAppearance(); });
  return h('div.appx-range', icon('remove', 's20'), r, icon('add', 's20'), out);
}

export function languageSelect(id) {
  const auto = LANGS.find((l) => l[0] === browserLanguage());
  const opts = [{ value: '', label: t('appx.lang_auto', { lang: auto ? auto[1] : 'English' }) }, ...LANGS.map(([v, label]) => ({ value: v, label }))];
  const sel = select(opts, P.lang || '', async (v) => { savePrefs({ lang: v }); flushPrefs(); await setLanguage(v); const { redrawSettings } = await import('../settings.js'); redrawSettings(); }, 'input');
  sel.setAttribute('aria-label', t('appx.language'));
  sel.id = id;
  return sel;
}

export const motionRow = () => switchRow(t('appx.motion'), t('appx.motion_hint'), P.motion === 'reduce', (v) => { savePrefs({ motion: v ? 'reduce' : 'system' }); applyAppearance(); });

export const replaySplash = () => { sessionStorage.removeItem('astrala.splash'); location.reload(); };
