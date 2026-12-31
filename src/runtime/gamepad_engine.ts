// Core browser engine orchestrator for WebDRC.
// Connects the Emscripten C++20 GamePad core, OPFS storage, Nintendo NUS provisioner,
// WebUSB RTL8822BU auto-detection, WebCodecs hardware H.264, AudioWorklet, and Input.

import { AudioEngine } from './audio_engine.js';
import { InputManager } from './input.js';
import { downloadGamepadNusFiles, type ProvisionProgress } from './nus_provisioner.js';
import {
  deleteSystemFile,
  hasProvisionedFirmware,
  loadPrefs,
  readSystemFile,
  requestPersistentStorage,
  savePrefs,
  writeSystemFile,
  type AppPrefs,
} from './storage.js';
import { WebCodecsVideoBridge } from './webcodecs_video.js';
import { WebUsbBridge, type DetectedIrAdapter, type DetectedUsbAdapter } from './webusb_bridge.js';

export interface PeripheralStatus {
  active: boolean;
  starting: boolean;
  name: string;
  lastError: string;
}

export const SCREEN_W = 854;
export const SCREEN_H = 480;

export interface GamePadStatus {
  power: 'off' | 'standby' | 'running';
  bootMode: number;
  subParam0: number;
  wakeListening: boolean;
  wakeChannel: number;
  hasWakeMemory: boolean;
  homeLed: number;
  batteryBrightness: number;
  batteryLed: number; // 0=Off,1=Blue,2=BlueBlink,3=Red,4=RedBlink,5=Amber
  rumbling: boolean;
  sensorBarOn: boolean;
  cameraOn: boolean;
  micOn: boolean;
  volume: number;
  battery: number;
  charger: boolean;
  headphones: boolean;
  cycles: number;
}

export interface UsbWifiStatus {
  active: boolean;
  starting: boolean;
  linked: boolean;
  wakeListening: boolean;
  wakeChannel: number;
  adapterName: string;
  ssid: string;
  channel: number;
  rssi: number;
  lastError: string;
}

interface EmscriptenModule {
  FS: {
    mkdirTree(path: string): void;
    writeFile(path: string, data: Uint8Array): void;
    readFile(path: string): Uint8Array;
    stat(path: string): { size: number; mtime: Date };
    unlink(path: string): void;
    analyzePath(path: string): { exists: boolean };
  };
  HEAPU8: Uint8Array;
  HEAP16: Int16Array;
  HEAP32: Int32Array;
  HEAPU32: Uint32Array;
  wasmMemory: WebAssembly.Memory;
  UTF8ToString(ptr: number): string;
  stringToUTF8(str: string, outPtr: number, maxBytes: number): void;
  lengthBytesUTF8(str: string): number;
  _malloc(size: number): number;
  _free(ptr: number): number;
  _vwug_last_error(): number;
  _vwug_build_gamepad_flash(
    dirPtr: number,
    region: number,
    fwPtr: number,
    fwLen: number,
    langNamePtr: number,
    langPtr: number,
    langLen: number,
  ): number;
  _vwug_start(dirPtr: number, realtime: number, mode: number, startOff: number): number;
  _vwug_stop(): void;
  _vwug_running(): number;
  _vwug_get_status_json(): number;
  _vwug_set_input(
    buttons: number,
    l3: number,
    r3: number,
    power: number,
    lx: number,
    ly: number,
    rx: number,
    ry: number,
    touch: number,
    tx: number,
    ty: number,
  ): void;
  _vwug_press_sync(): void;
  _vwug_press_tv(): void;
  _vwug_set_volume(v: number): void;
  _vwug_set_headphones(inVal: number): void;
  _vwug_set_charger(inVal: number, charging: number): void;
  _vwug_set_battery(level: number): void;
  _vwug_set_motion(ax: number, ay: number, az: number, gx: number, gy: number, gz: number): void;
  _vwug_motion_at_rest(): void;
  _vwug_screen_generation(): number;
  _vwug_screen_ptr(): number;
  _vwug_copy_screen(): number;
  _vwug_speaker_ptr(): number;
  _vwug_speaker_pull(maxFrames: number): number;
  _vwug_mic_push(ptr: number, count: number): void;
  _vwug_camera_push(ptr: number): void;
  _vwug_usb_start(locationId: number, fwDirPtr: number): number;
  _vwug_usb_stop(): void;
  _vwug_usb_set_last_channel(ch: number): void;
  _vwug_usb_status_json(): number;
  _vwug_nfc_start(locationId: number): number;
  _vwug_nfc_stop(): void;
  _vwug_nfc_status_json(): number;
  _vwug_ir_start(backendType: number, locationId: number): number;
  _vwug_ir_stop(): void;
  _vwug_ir_status_json(): number;
  _vwug_get_video_bridge_ptr(): number;
  _vwug_get_usb_bridge_ptr(): number;
  _vwug_get_usb_rx_offset(): number;
}

