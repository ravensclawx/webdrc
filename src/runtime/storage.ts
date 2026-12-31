// Persistent browser storage for WebDRC system files
// (flash.bin, flash.bin.overlay, uic_eeprom.bin, gamepad_wifi_memory.bin)
// Uses OPFS (Origin Private File System) with seamless IndexedDB fallback.

export const SYSTEM_FILES = [
  'flash.bin',
  'flash.bin.overlay',
  'uic_eeprom.bin',
  'uic_eeprom.bin.overlay',
  'gamepad_wifi_memory.bin',
] as const;

export type SystemFileName = (typeof SYSTEM_FILES)[number];

export interface AppPrefs {
  appearance: 'system' | 'light' | 'dark';
  region: 0 | 1 | 2; // 0=USA, 1=EUR, 2=JPN
  commonKey: string;
  nusBaseUrl: string;
  usbLastChannel: number;
  selectedUsbKey: string; // '' = Auto-select, or 'vid:pid:serial'
  selectedNfcKey: string; // '' = Auto-select, 'off' = Off, or device key
  selectedIrKey: string; // '' = Auto-select, 'off' = Off, or adapter key
  cameraDeviceId: string; // 'default' = Automatic, 'off' = Off, or MediaDeviceInfo.deviceId
  micDeviceId: string; // 'default' = Automatic, 'off' = Off, or MediaDeviceInfo.deviceId
  showOnScreenControls: boolean;
  keyMap: Record<string, string>;
}

export const DEFAULT_KEY_MAP: Record<string, string> = {
  A: 'KeyL',
  B: 'KeyK',
  X: 'KeyI',
  Y: 'KeyJ',
  Up: 'KeyW',
  Down: 'KeyS',
  Left: 'KeyA',
  Right: 'KeyD',
  L: 'KeyQ',
  R: 'KeyE',
  ZL: 'Digit1',
  ZR: 'Digit3',
  Plus: 'Enter',
  Minus: 'Backspace',
  Home: 'KeyH',
  L3: 'KeyZ',
  R3: 'KeyC',
};

const PREFS_KEY = 'webdrc.prefs.v1';

