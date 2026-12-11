// Runs before first paint: apply the saved theme so there is no flash, and decide whether
// to show the startup animation (once per browser session, never with reduced motion).
// The animation itself is pure CSS and hides itself after 1.5 s; this file also lets a click,
// key or tap skip it and removes the node afterwards, so it works even if the app fails to boot.
(function () {
  var root = document.documentElement;
  try {
    // One-time carry-over of settings saved under the pre-3.0 name.
    if (!localStorage.getItem('astrala.migrated')) {
      for (var i = localStorage.length - 1; i >= 0; i--) {
        var k = localStorage.key(i);
        if (k && k.indexOf('orrery.') === 0 && localStorage.getItem('astrala.' + k.slice(7)) === null) localStorage.setItem('astrala.' + k.slice(7), localStorage.getItem(k));
      }
      localStorage.setItem('astrala.migrated', '1');
    }
    var theme = localStorage.getItem('astrala.theme') || 'auto';
    var accent = localStorage.getItem('astrala.accent') || 'aurora';
    if (accent === 'orbit') { accent = 'aurora'; localStorage.setItem('astrala.accent', accent); } // the default accent's pre-3.0 name
    var dark = theme === 'dark' || (theme === 'auto' && matchMedia('(prefers-color-scheme: dark)').matches);
    root.dataset.theme = dark ? 'dark' : 'light';
    root.dataset.accent = accent;
    var reduce = matchMedia('(prefers-reduced-motion: reduce)').matches;
    if (sessionStorage.getItem('astrala.splash') || reduce || /[?&]nosplash/.test(location.search)) root.classList.add('no-splash');
    sessionStorage.setItem('astrala.splash', '1');
  } catch (e) { root.dataset.theme = 'light'; root.classList.add('no-splash'); }

  var events = ['pointerdown', 'keydown'];
  function splash() { return document.getElementById('splash'); }
  function done() {
    var s = splash();
    if (s) s.remove();
    events.forEach(function (e) { removeEventListener(e, skip, true); });
    document.removeEventListener('animationend', ended);
  }
  function ended(e) { if (e.target === splash()) done(); }
  // Skipping jumps the splash's own fade-out to its start, so it still leaves smoothly.
  function skip() {
    var s = splash();
    if (!s) { root.classList.add('no-splash'); return; }
    try {
      s.getAnimations().forEach(function (a) {
        var delay = a.effect.getComputedTiming().delay;
        if (a.currentTime < delay) a.currentTime = delay;
      });
    } catch (e) { done(); }
  }
  if (root.classList.contains('no-splash')) {
    document.addEventListener('DOMContentLoaded', done);
  } else {
    events.forEach(function (e) { addEventListener(e, skip, true); });
    document.addEventListener('animationend', ended);
    setTimeout(done, 2500); // backstop: the stylesheet did not load or animations are unavailable
  }
})();
