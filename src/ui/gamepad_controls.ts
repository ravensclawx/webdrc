// Touch controls and responsive GamePad layout.
import { BUTTON_BITS, type InputManager } from '../runtime/input.js';

const DPAD_MASK = BUTTON_BITS.Up | BUTTON_BITS.Down | BUTTON_BITS.Left | BUTTON_BITS.Right;
const ABXY_MASK = BUTTON_BITS.A | BUTTON_BITS.B | BUTTON_BITS.X | BUTTON_BITS.Y;
const ASPECT = 854 / 480;

export interface GamePadLayoutCallbacks {
  onOpenSettings: () => void;
  onPressSync: () => void;
  onPressTv: () => void;
  onUserInteract: () => void;
}

export class GamePadControlsController {
  private readonly leftCol: HTMLElement;
  private readonly rightCol: HTMLElement;
  private readonly screenBox: HTMLElement;
  private readonly bottomRow: HTMLElement;
  private readonly floatingMenuBtn: HTMLElement;

  private readonly homeBtn: HTMLButtonElement;
  private readonly homeBloom: HTMLDivElement;
  private readonly batteryLedDot: HTMLSpanElement;

  private showControls = true;
  private resizeObserver: ResizeObserver;

  constructor(
    private readonly viewport: HTMLElement,
    private readonly input: InputManager,
    private readonly cbs: GamePadLayoutCallbacks,
  ) {
    const q = <T extends HTMLElement>(sel: string) => viewport.querySelector<T>(`[data-el="${sel}"]`)!;
    this.leftCol = q('col-left');
    this.rightCol = q('col-right');
    this.screenBox = q('screen-box');
    this.bottomRow = q('bottom-row');
    this.floatingMenuBtn = q('floating-settings');
    this.homeBtn = q('btn-home');
    this.homeBloom = q('home-bloom');
    this.batteryLedDot = q('battery-led');

    this.bindSimpleButtons();
    this.bindStick(q('stick-left'), 'left');
    this.bindStick(q('stick-right'), 'right');
    this.bindDPad(q('dpad-canvas') as HTMLCanvasElement);
    this.bindAbxy(q('abxy-pad'));

    this.resizeObserver = new ResizeObserver(() => this.relayout());
    this.resizeObserver.observe(viewport);
    window.addEventListener('resize', () => this.relayout());
    this.relayout();
  }

  setShowControls(show: boolean): void {
    this.showControls = show;
    this.viewport.classList.toggle('controls-hidden', !show);
    this.relayout();
  }

  updateLeds(homeLed: number, batteryLed: number, brightness: number): void {
    const h = Math.max(0, Math.min(1, homeLed));
    if (h > 0.02) {
      this.homeBtn.style.borderColor = `rgba(34, 195, 255, ${h.toFixed(2)})`;
      this.homeBtn.style.borderWidth = '2px';
      this.homeBloom.style.opacity = h.toFixed(2);
    } else {
      this.homeBtn.style.borderColor = '';
      this.homeBtn.style.borderWidth = '';
      this.homeBloom.style.opacity = '0';
    }

    const colors = ['', 'blue', 'blue blink-slow', 'red', 'red blink-fast', 'amber'];
    const className = ('gp-bat-dot ' + (colors[batteryLed] ?? '')).trim();
    if (this.batteryLedDot.className !== className) this.batteryLedDot.className = className;
    this.batteryLedDot.style.setProperty('--brightness', String(brightness));
  }

