import { readWifiAdapters } from './wifi-adapters.mjs';
import esbuild from 'esbuild';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const PUBLIC_DIR = path.join(ROOT, 'public');
const DIST_DIR = path.join(ROOT, 'dist');

const slug = process.env.GITHUB_REPOSITORY || 'ravensclawx/webdrc';
if (!/^[\w.-]+\/[\w.-]+$/.test(slug)) throw new Error('Expected GITHUB_REPOSITORY=owner/repo');
const production = process.argv.includes('--minify');

fs.mkdirSync(DIST_DIR, { recursive: true });

// Copy static public assets (index.html, coi-serviceworker.js, firmware/, wasm/) into dist/
fs.cpSync(PUBLIC_DIR, DIST_DIR, { recursive: true });
for (const file of ['LICENSE', 'THIRD_PARTY.md']) {
  fs.copyFileSync(path.join(ROOT, file), path.join(DIST_DIR, file));
}
if (production) {
  for (const name of ['app.css.map', 'app.js.map']) {
    const map = path.join(DIST_DIR, name);
    if (fs.existsSync(map)) fs.unlinkSync(map);
  }
}

// Bundle TypeScript application + CSS into dist/app.js and dist/app.css
await esbuild.build({
  entryPoints: [path.join(ROOT, 'src', 'main.ts')],
  bundle: true,
  define: {
    __WIFI_ADAPTERS__: JSON.stringify(readWifiAdapters()),
    __GITHUB_REPOSITORY__: JSON.stringify(`https://github.com/${slug}`),
  },
  format: 'esm',
  target: ['es2022', 'chrome110', 'safari16', 'firefox115'],
  minify: production,
  sourcemap: !production,
  outfile: path.join(DIST_DIR, 'app.js'),
  loader: { '.css': 'css' },
});

// Add .nojekyll so GitHub Pages serves everything cleanly
fs.writeFileSync(path.join(DIST_DIR, '.nojekyll'), '');

console.log('[build:web] Built static site into dist/');
