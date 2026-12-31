import type { GamePadEngine } from '../runtime/gamepad_engine.js';
import { savePrefs } from '../runtime/storage.js';
import { adapterGuide } from './adapter_guide.js';
import { isWebSerialSupported, isWebUsbSupported } from '../runtime/webusb_bridge.js';
import { appearancePicker } from './appearance.js';
import { ICONS } from './icons.js';

const devices = {
  wifi: ['USB Wi-Fi adapter', 'For Wii U consoles', ICONS.wifi],
  camera: ['Camera', 'Take photos in games', ICONS.camera],
  microphone: ['Microphone', 'Use your voice in games', ICONS.mic],
  nfc: ['NFC reader', 'Scan amiibo with a Sony PaSoRi', ICONS.antenna],
  irdroid: ['TV remote', 'Control your TV with Irdroid or IR Toy', ICONS.tv],
  stir4200: ['Infrared', 'Use a SigmaTel STIr4200', ICONS.devices],
} as const;
type Device = keyof typeof devices;

function deviceRow(id: Device) {
  const [label, hint, icon] = devices[id];
  return `<div class="form-row permission">
    ${icon}<div>${label}<small>${hint}</small></div>
    <button class="ui-btn" data-access="${id}" aria-label="Allow ${label}">Allow</button>
  </div>`;
}

export const onboardingPages = `
  <div class="wizard-top">
    <button class="back" data-el="back">‹ Back</button>
    <span data-el="step"></span>
  </div>
  <div class="sheet-scroll wizard-scroll">
    <section data-page="welcome">
      <header class="sheet-hero">
        <img class="brand-icon" src="./webdrc.svg" alt="" width="76" height="76">
        <h1>Welcome to WebDRC</h1>
        <p>Choose your controls, connect devices and install GamePad firmware.</p>
      </header>
      <div class="form-body">
        <div class="form-section-title">Appearance</div>
        ${appearancePicker}
        <div class="form-section-title">Controls</div>
        <div class="form-group">
          <label class="form-row">Show on-screen controls
            <span class="ui-switch"><input type="checkbox" data-el="show-controls"><span class="ui-switch-track"></span></span>
          </label>
        </div>
        <div class="form-footer">You can also use a keyboard or a controller.</div>
      </div>
    </section>
    <section data-page="wifi" hidden>
      <header class="sheet-hero">
        <img src="./wifi-adapter.png" width="138" height="92" alt="USB Wi-Fi adapter">
        <h1>Connect a console</h1>
        <p>Plug in your adapter and allow access, or continue without a console.</p>
      </header>
      <div class="form-body">
        <div class="form-group">${deviceRow('wifi')}</div>
        <div class="form-section-title">Compatible adapters</div>
        ${adapterGuide}
      </div>
    </section>
    <section data-page="devices" hidden>
      <header class="sheet-hero">
        <div class="app-icon">${ICONS.devices}</div>
        <h1>Choose your devices</h1>
        <p>Allow only what you want to use. You can change these choices in Settings.</p>
      </header>
      <div class="form-body">
        <div class="form-group">${deviceRow('camera')}${deviceRow('microphone')}</div>
        <div class="form-section-title">Accessories</div>
        <div class="form-group">${deviceRow('nfc')}${deviceRow('irdroid')}${deviceRow('stir4200')}</div>
      </div>
    </section>
    <section data-page="ready" hidden>
      <header class="sheet-hero">
        <div class="app-icon">${ICONS.power}</div>
        <h1>WebDRC is ready</h1>
        <p>Press Power to turn it on. When your console shows the pairing symbols, press Sync on the GamePad.</p>
      </header>
    </section>
  </div>
  <div class="wizard-message" role="status"></div>
  <div class="sheet-actions wizard-actions">
    <button class="ui-btn primary" data-el="next">Continue</button>
  </div>
`;

const steps = ['welcome', 'wifi', 'devices', 'firmware'] as const;
type Step = typeof steps[number] | 'ready';

export class Onboarding {
  private readonly buttons: HTMLButtonElement[];
  private readonly message: HTMLElement;
  private page: Step = 'welcome';