const MEMFS_SYS_DIR = '/system/gamepad';
const MEMFS_FW_DIR = '/firmware';

export class GamePadEngine {
  public prefs: AppPrefs = loadPrefs();
  public readonly audio = new AudioEngine();
  public readonly input: InputManager;
  public readonly usbBridge = new WebUsbBridge();
  public readonly videoBridge = new WebCodecsVideoBridge();

  private mod: EmscriptenModule | null = null;
  private rafId = 0;
  private lastScreenGen = -1;
  private canvas: HTMLCanvasElement | null = null;
  private ctx2d: CanvasRenderingContext2D | null = null;
  private imageData: ImageData | null = null;

  private micScratchPtr = 0;
  private camScratchPtr = 0;
  private lastCamFrameMs = 0;
  private lastSyncCheckMs = 0;
  private lastOverlayMtime = 0;
  private lastEepromHash = 0;
  private lastWakeHash = 0;
  private syncInFlight = false;
  private lastStatusEmitMs = 0;
  private usbStarting = false;
  private rtwFwLoaded = false;
  private camAttempted = false;
  private micAttempted = false;
  private camPermGranted = false;
  private micPermGranted = false;

  public onStatus?: (pad: GamePadStatus, usb: UsbWifiStatus) => void;
  public onAdaptersChanged?: () => void;

  constructor() {
    this.input = new InputManager(this.prefs.keyMap);
    this.input.setRumbleEnabled(true);
    this.input.setMotionEnabled(true);
    this.audio.setSpeakerEnabled(true);
  }

  async init(): Promise<void> {
    if (this.mod) return;
    if (!window.crossOriginIsolated) {
      throw new Error(
        'Cross-Origin Isolation (SharedArrayBuffer) is required to run the WebAssembly GamePad core. Reload the page to activate the service worker.',
      );
    }

    // Load Emscripten ES6 module dynamically from ./wasm/gamepad_core.js (relative path works on GitHub Pages!)
    const wasmModuleUrl = new URL('./wasm/gamepad_core.js', window.location.href).href;
    const factoryMod = (await import(/* @vite-ignore */ wasmModuleUrl)) as {
      default: (opts?: Record<string, unknown>) => Promise<EmscriptenModule>;
    };
    const mod = await factoryMod.default({
      locateFile: (file: string) => new URL(`./wasm/${file}`, window.location.href).href,
      print: (line: string) => console.debug('[core]', line),
      printErr: (line: string) => console.debug('[core]', line),
    });
    this.mod = mod;

    mod.FS.mkdirTree(MEMFS_SYS_DIR);
    mod.FS.mkdirTree(MEMFS_FW_DIR);

    // Allocate reusable audio/camera transfer buffers inside WASM heap
    this.micScratchPtr = mod._malloc(2048 * 2);
    this.camScratchPtr = mod._malloc(640 * 480 * 4);

    // Attach zero-polling WebCodecs & WebUSB bridges over WASM SharedArrayBuffer
    const memBuf = mod.wasmMemory.buffer;
    this.videoBridge.init(memBuf, mod._vwug_get_video_bridge_ptr());
    await this.usbBridge.init(memBuf, mod._vwug_get_usb_bridge_ptr(), mod._vwug_get_usb_rx_offset());

    // Auto-start 5 GHz USB Wi-Fi, Sony PaSoRi NFC, and USB IR adapters whenever detected / plugged in
    this.usbBridge.onAdaptersChanged = () => {
      this.onAdaptersChanged?.();
      this.syncUsbAccessories();
    };
    this.syncUsbAccessories();

    // Preload redistributable Realtek RTL8822B firmware blob into MEMFS (/firmware/rtw8822b_fw.bin)
    void this.loadRealtekFirmware();

    // Mirror host laptop battery & AC adapter state automatically via Battery Status API
    void this.bindHostBattery();

    // Check existing camera/mic permissions silently (never prompts mid-game!)
    void this.refreshMediaPermissions();

    // Persist dirty flash/EEPROM whenever user switches away or closes tab
    document.addEventListener('visibilitychange', () => {
      if (document.hidden) void this.syncMemfsToOpfs();
    });
    window.addEventListener('pagehide', () => {
      void this.syncMemfsToOpfs();
    });
  }

