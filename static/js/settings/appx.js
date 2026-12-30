// Settings → App & appearance extras: theme presets, custom accent (contrast-checked), density, text size,
// reduced motion, startup animation, language, navigation, onboarding, install, app lock and open at login.
// Theme and the built-in accents are under Appearance, which shows a note when something here overrides them.

import { h, put, icon, api, BOOT, loadCss } from '../core.js';
import { toast, toastError, segmented, switchRow, topDialog } from '../ui.js';
import { t } from '../i18n.js';
import { P, savePrefs, applyAppearance, setAccentHex, openMoreSheet, startTour, openShortcuts, canInstall, promptInstall } from '../app.js';
import { textSize, languageSelect, motionRow, replaySplash } from './looks.js';
import { lockCard } from './lock.js';

const local = !(BOOT.config && BOOT.config.mode === 'server');
const PRESET_SW = {
  default: ['#5847c8', '#e3e0f9', '#131318'], midnight: ['#c7bfff', '#12121c', '#000000'], aurora: ['#006c50', '#cde9dc', '#0f1513'],
  solar: ['#8a4f00', '#fddcbf', '#fff8f3'], contrast: ['#000000', '#ffffff', '#2a1595'],
};

function card(title, ...kids) { return h('div.card.outlined.col', h('div.title-s', title), ...kids); }

function presets() {
  const box = h('div.appx-presets', { role: 'radiogroup', 'aria-label': t('appx.preset') });
  const draw = () => {
    box.textContent = '';
    for (const id of Object.keys(PRESET_SW)) {
      put(box, h('button.appx-preset' + (P.preset === id ? '.on' : ''), { type: 'button', role: 'radio', 'aria-checked': String(P.preset === id), dataset: { preset: id },
        onclick: () => { savePrefs({ preset: id }); applyAppearance(); draw(); } },
      h('span.sw', PRESET_SW[id].map((c) => h('i', { style: { background: c } }))), t('preset.' + id)));
    }
  };
  draw();
  return box;
}

function accent() {
  const input = h('input', { type: 'color', value: P.accent_hex || '#7a66f0', 'aria-label': t('appx.accent') });
  const checks = h('div.appx-checks', { 'aria-live': 'polite' });
  const show = (r) => {
    if (!r) { checks.textContent = ''; return; }
    const min = Math.min(...Object.values(r.checks));
    checks.textContent = t('appx.accent_checked', { ratio: min.toFixed(1) });
  };
  input.addEventListener('change', async () => { try { show(await setAccentHex(input.value)); } catch (e) { toastError(e); } });
  const clear = h('button.btn.small.text', { type: 'button', onclick: async () => { await setAccentHex(''); checks.textContent = ''; } }, icon('contrast'), t('appx.accent_clear'));
  if (P.accent_hex) api('/api/appx/palette?hex=' + encodeURIComponent(P.accent_hex)).then(show).catch(() => {});
  return h('div.col.gap8', h('div.appx-accent', input, clear), checks, h('div.body-s.muted', t('appx.accent_hint')));
}

function launcherCard() {
  const box = h('div');
  api('/api/appx/launcher').then((st) => {
    if (!st.supported) return;
    put(box, card(t('appx.launch'), switchRow(t('appx.launch'), t('appx.launch_hint'), st.enabled, async (v) => {
      try { await api('/api/appx/launcher', 'POST', { enabled: v }); toast(t('appx.saved')); } catch (e) { toastError(e); }
    })));
  }).catch(() => {});
  return box;
}

export const section = {
  id: 'appx', get label() { return t('settings.appx', null, 'App & appearance extras'); }, icon: 'auto_awesome',
  onMode() {},   // the same in both modes; what was typed stays
  render() {
    loadCss('/static/css/appx.css');
    return h('div.col.gap16.appx-settings',
      card(t('appx.preset'), presets()),
      card(t('appx.accent'), accent()),
      card(t('appx.density'), segmented([{ value: 'comfortable', label: t('density.comfortable') }, { value: 'compact', label: t('density.compact') }], P.density,
        (v) => { savePrefs({ density: v }); applyAppearance(); }),
      h('div.title-s', t('appx.font_size')), textSize(),
      motionRow()),
      card(t('appx.splash'), h('div.row.gap8.wrap',
        segmented(['classic', 'constellation', 'warp', 'shooting'].map((v) => ({ value: v, label: t('splash.' + v) })), P.splash, (v) => { savePrefs({ splash: v }); applyAppearance(); }),
        h('button.btn.small.tonal', { type: 'button', onclick: replaySplash }, icon('play_arrow'), t('appx.replay'))),
      h('div.body-s.muted', t('appx.splash_hint'))),
      card(t('appx.language'), languageSelect('appx-lang')),
      card(t('appx.navigation'), h('div.body-s.muted', t('nav.customize_hint')),
        h('div.row.gap8.wrap', h('button.btn.small.tonal', { type: 'button', onclick: () => openMoreSheet(true) }, icon('tune'), t('nav.customize')),
          canInstall() ? h('button.btn.small.tonal', { type: 'button', onclick: promptInstall }, icon('download'), t('pwa.install')) : null)),
      card(t('appx.onboarding'), h('div.row.gap8.wrap',
        h('button.btn.small.tonal', { type: 'button', onclick: () => { topDialog()?.close(); startTour(true); } }, icon('flag'), t('appx.tour')),
        h('button.btn.small.tonal', { type: 'button', onclick: () => import('../tour.js').then((m) => m.openWhatsNew()) }, icon('auto_awesome'), t('appx.whatsnew')),
        h('button.btn.small.tonal', { type: 'button', onclick: openShortcuts }, icon('keyboard'), t('appx.shortcuts')))),
      local ? card(t('appx.lock'), lockCard()) : null,
      local ? launcherCard() : null);
  },
};
