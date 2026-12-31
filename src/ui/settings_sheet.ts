import { adapterGuide } from './adapter_guide.js';
import { appearancePicker } from './appearance.js';
import type { GamePadEngine, UsbWifiStatus } from '../runtime/gamepad_engine.js';
import { DEFAULT_KEY_MAP, savePrefs } from '../runtime/storage.js';
import { isWebSerialSupported, isWebUsbSupported } from '../runtime/webusb_bridge.js';
import { ICONS } from './icons.js';

type TabId = 'general' | 'devices' | 'controls';

const KEY_LABELS: [string, string][] = [
  ['A', 'A'],
  ['B', 'B'],
  ['X', 'X'],
  ['Y', 'Y'],
  ['Up', 'D-Pad Up'],
  ['Down', 'D-Pad Down'],
  ['Left', 'D-Pad Left'],
  ['Right', 'D-Pad Right'],
  ['L', 'L'],
  ['R', 'R'],
  ['ZL', 'ZL'],
  ['ZR', 'ZR'],
  ['Plus', '+ (Start)'],
  ['Minus', '− (Select)'],
  ['Home', 'Home'],
  ['L3', 'Left stick click'],
  ['R3', 'Right stick click'],
];

function prettyKey(code: string): string {
  if (!code) return 'Unbound';
  if (code.startsWith('Key')) return code.slice(3);
  if (code.startsWith('Digit')) return code.slice(5);
  return code;
}

export class SettingsSheet {
  private readonly backdrop: HTMLDivElement;
  private readonly sheet: HTMLDivElement;
  private readonly panes: Record<TabId, HTMLDivElement>;
  private readonly tabs: Record<TabId, HTMLButtonElement>;

  // General controls
  private readonly adapterSelect: HTMLSelectElement;
  private readonly addWifiBtn: HTMLButtonElement;
  private readonly wifiStatusEl: HTMLSpanElement;
  private readonly usbFooterEl: HTMLDivElement;
  private readonly redownloadBtn: HTMLButtonElement;

  // Devices controls
  private readonly cameraSelect: HTMLSelectElement;
  private readonly allowCamBtn: HTMLButtonElement;
  private readonly micSelect: HTMLSelectElement;
  private readonly allowMicBtn: HTMLButtonElement;
  private readonly nfcSelect: HTMLSelectElement;
  private readonly addNfcBtn: HTMLButtonElement;
  private readonly nfcStatusEl: HTMLSpanElement;
  private readonly irSelect: HTMLSelectElement;
  private readonly addIrBtn: HTMLButtonElement;
  private readonly irMenu: HTMLDivElement;
  private readonly addIrdroidItem: HTMLButtonElement;
  private readonly addStirItem: HTMLButtonElement;
  private readonly irStatusEl: HTMLSpanElement;

  // Controls pane
  private readonly virtualControlsCheck: HTMLInputElement;
  private readonly controllerStatusEl: HTMLSpanElement;
  private readonly keybindListEl: HTMLDivElement;
  private readonly restoreKeysBtn: HTMLButtonElement;

  private listeningAction: string | null = null;
  private onRedownload?: () => void;
  private onVirtualControlsChanged?: (show: boolean) => void;

  private readonly onGlobalKeyDown = (e: KeyboardEvent) => {
    if (this.backdrop.classList.contains('hidden')) return;
    if (this.listeningAction) {
      e.preventDefault();
      e.stopPropagation();
      if (e.code !== 'Escape') {
        this.engine.prefs.keyMap[this.listeningAction] = e.code;
        this.engine.applyPrefs();
      }
      this.listeningAction = null;
      this.renderKeybinds();
      return;
    }
    if (e.key === 'Escape') {
      if (!this.irMenu.classList.contains('hidden')) {
        this.irMenu.classList.add('hidden');
        return;
      }
      this.close();
    }
  };