  relayout(): void {
    const rect = this.viewport.getBoundingClientRect();
    const maxW = Math.max(1, rect.width - 28);
    const maxH = Math.max(1, rect.height - 68);

    const stacked = this.showControls && rect.height > rect.width;
    this.viewport.classList.toggle('stacked', stacked);
    if (!this.showControls) {
      const sw = Math.min(maxW, maxH * ASPECT);
      const sh = sw / ASPECT;
      this.screenBox.style.width = `${Math.floor(sw)}px`;
      this.screenBox.style.height = `${Math.floor(sh)}px`;
      this.bottomRow.style.width = `${Math.floor(sw)}px`;
      return;
    }

    // In portrait, reserve space below the screen for both sets of controls.
    const u = stacked
      ? Math.min((maxH - maxW / ASPECT) / 370, maxW / 304, 1.9)
      : Math.min(maxH / 315, maxW / 640, 2.05);
    this.viewport.style.setProperty('--u', `${u.toFixed(3)}px`);

    const colW = u * 106;
    const bottomRowH = u * 45;
    const bottomGap = u * 8;

    const screenW = stacked ? maxW : Math.max(
      1,
      Math.min(maxW - (colW + u * 3) * 2, (maxH - bottomGap - bottomRowH - u * 2) * ASPECT),
    );
    const screenH = screenW / ASPECT;

    this.leftCol.style.width = `${Math.round(colW)}px`;
    this.rightCol.style.width = `${Math.round(colW)}px`;
    this.screenBox.style.width = `${Math.floor(screenW)}px`;
    this.screenBox.style.height = `${Math.floor(screenH)}px`;
    this.bottomRow.style.width = `${Math.floor(screenW)}px`;
    this.bottomRow.style.height = `${Math.round(bottomRowH)}px`;
    this.bottomRow.style.marginTop = `${Math.round(bottomGap)}px`;

    // Redraw D-pad canvas at crisp DPR after resize
    const dpad = this.viewport.querySelector<HTMLCanvasElement>('[data-el="dpad-canvas"]');
    if (dpad) {
      const px = Math.round(u * 94);
      this.drawDPadCanvas(dpad, px, Number(dpad.dataset.mask || 0));
    }
  }

  private bindSimpleButtons(): void {
    // Hold-type buttons: L, ZL, R, ZR, HOME, +, -
    this.viewport.querySelectorAll<HTMLElement>('[data-hold-btn]').forEach((btn) => {
      const name = btn.dataset.holdBtn!;
      const activePointers = new Set<number>();
      const setPressed = (down: boolean) => {
        btn.classList.toggle('pressed', down);
        if (name === 'Power') {
          // A quick tap can start and finish between input samples.
          if (down) this.input.triggerPowerPulse(250);
          this.input.setVirtualPower(down);
        } else this.input.setVirtualButton(name, down);
      };
      btn.addEventListener('pointerdown', (e) => {
        e.preventDefault();
        this.cbs.onUserInteract();
        btn.setPointerCapture(e.pointerId);
        activePointers.add(e.pointerId);
        setPressed(true);
      });
      const up = (e: PointerEvent) => {
        activePointers.delete(e.pointerId);
        if (activePointers.size === 0) setPressed(false);
      };
      btn.addEventListener('pointerup', up);
      btn.addEventListener('pointercancel', up);
      btn.addEventListener('lostpointercapture', () => {
        activePointers.clear();
        setPressed(false);
      });
    });

    // Click-type buttons: Settings, Sync, TV
    const bindTap = (el: HTMLElement, fn: () => void) => {
      el.addEventListener('click', (e) => {
        if (e.detail === 0) fn();
      });
      el.addEventListener('pointerdown', (e) => {
        e.preventDefault();
        this.cbs.onUserInteract();
        el.setPointerCapture(e.pointerId);
        el.classList.add('pressed');
      });
      const end = (e: PointerEvent, fire: boolean) => {
        const was = el.classList.contains('pressed');
        el.classList.remove('pressed');
        if (fire && was) {
          const r = el.getBoundingClientRect();
          if (e.clientX >= r.left && e.clientX <= r.right && e.clientY >= r.top && e.clientY <= r.bottom) {
            fn();
          }
        }
      };
      el.addEventListener('pointerup', (e) => end(e, true));
      el.addEventListener('pointercancel', (e) => end(e, false));
    };

    bindTap(this.viewport.querySelector('[data-el="btn-settings"]')!, this.cbs.onOpenSettings);
    bindTap(this.floatingMenuBtn, this.cbs.onOpenSettings);
    bindTap(this.viewport.querySelector('[data-el="btn-sync"]')!, this.cbs.onPressSync);
    bindTap(this.viewport.querySelector('[data-el="btn-tv"]')!, this.cbs.onPressTv);
  }

