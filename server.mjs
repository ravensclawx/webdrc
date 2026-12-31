// Local static development server for WebDRC.
// Serves dist/ with Cross-Origin Isolation headers (COOP/COEP for SharedArrayBuffer)
// and provides a stateless /nus/<titleId>/<file> pass-through to Nintendo's public NUS CDN.
import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.dirname(fileURLToPath(import.meta.url));
const DIST = path.join(ROOT, 'dist');
const PORT = Number(process.env.PORT || 8090);

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'application/javascript; charset=utf-8',
  '.mjs': 'application/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.wasm': 'application/wasm',
  '.json': 'application/json; charset=utf-8',
  '.bin': 'application/octet-stream',
  '.md': 'text/plain; charset=utf-8',
  '.txt': 'text/plain; charset=utf-8',
  '.svg': 'image/svg+xml',
  '.png': 'image/png',
};

const ALLOWED_TIDS = new Set([
  '0005001010043000',
  '0005001010043100',
  '0005001010043200',
  '0005001010044000',
  '0005001010044100',
  '0005001010044200',
]);

function proxyNus(req, res, pathname) {
  const parts = pathname.replace(/^\/nus\/?/, '').split('/').filter(Boolean);
  if (parts.length !== 2 || !ALLOWED_TIDS.has(parts[0].toLowerCase()) || !/^[a-zA-Z0-9._-]+$/.test(parts[1])) {
    res.writeHead(404, { 'Content-Type': 'text/plain' });
    res.end('Not Found');
    return;
  }
  const upstreamUrl = `http://ccs.cdn.c.shop.nintendowifi.net/ccs/download/${parts[0]}/${parts[1]}`;
  const upReq = http.get(upstreamUrl, (upRes) => {
    const headers = {
      'Content-Type': upRes.headers['content-type'] || 'application/octet-stream',
      'Access-Control-Allow-Origin': '*',
      'Cross-Origin-Resource-Policy': 'same-origin',
    };
    if (upRes.headers['content-length']) {
      headers['Content-Length'] = upRes.headers['content-length'];
    }
    res.writeHead(upRes.statusCode || 502, headers);
    upRes.pipe(res);
  });
  upReq.on('error', (err) => {
    if (!res.headersSent) {
      res.writeHead(502, { 'Content-Type': 'text/plain' });
      res.end(`NUS upstream error: ${err.message}`);
    }
  });
}

const server = http.createServer((req, res) => {
  const url = new URL(req.url || '/', `http://127.0.0.1:${PORT}`);
  let pathname;
  try {
    pathname = decodeURIComponent(url.pathname);
    if (pathname.includes('\0')) throw new URIError();
  } catch {
    res.writeHead(400).end();
    return;
  }

  if (pathname.startsWith('/nus/')) {
    proxyNus(req, res, pathname);
    return;
  }

  let filePath = path.join(DIST, pathname === '/' ? 'index.html' : pathname);
  if (!filePath.startsWith(DIST + path.sep)) {
    res.writeHead(403);
    res.end('Forbidden');
    return;
  }
  if (!fs.existsSync(filePath) || fs.statSync(filePath).isDirectory()) {
    filePath = path.join(DIST, 'index.html');
  }
  const ext = path.extname(filePath).toLowerCase();
  res.writeHead(200, {
    'Content-Type': MIME[ext] || 'application/octet-stream',
    'Cross-Origin-Opener-Policy': 'same-origin',
    'Cross-Origin-Embedder-Policy': 'require-corp',
    'Cross-Origin-Resource-Policy': 'same-origin',
    'Cache-Control': 'no-cache',
  });
  fs.createReadStream(filePath).pipe(res);
});

server.listen(PORT, '127.0.0.1', () => {
  console.log(`WebDRC running at http://127.0.0.1:${PORT}/`);
});
