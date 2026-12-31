import { ICONS } from './icons.js';
import { Onboarding, onboardingPages } from './onboarding.js';
import type { GamePadEngine } from '../runtime/gamepad_engine.js';
import { parseHex16 } from '../runtime/nus_provisioner.js';
import { savePrefs } from '../runtime/storage.js';

export class SetupSheet {
  private readonly onboarding: Onboarding;
  private readonly backdrop: HTMLDivElement;
  private readonly title: HTMLHeadingElement;
  private readonly regionSelect: HTMLSelectElement;
  private readonly keyInput: HTMLInputElement;
  private readonly serverInput: HTMLInputElement;
  private readonly advancedDetails: HTMLDetailsElement;
  private readonly importBtn: HTMLButtonElement;
  private readonly fileInput: HTMLInputElement;
  private readonly progressWrap: HTMLDivElement;
  private readonly progressFill: HTMLDivElement;
  private readonly progressPct: HTMLSpanElement;
  private readonly stageText: HTMLDivElement;
  private readonly cancelBtn: HTMLButtonElement;
  private readonly startBtn: HTMLButtonElement;

  private abortCtrl: AbortController | null = null;
  private running = false;
  private firstRun = true;
  private onComplete?: () => void;
  private onDismiss?: () => void;

  constructor(private readonly engine: GamePadEngine, onControls: (show: boolean) => void) {
    this.backdrop = document.createElement('div');
    this.backdrop.className = 'sheet-backdrop hidden';
    this.backdrop.setAttribute('role', 'dialog');
    this.backdrop.setAttribute('aria-modal', 'true');
    this.backdrop.setAttribute('aria-label', 'Set up WebDRC');

    this.backdrop.innerHTML = `
      <div class="sheet setup-sheet" data-testid="setup-sheet">
        ${onboardingPages}
        <div class="sheet-scroll" data-page="firmware">
          <header class="sheet-hero">
            <div class="app-icon">${ICONS.gamepad}</div>
            <h1 data-el="title">Set up WebDRC</h1>
            <p>Download the Wii U GamePad firmware (15 MB) or import your own files.</p>
          </header>
          <div class="form-body">
            <div class="form-group">
              <div class="form-row">
                <label for="setup-region">Region</label>
                <select id="setup-region" class="ui-select" data-el="region">
                  <option value="0">North America</option>
                  <option value="1">Europe</option>
                  <option value="2">Japan</option>
                </select>
              </div>
              <div class="form-row">
                <label for="setup-common-key">Wii U common key</label>
                <input id="setup-common-key" class="ui-input" data-el="key"
                       type="password" autocomplete="off" spellcheck="false"
                       placeholder="32 hexadecimal digits" />
              </div>
            </div>
            <div class="form-footer">Your key is saved only in this browser.</div>
            <details class="disclosure" data-el="advanced">
              <summary>Firmware server</summary>
              <div class="form-group">
                <div class="form-row">
                  <label for="setup-server">Relay URL</label>
                  <input id="setup-server" class="ui-input" data-el="server"
                         type="text" autocomplete="off" spellcheck="false"
                         placeholder="https://example.com" />
                </div>
              </div>
              <div class="form-footer">Enter a relay address to download firmware on this site.</div>
            </details>
            <input type="file" multiple accept=".bin" data-el="file-input" hidden />
          </div>
        </div>

        <div class="progress-wrap hidden" data-el="progress-wrap">
          <div class="progress-track"><div class="progress-fill" data-el="progress-fill"></div></div>
          <span class="mono-metric" data-el="progress-pct">0%</span>
        </div>

        <div class="sheet-stage-text" data-page="firmware" data-el="stage" role="status"></div>
        <div class="sheet-actions" data-page="firmware">
          <button type="button" class="ui-btn" data-el="import-btn" title="Choose flash.bin and uic_eeprom.bin">${ICONS.folder} Import files</button>
          <button type="button" class="ui-btn" data-el="cancel">Cancel</button>
          <button type="button" class="ui-btn primary" data-el="start">Download &amp; install</button>
        </div>
      </div>
    `;

    const q = <T extends HTMLElement>(sel: string) => this.backdrop.querySelector<T>(`[data-el="${sel}"]`)!;
    this.onboarding = new Onboarding(this.backdrop, engine, () => this.complete(), onControls);
    this.title = q('title');
    this.regionSelect = q('region');
    this.keyInput = q('key');
    this.serverInput = q('server');
    this.advancedDetails = q('advanced');
    this.importBtn = q('import-btn');
    this.fileInput = q('file-input');
    this.progressWrap = q('progress-wrap');
    this.progressFill = q('progress-fill');
    this.progressPct = q('progress-pct');
    this.stageText = q('stage');
    this.cancelBtn = q('cancel');
    this.startBtn = q('start');

    this.regionSelect.addEventListener('change', () => this.persistFields());
    this.keyInput.addEventListener('input', () => this.persistFields());
    this.serverInput.addEventListener('input', () => this.persistFields());
    this.keyInput.addEventListener('keydown', (e) => {
      if (e.key === 'Enter' && !this.running) void this.startDownload();
    });

    this.startBtn.addEventListener('click', () => void this.startDownload());
    this.cancelBtn.addEventListener('click', () => this.cancelOrClose());
    this.importBtn.addEventListener('click', () => this.fileInput.click());
    this.fileInput.addEventListener('change', () => void this.handleFileImport());
  }

