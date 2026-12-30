// Runs before first paint, right after boot.js: applies this browser's cached appearance preferences
// (theme preset, custom accent palette, density, font size, reduced motion, splash variant, language direction)
// so there is no flash. The source of truth is the account's preferences (/api/appx/prefs, applied by shell/theme.js,
// which refreshes this cache). Classic script on purpose: the page CSP allows same-origin scripts.
(function () {
  var root = document.documentElement;
  try {
    var p = JSON.parse(localStorage.getItem('astrala.appx') || '{}');
    if (p.preset && p.preset !== 'default') root.dataset.preset = p.preset;
    if (p.preset === 'midnight') root.dataset.theme = 'dark';
    if (p.preset === 'solar') root.dataset.theme = 'light';
    root.dataset.mode = p.advanced === true ? 'advanced' : 'simple';
    if (p.density === 'compact') root.dataset.density = 'compact';
    if (p.font_scale && p.font_scale !== 1) root.style.setProperty('--font-scale', String(p.font_scale));
    if (p.motion === 'reduce') { root.dataset.motion = 'reduce'; root.classList.add('no-splash'); }
    if (p.splash && p.splash !== 'classic') root.dataset.splash = p.splash;
    var pal = p.palette && p.palette[root.dataset.theme === 'dark' ? 'dark' : 'light'];
    if (pal) { root.dataset.accent = 'custom'; for (var k in pal) if (/^--[a-z0-9-]+$/.test(k) && /^#[0-9a-f]{6}$/i.test(pal[k])) root.style.setProperty(k, pal[k]); }
    var lang = localStorage.getItem('astrala.lang');
    if (lang) { root.lang = lang; root.dir = /^(ar|he|fa|ur)\b/.test(lang) ? 'rtl' : 'ltr'; }
  } catch (e) { /* defaults */ }
})();
