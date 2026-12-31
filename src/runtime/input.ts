// GamePad input manager: Browser Gamepad API (with rumble), customizable keyboard bindings,
// resistive touchscreen coordinates, mouse-drag / DeviceMotion 6-axis IMU, and 640x480 webcam.

export const BUTTON_BITS: Record<string, number> = {
  A: 0x8000,
  B: 0x4000,
  X: 0x2000,
  Y: 0x1000,
  Left: 0x0800,
  Right: 0x0400,
  Up: 0x0200,
  Down: 0x0100,
  ZL: 0x0080,
  ZR: 0x0040,
  L: 0x0020,
  R: 0x0010,
  Plus: 0x0008,
  Minus: 0x0004,
  Home: 0x0002,
};

export interface GamePadInputState {
  buttons: number;
  l3: boolean;
  r3: boolean;
  power: boolean;
  lx: number;
  ly: number;
  rx: number;
  ry: number;
  touch: boolean;
  tx: number;
  ty: number;
}

export interface MotionState {
  hasUpdate: boolean;
  ax: number;
  ay: number;
  az: number;
  gx: number;
  gy: number;
  gz: number;
}

function deadzone(v: number, dz = 0.12): number {
  if (Math.abs(v) < dz) return 0;
  const sign = v < 0 ? -1 : 1;
  return sign * Math.min(1, (Math.abs(v) - dz) / (1 - dz));
}

export class InputManager {
  private keysDown = new Set<string>();
  private keyMap: Record<string, string>;
  private virtualButtons = 0;
  private virtualL3 = false;
  private virtualR3 = false;
  private virtualPower = false;
  private virtualStick = { lx: 0, ly: 0, rx: 0, ry: 0 };

  private touchActive = false;
  private touchX = 0;
  private touchY = 0;
  private powerHeldUntil = 0;

  // Motion (mouse right-drag gyro or DeviceMotion)
  private motionEnabled = true;
  private mouseGyro = { gx: 0, gy: 0, gz: 0, active: false };
  private deviceMotion: MotionState = { hasUpdate: false, ax: 0, ay: 1, az: 0, gx: 0, gy: 0, gz: 0 };

  // Rumble
  private rumbleEnabled = true;
  private wasRumbling = false;

  // Camera capture
  private camStream: MediaStream | null = null;
  private camVideo: HTMLVideoElement | null = null;
  private camCanvas: HTMLCanvasElement | null = null;
  private camCtx: CanvasRenderingContext2D | null = null;
  private activeCamId = '';

  // Block keyboard input when a modal/input field is focused
  public keyboardSuspended = false;

  private readonly onKeyDown = (e: KeyboardEvent) => {
    if (this.keyboardSuspended) return;
    if (e.metaKey || e.ctrlKey || e.altKey) return;
    const tag = (e.target as HTMLElement | null)?.tagName;
    if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return;
    this.keysDown.add(e.code);
  };

  private readonly onKeyUp = (e: KeyboardEvent) => {
    this.keysDown.delete(e.code);
  };

  private readonly onBlur = () => {
    this.keysDown.clear();
    this.touchActive = false;
  };

  private readonly onDeviceMotion = (e: DeviceMotionEvent) => {
    if (!this.motionEnabled) return;
    const acc = e.accelerationIncludingGravity;
    const rot = e.rotationRate;
    if (!acc || acc.x === null || acc.y === null || acc.z === null) return;
    const g = 9.80665;
    const degToRad = Math.PI / 180;
    this.deviceMotion = {
      hasUpdate: true,
      ax: acc.x / g,
      ay: acc.z / g,
      az: -acc.y / g,
      gx: (rot?.alpha ?? 0) * degToRad,
      gy: (rot?.gamma ?? 0) * degToRad,
      gz: (rot?.beta ?? 0) * degToRad,
    };
  };

  constructor(keyMap: Record<string, string>) {
    this.keyMap = { ...keyMap };
    window.addEventListener('keydown', this.onKeyDown);
    window.addEventListener('keyup', this.onKeyUp);
    window.addEventListener('blur', this.onBlur);
    window.addEventListener('devicemotion', this.onDeviceMotion);
  }

  destroy(): void {
    window.removeEventListener('keydown', this.onKeyDown);
    window.removeEventListener('keyup', this.onKeyUp);
    window.removeEventListener('blur', this.onBlur);
    window.removeEventListener('devicemotion', this.onDeviceMotion);
    this.stopCamera();
  }

  setKeyMap(map: Record<string, string>): void {
    this.keyMap = { ...map };
  }

  setRumbleEnabled(en: boolean): void {
    this.rumbleEnabled = en;
  }

  setMotionEnabled(en: boolean): void {
    this.motionEnabled = en;
  }

  triggerPowerPulse(durationMs: number): void {
    this.powerHeldUntil = performance.now() + durationMs;
  }