  async refreshMediaPermissions(): Promise<{ camera: boolean; microphone: boolean }> {
    const check = async (kind: 'camera' | 'microphone'): Promise<boolean> => {
      try {
        if (navigator.permissions?.query) {
          const st = await navigator.permissions.query({ name: kind as PermissionName });
          if (st.state === 'granted') return true;
          if (st.state === 'denied') return false;
        }
      } catch {
        // Fall back to enumerateDevices label check
      }
      try {
        if (navigator.mediaDevices?.enumerateDevices) {
          const list = await navigator.mediaDevices.enumerateDevices();
          const wantKind = kind === 'camera' ? 'videoinput' : 'audioinput';
          return list.some((d) => d.kind === wantKind && Boolean(d.label));
        }
      } catch {
        // Ignore
      }
      return false;
    };
    const [cam, mic] = await Promise.all([check('camera'), check('microphone')]);
    this.camPermGranted = cam;
    this.micPermGranted = mic;
    return { camera: cam, microphone: mic };
  }

  async requestMediaAccess(kind: 'camera' | 'microphone'): Promise<boolean> {
    if (!navigator.mediaDevices?.getUserMedia) return false;
    const stream = await navigator.mediaDevices.getUserMedia(
      kind === 'camera' ? { video: true, audio: false } : { video: false, audio: true },
    );
    for (const track of stream.getTracks()) track.stop();
    if (kind === 'camera') {
      this.camPermGranted = true;
      this.camAttempted = false;
    } else {
      this.micPermGranted = true;
      this.micAttempted = false;
    }
    return true;
  }

  hasMediaPermission(kind: 'camera' | 'microphone'): boolean {
    return kind === 'camera' ? this.camPermGranted : this.micPermGranted;
  }

  private async bindHostBattery(): Promise<void> {
    const nav = navigator as unknown as {
      getBattery?: () => Promise<{
        charging: boolean;
        level: number;
        addEventListener(type: string, listener: () => void): void;
      }>;
    };
    if (typeof nav.getBattery !== 'function') return;
    try {
      const bat = await nav.getBattery();
      const sync = () => {
        if (!this.mod) return;
        const pct = bat.level;
        const level = pct >= 0.85 ? 6 : pct >= 0.65 ? 5 : pct >= 0.45 ? 4 : pct >= 0.25 ? 3 : pct >= 0.1 ? 2 : 1;
        this.mod._vwug_set_battery(level);
        this.mod._vwug_set_charger(bat.charging ? 1 : 0, bat.charging && pct < 0.99 ? 1 : 0);
      };
      sync();
      bat.addEventListener('chargingchange', sync);
      bat.addEventListener('levelchange', sync);
    } catch {
      // Fall back to AC plugged in, full battery
    }
  }

  private async loadRealtekFirmware(): Promise<void> {
    if (!this.mod || this.rtwFwLoaded) return;
    try {
      const url = new URL('./firmware/rtw8822b_fw.bin', window.location.href).href;
      const resp = await fetch(url);
      if (!resp.ok) return;
      const bytes = new Uint8Array(await resp.arrayBuffer());
      this.mod.FS.writeFile(`${MEMFS_FW_DIR}/rtw8822b_fw.bin`, bytes);
      this.rtwFwLoaded = true;
      // If a USB adapter was already auto-detected at page load, connect it automatically!
      if (this.usbBridge.getAdapters().length > 0 && !this.getUsbStatus().active) {
        void this.startUsbWifi();
      }
    } catch (err) {
      console.warn('[USB-WiFi] Could not load rtw8822b_fw.bin:', err);
    }
  }

  attachCanvas(canvas: HTMLCanvasElement): void {
    this.canvas = canvas;
    canvas.width = SCREEN_W;
    canvas.height = SCREEN_H;
    this.ctx2d = canvas.getContext('2d', { alpha: false });
    this.imageData = this.ctx2d ? this.ctx2d.createImageData(SCREEN_W, SCREEN_H) : null;
  }

  private withCString<T>(s: string, fn: (ptr: number) => T): T {
    const mod = this.mod!;
    const len = mod.lengthBytesUTF8(s) + 1;
    const ptr = mod._malloc(len);
    try {
      mod.stringToUTF8(s, ptr, len);
      return fn(ptr);
    } finally {
      mod._free(ptr);
    }
  }

  async hasFirmware(): Promise<boolean> {
    return hasProvisionedFirmware();
  }