  constructor(
    private readonly engine: GamePadEngine,
    opts: { onRedownload: () => void; onVirtualControlsChanged?: (show: boolean) => void },
  ) {
    this.onRedownload = opts.onRedownload;
    this.onVirtualControlsChanged = opts.onVirtualControlsChanged;
    this.backdrop = document.createElement('div');
    this.backdrop.className = 'sheet-backdrop hidden';
    this.backdrop.setAttribute('role', 'dialog');
    this.backdrop.setAttribute('aria-modal', 'true');
    this.backdrop.setAttribute('aria-label', 'WebDRC settings');

    this.backdrop.innerHTML = `
      <div class="sheet settings-sheet" data-testid="settings-sheet" data-el="sheet">
        <div class="settings-toolbar">
          <button type="button" class="settings-tab active" data-tab="general">
            ${ICONS.settings}
            <span>General</span>
          </button>
          <button type="button" class="settings-tab" data-tab="devices">
            ${ICONS.devices}
            <span>Devices</span>
          </button>
          <button type="button" class="settings-tab" data-tab="controls">
            ${ICONS.controller}
            <span>Controls</span>
          </button>
          <button type="button" class="sheet-close-btn" data-el="close" aria-label="Close">
            ${ICONS.close}
          </button>
        </div>

        <div class="sheet-scroll">
          <!-- General Pane -->
          <div class="form-body" data-pane="general">
            <div class="form-section-title">Appearance</div>
            ${appearancePicker}

            <div class="form-section-title">Wi-Fi</div>
            <div class="form-group">
              <div class="form-row">
                <span class="form-label">USB adapter</span>
                <div class="form-row-controls">
                  <select class="ui-select" aria-label="USB adapter" data-el="adapter"></select>
                  <button type="button" class="ui-btn icon-btn" data-el="add-wifi" title="Add Wi-Fi adapter…" aria-label="Add Wi-Fi adapter">${ICONS.plus}</button>
                </div>
              </div>
              <div class="form-row">
                <span class="form-label">Status</span>
                <span class="form-value" data-el="wifi-status">Not connected</span>
              </div>
            </div>

            <div class="form-footer" data-el="usb-footer" hidden>Use Chrome or Edge to connect a USB adapter.</div>

            <details class="disclosure">
              <summary>Compatible adapters</summary>
              ${adapterGuide}
            </details>

            <div class="form-section-title">Software</div>
            <div class="form-group">
              <div class="form-row">
                <span class="form-label">GamePad firmware</span>
                <button type="button" class="ui-btn" data-el="redownload">Reinstall…</button>
              </div>
            </div>
            <div class="form-footer project-links">
              WebDRC by ravensclawx · <a href="${__GITHUB_REPOSITORY__}" target="_blank" rel="noopener noreferrer">GitHub ↗</a>
              · <a href="./THIRD_PARTY.md" target="_blank" rel="noopener">Licenses</a>
            </div>
          </div>

          <!-- Devices Pane -->
          <div class="form-body" data-pane="devices" style="display:none">
            <div class="form-section-title">Camera and microphone</div>
            <div class="form-group">
              <div class="form-row">
                <span class="form-label">Camera</span>
                <div class="form-row-controls">
                  <select class="ui-select" aria-label="Camera" data-el="camera" style="display:none"></select>
                  <button type="button" class="ui-btn" data-el="allow-cam">Allow…</button>
                </div>
              </div>
              <div class="form-row">
                <span class="form-label">Microphone</span>
                <div class="form-row-controls">
                  <select class="ui-select" aria-label="Microphone" data-el="mic" style="display:none"></select>
                  <button type="button" class="ui-btn" data-el="allow-mic">Allow…</button>
                </div>
              </div>
            </div>

            <div class="form-section-title">NFC reader</div>
            <div class="form-group">
              <div class="form-row">
                <span class="form-label">Reader</span>
                <div class="form-row-controls">
                  <select class="ui-select" aria-label="NFC reader" data-el="nfc-select"></select>
                  <button type="button" class="ui-btn icon-btn" data-el="add-nfc" title="Add NFC reader…" aria-label="Add NFC reader">${ICONS.plus}</button>
                </div>
              </div>
              <div class="form-row">
                <span class="form-label">Status</span>
                <span class="form-value" data-el="nfc-status">Not connected</span>
              </div>
            </div>

            <div class="form-section-title">Infrared</div>
            <div class="form-group" style="overflow:visible">
              <div class="form-row">
                <span class="form-label">Adapter</span>
                <div class="form-row-controls">
                  <select class="ui-select" aria-label="Infrared adapter" data-el="ir-select"></select>
                  <div class="popover-anchor">
                    <button type="button" class="ui-btn icon-btn" data-el="add-ir" title="Add infrared adapter…" aria-label="Add infrared adapter">${ICONS.plus}</button>
                    <div class="ui-menu hidden" data-el="ir-menu">
                      <button type="button" class="ui-menu-item" data-el="add-irdroid">USB Infrared Toy / Irdroid…</button>
                      <button type="button" class="ui-menu-item" data-el="add-stir">SigmaTel STIr4200 (IrDA)…</button>
                    </div>
                  </div>
                </div>
              </div>
              <div class="form-row">
                <span class="form-label">Status</span>
                <span class="form-value" data-el="ir-status">Not connected</span>
              </div>
            </div>
          </div>

          <!-- Controls Pane -->
          <div class="form-body" data-pane="controls" style="display:none">
            <div class="form-section-title">GamePad</div>
            <div class="form-group">
              <div class="form-row">
                <span class="form-label">Show on-screen controls</span>
                <label class="ui-switch">
                  <input type="checkbox" aria-label="Show on-screen controls" data-el="virtual-controls" />
                  <span class="ui-switch-track"></span>
                </label>
              </div>
            </div>

            <div class="form-section-title">Controller</div>
            <div class="form-group">
              <div class="form-row">
                <span class="form-label">Status</span>
                <span class="form-value" data-el="controller-status">Not connected</span>
              </div>
            </div>

            <div class="form-section-title" style="display:flex;justify-content:space-between;align-items:center">
              <span>Keyboard</span>
              <button type="button" class="ui-btn" data-el="restore-keys">Reset keys</button>
            </div>
            <div class="form-group" data-el="keybind-list"></div>

            <div class="form-section-title">Shortcuts</div>
            <div class="form-group">
              <div class="form-row"><span class="form-label">Power</span><span class="mono-metric">⌘P / Ctrl+P</span></div>
              <div class="form-row"><span class="form-label">Sync</span><span class="mono-metric">⌘Y / Ctrl+Y</span></div>
              <div class="form-row"><span class="form-label">TV</span><span class="mono-metric">⌘T / Ctrl+T</span></div>
              <div class="form-row"><span class="form-label">Full screen</span><span class="mono-metric">F11</span></div>
              <div class="form-row"><span class="form-label">Settings</span><span class="mono-metric">⌘, / Ctrl+,</span></div>
            </div>
          </div>
        </div>
      </div>
    `;

    const q = <T extends HTMLElement>(sel: string) => this.backdrop.querySelector<T>(`[data-el="${sel}"]`)!;
    this.sheet = q('sheet');
    this.panes = {
      general: this.backdrop.querySelector('[data-pane="general"]')!,
      devices: this.backdrop.querySelector('[data-pane="devices"]')!,
      controls: this.backdrop.querySelector('[data-pane="controls"]')!,
    };
    this.tabs = {
      general: this.backdrop.querySelector('[data-tab="general"]')!,
      devices: this.backdrop.querySelector('[data-tab="devices"]')!,
      controls: this.backdrop.querySelector('[data-tab="controls"]')!,
    };

    this.adapterSelect = q('adapter');
    this.addWifiBtn = q('add-wifi');
    this.wifiStatusEl = q('wifi-status');
    this.usbFooterEl = q('usb-footer');
    this.redownloadBtn = q('redownload');

    this.cameraSelect = q('camera');
    this.allowCamBtn = q('allow-cam');
    this.micSelect = q('mic');
    this.allowMicBtn = q('allow-mic');
    this.nfcSelect = q('nfc-select');
    this.addNfcBtn = q('add-nfc');
    this.nfcStatusEl = q('nfc-status');
    this.irSelect = q('ir-select');
    this.addIrBtn = q('add-ir');
    this.irMenu = q('ir-menu');
    this.addIrdroidItem = q('add-irdroid');
    this.addStirItem = q('add-stir');
    this.irStatusEl = q('ir-status');

    this.virtualControlsCheck = q('virtual-controls');
    this.controllerStatusEl = q('controller-status');
    this.keybindListEl = q('keybind-list');
    this.restoreKeysBtn = q('restore-keys');

    q('close').addEventListener('click', () => this.close());
    this.backdrop.addEventListener('click', (e) => {
      if (e.target === this.backdrop) {
        this.close();
        return;
      }
      if (!this.irMenu.classList.contains('hidden') && !this.irMenu.contains(e.target as Node) && e.target !== this.addIrBtn) {
        this.irMenu.classList.add('hidden');
      }
    });
    window.addEventListener('keydown', this.onGlobalKeyDown);

    (Object.keys(this.tabs) as TabId[]).forEach((id) => {
      this.tabs[id].addEventListener('click', () => this.selectTab(id));
    });

    // General events
    this.adapterSelect.addEventListener('change', () => {
      this.engine.prefs.selectedUsbKey = this.adapterSelect.value;
      savePrefs(this.engine.prefs);
      void this.engine.startUsbWifi();
    });
    this.addWifiBtn.addEventListener('click', async () => {
      try {
        await this.engine.connectNewUsbAdapter();
        this.refreshAdapters();
      } catch (err) {
        if (err instanceof Error && err.name !== 'NotFoundError') {
          this.wifiStatusEl.textContent = 'Couldn’t connect';
        }
      }
    });
    this.redownloadBtn.addEventListener('click', () => {
      this.close();
      this.onRedownload?.();
    });

    // Devices events
    this.cameraSelect.addEventListener('change', () => {
      this.engine.prefs.cameraDeviceId = this.cameraSelect.value;
      this.engine.applyPrefs();
    });
    this.allowCamBtn.addEventListener('click', async () => {
      try {
        await this.engine.requestMediaAccess('camera');
        await this.refreshMediaDevices();
      } catch {
        // User dismissed or no camera present
      }
    });

    this.micSelect.addEventListener('change', () => {
      this.engine.prefs.micDeviceId = this.micSelect.value;
      this.engine.applyPrefs();
    });
    this.allowMicBtn.addEventListener('click', async () => {
      try {
        await this.engine.requestMediaAccess('microphone');
        await this.refreshMediaDevices();
      } catch {
        // User dismissed or no microphone present
      }
    });

    this.nfcSelect.addEventListener('change', () => {
      this.engine.prefs.selectedNfcKey = this.nfcSelect.value;
      this.engine.applyPrefs();
    });
    this.addNfcBtn.addEventListener('click', async () => {
      try {
        await this.engine.connectNewNfcAdapter();
        this.refreshAdapters();
      } catch (err) {
        if (err instanceof Error && err.name !== 'NotFoundError') {
          this.nfcStatusEl.textContent = 'Couldn’t connect';
        }
      }
    });

    this.irSelect.addEventListener('change', () => {
      this.engine.prefs.selectedIrKey = this.irSelect.value;
      this.engine.applyPrefs();
    });
    this.addIrBtn.addEventListener('click', (e) => {
      e.stopPropagation();
      this.irMenu.classList.toggle('hidden');
    });
    this.addIrdroidItem.addEventListener('click', async () => {
      this.irMenu.classList.add('hidden');
      try {
        await this.engine.connectNewIrAdapter('irdroid');
        this.refreshAdapters();
      } catch (err) {
        if (err instanceof Error && err.name !== 'NotFoundError') {
          this.irStatusEl.textContent = 'Couldn’t connect';
        }
      }
    });
    this.addStirItem.addEventListener('click', async () => {
      this.irMenu.classList.add('hidden');
      try {
        await this.engine.connectNewIrAdapter('stir4200');
        this.refreshAdapters();
      } catch (err) {
        if (err instanceof Error && err.name !== 'NotFoundError') {
          this.irStatusEl.textContent = 'Couldn’t connect';
        }
      }
    });

    // Controls events
    this.virtualControlsCheck.addEventListener('change', () => {
      this.engine.prefs.showOnScreenControls = this.virtualControlsCheck.checked;
      savePrefs(this.engine.prefs);
      this.onVirtualControlsChanged?.(this.virtualControlsCheck.checked);
    });
    this.restoreKeysBtn.addEventListener('click', () => {
      this.engine.prefs.keyMap = { ...DEFAULT_KEY_MAP };
      this.engine.applyPrefs();
      this.renderKeybinds();
    });
  }