  private bindStick(container: HTMLElement, side: 'left' | 'right'): void {
    const cap = container.querySelector<HTMLElement>('.gp-stick-cap')!;
    const clickRing = container.querySelector<HTMLElement>('.gp-stick-click-ring')!;

    let ownerId: number | null = null;
    let originX = 0;
    let originY = 0;
    let lastTapMs = 0;
    let tapStartMs = 0;
    let clicked = false;

    const reset = () => {
      if (ownerId !== null) {
        this.input.setVirtualStick(side, 0, 0);
      }
      if (clicked) {
        clicked = false;
        this.input.setVirtualButton(side === 'left' ? 'L3' : 'R3', false);
        clickRing.classList.remove('active');
      }
      ownerId = null;
      container.classList.remove('active');
      cap.style.transition = 'transform 110ms cubic-bezier(0.22, 1, 0.36, 1)';
      cap.style.transform = 'translate(0px, 0px)';
    };

    container.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      if (ownerId !== null) return;
      this.cbs.onUserInteract();
      container.setPointerCapture(e.pointerId);
      ownerId = e.pointerId;
      container.classList.add('active');
      cap.style.transition = 'none';

      const rect = container.getBoundingClientRect();
      const radius = rect.width / 2;
      originX = (e.clientX - (rect.left + radius)) / radius;
      originY = (e.clientY - (rect.top + radius)) / radius;

      const now = performance.now();
      if (lastTapMs !== 0 && now - lastTapMs <= 260) {
        tapStartMs = 0;
        clicked = true;
        this.input.setVirtualButton(side === 'left' ? 'L3' : 'R3', true);
        clickRing.classList.add('active');
      } else {
        tapStartMs = now;
      }
      lastTapMs = 0;
    });

    container.addEventListener('pointermove', (e) => {
      if (e.pointerId !== ownerId) return;
      const rect = container.getBoundingClientRect();
      const radius = rect.width / 2;
      const px = (e.clientX - (rect.left + radius)) / radius;
      const py = (e.clientY - (rect.top + radius)) / radius;
      const dx = px - originX;
      const dy = py - originY;
      const dist = Math.hypot(dx, dy);
      if (dist > 0.18) tapStartMs = 0;

      // Analog stick deadzone & travel curve
      const mag = Math.max(0, Math.min(1, (dist - 0.06) / 0.56));
      const ax = mag === 0 || dist === 0 ? 0 : (dx / dist) * mag;
      const ay = mag === 0 || dist === 0 ? 0 : (dy / dist) * mag;
      this.input.setVirtualStick(side, ax, -ay);

      const tx = originX * 0.4 + ax * 0.45;
      const ty = originY * 0.4 + ay * 0.45;
      const tDist = Math.hypot(tx, ty);
      const scale = (radius * 0.96 * 0.36) / Math.max(0.36, tDist);
      cap.style.transform = `translate(${(tx * scale).toFixed(1)}px, ${(ty * scale).toFixed(1)}px) scale(0.95)`;
    });

    const end = (e: PointerEvent) => {
      if (e.pointerId !== ownerId) return;
      const now = performance.now();
      if (tapStartMs !== 0 && now - tapStartMs <= 220) {
        lastTapMs = now;
      }
      reset();
    };
    container.addEventListener('pointerup', end);
    container.addEventListener('pointercancel', end);
    container.addEventListener('lostpointercapture', reset);
  }

  private bindDPad(canvas: HTMLCanvasElement): void {
    let activePointer: number | null = null;
    let activeMask = 0;

    const updateMask = (mask: number) => {
      if (mask === activeMask) return;
      activeMask = mask;
      canvas.dataset.mask = String(mask);
      this.input.setVirtualButtonGroup(DPAD_MASK, mask);
      const rect = canvas.getBoundingClientRect();
      this.drawDPadCanvas(canvas, Math.round(rect.width), mask);
    };

    const compute = (e: PointerEvent) => {
      const rect = canvas.getBoundingClientRect();
      const r = rect.width / 2;
      const dx = e.clientX - (rect.left + r);
      const dy = e.clientY - (rect.top + r);
      if (Math.hypot(dx, dy) < r * 0.17) {
        updateMask(0);
        return;
      }
      let mask = 0;
      if (Math.abs(dx) >= Math.abs(dy) * 0.414214) {
        mask |= dx > 0 ? BUTTON_BITS.Right : BUTTON_BITS.Left;
      }
      if (Math.abs(dy) >= Math.abs(dx) * 0.414214) {
        mask |= dy > 0 ? BUTTON_BITS.Down : BUTTON_BITS.Up;
      }
      updateMask(mask);
    };

    canvas.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      this.cbs.onUserInteract();
      canvas.setPointerCapture(e.pointerId);
      activePointer = e.pointerId;
      compute(e);
    });
    canvas.addEventListener('pointermove', (e) => {
      if (e.pointerId !== activePointer) return;
      compute(e);
    });
    const end = (e: PointerEvent) => {
      if (e.pointerId !== activePointer) return;
      activePointer = null;
      updateMask(0);
    };
    canvas.addEventListener('pointerup', end);
    canvas.addEventListener('pointercancel', end);
    canvas.addEventListener('lostpointercapture', () => {
      activePointer = null;
      updateMask(0);
    });
  }

  private drawDPadCanvas(canvas: HTMLCanvasElement, cssSize: number, mask: number): void {
    if (cssSize <= 0) return;
    const dpr = Math.min(window.devicePixelRatio || 1, 3);
    const px = Math.round(cssSize * dpr);
    if (canvas.width !== px || canvas.height !== px) {
      canvas.width = px;
      canvas.height = px;
    }
    const ctx = canvas.getContext('2d');
    if (!ctx) return;

    ctx.save();
    ctx.clearRect(0, 0, px, px);
    ctx.scale(dpr, dpr);

    const w = cssSize;
    const h = cssSize;
    const arm = w * 0.34;
    const pad = w * 0.05;
    const r = arm * 0.22;
    const vL = (w - arm) / 2;
    const vR = vL + arm;
    const hT = (h - arm) / 2;
    const hB = hT + arm;
    const top = pad;
    const bot = h - pad;
    const lft = pad;
    const rgt = w - pad;

    const down = mask !== 0;
    if (down) {
      ctx.translate(w / 2, h / 2);
      ctx.scale(0.95, 0.95);
      ctx.translate(-w / 2, -h / 2);
    }

    const traceCross = () => {
      ctx.beginPath();
      ctx.moveTo(vL + r, top);
      ctx.lineTo(vR - r, top);
      ctx.quadraticCurveTo(vR, top, vR, top + r);
      ctx.lineTo(vR, hT);
      ctx.lineTo(rgt - r, hT);
      ctx.quadraticCurveTo(rgt, hT, rgt, hT + r);
      ctx.lineTo(rgt, hB - r);
      ctx.quadraticCurveTo(rgt, hB, rgt - r, hB);
      ctx.lineTo(vR, hB);
      ctx.lineTo(vR, bot - r);
      ctx.quadraticCurveTo(vR, bot, vR - r, bot);
      ctx.lineTo(vL + r, bot);
      ctx.quadraticCurveTo(vL, bot, vL, bot - r);
      ctx.lineTo(vL, hB);
      ctx.lineTo(lft + r, hB);
      ctx.quadraticCurveTo(lft, hB, lft, hB - r);
      ctx.lineTo(lft, hT + r);
      ctx.quadraticCurveTo(lft, hT, lft + r, hT);
      ctx.lineTo(vL, hT);
      ctx.lineTo(vL, top + r);
      ctx.quadraticCurveTo(vL, top, vL + r, top);
      ctx.closePath();
    };

    const colors = getComputedStyle(canvas);
    traceCross();
    ctx.fillStyle = colors.getPropertyValue('--cap');
    ctx.fill();
    ctx.strokeStyle = down ? colors.getPropertyValue('--accent') : colors.getPropertyValue('--control-border');
    ctx.lineWidth = 1.2;
    ctx.stroke();

    const cx = w / 2;
    const cy = h / 2;
    const tickStart = w * 0.23;
    const tickEnd = w * 0.35;

    const drawTick = (dirX: number, dirY: number, lit: boolean) => {
      if (lit) {
        ctx.save();
        traceCross();
        ctx.clip();
        ctx.beginPath();
        ctx.arc(cx + dirX * tickEnd, cy + dirY * tickEnd, arm * 0.65, 0, Math.PI * 2);
        ctx.fillStyle = colors.getPropertyValue('--pressed');
        ctx.fill();
        ctx.restore();
      }
      ctx.beginPath();
      ctx.moveTo(cx + dirX * tickStart, cy + dirY * tickStart);
      ctx.lineTo(cx + dirX * tickEnd, cy + dirY * tickEnd);
      ctx.strokeStyle = colors.getPropertyValue('--text-primary');
      ctx.lineWidth = 1.75;
      ctx.lineCap = 'round';
      ctx.stroke();
    };

    drawTick(0, -1, (mask & BUTTON_BITS.Up) !== 0);
    drawTick(0, 1, (mask & BUTTON_BITS.Down) !== 0);
    drawTick(-1, 0, (mask & BUTTON_BITS.Left) !== 0);
    drawTick(1, 0, (mask & BUTTON_BITS.Right) !== 0);

    ctx.restore();
  }

  private bindAbxy(pad: HTMLElement): void {
    const capX = pad.querySelector<HTMLElement>('[data-face="X"]')!;
    const capY = pad.querySelector<HTMLElement>('[data-face="Y"]')!;
    const capA = pad.querySelector<HTMLElement>('[data-face="A"]')!;
    const capB = pad.querySelector<HTMLElement>('[data-face="B"]')!;

    const FACE_OFFSET = 0.315;
    const FACE_HIT = 0.25;
    const pointers = new Map<number, { x: number; y: number }>();

    const recompute = () => {
      const rect = pad.getBoundingClientRect();
      let mask = 0;
      for (const p of pointers.values()) {
        const x = (p.x - rect.left) / rect.width - 0.5;
        const y = (p.y - rect.top) / rect.height - 0.5;
        const dx = Math.abs(x) - FACE_OFFSET;
        const dy = Math.abs(y) - FACE_OFFSET;
        if (dx * dx + y * y <= FACE_HIT * FACE_HIT) {
          mask |= x > 0 ? BUTTON_BITS.A : BUTTON_BITS.Y;
        }
        if (dy * dy + x * x <= FACE_HIT * FACE_HIT) {
          mask |= y > 0 ? BUTTON_BITS.B : BUTTON_BITS.X;
        }
      }
      this.input.setVirtualButtonGroup(ABXY_MASK, mask);
      capX.classList.toggle('pressed', (mask & BUTTON_BITS.X) !== 0);
      capY.classList.toggle('pressed', (mask & BUTTON_BITS.Y) !== 0);
      capA.classList.toggle('pressed', (mask & BUTTON_BITS.A) !== 0);
      capB.classList.toggle('pressed', (mask & BUTTON_BITS.B) !== 0);
    };

    pad.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      this.cbs.onUserInteract();
      pad.setPointerCapture(e.pointerId);
      pointers.set(e.pointerId, { x: e.clientX, y: e.clientY });
      recompute();
    });
    pad.addEventListener('pointermove', (e) => {
      if (!pointers.has(e.pointerId)) return;
      pointers.set(e.pointerId, { x: e.clientX, y: e.clientY });
      recompute();
    });
    const end = (e: PointerEvent) => {
      if (!pointers.delete(e.pointerId)) return;
      recompute();
    };
    pad.addEventListener('pointerup', end);
    pad.addEventListener('pointercancel', end);
    pad.addEventListener('lostpointercapture', () => {
      pointers.clear();
      recompute();
    });
  }
}