  get element(): HTMLElement {
    return this.backdrop;
  }

  open(opts: { firstRun: boolean; onComplete: () => void; onDismiss?: () => void }): void {
    this.firstRun = opts.firstRun;
    this.onComplete = opts.onComplete;
    this.onDismiss = opts.onDismiss;

    this.title.textContent = opts.firstRun ? 'Install firmware' : 'Reinstall firmware';
    this.cancelBtn.style.display = opts.firstRun ? 'none' : '';
    this.regionSelect.value = String(this.engine.prefs.region);
    this.keyInput.value = this.engine.prefs.commonKey;
    this.serverInput.value = this.engine.prefs.nusBaseUrl;
    // Show the firmware server field if running on static host without a relay configured
    this.advancedDetails.open = !this.engine.prefs.nusBaseUrl.trim();

    this.setStage('', false);
    this.setBusy(false);
    this.backdrop.classList.remove('hidden');
    this.engine.input.keyboardSuspended = true;
    this.onboarding.open(opts.firstRun);
  }

  refreshAdapters(): void {
    this.onboarding.refresh();
  }

  private complete(): void {
    this.close();
    this.onComplete?.();
  }

  private installed(): void {
    this.setBusy(false);
    this.setStage('', false);
    if (this.firstRun) this.onboarding.installed();
    else this.complete();
  }

  close(): void {
    this.backdrop.classList.add('hidden');
    this.engine.input.keyboardSuspended = false;
  }

  private persistFields(): void {
    const r = Number(this.regionSelect.value);
    this.engine.prefs.region = (r === 1 ? 1 : r === 2 ? 2 : 0) as 0 | 1 | 2;
    this.engine.prefs.commonKey = this.keyInput.value.trim();
    this.engine.prefs.nusBaseUrl = this.serverInput.value.trim();
    savePrefs(this.engine.prefs);
  }

  private setStage(text: string, isError: boolean): void {
    this.stageText.textContent = text;
    this.stageText.classList.toggle('error', isError);
  }

  private setBusy(busy: boolean): void {
    this.running = busy;
    this.backdrop.querySelector<HTMLButtonElement>('[data-el="back"]')!.disabled = busy;
    this.regionSelect.disabled = busy;
    this.keyInput.disabled = busy;
    this.serverInput.disabled = busy;
    this.importBtn.disabled = busy;
    this.startBtn.disabled = busy;
    this.startBtn.style.display = busy ? 'none' : '';
    this.cancelBtn.style.display = (busy ? this.abortCtrl !== null : !this.firstRun) ? '' : 'none';
    this.progressWrap.classList.toggle('hidden', !busy);
  }

  private cancelOrClose(): void {
    if (this.running && this.abortCtrl) {
      this.abortCtrl.abort();
      this.setStage('Cancelling…', false);
      return;
    }
    this.close();
    this.onDismiss?.();
  }

  private async startDownload(): Promise<void> {
    if (this.running) return;
    this.persistFields();

    if (!parseHex16(this.engine.prefs.commonKey)) {
      this.setStage('Enter a key with 32 hexadecimal digits.', true);
      this.keyInput.focus();
      this.keyInput.select();
      return;
    }
    if (!this.engine.prefs.nusBaseUrl) {
      this.advancedDetails.open = true;
      this.setStage('Enter a relay URL or import your files.', true);
      this.serverInput.focus();
      return;
    }

    this.abortCtrl = new AbortController();
    this.setBusy(true);
    this.progressFill.style.width = '2%';
    this.progressPct.textContent = '2%';
    this.setStage('Connecting to the firmware server…', false);

    try {
      await this.engine.provisionFromNus(
        this.engine.prefs.region,
        this.engine.prefs.commonKey,
        this.engine.prefs.nusBaseUrl,
        (p) => {
          const pct = Math.max(0, Math.min(100, Math.round(p.fraction * 100)));
          this.progressFill.style.width = `${pct}%`;
          this.progressPct.textContent = `${pct}%`;
          this.setStage(p.stage, false);
        },
        this.abortCtrl.signal,
      );
      this.installed();
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      this.setBusy(false);
      this.setStage(msg === 'Cancelled' ? 'Download cancelled.' : msg, msg !== 'Cancelled');
    } finally {
      this.abortCtrl = null;
    }
  }

  private async handleFileImport(): Promise<void> {
    const files = Array.from(this.fileInput.files || []);
    this.fileInput.value = '';
    if (files.length === 0) return;

    const flashFile = files.find((f) => f.name.toLowerCase() === 'flash.bin');
    const eepromFile = files.find((f) => f.name.toLowerCase() === 'uic_eeprom.bin');
    if (!flashFile || !eepromFile) {
      this.setStage('Select both flash.bin and uic_eeprom.bin.', true);
      return;
    }

    this.setBusy(true);
    this.progressFill.style.width = '50%';
    this.progressPct.textContent = '50%';
    this.setStage('Importing files…', false);

    try {
      const [flashBuf, eepromBuf] = await Promise.all([flashFile.arrayBuffer(), eepromFile.arrayBuffer()]);
      await this.engine.importLocalFiles(new Uint8Array(flashBuf), new Uint8Array(eepromBuf));
      this.progressFill.style.width = '100%';
      this.progressPct.textContent = '100%';
      this.installed();
    } catch (err) {
      this.setBusy(false);
      this.setStage(err instanceof Error ? err.message : String(err), true);
    }
  }
}
