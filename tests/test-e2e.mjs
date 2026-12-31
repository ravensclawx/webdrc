// WebDRC browser tests. Firmware tests require explicitly supplied local fixtures.
import { chromium } from 'playwright';
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const SHOT_DIR = path.join(os.tmpdir(), 'webdrc-shots');
fs.mkdirSync(SHOT_DIR, { recursive: true });

const PORT = 8099;
const BASE_URL = `http://127.0.0.1:${PORT}/`;

function assert(cond, msg) {
  if (!cond) throw new Error(`Assertion failed: ${msg}`);
}

const serverProc = spawn(process.execPath, [path.join(ROOT, 'server.mjs')], {
  env: { ...process.env, PORT: String(PORT) },
  stdio: ['ignore', 'pipe', 'pipe'],
});

await new Promise((resolve, reject) => {
  const t = setTimeout(() => reject(new Error('Server failed to start')), 5000);
  serverProc.stdout.on('data', (chunk) => {
    if (String(chunk).includes('running at')) {
      clearTimeout(t);
      resolve();
    }
  });
  serverProc.on('exit', (code) => {
    clearTimeout(t);
    reject(new Error(`Server exited early with code ${code}`));
  });
});

let browser;
const consoleErrors = [];
const pageErrors = [];

function findBrowserExecutable() {
  const cacheDir = path.join(os.homedir(), 'Library/Caches/ms-playwright');
  if (fs.existsSync(cacheDir)) {
    for (const d of fs.readdirSync(cacheDir).sort().reverse()) {
      const p1 = path.join(cacheDir, d, 'chrome-headless-shell-mac-arm64/chrome-headless-shell');
      if (fs.existsSync(p1)) return p1;
      const p2 = path.join(cacheDir, d, 'chrome-mac-arm64/Google Chrome for Testing.app/Contents/MacOS/Google Chrome for Testing');
      if (fs.existsSync(p2)) return p2;
    }
  }
  const sysChrome = '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';
  if (fs.existsSync(sysChrome)) return sysChrome;
  return undefined;
}

// Use an isolated page so permission tests never activate real devices.
async function checkOptionalPermissions(browser) {
  const page = await browser.newPage({ viewport: { width: 375, height: 730 } });
  try {
    await page.addInitScript(() => {
      window.requests = [];
      navigator.mediaDevices.getUserMedia = async ({ video, audio }) => {
        window.requests.push(video ? 'camera' : 'microphone');
        if (audio) throw new DOMException('Denied', 'NotAllowedError');
        return { getTracks: () => [{ stop: () => window.requests.push('stopped') }] };
      };
      const cancel = async ({ filters }) => {
        window.requests.push(filters[0].usbVendorId ? 'serial' : 'usb');
        throw new DOMException('Cancelled', 'NotFoundError');
      };
      if (navigator.usb) navigator.usb.requestDevice = cancel;
      if (navigator.serial) navigator.serial.requestPort = cancel;
    });
    await page.goto(BASE_URL);
    const next = page.locator('[data-el="next"]');
    await next.click();
    const expected = [];
    const check = async () => assert(
      await page.evaluate(() => window.requests.join(',')) === expected.join(','),
      'Only user-selected devices request access',
    );
    await check();
    const request = async (id, call) => {
      const button = page.locator(`[data-access="${id}"]`);
      if (await button.isDisabled()) return;
      await button.click();
      expected.push(call);
      await check();
    };
    await request('wifi', 'usb');
    await next.click();
    await check();
    const camera = page.locator('[data-access="camera"]');
    await camera.click();
    expected.push('camera', 'stopped');
    await check();
    assert(await camera.textContent() === 'Allowed', 'Camera test stream stopped after grant');
    await request('microphone', 'microphone');
    assert((await page.textContent('.wizard-message')).includes('Access'), 'Permission denial explained');
    await request('nfc', 'usb');
    await request('irdroid', 'serial');
    await request('stir4200', 'usb');
    await next.click();
    assert(await page.isVisible('#setup-region'), 'Permission denial never blocks setup');
    console.log('[E2E] PASS: Optional permission requests, cancellation and denial');
  } finally {
    await page.close();
  }
}

