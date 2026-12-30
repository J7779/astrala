// Theme (light / dark / auto), accents and the other appearance preferences, applied to <html>.
// boot.js and appx-boot.js apply the cached values before first paint; this module is the running app's copy.
// Emits 'theme' after a theme or accent change and 'appearance' after any appearance preference was applied.

import { $, api, emit, patchSettings } from '../core.js';
import { P, savePrefs } from '../prefs.js';
import { applyMode } from '../mode.js';

export const ACCENTS = ['aurora', 'nebula', 'ember'];
const systemDark = matchMedia('(prefers-color-scheme: dark)');

export function applyTheme(theme, accent) {
  const root = document.documentElement;
  if (theme) {
    try { localStorage.setItem('astrala.theme', theme); } catch {}
    const dark = theme === 'dark' || (theme === 'auto' && systemDark.matches);
    root.dataset.theme = dark ? 'dark' : 'light';
  }
  if (accent) {
    if (!ACCENTS.includes(accent)) accent = 'aurora'; // includes “orbit”, the default accent's pre-3.0 name
    try { localStorage.setItem('astrala.accent', accent); } catch {}
    root.dataset.accent = accent;
    if (P.accent_hex) savePrefs({ accent_hex: '' });   // choosing a built-in accent replaces a custom one
  }
  // a preset can fix the mode (Midnight is always dark, Solar always light)
  if (P.preset === 'midnight') root.dataset.theme = 'dark';
  if (P.preset === 'solar') root.dataset.theme = 'light';
  paintAccent();
  const dark = root.dataset.theme === 'dark';
  const btn = $('#rail-theme .ms');
  if (btn) btn.textContent = dark ? 'light_mode' : 'dark_mode';
  const meta = $('meta[name=theme-color]');
  if (meta) meta.content = dark ? '#131318' : '#fcf8ff';
  emit('theme');
}
export function toggleTheme() {
  const next = document.documentElement.dataset.theme === 'dark' ? 'light' : 'dark';
  applyTheme(next);
  patchSettings({ theme: next });
}
systemDark.addEventListener('change', () => {
  if ((localStorage.getItem('astrala.theme') || 'auto') === 'auto') applyTheme('auto');
});

const ACCENT_VARS = ['--primary', '--on-primary', '--primary-container', '--on-primary-container', '--secondary', '--on-secondary',
  '--secondary-container', '--on-secondary-container', '--inverse-primary', '--chart-1'];
function paintAccent() {
  const root = document.documentElement;
  for (const v of ACCENT_VARS) root.style.removeProperty(v);
  const pal = P.accent_hex && P.palette && P.palette[root.dataset.theme === 'dark' ? 'dark' : 'light'];
  if (pal) { root.dataset.accent = 'custom'; for (const v of ACCENT_VARS) if (pal[v]) root.style.setProperty(v, pal[v]); }
  else if (root.dataset.accent === 'custom') root.dataset.accent = localStorage.getItem('astrala.accent') || 'aurora';
}
/** Apply appearance preferences to <html> (presets and accents are pure token overrides: static/css/appx.css). */
export function applyAppearance() {
  const root = document.documentElement;
  if (P.preset && P.preset !== 'default') root.dataset.preset = P.preset; else delete root.dataset.preset;
  if (P.density === 'compact') root.dataset.density = 'compact'; else delete root.dataset.density;
  if (P.font_scale && +P.font_scale !== 1) root.style.setProperty('--font-scale', String(P.font_scale)); else root.style.removeProperty('--font-scale');
  applyMode();
  if (P.motion === 'reduce') root.dataset.motion = 'reduce'; else delete root.dataset.motion;
  if (P.splash && P.splash !== 'classic') root.dataset.splash = P.splash; else delete root.dataset.splash;
  applyTheme(localStorage.getItem('astrala.theme') || 'auto');
  emit('appearance');
}
/** Set a custom accent colour ('' to go back to the preset's): the server builds a contrast-checked palette. */
export async function setAccentHex(hex) {
  if (!hex) { savePrefs({ accent_hex: '', palette: null }); applyTheme(); return; }
  const r = await api('/api/appx/palette?hex=' + encodeURIComponent(hex));
  savePrefs({ accent_hex: hex, palette: r.palette });
  applyTheme();
  return r;
}
