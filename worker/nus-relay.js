// Stateless Cloudflare Worker CORS + HTTPS pass-through for Nintendo's public NUS CDN.
// Deploy on Cloudflare Workers free tier (wrangler deploy) to let a static GitHub Pages
// deployment fetch Nintendo's official Wii U GamePad firmware directly from the browser.
//
// Security & privacy:
// - Never receives your Wii U Common Key (decryption happens 100% in your browser via WebCrypto).
// - Never stores or redistributes any Nintendo files.
// - Restricts requests strictly to the 6 Wii U GamePad firmware & language title IDs.

const ALLOWED_TIDS = new Set([
  '0005001010043000', // JPN GamePad Firmware
  '0005001010043100', // USA GamePad Firmware
  '0005001010043200', // EUR GamePad Firmware
  '0005001010044000', // JPN GamePad Language
  '0005001010044100', // USA GamePad Language
  '0005001010044200', // EUR GamePad Language
]);

const CORS_HEADERS = {
  'Access-Control-Allow-Origin': '*',
  'Access-Control-Allow-Methods': 'GET, HEAD, OPTIONS',
  'Access-Control-Allow-Headers': 'Content-Type',
};

export default {
  async fetch(request) {
    if (request.method === 'OPTIONS') {
      return new Response(null, { status: 204, headers: CORS_HEADERS });
    }
    if (request.method !== 'GET' && request.method !== 'HEAD') {
      return new Response('Method Not Allowed', { status: 405, headers: CORS_HEADERS });
    }

    const url = new URL(request.url);
    const parts = url.pathname.replace(/^\/+|\/+$/g, '').split('/');
    // Expect /<titleId>/<file> (e.g. /0005001010043100/tmd.6412)
    if (parts.length !== 2 || !ALLOWED_TIDS.has(parts[0].toLowerCase()) || !/^(?:tmd(?:\.\d+)?|cetk|[a-f0-9]{8})$/i.test(parts[1])) {
      return new Response('Not Found', { status: 404, headers: CORS_HEADERS });
    }

    const upstream = `http://ccs.cdn.c.shop.nintendowifi.net/ccs/download/${parts[0]}/${parts[1]}`;
    let resp;
    try {
      resp = await fetch(upstream, { method: request.method, redirect: 'manual' });
    } catch {
      return new Response('Firmware server unavailable', { status: 502, headers: CORS_HEADERS });
    }
    if (resp.status >= 300 && resp.status < 400) {
      return new Response('Unexpected redirect', { status: 502, headers: CORS_HEADERS });
    }
    const headers = new Headers(resp.headers);
    for (const [k, v] of Object.entries(CORS_HEADERS)) headers.set(k, v);
    headers.set('Cross-Origin-Resource-Policy', 'cross-origin');

    return new Response(resp.body, {
      status: resp.status,
      statusText: resp.statusText,
      headers,
    });
  },
};