  get element(): HTMLElement {
    return this.backdrop;
  }

  open(tab: TabId = 'general'): void {
    this.irMenu.classList.add('hidden');
    this.selectTab(tab);
    this.refreshAll();
    this.backdrop.classList.remove('hidden');
    this.tabs[tab].focus({ preventScroll: true });
    this.engine.input.keyboardSuspended = true;
  }

  close(): void {
    this.listeningAction = null;
    this.irMenu.classList.add('hidden');
    this.backdrop.classList.add('hidden');
    this.engine.input.keyboardSuspended = false;
  }

  isOpen(): boolean {
    return !this.backdrop.classList.contains('hidden');
  }

  selectTab(id: TabId): void {
    this.irMenu.classList.add('hidden');
    (Object.keys(this.panes) as TabId[]).forEach((k) => {
      this.panes[k].style.display = k === id ? '' : 'none';
      this.tabs[k].classList.toggle('active', k === id);
      this.tabs[k].setAttribute('aria-pressed', String(k === id));
    });
    this.sheet.querySelector('.sheet-scroll')!.scrollTop = 0;
    if (id === 'devices') {
      void this.refreshMediaDevices();
      this.refreshAdapters();
    }

  }

  refreshAll(): void {
    this.refreshAdapters();
    void this.refreshMediaDevices();
    this.updateLiveStatus(this.engine.getUsbStatus());
    this.virtualControlsCheck.checked = this.engine.prefs.showOnScreenControls;
    this.renderKeybinds();
  }

