// Settings → App & appearance extras: theme presets, custom accent (contrast-checked), density, text size,
// reduced motion, startup animation, language, navigation, onboarding, install, app lock and open at login.

import { h, put, icon, api, BOOT, loadCss } from '../core.js';
import { toast, toastError, segmented, select, switchRow, field, topDialog } from '../ui.js';
import { t, LANGS, setLanguage, browserLanguage } from '../i18n.js';
import { P, savePrefs, flushPrefs, applyAppearance, setAccentHex, openMoreSheet, startTour, openShortcuts, canInstall, promptInstall, refreshLock } from '../app.js';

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

function sizeRange() {
  const out = h('span.mono', `${Math.round((P.font_scale || 1) * 100)}%`);
  const r = h('input', { type: 'range', min: '85', max: '130', step: '5', value: String(Math.round((P.font_scale || 1) * 100)), 'aria-label': t('appx.font_size') });
  r.addEventListener('input', () => { out.textContent = `${r.value}%`; savePrefs({ font_scale: +r.value / 100 }); applyAppearance(); });
  return h('div.appx-range', icon('remove', 's20'), r, icon('add', 's20'), out);
}

function language() {
  const auto = LANGS.find((l) => l[0] === browserLanguage());
  const opts = [{ value: '', label: t('appx.lang_auto', { lang: auto ? auto[1] : 'English' }) }, ...LANGS.map(([v, label]) => ({ value: v, label }))];
  const sel = select(opts, P.lang || '', async (v) => { savePrefs({ lang: v }); flushPrefs(); await setLanguage(v); const { redrawSettings } = await import('../settings.js'); redrawSettings(); }, 'input');
  sel.setAttribute('aria-label', t('appx.language'));
  sel.id = 'appx-lang';
  return sel;
}

function lockCard() {
  const box = h('div.col.gap8');
  const draw = async () => {
    const st = await refreshLock();
    box.textContent = '';
    const cur = h('input.input', { type: 'password', autocomplete: 'current-password', placeholder: t('lock.current') });
    const pw = h('input.input', { type: 'password', autocomplete: 'new-password', placeholder: t('lock.passphrase') });
    const idle = h('input.input', { type: 'number', min: '0', max: '1440', value: String(st.idle_minutes ?? 15) });
    let onStart = st.on_start !== false;
    const save = async (patch) => {
      try {
        await api('/api/appx/lock', 'PUT', { ...(st.enabled ? { current: cur.value } : {}), ...patch });
        toast(t('appx.saved')); draw();
      } catch (e) { toastError(e); }
    };
    put(box, h('div.body-s.muted', t('lock.hint')),
      st.enabled ? field(t('lock.current'), cur) : null,
      field(st.enabled ? t('lock.new_passphrase') : t('lock.passphrase'), pw),
      field(t('lock.idle'), idle),
      switchRow(t('lock.on_start'), null, onStart, (v) => { onStart = v; }),
      h('div.row.gap8.wrap',
        h('button.btn.small.filled', { type: 'button', onclick: () => save({ enabled: true, idle_minutes: +idle.value || 0, on_start: onStart, ...(pw.value ? { passphrase: pw.value } : {}) }) },
          icon('lock'), t(st.enabled ? 'lock.save' : 'lock.enable')),
        st.enabled ? h('button.btn.small.text', { type: 'button', onclick: () => save({ enabled: false }) }, t('lock.disable')) : null,
        st.enabled ? h('button.btn.small.tonal', { type: 'button', onclick: async () => { await api('/api/appx/lock/lock', 'POST'); location.assign('/lock'); } }, icon('lock'), t('lock.lock_now')) : null));
  };
  draw().catch(() => put(box, h('div.body-s.muted', '—')));
  return box;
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
  render() {
    loadCss('/static/css/appx.css');
    return h('div.col.gap16.appx-settings',
      card(t('appx.preset'), presets()),
      card(t('appx.accent'), accent()),
      card(t('appx.density'), segmented([{ value: 'comfortable', label: t('density.comfortable') }, { value: 'compact', label: t('density.compact') }], P.density,
        (v) => { savePrefs({ density: v }); applyAppearance(); }),
      h('div.title-s', t('appx.font_size')), sizeRange(),
      switchRow(t('appx.motion'), t('appx.motion_hint'), P.motion === 'reduce', (v) => { savePrefs({ motion: v ? 'reduce' : 'system' }); applyAppearance(); })),
      card(t('appx.splash'), h('div.row.gap8.wrap',
        segmented(['classic', 'constellation', 'warp', 'shooting'].map((v) => ({ value: v, label: t('splash.' + v) })), P.splash, (v) => { savePrefs({ splash: v }); applyAppearance(); }),
        h('button.btn.small.tonal', { type: 'button', onclick: () => { sessionStorage.removeItem('astrala.splash'); location.reload(); } }, icon('play_arrow'), t('appx.replay'))),
      h('div.body-s.muted', t('appx.splash_hint'))),
      card(t('appx.language'), language()),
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