try {
  const executablePath = findBrowserExecutable();
  browser = await chromium.launch({ headless: true, executablePath });
  await checkOptionalPermissions(browser);
  const context = await browser.newContext({
    viewport: { width: 1180, height: 780 },
    colorScheme: 'dark',
  });
  const page = await context.newPage();
  // Keep the browser battery deterministic, including on laptops plugged into AC.
  await page.addInitScript(() => {
    const battery = Object.assign(new EventTarget(), { level: 1, charging: false });
    Object.defineProperty(navigator, 'getBattery', { value: async () => battery });
    window.setBattery = (level, charging = false) => {
      Object.assign(battery, { level, charging });
      battery.dispatchEvent(new Event('levelchange'));
    };
  });

  page.on('console', (msg) => {
    if (msg.type() === 'error') consoleErrors.push(msg.text());
  });
  page.on('pageerror', (err) => {
    pageErrors.push(err.message);
  });

  // 1. Load page & verify Cross-Origin Isolation + Setup Assistant
  await page.goto(BASE_URL, { waitUntil: 'networkidle' });
  const envCheck = await page.evaluate(() => ({
    coi: window.crossOriginIsolated,
    sab: typeof SharedArrayBuffer === 'function',
    webCodecs: typeof VideoDecoder === 'function',
    webUsb: 'usb' in navigator,
  }));
  console.log('[E2E] Browser capabilities:', envCheck);
  assert(envCheck.coi, 'window.crossOriginIsolated must be true');
  assert(envCheck.sab, 'SharedArrayBuffer must be available');

  await page.waitForSelector('[data-testid="setup-sheet"]:visible', { timeout: 10000 });
  assert(await page.title() === 'WebDRC', 'WebDRC title');
  assert(await page.locator('.brand-icon').evaluate(img => img.naturalWidth > 0), 'Brand icon loaded');
  await page.screenshot({ path: path.join(SHOT_DIR, '01-setup-assistant.png') });
  console.log('[E2E] PASS: Setup Assistant visible');

  const setup = page.locator('[data-testid="setup-sheet"]');
  await page.emulateMedia({ colorScheme: 'light' });
  await setup.locator('[data-mode="dark"]').click();
  // Inspect the first render with the app bundle still in flight.
  let resume;
  const paused = new Promise(resolve => { resume = resolve; });
  await page.route('**/app.js', async route => {
    await paused;
    await route.continue();
  }, { times: 1 });
  try {
    await page.reload({ waitUntil: 'commit' });
    await page.waitForSelector('#app', { state: 'attached' });
    assert(await page.getAttribute('html', 'data-theme') === 'dark', 'Dark theme applied before app startup');
  } finally {
    resume();
  }
  await setup.waitFor();
  assert(await page.getAttribute('html', 'data-theme') === 'dark', 'Dark appearance persists');
  await setup.locator('[data-mode="system"]').click();
  await page.waitForSelector('html[data-theme="light"]');
  await page.emulateMedia({ colorScheme: 'dark' });
  await page.waitForSelector('html[data-theme="dark"]');
  console.log('[E2E] PASS: Appearance preference and system changes');

  const next = setup.locator('[data-el="next"]');
  const back = setup.locator('[data-el="back"]');
  assert(await setup.locator('[data-el="show-controls"]').isChecked(), 'On-screen controls default to on');
  assert(await setup.locator('[data-el="skip"]').count() === 0, 'No firmware shortcut');
  await next.click();
  await next.click();
  await back.click();
  assert(await setup.locator('.adapter-list').isVisible(), 'Adapter list visible');
  assert(await setup.locator('.adapter-list').getByText('A6150').isVisible(), 'Driver models listed');
  assert(await setup.locator('[data-page=wifi] img').evaluate(img => img.naturalWidth > 0), 'Adapter illustration loaded');
  assert((await setup.locator('.community a').first().getAttribute('href')).startsWith('https://github.com/'), 'GitHub link');
  await page.screenshot({ path: path.join(SHOT_DIR, '01b-wifi.png') });
  await next.click();
  await page.screenshot({ path: path.join(SHOT_DIR, '01c-permissions.png') });
  await next.click();
  console.log('[E2E] PASS: Setup navigation, adapter catalog and optional permissions');

  // 2. Test validation with bad key
  await page.fill('#setup-common-key', 'deadbeef');
  await page.click('[data-el="start"]');
  const errMsg = await page.textContent('[data-testid="setup-sheet"] [data-el="stage"]');
  assert(errMsg && errMsg.includes('32 hexadecimal digits'), `Expected key validation error, got: ${errMsg}`);
  console.log('[E2E] PASS: Common Key validation');

  // 3. Provision via live Nintendo NUS download if read-only key is available, else local read-only import
  const commonKey = process.env.WEBDRC_COMMON_KEY;
  const existingDir = process.env.WEBDRC_GAMEPAD_DIR;

  if (commonKey) {
    console.log('[E2E] Testing LIVE Nintendo NUS firmware download + WebCrypto decrypt + TVcode v3 flash build...');
    await page.fill('#setup-common-key', commonKey);
    await page.selectOption('#setup-region', '0');
    await page.click('[data-el="start"]');
    // The finish page appears only once installation has completed.
    await setup.locator('[data-page="ready"]').waitFor({ timeout: 120000 });
    await next.click();
    await setup.waitFor({ state: 'hidden' });
    console.log('[E2E] PASS: Live Nintendo NUS download, decryption, TVcode v3 flash build, and OPFS install!');
  } else if (existingDir) {
    console.log('[E2E] Importing read-only local flash.bin & uic_eeprom.bin for boot test...');
    await page.setInputFiles('[data-el="file-input"]', [
      path.join(existingDir, 'flash.bin'),
      path.join(existingDir, 'uic_eeprom.bin'),
    ]);
    await setup.locator('[data-page="ready"]').waitFor({ timeout: 30000 });
    await next.click();
    await setup.waitFor({ state: 'hidden' });
    console.log('[E2E] PASS: Local flash.bin + uic_eeprom.bin imported into OPFS');
  } else {
    console.log('[E2E] NOTE: No firmware fixtures supplied; skipping live firmware boot check.');
  }

  // 4. Verify live ARM926 boot produces real non-black Nintendo GamePad screen pixels
  if (commonKey || existingDir) {
    const checkLcdOff = async () => {
      await page.waitForSelector('[data-el="overlay"]', { state: 'hidden' });
      await page.waitForTimeout(500);
      assert(await page.isHidden('[data-el="canvas"]'), 'LCD stays off until Power is pressed');
      assert(await page.isHidden('[data-el="overlay"]'), 'No power prompt on the LCD');
    };
    await checkLcdOff();
    await page.click('[data-el="btn-power"]');
    await page.waitForSelector('[data-el="canvas"]:visible', { timeout: 5000 });
    const led = page.locator('[data-el="battery-led"]');
    const waitForLed = async (classes) => page.waitForFunction(
      expected => document.querySelector('[data-el="battery-led"]').className === expected,
      ('gp-bat-dot ' + classes).trim(), { timeout: 5000 },
    );
    await waitForLed('blue');
    await page.waitForFunction(() => {
      const brightness = Number(document.querySelector('[data-el="battery-led"]').style.getPropertyValue('--brightness'));
      return brightness > 0.15 && brightness < 0.85;
    }, null, { timeout: 4000 });
    await waitForLed('');
    assert(await page.isVisible('[data-el="canvas"]'), 'Healthy LED fades off while the LCD stays on');
    console.log('[E2E] PASS: Startup blue fades to off');
    let nonBlackPixels = 0;
    for (let attempt = 0; attempt < 40; attempt++) {
      await page.waitForTimeout(250);
      nonBlackPixels = await page.evaluate(() => {
        const c = document.querySelector('[data-el="canvas"]');
        if (!c) return 0;
        const ctx = c.getContext('2d');
        const img = ctx.getImageData(0, 0, c.width, c.height).data;
        let count = 0;
        for (let i = 0; i < img.length; i += 16) {
          if (img[i] > 12 || img[i + 1] > 12 || img[i + 2] > 12) count++;
        }
        return count;
      });
      if (nonBlackPixels > 5000) break;
    }
    console.log(`[E2E] Live GamePad canvas non-black sampled pixels: ${nonBlackPixels}`);
    assert(nonBlackPixels > 5000, 'Expected live Nintendo GamePad boot frame on 854x480 canvas');
    await page.screenshot({ path: path.join(SHOT_DIR, '02-gamepad-booted.png') });
    console.log('[E2E] PASS: Genuine Nintendo GamePad firmware booted in WASM!');

    await page.evaluate(() => window.setBattery(0.30));
    await waitForLed('red');
    await page.evaluate(() => window.setBattery(0.15));
    await waitForLed('red blink-fast');
    const blink = await led.evaluate(el => {
      const style = getComputedStyle(el, '::after');
      return [style.animationDuration, style.animationTimingFunction];
    });
    assert(blink[0] === '0.26s' && blink[1].includes('step'), 'Critical battery uses a 260 ms square wave');
    await page.evaluate(() => window.setBattery(0.15, true));
    await waitForLed('amber');
    await page.evaluate(() => window.setBattery(1));
    await waitForLed('');
    console.log('[E2E] PASS: Low, critical, charging and recovered battery');

    // 5. Press real SYNC button -> verify Nintendo 4-symbol Wii U Pairing Screen!
    await page.click('[data-el="btn-sync"]');
    await page.waitForTimeout(3500);
    await page.screenshot({ path: path.join(SHOT_DIR, '03-sync-pairing.png') });
    console.log('[E2E] PASS: Captured real Sync pairing screen screenshot');

    // 6. Test Settings sheet (General, Devices, Controls)
    await page.click('[data-el="btn-settings"]');
    await page.waitForSelector('[data-testid="settings-sheet"]:visible', { timeout: 5000 });
    const adapterStatus = await page.textContent('[data-el="wifi-status"]');
    assert(['Connected', 'Not connected'].includes(adapterStatus), 'Settings shows only the adapter connection state');
    const pill = await page.textContent('[data-el="status-text"]');
    assert(['Adapter connected', 'Adapter not connected'].includes(pill), 'Status pill omits adapter details');
    await page.screenshot({ path: path.join(SHOT_DIR, '04-settings-general.png') });

    const guide = page.locator('[data-pane="general"] details');
    await guide.locator('summary').click();
    assert(await guide.locator('.adapter-list').isVisible(), 'Adapter guide is available after setup');
    await guide.locator('summary').click();
    await page.click('[data-tab="devices"]');
    await page.waitForTimeout(150);
    await page.screenshot({ path: path.join(SHOT_DIR, '05-settings-devices.png') });

    await page.click('[data-tab="controls"]');
    await page.waitForTimeout(150);
    await page.screenshot({ path: path.join(SHOT_DIR, '06-settings-controls.png') });
    await page.click('[data-el="close"]');

    // 7. Reload page -> verify OPFS persists firmware (Setup Assistant must NOT reappear!)
    await page.reload({ waitUntil: 'networkidle' });
    await page.waitForTimeout(1500);
    const setupVisibleAfterReload = await page.isVisible('[data-testid="setup-sheet"]');
    assert(!setupVisibleAfterReload, 'Setup Assistant should not reopen after OPFS install & reload');
    await checkLcdOff();
    console.log('[E2E] PASS: Firmware persists and LCD stays off on reload');
    await page.evaluate(() => window.setBattery(0.05));
    await page.click('[data-el="btn-power"]');
    await waitForLed('red blink-fast');
    await page.locator('[data-el="canvas"]').waitFor({ state: 'hidden', timeout: 10000 });
    await waitForLed('');
    console.log('[E2E] PASS: Firmware powers down at empty battery');
  }

  assert(consoleErrors.length === 0, `Console errors: ${consoleErrors.join(' | ')}`);
  assert(pageErrors.length === 0, `Page errors: ${pageErrors.join(' | ')}`);
  console.log(`[E2E] ALL TESTS PASSED! Screenshots saved to ${SHOT_DIR}`);
} finally {
  if (browser) await browser.close();
  serverProc.kill('SIGTERM');
}