  async provisionFromNus(
    region: 0 | 1 | 2,
    commonKeyHex: string,
    nusBaseUrl: string,
    onProgress: (p: ProvisionProgress) => void,
    signal?: AbortSignal,
  ): Promise<void> {
    await this.init();
    const mod = this.mod!;
    void requestPersistentStorage();

    const dl = await downloadGamepadNusFiles(region, commonKeyHex, nusBaseUrl, onProgress, signal);

    // Copy decrypted blobs into WASM heap and invoke C++ gamepad_builder.cpp + tvcode_builder.cpp!
    const fwPtr = mod._malloc(dl.fwBlob.byteLength);
    const langPtr = dl.langBlob ? mod._malloc(dl.langBlob.byteLength) : 0;
    try {
      mod.HEAPU8.set(dl.fwBlob, fwPtr);
      if (dl.langBlob && langPtr) mod.HEAPU8.set(dl.langBlob, langPtr);

      // Clear any previous pairing overlay so clean install starts fresh
      const stageDir = '/system/staging';
      mod.FS.mkdirTree(stageDir);

      const ok = this.withCString(stageDir, (dirPtr) =>
        this.withCString(dl.langName, (langNamePtr) =>
          mod._vwug_build_gamepad_flash(
            dirPtr,
            region,
            fwPtr,
            dl.fwBlob.byteLength,
            langNamePtr,
            langPtr,
            dl.langBlob ? dl.langBlob.byteLength : 0,
          ),
        ),
      );
      if (!ok) {
        const msg = mod.UTF8ToString(mod._vwug_last_error());
        throw new Error(msg || 'Failed to build GamePad flash image');
      }

      onProgress({ fraction: 0.96, stage: 'Saving to browser storage…', detail: 'flash.bin + uic_eeprom.bin' });
      const flashBytes = mod.FS.readFile(`${stageDir}/flash.bin`);
      const eepromBytes = mod.FS.readFile(`${stageDir}/uic_eeprom.bin`);
      await writeSystemFile('flash.bin', flashBytes);
      await writeSystemFile('uic_eeprom.bin', eepromBytes);
      await deleteSystemFile('flash.bin.overlay');
      await deleteSystemFile('uic_eeprom.bin.overlay');
      await deleteSystemFile('gamepad_wifi_memory.bin');

      // Mirror straight into active MEMFS folder
      mod.FS.writeFile(`${MEMFS_SYS_DIR}/flash.bin`, flashBytes);
      mod.FS.writeFile(`${MEMFS_SYS_DIR}/uic_eeprom.bin`, eepromBytes);
      for (const extra of ['flash.bin.overlay', 'uic_eeprom.bin.overlay', 'gamepad_wifi_memory.bin']) {
        if (mod.FS.analyzePath(`${MEMFS_SYS_DIR}/${extra}`).exists) {
          mod.FS.unlink(`${MEMFS_SYS_DIR}/${extra}`);
        }
      }

      onProgress({ fraction: 1.0, stage: 'Installed', detail: 'Ready to power on.' });
    } finally {
      mod._free(fwPtr);
      if (langPtr) mod._free(langPtr);
    }
  }

  async importLocalFiles(flashData: Uint8Array, eepromData: Uint8Array): Promise<void> {
    await this.init();
    if (flashData.byteLength < 32 * 1024 * 1024) {
      throw new Error('flash.bin must be a 32 MiB Wii U GamePad flash image.');
    }
    if (eepromData.byteLength < 2048) {
      throw new Error('uic_eeprom.bin must be a 2 KiB UIC EEPROM image.');
    }
    void requestPersistentStorage();
    await writeSystemFile('flash.bin', flashData);
    await writeSystemFile('uic_eeprom.bin', eepromData);
    await deleteSystemFile('flash.bin.overlay');
    await deleteSystemFile('uic_eeprom.bin.overlay');
    await deleteSystemFile('gamepad_wifi_memory.bin');
    const mod = this.mod!;
    mod.FS.writeFile(`${MEMFS_SYS_DIR}/flash.bin`, flashData);
    mod.FS.writeFile(`${MEMFS_SYS_DIR}/uic_eeprom.bin`, eepromData);
    for (const extra of ['flash.bin.overlay', 'uic_eeprom.bin.overlay', 'gamepad_wifi_memory.bin']) {
      if (mod.FS.analyzePath(`${MEMFS_SYS_DIR}/${extra}`).exists) {
        mod.FS.unlink(`${MEMFS_SYS_DIR}/${extra}`);
      }
    }
  }