export function defaultNusBaseUrl(): string {
  if (typeof window === 'undefined') return '/nus';
  const host = window.location.hostname;
  if (host === 'localhost' || host === '127.0.0.1' || host === '[::1]') {
    return '/nus';
  }
  // When hosted statically (e.g. GitHub Pages), users can configure a stateless CORS relay
  // (see worker/nus-relay.js) or override via ?nus=https://... query parameter.
  const params = new URLSearchParams(window.location.search);
  const q = params.get('nus');
  if (q && /^https?:\/\//i.test(q)) return q.replace(/\/+$/, '');
  return host === 'ravensclawx.github.io' ? 'https://webdrc-relay.pages.dev' : '';
}

export function loadPrefs(): AppPrefs {
  const defaults: AppPrefs = {
    appearance: 'system',
    region: 0,
    commonKey: '',
    nusBaseUrl: defaultNusBaseUrl(),
    usbLastChannel: 36,
    selectedUsbKey: '',
    selectedNfcKey: '',
    selectedIrKey: '',
    cameraDeviceId: 'default',
    micDeviceId: 'default',
    showOnScreenControls: true,
    keyMap: { ...DEFAULT_KEY_MAP },
  };
  try {
    // Existing installations keep their settings across the rename.
    const raw = localStorage.getItem(PREFS_KEY) ?? localStorage.getItem('vwug.prefs.v1');
    if (!raw) return defaults;
    const parsed = JSON.parse(raw) as Partial<AppPrefs>;
    // Migrate the original relay address while preserving custom servers.
    if (parsed.nusBaseUrl === 'https://webdrc-relay.ravensclawx.workers.dev') {
      delete parsed.nusBaseUrl;
    }
    return {
      ...defaults,
      ...parsed,
      nusBaseUrl: parsed.nusBaseUrl?.trim() || defaults.nusBaseUrl,
      keyMap: { ...DEFAULT_KEY_MAP, ...(parsed.keyMap || {}) },
    };
  } catch {
    return defaults;
  }
}

export function savePrefs(prefs: AppPrefs): void {
  try {
    localStorage.setItem(PREFS_KEY, JSON.stringify(prefs));
    localStorage.removeItem('vwug.prefs.v1');
  } catch {
    // Ignore storage quota / private mode errors
  }
}

// ---- OPFS + IndexedDB Backend ----

// Preserve the original database name so existing firmware stays accessible.
const IDB_NAME = 'virtual-wii-u-gamepad-fs';
const IDB_STORE = 'files';

let opfsSupportedCache: boolean | null = null;

async function hasOpfs(): Promise<boolean> {
  if (opfsSupportedCache !== null) return opfsSupportedCache;
  try {
    if (!navigator.storage || typeof navigator.storage.getDirectory !== 'function') {
      opfsSupportedCache = false;
      return false;
    }
    const root = await navigator.storage.getDirectory();
    const dir = await root.getDirectoryHandle('gamepad', { create: true });
    // Verify createWritable exists (Safari/Chrome modern OPFS)
    const test = await dir.getFileHandle('.probe', { create: true });
    if (typeof test.createWritable !== 'function') {
      opfsSupportedCache = false;
      return false;
    }
    await dir.removeEntry('.probe').catch(() => {});
    opfsSupportedCache = true;
    return true;
  } catch {
    opfsSupportedCache = false;
    return false;
  }
}

function openIdb(): Promise<IDBDatabase> {
  return new Promise((resolve, reject) => {
    const req = indexedDB.open(IDB_NAME, 1);
    req.onupgradeneeded = () => {
      if (!req.result.objectStoreNames.contains(IDB_STORE)) {
        req.result.createObjectStore(IDB_STORE);
      }
    };
    req.onsuccess = () => resolve(req.result);
    req.onerror = () => reject(req.error);
  });
}

export async function storageBackendName(): Promise<'OPFS' | 'IndexedDB'> {
  return (await hasOpfs()) ? 'OPFS' : 'IndexedDB';
}

export async function writeSystemFile(name: SystemFileName, data: Uint8Array): Promise<void> {
  if (await hasOpfs()) {
    const root = await navigator.storage.getDirectory();
    const dir = await root.getDirectoryHandle('gamepad', { create: true });
    const fh = await dir.getFileHandle(name, { create: true });
    const w = await fh.createWritable();
    await w.write(new Uint8Array(data)); // copy out of SharedArrayBuffer if needed
    await w.close();
    return;
  }
  const db = await openIdb();
  await new Promise<void>((resolve, reject) => {
    const tx = db.transaction(IDB_STORE, 'readwrite');
    tx.objectStore(IDB_STORE).put(new Uint8Array(data), name);
    tx.oncomplete = () => resolve();
    tx.onerror = () => reject(tx.error);
  });
  db.close();
}

export async function readSystemFile(name: SystemFileName): Promise<Uint8Array | null> {
  if (await hasOpfs()) {
    try {
      const root = await navigator.storage.getDirectory();
      const dir = await root.getDirectoryHandle('gamepad', { create: false });
      const fh = await dir.getFileHandle(name, { create: false });
      const file = await fh.getFile();
      return new Uint8Array(await file.arrayBuffer());
    } catch {
      return null;
    }
  }
  try {
    const db = await openIdb();
    const result = await new Promise<Uint8Array | null>((resolve, reject) => {
      const tx = db.transaction(IDB_STORE, 'readonly');
      const req = tx.objectStore(IDB_STORE).get(name);
      req.onsuccess = () => resolve(req.result ? new Uint8Array(req.result) : null);
      req.onerror = () => reject(req.error);
    });
    db.close();
    return result;
  } catch {
    return null;
  }
}

export async function deleteSystemFile(name: SystemFileName): Promise<void> {
  if (await hasOpfs()) {
    try {
      const root = await navigator.storage.getDirectory();
      const dir = await root.getDirectoryHandle('gamepad', { create: false });
      await dir.removeEntry(name);
    } catch {
      // Ignore if absent
    }
    return;
  }
  try {
    const db = await openIdb();
    await new Promise<void>((resolve, reject) => {
      const tx = db.transaction(IDB_STORE, 'readwrite');
      tx.objectStore(IDB_STORE).delete(name);
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error);
    });
    db.close();
  } catch {
    // Ignore
  }
}

export async function hasProvisionedFirmware(): Promise<boolean> {
  const flash = await readSystemFile('flash.bin');
  const eeprom = await readSystemFile('uic_eeprom.bin');
  return Boolean(flash && flash.byteLength >= 32 * 1024 * 1024 && eeprom && eeprom.byteLength >= 2048);
}

export async function requestPersistentStorage(): Promise<boolean> {
  try {
    if (navigator.storage && typeof navigator.storage.persist === 'function') {
      return await navigator.storage.persist();
    }
  } catch {
    // Ignore
  }
  return false;
}
