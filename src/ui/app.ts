import { bindAppearance } from './appearance.js';
import { GamePadEngine, SCREEN_H, SCREEN_W, type GamePadStatus, type UsbWifiStatus } from '../runtime/gamepad_engine.js';
import { isWebUsbSupported } from '../runtime/webusb_bridge.js';
import { GamePadControlsController } from './gamepad_controls.js';
import { ICONS } from './icons.js';
import { SettingsSheet } from './settings_sheet.js';
import { SetupSheet } from './setup_sheet.js';

export class App {
  private readonly engine = new GamePadEngine();
  private readonly setupSheet: SetupSheet;
  private readonly settingsSheet: SettingsSheet;
  private controls!: GamePadControlsController;

  private viewportEl!: HTMLDivElement;
  private canvas!: HTMLCanvasElement;
  private overlayEl!: HTMLDivElement;
  private overlayTitleEl!: HTMLDivElement;
  private overlaySubtitleEl!: HTMLDivElement;
  private overlaySetupBtn!: HTMLButtonElement;

  private statusPillEl!: HTMLButtonElement;
  private statusDotEl!: HTMLSpanElement;
  private statusTextEl!: HTMLSpanElement;

  private hasFirmware = false;
  private rightDragging = false;
  private lastDragX = 0;
  private lastDragY = 0;

  constructor(private readonly root: HTMLElement) {
    this.setupSheet = new SetupSheet(this.engine, show => this.controls.setShowControls(show));
    this.settingsSheet = new SettingsSheet(this.engine, {
      onRedownload: () => this.openSetup(false),
      onVirtualControlsChanged: (show) => this.controls.setShowControls(show),
    });

    this.renderShell();
    bindAppearance(this.root, this.engine, () => this.controls.relayout());
    this.bindScreenEvents();
    this.bindKeyboardShortcuts();

    this.engine.onStatus = (pad, usb) => this.handleStatusUpdate(pad, usb);
    this.engine.onAdaptersChanged = () => {
      this.setupSheet.refreshAdapters();
      this.settingsSheet.refreshAdapters();
    };

    void this.boot();
  }