  async startGamepad(mode = 0, startOff = true): Promise<void> {
    await this.init();
    const mod = this.mod!;
    this.stopGamepad();

    // Hydrate MEMFS from OPFS
    const flash = await readSystemFile('flash.bin');
    const eeprom = await readSystemFile('uic_eeprom.bin');
    if (!flash || !eeprom) {
      throw new Error('GamePad firmware not installed yet.');
    }
    mod.FS.writeFile(`${MEMFS_SYS_DIR}/flash.bin`, flash);
    mod.FS.writeFile(`${MEMFS_SYS_DIR}/uic_eeprom.bin`, eeprom);

    const overlay = await readSystemFile('flash.bin.overlay');
    if (overlay) {
      mod.FS.writeFile(`${MEMFS_SYS_DIR}/flash.bin.overlay`, overlay);
      this.lastOverlayMtime = mod.FS.stat(`${MEMFS_SYS_DIR}/flash.bin.overlay`).mtime.getTime();
    } else if (mod.FS.analyzePath(`${MEMFS_SYS_DIR}/flash.bin.overlay`).exists) {
      mod.FS.unlink(`${MEMFS_SYS_DIR}/flash.bin.overlay`);
    }

    const eepromOverlay = await readSystemFile('uic_eeprom.bin.overlay');
    if (eepromOverlay) {
      mod.FS.writeFile(`${MEMFS_SYS_DIR}/uic_eeprom.bin.overlay`, eepromOverlay);
      this.lastEepromHash = this.fnv1a(eepromOverlay);
    } else if (mod.FS.analyzePath(`${MEMFS_SYS_DIR}/uic_eeprom.bin.overlay`).exists) {
      mod.FS.unlink(`${MEMFS_SYS_DIR}/uic_eeprom.bin.overlay`);
      this.lastEepromHash = 0;
    }

    const wake = await readSystemFile('gamepad_wifi_memory.bin');
    if (wake) {
      mod.FS.writeFile(`${MEMFS_SYS_DIR}/gamepad_wifi_memory.bin`, wake);
      this.lastWakeHash = this.fnv1a(wake);
    } else if (mod.FS.analyzePath(`${MEMFS_SYS_DIR}/gamepad_wifi_memory.bin`).exists) {
      mod.FS.unlink(`${MEMFS_SYS_DIR}/gamepad_wifi_memory.bin`);
      this.lastWakeHash = 0;
    }

    // Speaker always on at full hardware volume; host battery mirrored if available (else AC + Full)
    mod._vwug_set_volume(255);
    mod._vwug_set_battery(6);
    mod._vwug_set_charger(1, 0);
    void this.bindHostBattery();
    mod._vwug_usb_set_last_channel(this.prefs.usbLastChannel || 36);

    const ok = this.withCString(MEMFS_SYS_DIR, (dirPtr) =>
      mod._vwug_start(dirPtr, 1, mode, startOff ? 1 : 0),
    );
    if (!ok) {
      throw new Error(mod.UTF8ToString(mod._vwug_last_error()) || 'Failed to start GamePad');
    }

    // Auto-start USB 5 GHz adapter, NFC reader, and IR transceiver if already authorized & plugged in
    this.syncUsbAccessories();

    this.lastScreenGen = -1;
    this.startLoop();
  }

  private syncUsbAccessories(): void {
    // 1. 5 GHz Wi-Fi
    const wifiAdapters = this.usbBridge.getWifiAdapters();
    const wifiSt = this.getUsbStatus();
    if (wifiAdapters.length > 0 && !wifiSt.active && !wifiSt.starting) {
      void this.startUsbWifi();
    } else if (wifiAdapters.length === 0 && (wifiSt.active || wifiSt.starting)) {
      this.stopUsbWifi();
    }

    // 2. NFC Reader (Sony PaSoRi RC-S380)
    const nfcAdapters = this.usbBridge.getNfcAdapters();
    const nfcSt = this.getNfcStatus();
    if (this.prefs.selectedNfcKey === 'off') {
      if (nfcSt.active || nfcSt.starting) this.stopNfc();
    } else if (nfcAdapters.length > 0 && !nfcSt.active && !nfcSt.starting) {
      this.startNfc();
    } else if (nfcAdapters.length === 0 && (nfcSt.active || nfcSt.starting)) {
      this.stopNfc();
    }

    // 3. Infrared Transceiver (Irdroid / STIr4200)
    const irAdapters = this.usbBridge.getIrAdapters();
    const irSt = this.getIrStatus();
    if (this.prefs.selectedIrKey === 'off') {
      if (irSt.active || irSt.starting) this.stopIr();
    } else if (irAdapters.length > 0 && !irSt.active && !irSt.starting) {
      this.startIr();
    } else if (irAdapters.length === 0 && (irSt.active || irSt.starting)) {
      this.stopIr();
    }
  }