  refreshAdapters(): void {
    const usbOk = isWebUsbSupported();
    const serialOk = isWebSerialSupported();
    const addOpt = (sel: HTMLSelectElement, val: string, label: string) => {
      const o = document.createElement('option');
      o.value = val;
      o.textContent = label;
      sel.appendChild(o);
    };

    // 1. Wi-Fi
    this.addWifiBtn.disabled = !usbOk;
    this.adapterSelect.disabled = !usbOk;
    this.usbFooterEl.hidden = usbOk;
    const wifiList = this.engine.usbBridge.getWifiAdapters();
    this.adapterSelect.innerHTML = '';
    addOpt(this.adapterSelect, '', 'Automatic');
    wifiList.forEach((adapter, i) => addOpt(this.adapterSelect, adapter.key, `Adapter ${i + 1}`));
    this.adapterSelect.hidden = wifiList.length < 2;
    this.adapterSelect.value = wifiList.some((a) => a.key === this.engine.prefs.selectedUsbKey)
      ? this.engine.prefs.selectedUsbKey
      : '';

    // 2. NFC reader
    this.addNfcBtn.disabled = !usbOk;
    this.nfcSelect.disabled = !usbOk;
    const nfcList = this.engine.usbBridge.getNfcAdapters();
    this.nfcSelect.innerHTML = '';
    addOpt(this.nfcSelect, '', 'Automatic');
    for (const a of nfcList) addOpt(this.nfcSelect, a.key, a.name);
    addOpt(this.nfcSelect, 'off', 'Off');
    this.nfcSelect.value =
      this.engine.prefs.selectedNfcKey === 'off' || nfcList.some((a) => a.key === this.engine.prefs.selectedNfcKey)
        ? this.engine.prefs.selectedNfcKey
        : '';

    // 3. Infrared Adapter
    this.addIrdroidItem.disabled = !serialOk;
    this.addStirItem.disabled = !usbOk;
    this.addIrBtn.disabled = !serialOk && !usbOk;
    this.irSelect.disabled = !serialOk && !usbOk;
    const irList = this.engine.usbBridge.getIrAdapters();
    this.irSelect.innerHTML = '';
    addOpt(this.irSelect, '', 'Automatic');
    for (const a of irList) addOpt(this.irSelect, a.key, a.name);
    addOpt(this.irSelect, 'off', 'Off');
    this.irSelect.value =
      this.engine.prefs.selectedIrKey === 'off' || irList.some((a) => a.key === this.engine.prefs.selectedIrKey)
        ? this.engine.prefs.selectedIrKey
        : '';
  }