  constructor(
    private readonly root: HTMLElement,
    private readonly engine: GamePadEngine,
    private readonly finish: () => void,
    onControls: (show: boolean) => void,
  ) {
    const get = <T extends HTMLElement>(name: string) => root.querySelector<T>(`[data-el="${name}"]`)!;
    const controls = get<HTMLInputElement>('show-controls');
    controls.checked = engine.prefs.showOnScreenControls;
    controls.onchange = () => {
      engine.prefs.showOnScreenControls = controls.checked;
      savePrefs(engine.prefs);
      onControls(controls.checked);
    };
    this.message = root.querySelector('.wizard-message')!;
    this.buttons = Array.from(root.querySelectorAll('[data-access]'));
    for (const button of this.buttons) {
      button.onclick = () => void this.request(button, button.dataset.access as Device);
    }
    get('next').onclick = () => {
      if (this.page === 'ready') this.finish();
      else if (this.page !== 'firmware') this.show(steps[steps.indexOf(this.page) + 1]);
    };
    get('back').onclick = () => {
      if (this.page !== 'ready' && this.page !== 'welcome') this.show(steps[steps.indexOf(this.page) - 1]);
    };
  }

  installed(): void {
    this.show('ready');
  }

  open(firstRun: boolean): void {
    this.show(firstRun ? 'welcome' : 'firmware');
    this.root.querySelector<HTMLElement>('.wizard-top')!.hidden = !firstRun;
  }

  private show(page: Step): void {
    this.page = page;
    const ready = page === 'ready';
    const firmware = page === 'firmware';
    this.root.querySelectorAll<HTMLElement>('[data-page]').forEach(el => el.hidden = el.dataset.page !== page);
    this.root.querySelector<HTMLElement>('.wizard-scroll')!.hidden = firmware;
    this.root.querySelector<HTMLElement>('.wizard-actions')!.hidden = firmware;
    this.root.querySelector<HTMLElement>('.wizard-top')!.hidden = ready;
    this.root.querySelector<HTMLElement>('[data-el="step"]')!.textContent = ready ? '' : `Step ${steps.indexOf(page) + 1} of ${steps.length}`;
    this.root.querySelector<HTMLElement>('[data-el="back"]')!.hidden = page === 'welcome';
    const next = this.root.querySelector<HTMLButtonElement>('[data-el="next"]')!;
    next.textContent = ready ? 'Done' : page === 'welcome' ? 'Get started' : 'Continue';
    this.message.textContent = '';
    this.refresh();
    if (page === 'devices') void this.engine.refreshMediaPermissions().then(() => this.refresh());
    const scroll = this.root.querySelector<HTMLElement>('.sheet-scroll:not([hidden])')!;
    scroll.scrollTop = 0;
    const heading = scroll.querySelector<HTMLElement>('section:not([hidden]) h1, :scope > header h1')!;
    heading.tabIndex = -1;
    heading.focus({ preventScroll: true });
  }

  refresh(): void {
    if (this.page !== 'wifi' && this.page !== 'devices') return;
    const bridge = this.engine.usbBridge;
    for (const button of this.buttons) {
      const id = button.dataset.access as Device;
      const media = id === 'camera' || id === 'microphone';
      const available = media ? !!navigator.mediaDevices?.getUserMedia
        : id === 'irdroid' ? isWebSerialSupported() : isWebUsbSupported();
      const allowed = media ? this.engine.hasMediaPermission(id)
        : id === 'wifi' ? bridge.getWifiAdapters().length > 0
        : id === 'nfc' ? bridge.getNfcAdapters().length > 0
        : bridge.getIrAdapters().some(adapter => adapter.backend === id);
      button.disabled = !available || allowed || button.hasAttribute('aria-busy');
      button.textContent = allowed ? 'Allowed' : !available ? 'Unavailable' : button.hasAttribute('aria-busy') ? 'Waiting…' : 'Allow';
      button.classList.toggle('allowed', allowed);
      button.setAttribute('aria-label', `${devices[id][0]} — ${button.textContent}`);
    }
    const missingUsb = !isWebUsbSupported() || (this.page === 'devices' && !isWebSerialSupported());
    if (missingUsb && !this.message.textContent) {
      this.message.textContent = 'Use Chrome or Edge for USB accessories.';
    }
  }

  private async request(button: HTMLButtonElement, id: Device): Promise<void> {
    this.message.textContent = '';
    button.setAttribute('aria-busy', 'true');
    this.refresh();
    const current = this.page;
    try {
      const granted = id === 'camera' || id === 'microphone' ? await this.engine.requestMediaAccess(id)
        : id === 'wifi' ? await this.engine.connectNewUsbAdapter()
        : id === 'nfc' ? await this.engine.connectNewNfcAdapter()
        : await this.engine.connectNewIrAdapter(id);
      if (!granted && this.page === current) this.message.textContent = 'No device selected. You can try again or continue.';
    } catch (error) {
      if (this.page === current) {
        this.message.textContent = error instanceof Error && error.name === 'NotFoundError'
          ? 'No device selected. You can try again or continue.'
          : 'Access wasn’t granted. Check your browser permissions or continue without this device.';
      }
    } finally {
      button.removeAttribute('aria-busy');
      this.refresh();
    }
  }
}