  private renderShell(): void {
    this.root.innerHTML = `
      <div class="gp-viewport" data-el="viewport">
        <button type="button" class="gp-floating-status" data-el="status-pill" title="USB adapter">
          <span class="status-dot" data-el="status-dot"></span>
          <span data-el="status-text">Loading…</span>
        </button>

        <button type="button" class="gp-cap gp-floating-power gp-btn-power" data-hold-btn="Power" aria-label="Power" title="Power">
          ${ICONS.power}
        </button>
        <button type="button" class="gp-cap gp-floating-settings" data-el="floating-settings" title="Settings… (⌘,)" aria-label="Settings">
          ${ICONS.settings}
        </button>

        <div class="gp-shell-row">
          <div class="gp-col gp-col-left" data-el="col-left">
            <div class="gp-shoulders">
              <button type="button" class="gp-cap gp-trigger" data-hold-btn="L">L</button>
              <button type="button" class="gp-cap gp-trigger" data-hold-btn="ZL">ZL</button>
            </div>

            <div class="gp-stick" data-el="stick-left" title="Left Stick (double-click for L3)">
              <div class="gp-stick-cap">
                <div class="gp-stick-click-ring"></div>
              </div>
            </div>

            <canvas class="gp-dpad" data-el="dpad-canvas"></canvas>
          </div>

          <div class="gp-center">
            <div class="gp-screen-box" data-el="screen-box">
              <div class="gp-lcd">
                <canvas class="screen-canvas" data-el="canvas" width="${SCREEN_W}" height="${SCREEN_H}"></canvas>
                <div class="screen-overlay hidden" data-el="overlay">
                  <div class="overlay-title" data-el="overlay-title"></div>
                  <div class="overlay-subtitle" data-el="overlay-subtitle"></div>
                  <div class="overlay-actions">
                    <button type="button" class="ui-btn primary" data-el="overlay-setup" style="display:none">Set up</button>
                  </div>
                </div>
              </div>
            </div>

            <div class="gp-bottom-row" data-el="bottom-row">
              <div class="gp-bottom-group gp-bottom-left">
                <div class="gp-bottom-cell">
                  <div class="gp-bottom-slot">
                    <button type="button" class="gp-cap gp-circle gp-btn-sm" data-el="btn-settings" title="Settings… (⌘,)" aria-label="Settings">
                      ${ICONS.settings}
                    </button>
                  </div>
                  <span class="gp-silk">Settings</span>
                </div>
                <div class="gp-bottom-cell">
                  <div class="gp-bottom-slot">
                    <button type="button" class="gp-sync" data-el="btn-sync" title="Press Sync (⌘Y)" aria-label="Sync"></button>
                  </div>
                  <span class="gp-silk">SYNC</span>
                </div>
              </div>

              <div class="gp-bottom-group gp-bottom-center">
                <div class="gp-bottom-cell">
                  <div class="gp-bottom-slot gp-home-wrap">
                    <div class="gp-home-bloom" data-el="home-bloom"></div>
                    <button type="button" class="gp-cap gp-circle gp-btn-home" data-el="btn-home" data-hold-btn="Home" title="HOME" aria-label="HOME">
                      ${ICONS.home}
                    </button>
                  </div>
                  <span class="gp-silk">HOME</span>
                </div>
              </div>

              <div class="gp-bottom-group gp-bottom-right">
                <div class="gp-bottom-cell">
                  <div class="gp-bottom-slot">
                    <span class="gp-bat-dot" data-el="battery-led" title="Battery / Power LED"></span>
                  </div>
                  <span class="gp-silk">BATTERY</span>
                </div>
                <div class="gp-bottom-cell">
                  <div class="gp-bottom-slot">
                    <button type="button" class="gp-cap gp-btn-sm gp-btn-tv" data-el="btn-tv" title="Press TV (⌘T)" aria-label="TV Control">TV</button>
                  </div>
                  <span class="gp-silk">CONTROL</span>
                </div>
                <div class="gp-bottom-cell">
                  <div class="gp-bottom-slot">
                    <button type="button" class="gp-cap gp-circle gp-btn-sm gp-btn-power" data-el="btn-power" data-hold-btn="Power" title="Press Power (⌘P)" aria-label="Power">
                      ${ICONS.power}
                    </button>
                  </div>
                  <span class="gp-silk">POWER</span>
                </div>
              </div>
            </div>
          </div>

          <div class="gp-col gp-col-right" data-el="col-right">
            <div class="gp-shoulders">
              <button type="button" class="gp-cap gp-trigger" data-hold-btn="R">R</button>
              <button type="button" class="gp-cap gp-trigger" data-hold-btn="ZR">ZR</button>
            </div>

            <div class="gp-stick" data-el="stick-right" title="Right Stick (double-click for R3)">
              <div class="gp-stick-cap">
                <div class="gp-stick-click-ring"></div>
              </div>
            </div>

            <div class="gp-abxy" data-el="abxy-pad">
              <div class="gp-cap gp-circle gp-face gp-face-x" data-face="X">X</div>
              <div class="gp-cap gp-circle gp-face gp-face-y" data-face="Y">Y</div>
              <div class="gp-cap gp-circle gp-face gp-face-a" data-face="A">A</div>
              <div class="gp-cap gp-circle gp-face gp-face-b" data-face="B">B</div>
            </div>

            <div class="gp-start-select">
              <div class="gp-ss-item">
                <button type="button" class="gp-cap gp-circle gp-btn-ss" data-hold-btn="Plus">+</button>
                <span class="gp-silk">START</span>
              </div>
              <div class="gp-ss-item">
                <button type="button" class="gp-cap gp-circle gp-btn-ss" data-hold-btn="Minus">−</button>
                <span class="gp-silk">SELECT</span>
              </div>
            </div>
          </div>
        </div>
      </div>
    `;

    const q = <T extends HTMLElement>(sel: string) => this.root.querySelector<T>(`[data-el="${sel}"]`)!;
    this.viewportEl = q('viewport');
    this.canvas = q('canvas');
    this.overlayEl = q('overlay');
    this.overlayTitleEl = q('overlay-title');
    this.overlaySubtitleEl = q('overlay-subtitle');
    this.overlaySetupBtn = q('overlay-setup');
    this.statusPillEl = q('status-pill');
    this.statusDotEl = q('status-dot');
    this.statusTextEl = q('status-text');

    this.root.appendChild(this.setupSheet.element);
    this.root.appendChild(this.settingsSheet.element);
    this.engine.attachCanvas(this.canvas);

    this.controls = new GamePadControlsController(this.viewportEl, this.engine.input, {
      onOpenSettings: () => this.settingsSheet.open('general'),
      onPressSync: () => this.engine.pressSync(),
      onPressTv: () => this.engine.pressTv(),
      onUserInteract: () => void this.engine.audio.ensureStarted(),
    });
    this.controls.setShowControls(this.engine.prefs.showOnScreenControls);

    this.overlaySetupBtn.addEventListener('click', () => this.openSetup(true));

    this.statusPillEl.addEventListener('click', async () => {
      if (!this.hasFirmware) {
        this.openSetup(true);
        return;
      }
      const usb = this.engine.getUsbStatus();
      if (usb.active) return;
      if (isWebUsbSupported() && !usb.starting) {
        try {
          await this.engine.connectNewUsbAdapter();
          this.settingsSheet.refreshAdapters();
          return;
        } catch {
          // User dismissed USB picker — open Settings instead
        }
      }
      this.settingsSheet.open('general');
    });
  }