  private async refreshMediaDevices(): Promise<void> {
    const perms = await this.engine.refreshMediaPermissions();
    this.cameraSelect.style.display = perms.camera ? '' : 'none';
    this.allowCamBtn.style.display = perms.camera ? 'none' : '';
    this.micSelect.style.display = perms.microphone ? '' : 'none';
    this.allowMicBtn.style.display = perms.microphone ? 'none' : '';

    if (!perms.camera && !perms.microphone) return;

    const fill = (sel: HTMLSelectElement, devices: MediaDeviceInfo[], current: string, kindLabel: string) => {
      sel.innerHTML = '';
      const add = (val: string, text: string) => {
        const o = document.createElement('option');
        o.value = val;
        o.textContent = text;
        sel.appendChild(o);
      };
      add('default', 'Automatic');
      devices.forEach((d, i) => {
        if (!d.deviceId || d.deviceId === 'default' || d.deviceId === 'communications') return;
        add(d.deviceId, d.label || `${kindLabel} ${i + 1}`);
      });
      add('off', 'Off');
      const target = current || 'default';
      sel.value = Array.from(sel.options).some((o) => o.value === target) ? target : 'default';
    };

    try {
      const list = navigator.mediaDevices?.enumerateDevices ? await navigator.mediaDevices.enumerateDevices() : [];
      if (perms.camera) {
        fill(
          this.cameraSelect,
          list.filter((d) => d.kind === 'videoinput'),
          this.engine.prefs.cameraDeviceId,
          'Camera',
        );
      }
      if (perms.microphone) {
        fill(
          this.micSelect,
          list.filter((d) => d.kind === 'audioinput'),
          this.engine.prefs.micDeviceId,
          'Microphone',
        );
      }
    } catch {
      if (perms.camera) fill(this.cameraSelect, [], this.engine.prefs.cameraDeviceId, 'Camera');
      if (perms.microphone) fill(this.micSelect, [], this.engine.prefs.micDeviceId, 'Microphone');
    }
  }

