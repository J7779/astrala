// Astrala service worker (served at /sw.js by astrala/features/appx.py, which fills in the version).
// Rules:
//  - Only static shell assets (/static/js, css, brand, locales, fonts, the manifest) are ever cached, network-first,
//    so an update is picked up on the next load and the cache is only a fallback when the server is unreachable.
//  - The HTML shell (/) and every other page are never cached (they carry the signed-in user's state):
//    navigations go to the network, and only when that fails is the offline page shown.
//  - API responses (/api/, /v1/, /ollama, /auth/) and user content are never touched: no respondWith at all.
//  - Cache names carry the version; activation deletes every other astrala-shell-* cache.
const VERSION = '__ASTRALA_SW_VERSION__';
const CACHE = `astrala-shell-${VERSION}`;
const OFFLINE = '/static/offline.html';
const PRECACHE = [OFFLINE, '/static/brand/icon.svg', '/static/css/tokens.css'];
const SHELL = /^\/static\/(js|css|brand|locales|vendor\/fonts)\/|^\/static\/manifest\.webmanifest$/;

self.addEventListener('install', (event) => {
  event.waitUntil(caches.open(CACHE).then((c) => c.addAll(PRECACHE)).then(() => self.skipWaiting()));
});

self.addEventListener('activate', (event) => {
  event.waitUntil(caches.keys()
    .then((keys) => Promise.all(keys.filter((k) => k.startsWith('astrala-shell-') && k !== CACHE).map((k) => caches.delete(k))))
    .then(() => self.clients.claim()));
});

self.addEventListener('fetch', (event) => {
  const req = event.request;
  if (req.method !== 'GET') return;
  const url = new URL(req.url);
  if (url.origin !== self.location.origin) return;
  if (req.mode === 'navigate') {
    // Never cached; the offline page only when the server cannot be reached at all.
    event.respondWith(fetch(req).catch(() => caches.match(OFFLINE)));
    return;
  }
  if (!SHELL.test(url.pathname) || url.search) return;   // /api/ and everything else: not ours
  event.respondWith(fetch(req).then((res) => {
    if (res.ok && res.type === 'basic') {
      const copy = res.clone();
      caches.open(CACHE).then((c) => c.put(req, copy)).catch(() => {});
    }
    return res;
  }).catch(() => caches.match(req).then((hit) => hit || Response.error())));
});