  private async boot(): Promise<void> {
    try {
      await this.engine.init();
      this.hasFirmware = await this.engine.hasFirmware();

      if (!this.hasFirmware) {
        this.showOverlay(
          'Set up WebDRC',
          'Install GamePad firmware to begin.',
          true,
        );
        this.statusTextEl.textContent = 'Set up WebDRC';
        this.openSetup(true);
        return;
      }

      await this.engine.startGamepad();
      this.overlayEl.classList.add('hidden');
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      this.showOverlay('Unable to Start', msg, false);
      this.statusTextEl.textContent = 'Error';
    }
  }

  private openSetup(firstRun: boolean): void {
    this.viewportEl.inert = true;
    this.setupSheet.open({
      onDismiss: () => { this.viewportEl.inert = false; },
      firstRun,
      onComplete: () => {
        this.viewportEl.inert = false;
        this.hasFirmware = true;
        void this.engine.startGamepad().then(() => {
          this.overlayEl.classList.add('hidden');
        });
      },
    });
  }

  private showOverlay(title: string, subtitle: string, showSetup: boolean): void {
    this.overlayTitleEl.textContent = title;
    this.overlaySubtitleEl.textContent = subtitle;
    this.overlaySetupBtn.style.display = showSetup ? '' : 'none';
    this.overlayEl.classList.remove('hidden');
  }

  private handleStatusUpdate(pad: GamePadStatus, usb: UsbWifiStatus): void {
    this.controls.updateLeds(pad.homeLed, pad.batteryLed, pad.batteryBrightness);

    if (this.hasFirmware) {
      this.statusPillEl.disabled = usb.active;
      this.statusDotEl.classList.toggle('connected', usb.active);
      const label = usb.active ? 'Adapter connected' : 'Adapter not connected';
      if (this.statusTextEl.textContent !== label) this.statusTextEl.textContent = label;

      // Keep the LCD black while off or asleep, even if the last frame is still buffered.
      this.canvas.hidden = pad.power !== 'running';
    }

    if (this.settingsSheet.isOpen()) this.settingsSheet.updateLiveStatus(usb);
  }

  private bindScreenEvents(): void {
    const toScreenCoords = (clientX: number, clientY: number) => {
      const rect = this.canvas.getBoundingClientRect();
      const x = ((clientX - rect.left) / rect.width) * SCREEN_W;
      const y = ((clientY - rect.top) / rect.height) * SCREEN_H;
      return { x, y };
    };

    this.canvas.addEventListener('contextmenu', (e) => e.preventDefault());

    this.canvas.addEventListener('pointerdown', (e) => {
      void this.engine.audio.ensureStarted();
      this.canvas.setPointerCapture(e.pointerId);
      if (e.button === 2) {
        this.rightDragging = true;
        this.lastDragX = e.clientX;
        this.lastDragY = e.clientY;
        return;
      }
      const { x, y } = toScreenCoords(e.clientX, e.clientY);
      this.engine.input.setTouch(true, x, y);
    });

    this.canvas.addEventListener('pointermove', (e) => {
      if (this.rightDragging) {
        const dx = e.clientX - this.lastDragX;
        const dy = e.clientY - this.lastDragY;
        this.lastDragX = e.clientX;
        this.lastDragY = e.clientY;
        this.engine.input.addMouseMotion(-dy * 0.04, -dx * 0.04);
        return;
      }
      if (e.buttons & 1) {
        const { x, y } = toScreenCoords(e.clientX, e.clientY);
        this.engine.input.setTouch(true, x, y);
      }
    });

    const release = () => {
      if (this.rightDragging) {
        this.rightDragging = false;
        this.engine.input.endMouseMotion();
      }
      this.engine.input.setTouch(false);
    };
    this.canvas.addEventListener('pointerup', release);
    this.canvas.addEventListener('pointercancel', release);
  }

  private bindKeyboardShortcuts(): void {
    window.addEventListener('keydown', (e) => {
      if (!this.setupSheet.element.classList.contains('hidden')) return;
      const mod = e.metaKey || e.ctrlKey;
      if (!mod) {
        if (e.key === 'F11') {
          e.preventDefault();
          void this.toggleFullScreen();
        }
        return;
      }
      const k = e.key.toLowerCase();
      if (k === 'p') {
        e.preventDefault();
        this.engine.pressPower();
      } else if (k === 'y') {
        e.preventDefault();
        this.engine.pressSync();
      } else if (k === 't') {
        e.preventDefault();
        this.engine.pressTv();
      } else if (k === ',') {
        e.preventDefault();
        if (this.settingsSheet.isOpen()) this.settingsSheet.close();
        else this.settingsSheet.open('general');
      }
    });
  }

  private async toggleFullScreen(): Promise<void> {
    try {
      if (!document.fullscreenElement) {
        await document.documentElement.requestFullscreen();
      } else {
        await document.exitFullscreen();
      }
    } catch {
      // Ignore fullscreen denial
    }
  }
}