  stopGamepad(): void {
    if (this.rafId) {
      cancelAnimationFrame(this.rafId);
      this.rafId = 0;
    }
    if (this.mod && this.mod._vwug_running()) {
      this.mod._vwug_stop();
      void this.syncMemfsToOpfs();
    }
    this.audio.clearSpeaker();
    this.audio.stopMicrophone();
    this.input.stopCamera();
  }

  async startUsbWifi(locationId = 0): Promise<boolean> {
    if (!this.mod || this.usbStarting) return false;
    await this.loadRealtekFirmware();
    if (!this.rtwFwLoaded) return false;

    const adapters = this.usbBridge.getAdapters();
    if (adapters.length === 0) return false;

    let targetLoc = locationId;
    if (targetLoc === 0 && this.prefs.selectedUsbKey) {
      const sel = adapters.find((a) => a.key === this.prefs.selectedUsbKey);
      if (sel) targetLoc = sel.locationId;
    }

    this.usbStarting = true;
    try {
      this.mod._vwug_usb_set_last_channel(this.prefs.usbLastChannel || 36);
      const ok = this.withCString(MEMFS_FW_DIR, (fwPtr) => this.mod!._vwug_usb_start(targetLoc, fwPtr));
      return ok !== 0;
    } finally {
      this.usbStarting = false;
    }
  }

  stopUsbWifi(): void {
    this.mod?._vwug_usb_stop();
  }

  async connectNewUsbAdapter(): Promise<DetectedUsbAdapter | null> {
    const dev = await this.usbBridge.requestWifiAdapter();
    if (dev) {
      this.prefs.selectedUsbKey = dev.key;
      savePrefs(this.prefs);
      const st = this.getUsbStatus();
      if (!st.active && !st.starting) {
        await this.startUsbWifi(dev.locationId);
      }
    }
    return dev;
  }

  startNfc(locationId = 0): void {
    if (!this.mod || this.prefs.selectedNfcKey === 'off') return;
    const list = this.usbBridge.getNfcAdapters();
    if (list.length === 0) return;
    let loc = locationId;
    if (loc === 0 && this.prefs.selectedNfcKey) {
      const sel = list.find((a) => a.key === this.prefs.selectedNfcKey);
      if (sel) loc = sel.locationId;
    }
    this.mod._vwug_nfc_start(loc);
  }

  stopNfc(): void {
    this.mod?._vwug_nfc_stop();
  }

  async connectNewNfcAdapter(): Promise<DetectedUsbAdapter | null> {
    const dev = await this.usbBridge.requestNfcAdapter();
    if (dev) {
      this.prefs.selectedNfcKey = dev.key;
      savePrefs(this.prefs);
      this.startNfc(dev.locationId);
    }
    return dev;
  }

  getNfcStatus(): PeripheralStatus {
    if (!this.mod) return { active: false, starting: false, name: '', lastError: '' };
    return JSON.parse(this.mod.UTF8ToString(this.mod._vwug_nfc_status_json())) as PeripheralStatus;
  }

  startIr(adapter?: DetectedIrAdapter): void {
    if (!this.mod || this.prefs.selectedIrKey === 'off') return;
    const list = this.usbBridge.getIrAdapters();
    if (list.length === 0) return;
    const target =
      adapter ??
      (this.prefs.selectedIrKey ? list.find((a) => a.key === this.prefs.selectedIrKey) : undefined) ??
      list[0];
    if (!target) return;
    const backendType = target.backend === 'irdroid' ? 1 : 2;
    this.mod._vwug_ir_start(backendType, target.locationId);
  }

  stopIr(): void {
    this.mod?._vwug_ir_stop();
  }

  async connectNewIrAdapter(kind: 'irdroid' | 'stir4200'): Promise<DetectedIrAdapter | null> {
    const dev = await this.usbBridge.requestIrAdapter(kind);
    if (dev) {
      this.prefs.selectedIrKey = dev.key;
      savePrefs(this.prefs);
      this.startIr(dev);
    }
    return dev;
  }

  getIrStatus(): PeripheralStatus {
    if (!this.mod) return { active: false, starting: false, name: '', lastError: '' };
    return JSON.parse(this.mod.UTF8ToString(this.mod._vwug_ir_status_json())) as PeripheralStatus;
  }

