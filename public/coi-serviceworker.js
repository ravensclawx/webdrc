// Minimal Cross-Origin Isolation Service Worker for static hosting (GitHub Pages).
// Injects COOP + COEP headers client-side so SharedArrayBuffer & Emscripten pthreads
// work out-of-the-box on static hosts that cannot configure custom HTTP response headers.
/* eslint-disable no-restricted-globals */

if (typeof window === 'undefined') {
  self.addEventListener('install', () => {
    self.skipWaiting();
  });

  self.addEventListener('activate', (event) => {
    event.waitUntil(self.clients.claim());
  });

  self.addEventListener('fetch', (event) => {
    const req = event.request;
    if (req.cache === 'only-if-cached' && req.mode !== 'same-origin') return;
    // Only decorate same-origin resources; leave external CORS fetches (like NUS relays) untouched.
    const url = new URL(req.url);
    if (url.origin !== self.location.origin) return;

    event.respondWith(
      fetch(req)
        .then((response) => {
          if (response.status === 0) return response;
          const headers = new Headers(response.headers);
          headers.set('Cross-Origin-Embedder-Policy', 'require-corp');
          headers.set('Cross-Origin-Opener-Policy', 'same-origin');
          headers.set('Cross-Origin-Resource-Policy', 'same-origin');
          return new Response(response.body, {
            status: response.status,
            statusText: response.statusText,
            headers,
          });
        })
        .catch((err) => {
          console.error('[coi-sw] fetch failed:', err);
          throw err;
        }),
    );
  });
} else {
  (async () => {
    if (window.crossOriginIsolated) return;
    if (!('serviceWorker' in navigator)) return;
    try {
      const reg = await navigator.serviceWorker.register(new URL('./coi-serviceworker.js', window.location.href));
      if (reg.active && !navigator.serviceWorker.controller) {
        window.location.reload();
      } else if (!navigator.serviceWorker.controller) {
        navigator.serviceWorker.addEventListener('controllerchange', () => {
          window.location.reload();
        });
      }
    } catch (err) {
      console.warn('[coi-sw] registration skipped:', err);
    }
  })();
}