  setTouch(active: boolean, x = 0, y = 0): void {
    this.touchActive = active;
    this.touchX = Math.max(0, Math.min(853, Math.round(x)));
    this.touchY = Math.max(0, Math.min(479, Math.round(y)));
  }

  setVirtualButton(name: string, pressed: boolean): void {
    if (name === 'L3') {
      this.virtualL3 = pressed;
      return;
    }
    if (name === 'R3') {
      this.virtualR3 = pressed;
      return;
    }
    const bit = BUTTON_BITS[name];
    if (!bit) return;
    if (pressed) this.virtualButtons |= bit;
    else this.virtualButtons &= ~bit;
  }

  setVirtualButtonGroup(mask: number, value: number): void {
    this.virtualButtons = (this.virtualButtons & ~mask) | (value & mask);
  }

  setVirtualPower(held: boolean): void {
    this.virtualPower = held;
  }

  setVirtualStick(side: 'left' | 'right', x: number, y: number): void {
    if (side === 'left') {
      this.virtualStick.lx = Math.max(-1, Math.min(1, x));
      this.virtualStick.ly = Math.max(-1, Math.min(1, y));
    } else {
      this.virtualStick.rx = Math.max(-1, Math.min(1, x));
      this.virtualStick.ry = Math.max(-1, Math.min(1, y));
    }
  }

  addMouseMotion(dpitch: number, dyaw: number): void {
    if (!this.motionEnabled) return;
    this.mouseGyro.gx = dpitch;
    this.mouseGyro.gy = dyaw;
    this.mouseGyro.gz = 0;
    this.mouseGyro.active = true;
  }

  endMouseMotion(): void {
    this.mouseGyro.gx = 0;
    this.mouseGyro.gy = 0;
    this.mouseGyro.gz = 0;
    this.mouseGyro.active = false;
  }

  getConnectedControllers(): { index: number; id: string }[] {
    if (typeof navigator === 'undefined' || !navigator.getGamepads) return [];
    const pads = navigator.getGamepads();
    const out: { index: number; id: string }[] = [];
    for (const p of pads) {
      if (p && p.connected) out.push({ index: p.index, id: p.id });
    }
    return out;
  }

  sample(): GamePadInputState {
    let buttons = this.virtualButtons;
    let l3 = this.virtualL3;
    let r3 = this.virtualR3;
    let lx = this.virtualStick.lx;
    let ly = this.virtualStick.ly;
    let rx = this.virtualStick.rx;
    let ry = this.virtualStick.ry;

    // 1. Keyboard bindings
    if (!this.keyboardSuspended) {
      for (const [name, code] of Object.entries(this.keyMap)) {
        if (!code || !this.keysDown.has(code)) continue;
        if (name === 'L3') l3 = true;
        else if (name === 'R3') r3 = true;
        else if (BUTTON_BITS[name]) buttons |= BUTTON_BITS[name];
      }
      // Arrow keys also nudge left stick if not using WASD
      if (this.keysDown.has('ArrowLeft')) lx = -1;
      if (this.keysDown.has('ArrowRight')) lx = 1;
      if (this.keysDown.has('ArrowUp')) ly = 1;
      if (this.keysDown.has('ArrowDown')) ly = -1;
    }

    // 2. Standard W3C Gamepad API mapping (Xbox, DualSense, DualShock 4, Switch Pro)
    if (navigator.getGamepads) {
      const pads = navigator.getGamepads();
      for (const gp of pads) {
        if (!gp || !gp.connected) continue;
        const b = gp.buttons;
        const pressed = (idx: number) => Boolean(b[idx] && (b[idx].pressed || b[idx].value > 0.35));
        // Nintendo layout: east = A (idx 1), south = B (idx 0), north = X (idx 3), west = Y (idx 2)
        if (pressed(1)) buttons |= BUTTON_BITS.A;
        if (pressed(0)) buttons |= BUTTON_BITS.B;
        if (pressed(3)) buttons |= BUTTON_BITS.X;
        if (pressed(2)) buttons |= BUTTON_BITS.Y;
        if (pressed(4)) buttons |= BUTTON_BITS.L;
        if (pressed(5)) buttons |= BUTTON_BITS.R;
        if (pressed(6)) buttons |= BUTTON_BITS.ZL;
        if (pressed(7)) buttons |= BUTTON_BITS.ZR;
        if (pressed(8)) buttons |= BUTTON_BITS.Minus;
        if (pressed(9)) buttons |= BUTTON_BITS.Plus;
        if (pressed(10)) l3 = true;
        if (pressed(11)) r3 = true;
        if (pressed(12)) buttons |= BUTTON_BITS.Up;
        if (pressed(13)) buttons |= BUTTON_BITS.Down;
        if (pressed(14)) buttons |= BUTTON_BITS.Left;
        if (pressed(15)) buttons |= BUTTON_BITS.Right;
        if (pressed(16)) buttons |= BUTTON_BITS.Home;

        if (gp.axes.length >= 2) {
          const glx = deadzone(gp.axes[0]);
          const gly = deadzone(-gp.axes[1]); // up positive
          if (Math.abs(glx) > Math.abs(lx)) lx = glx;
          if (Math.abs(gly) > Math.abs(ly)) ly = gly;
        }
        if (gp.axes.length >= 4) {
          const grx = deadzone(gp.axes[2]);
          const gry = deadzone(-gp.axes[3]);
          if (Math.abs(grx) > Math.abs(rx)) rx = grx;
          if (Math.abs(gry) > Math.abs(ry)) ry = gry;
        }
        break; // primary controller
      }
    }

    return {
      buttons,
      l3,
      r3,
      power: this.virtualPower || performance.now() < this.powerHeldUntil,
      lx,
      ly,
      rx,
      ry,
      touch: this.touchActive,
      tx: this.touchX,
      ty: this.touchY,
    };
  }