  async resetPairing(): Promise<void> {
    const wasRunning = Boolean(this.mod?._vwug_running());
    this.stopGamepad();
    await deleteSystemFile('flash.bin.overlay');
    await deleteSystemFile('uic_eeprom.bin.overlay');
    await deleteSystemFile('gamepad_wifi_memory.bin');
    if (this.mod) {
      for (const extra of ['flash.bin.overlay', 'uic_eeprom.bin.overlay', 'gamepad_wifi_memory.bin']) {
        if (this.mod.FS.analyzePath(`${MEMFS_SYS_DIR}/${extra}`).exists) {
          this.mod.FS.unlink(`${MEMFS_SYS_DIR}/${extra}`);
        }
      }
    }
    if (wasRunning) {
      await this.startGamepad();
    }
  }

  pressPower(): void {
    void this.audio.ensureStarted();
    const running = this.getStatus().power === 'running';
    this.input.triggerPowerPulse(running ? 1600 : 250);
  }

  pressSync(): void {
    void this.audio.ensureStarted();
    this.mod?._vwug_press_sync();
  }

  pressTv(): void {
    void this.audio.ensureStarted();
    this.mod?._vwug_press_tv();
  }

  applyPrefs(): void {
    savePrefs(this.prefs);
    this.input.setKeyMap(this.prefs.keyMap);
    // Allow immediate switch if user changed camera/mic device while firmware has it open
    this.camAttempted = false;
    this.micAttempted = false;
    if (this.prefs.cameraDeviceId === 'off') this.input.stopCamera();
    if (this.prefs.micDeviceId === 'off') this.audio.stopMicrophone();
    this.syncUsbAccessories();
  }

  getStatus(): GamePadStatus {
    if (!this.mod) {
      return {
        power: 'off',
        bootMode: 0,
        subParam0: 0,
        wakeListening: false,
        wakeChannel: 0,
        hasWakeMemory: false,
        homeLed: 0,
        batteryLed: 0,
        batteryBrightness: 0,
        rumbling: false,
        sensorBarOn: false,
        cameraOn: false,
        micOn: false,
        volume: 255,
        battery: 6,
        charger: true,
        headphones: false,
        cycles: 0,
      };
    }
    const json = this.mod.UTF8ToString(this.mod._vwug_get_status_json());
    return JSON.parse(json) as GamePadStatus;
  }

  getUsbStatus(): UsbWifiStatus {
    if (!this.mod) {
      return {
        active: false,
        starting: false,
        linked: false,
        wakeListening: false,
        wakeChannel: 0,
        adapterName: '',
        ssid: '',
        channel: 0,
        rssi: 0,
        lastError: '',
      };
    }
    const json = this.mod.UTF8ToString(this.mod._vwug_usb_status_json());
    return JSON.parse(json) as UsbWifiStatus;
  }