  updateLiveStatus(usb: UsbWifiStatus): void {
    const showStatus = (element: HTMLElement, active: boolean, off = false) => {
      const label = off ? 'Off' : active ? 'Connected' : 'Not connected';
      if (element.textContent !== label) element.textContent = label;
      element.classList.toggle('connected', active && !off);
    };
    showStatus(this.wifiStatusEl, usb.active);
    showStatus(this.nfcStatusEl, this.engine.getNfcStatus().active, this.engine.prefs.selectedNfcKey === 'off');
    showStatus(this.irStatusEl, this.engine.getIrStatus().active, this.engine.prefs.selectedIrKey === 'off');

    showStatus(this.controllerStatusEl, this.engine.input.getConnectedControllers().length > 0);
  }

  private renderKeybinds(): void {
    this.keybindListEl.innerHTML = '';
    for (const [action, label] of KEY_LABELS) {
      const row = document.createElement('div');
      row.className = 'form-row';
      const lbl = document.createElement('span');
      lbl.className = 'form-label';
      lbl.textContent = label;
      const cap = document.createElement('button');
      cap.type = 'button';
      cap.className = 'keycap' + (this.listeningAction === action ? ' listening' : '');
      cap.textContent = this.listeningAction === action ? 'Press a key…' : prettyKey(this.engine.prefs.keyMap[action]);
      cap.addEventListener('click', () => {
        this.listeningAction = this.listeningAction === action ? null : action;
        this.renderKeybinds();
      });
      row.append(lbl, cap);
      this.keybindListEl.appendChild(row);
    }
  }
}