  sampleMotion(): MotionState | null {
    if (!this.motionEnabled) return null;
    if (this.mouseGyro.active) {
      const m = { hasUpdate: true, ax: 0, ay: 1, az: 0, gx: this.mouseGyro.gx, gy: this.mouseGyro.gy, gz: 0 };
      this.mouseGyro.gx *= 0.65;
      this.mouseGyro.gy *= 0.65;
      return m;
    }
    if (this.deviceMotion.hasUpdate) {
      const copy = { ...this.deviceMotion };
      this.deviceMotion.hasUpdate = false;
      return copy;
    }
    return null;
  }

  applyRumble(active: boolean): void {
    const want = active && this.rumbleEnabled;
    if (want === this.wasRumbling && !want) return;
    this.wasRumbling = want;
    if (!navigator.getGamepads) return;
    for (const gp of navigator.getGamepads()) {
      if (!gp || !gp.connected) continue;
      const act = (gp as unknown as {
        vibrationActuator?: { playEffect?: (type: string, params: Record<string, number>) => Promise<void> };
      }).vibrationActuator;
      if (act?.playEffect) {
        void act
          .playEffect('dual-rumble', {
            startDelay: 0,
            duration: want ? 120 : 0,
            weakMagnitude: want ? 0.6 : 0,
            strongMagnitude: want ? 0.75 : 0,
          })
          .catch(() => {});
      }
    }
  }

  async updateCamera(wantActive: boolean, deviceId: string): Promise<void> {
    if (!wantActive || !deviceId) {
      this.stopCamera();
      return;
    }
    if (this.camStream && this.activeCamId === deviceId) return;
    this.stopCamera();

    try {
      if (!navigator.mediaDevices?.getUserMedia) return;
      const stream = await navigator.mediaDevices.getUserMedia({
        video:
          deviceId === 'default'
            ? { width: { ideal: 640 }, height: { ideal: 480 } }
            : { deviceId: { exact: deviceId }, width: { ideal: 640 }, height: { ideal: 480 } },
        audio: false,
      });
      const video = document.createElement('video');
      video.srcObject = stream;
      video.muted = true;
      video.playsInline = true;
      await video.play();
      const canvas = document.createElement('canvas');
      canvas.width = 640;
      canvas.height = 480;
      const ctx = canvas.getContext('2d', { willReadFrequently: true });
      this.camStream = stream;
      this.camVideo = video;
      this.camCanvas = canvas;
      this.camCtx = ctx;
      this.activeCamId = deviceId;
    } catch (err) {
      console.warn('[Camera] Open failed:', err);
      this.stopCamera();
    }
  }

  grabCameraFrame(): Uint8ClampedArray | null {
    if (!this.camVideo || !this.camCtx || this.camVideo.readyState < 2) return null;
    const vw = this.camVideo.videoWidth;
    const vh = this.camVideo.videoHeight;
    if (!vw || !vh) return null;
    // Center-crop widescreen webcams (e.g. 16:9) into 4:3 (640x480) without distorting aspect ratio
    const targetAspect = 640 / 480;
    const srcAspect = vw / vh;
    let sx = 0, sy = 0, sw = vw, sh = vh;
    if (srcAspect > targetAspect) {
      sw = Math.round(vh * targetAspect);
      sx = Math.round((vw - sw) / 2);
    } else if (srcAspect < targetAspect) {
      sh = Math.round(vw / targetAspect);
      sy = Math.round((vh - sh) / 2);
    }
    this.camCtx.drawImage(this.camVideo, sx, sy, sw, sh, 0, 0, 640, 480);
    return this.camCtx.getImageData(0, 0, 640, 480).data;
  }

  stopCamera(): void {
    if (this.camStream) {
      for (const t of this.camStream.getTracks()) t.stop();
      this.camStream = null;
    }
    if (this.camVideo) {
      this.camVideo.srcObject = null;
      this.camVideo = null;
    }
    this.camCanvas = null;
    this.camCtx = null;
    this.activeCamId = '';
  }
}