  private startLoop(): void {
    const tick = (nowMs: number) => {
      this.rafId = requestAnimationFrame(tick);
      if (!this.mod) return;

      // 1. Sample input & push to GamePad UIC
      const inp = this.input.sample();
      this.mod._vwug_set_input(
        inp.buttons,
        inp.l3 ? 1 : 0,
        inp.r3 ? 1 : 0,
        inp.power ? 1 : 0,
        inp.lx,
        inp.ly,
        inp.rx,
        inp.ry,
        inp.touch ? 1 : 0,
        inp.tx,
        inp.ty,
      );

      const mot = this.input.sampleMotion();
      if (mot) {
        this.mod._vwug_set_motion(mot.ax, mot.ay, mot.az, mot.gx, mot.gy, mot.gz);
      }

      // 2. Blit 854x480 screen when generation advances
      const gen = this.mod._vwug_screen_generation();
      if (gen !== this.lastScreenGen && this.ctx2d && this.imageData) {
        this.lastScreenGen = gen;
        const powered = this.mod._vwug_copy_screen() !== 0;
        if (powered) {
          const ptr = this.mod._vwug_screen_ptr();
          this.imageData.data.set(this.mod.HEAPU8.subarray(ptr, ptr + SCREEN_W * SCREEN_H * 4));
          this.ctx2d.putImageData(this.imageData, 0, 0);
        } else {
          this.ctx2d.fillStyle = '#000000';
          this.ctx2d.fillRect(0, 0, SCREEN_W, SCREEN_H);
        }
      }

      // 3. Drain 48 kHz stereo speaker ring buffer into AudioWorklet
      const frames = this.mod._vwug_speaker_pull(2048);
      if (frames > 0) {
        const ptr = this.mod._vwug_speaker_ptr();
        const view = this.mod.HEAP16.subarray(ptr >> 1, (ptr >> 1) + frames * 2);
        this.audio.pushSpeakerSamples(view);
      }

      // 4. Periodic status, rumble, mic, camera, and OPFS flash sync (~10 Hz)
      if (nowMs - this.lastStatusEmitMs >= 100) {
        this.lastStatusEmitMs = nowMs;
        const st = this.getStatus();
        const usb = this.getUsbStatus();
        this.input.applyRumble(st.rumbling);

        // Save last connected 5 GHz channel for instant reconnects
        if (usb.linked && usb.channel > 0 && usb.channel !== this.prefs.usbLastChannel) {
          this.prefs.usbLastChannel = usb.channel;
          savePrefs(this.prefs);
        }

        // Auto-open selected (or default) browser mic & camera ONLY if permission was already granted
        // in Settings (never interrupts gameplay with a surprise browser permission popup).
        const micId = this.prefs.micDeviceId || 'default';
        if (st.micOn && micId !== 'off' && this.micPermGranted) {
          if (!this.micAttempted) {
            this.micAttempted = true;
            void this.audio.updateMicrophone(true, micId, (mono16) => {
              if (!this.mod || !this.micScratchPtr) return;
              const n = Math.min(mono16.length, 2048);
              this.mod.HEAP16.set(mono16.subarray(0, n), this.micScratchPtr >> 1);
              this.mod._vwug_mic_push(this.micScratchPtr, n);
            });
          }
        } else {
          this.micAttempted = false;
          void this.audio.updateMicrophone(false, '', () => {});
        }

        const camId = this.prefs.cameraDeviceId || 'default';
        if (st.cameraOn && camId !== 'off' && this.camPermGranted) {
          if (!this.camAttempted) {
            this.camAttempted = true;
            void this.input.updateCamera(true, camId);
          }
        } else {
          this.camAttempted = false;
          void this.input.updateCamera(false, '');
        }

        this.onStatus?.(st, usb);
      }

      // Push webcam frames at ~15 fps whenever camera stream is active
      if (this.camAttempted && nowMs - this.lastCamFrameMs >= 66) {
        const frame = this.input.grabCameraFrame();
        if (frame && this.camScratchPtr) {
          this.lastCamFrameMs = nowMs;
          this.mod.HEAPU8.set(frame, this.camScratchPtr);
          this.mod._vwug_camera_push(this.camScratchPtr);
        }
      }

      // Sync dirty uic_eeprom.bin.overlay, flash.bin.overlay & gamepad_wifi_memory.bin to OPFS every 1s
      if (nowMs - this.lastSyncCheckMs >= 1000) {
        this.lastSyncCheckMs = nowMs;
        void this.syncMemfsToOpfs();
      }
    };
    this.rafId = requestAnimationFrame(tick);
  }

  private fnv1a(bytes: Uint8Array): number {
    let h = 2166136261 >>> 0;
    for (let i = 0; i < bytes.length; i++) {
      h ^= bytes[i];
      h = Math.imul(h, 16777619) >>> 0;
    }
    return h || 1;
  }

  async syncMemfsToOpfs(): Promise<void> {
    if (!this.mod || this.syncInFlight) return;
    this.syncInFlight = true;
    try {
      // 1. UIC EEPROM overlay (2 KiB — holds Wii U pairing credentials, console MAC, WPA2 PSK!)
      const eepPath = `${MEMFS_SYS_DIR}/uic_eeprom.bin.overlay`;
      if (this.mod.FS.analyzePath(eepPath).exists) {
        const data = this.mod.FS.readFile(eepPath);
        const h = this.fnv1a(data);
        if (h !== this.lastEepromHash) {
          await writeSystemFile('uic_eeprom.bin.overlay', data);
          this.lastEepromHash = h;
        }
      }

      // 2. Wi-Fi wake memory (WoWL filter for Standby wake)
      const wakePath = `${MEMFS_SYS_DIR}/gamepad_wifi_memory.bin`;
      if (this.mod.FS.analyzePath(wakePath).exists) {
        const data = this.mod.FS.readFile(wakePath);
        const h = this.fnv1a(data);
        if (h !== this.lastWakeHash) {
          await writeSystemFile('gamepad_wifi_memory.bin', data);
          this.lastWakeHash = h;
        }
      }

      // 3. SPI flash overlay (32 MiB — holds pairing flag, TV remote brand, Quick Start cache, settings)
      const ovPath = `${MEMFS_SYS_DIR}/flash.bin.overlay`;
      if (this.mod.FS.analyzePath(ovPath).exists) {
        const mtime = this.mod.FS.stat(ovPath).mtime.getTime();
        if (mtime !== this.lastOverlayMtime) {
          await writeSystemFile('flash.bin.overlay', this.mod.FS.readFile(ovPath));
          this.lastOverlayMtime = mtime;
        }
      }
    } catch {
      // Ignore transient write errors
    } finally {
      this.syncInFlight = false;
    }
  }
}
