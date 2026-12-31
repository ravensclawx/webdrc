// Multi-device Browser WebUSB + Web Serial transport bridge for WASM.
// Concurrently manages:
//   - 5 GHz Wi-Fi: Realtek RTL8822BU (8-URB Bulk-IN streaming ring)
//   - NFC Reader:  Sony PaSoRi RC-S380 / RC-S380/P (054C:06C1, 054C:06C3) via WebUSB
//   - Infrared:    USB Infrared Toy / Irdroid (04D8:FD08, 04D8:F58B) via Web Serial
//                  SigmaTel STIr4200 (066F:4200) via WebUSB

export type UsbDeviceCategory = 'wifi' | 'nfc' | 'ir';

export interface SupportedAdapterDef {
  vid: number;
  pid: number;
  name: string;
  category: UsbDeviceCategory;
}

declare const __WIFI_ADAPTERS__: SupportedAdapterDef[];
export const SUPPORTED_RTL8822BU_DEVICES = __WIFI_ADAPTERS__;

export const SUPPORTED_NFC_DEVICES: SupportedAdapterDef[] = [
  { vid: 0x054c, pid: 0x06c1, name: 'Sony PaSoRi RC-S380', category: 'nfc' },
  { vid: 0x054c, pid: 0x06c3, name: 'Sony PaSoRi RC-S380/P', category: 'nfc' },
];

export const SUPPORTED_WEBUSB_IR_DEVICES: SupportedAdapterDef[] = [
  { vid: 0x066f, pid: 0x4200, name: 'SigmaTel STIr4200 (IrDA)', category: 'ir' },
];

export const SUPPORTED_SERIAL_IR_DEVICES = [
  { vid: 0x04d8, pid: 0xfd08, name: 'USB Infrared Toy / Irdroid' },
  { vid: 0x04d8, pid: 0xf58b, name: 'Irdroid USB IR Transceiver' },
];

const ALL_WEBUSB_DEFS: SupportedAdapterDef[] = [
  ...SUPPORTED_RTL8822BU_DEVICES,
  ...SUPPORTED_NFC_DEVICES,
  ...SUPPORTED_WEBUSB_IR_DEVICES,
];

export interface DetectedUsbAdapter {
  key: string;
  locationId: number;
  vid: number;
  pid: number;
  name: string;
  category: UsbDeviceCategory;
  device: USBDevice;
}

export interface DetectedIrAdapter {
  key: string;
  locationId: number;
  backend: 'irdroid' | 'stir4200';
  name: string;
  vid: number;
  pid: number;
  port?: SerialPort;
  device?: USBDevice;
}

const OP_ENUMERATE = 1;
const OP_OPEN = 2;
const OP_CLOSE = 3;
const OP_CONTROL_READ = 4;
const OP_CONTROL_WRITE = 5;
const OP_BULK_READ = 6;
const OP_BULK_WRITE = 7;
const OP_CLEAR_HALT = 8;
const OP_START_RX_LOOP = 9;
const OP_STOP_RX_LOOP = 10;
const OP_SERIAL_OPEN = 11;
const OP_SERIAL_CLOSE = 12;
const OP_SERIAL_WRITE = 13;

const RX_RING_SLOTS = 128;
const RX_SLOT_BYTES = 16384;

export function isWebUsbSupported(): boolean {
  return typeof navigator !== 'undefined' && 'usb' in navigator && Boolean(navigator.usb);
}

export function isWebSerialSupported(): boolean {
  return typeof navigator !== 'undefined' && 'serial' in navigator && Boolean(navigator.serial);
}

function adapterDefFor(vid: number, pid: number): SupportedAdapterDef | undefined {
  return ALL_WEBUSB_DEFS.find((d) => d.vid === vid && d.pid === pid);
}

function deviceKey(d: USBDevice, idx: number): string {
  const v = d.vendorId.toString(16).padStart(4, '0');
  const p = d.productId.toString(16).padStart(4, '0');
  return `${v}:${p}:${d.serialNumber || idx}`;
}

function hashLocationId(key: string): number {
  let h = 2166136261 >>> 0;
  for (let i = 0; i < key.length; i++) {
    h ^= key.charCodeAt(i);
    h = Math.imul(h, 16777619) >>> 0;
  }
  return h === 0 ? 1 : h;
}

function waitNotEqualAsync(i32: Int32Array, idx: number, expected: number): Promise<void> {
  const atomicsAny = Atomics as unknown as {
    waitAsync?: (arr: Int32Array, index: number, value: number) => { async: boolean; value: Promise<string> | string };
  };
  if (typeof atomicsAny.waitAsync === 'function') {
    const res = atomicsAny.waitAsync(i32, idx, expected);
    if (!res.async) return Promise.resolve();
    return (res.value as Promise<string>).then(() => undefined);
  }
  return new Promise((resolve) => {
    const poll = () => {
      if (Atomics.load(i32, idx) !== expected) resolve();
      else setTimeout(poll, 2);
    };
    poll();
  });
}

interface OpenUsbHandle {
  handle: number;
  device: USBDevice;
  interfaceNumber: number;
  pendingBulkIn: Map<number, Promise<USBInTransferResult>>;
}

export class WebUsbBridge {
  private memBuffer: ArrayBufferLike | null = null;
  private basePtr = 0;
  private rxOffset = 0;
  private stopped = false;

  private allUsbDevices: DetectedUsbAdapter[] = [];
  private serialIrPorts: DetectedIrAdapter[] = [];
  private openHandles = new Map<number, OpenUsbHandle>();
  private nextHandle = 1;

  // High-rate Bulk-IN ring (used by RTL8822BU Wi-Fi)
  private rxHandle = 0;
  private rxRunning = false;
  private rxGeneration = 0;

  // Web Serial active port (used by Irdroid / USB Infrared Toy)
  private activeSerialPort: SerialPort | null = null;
  private serialWriter: WritableStreamDefaultWriter<Uint8Array> | null = null;

  public onAdaptersChanged?: () => void;

  private readonly handleUsbConnect = () => {
    void this.refreshAll();
  };

  private readonly handleUsbDisconnect = (ev: USBConnectionEvent) => {
    for (const [h, entry] of this.openHandles.entries()) {
      if (entry.device === ev.device) {
        if (this.rxHandle === h) {
          this.rxRunning = false;
          this.rxHandle = 0;
          this.signalRxError();
        }
        this.openHandles.delete(h);
      }
    }
    void this.refreshAll();
  };

  private readonly handleSerialChange = () => {
    void this.refreshAll();
  };

  async init(wasmMemoryBuffer: ArrayBufferLike, bridgePtr: number, rxOffset: number): Promise<void> {
    this.memBuffer = wasmMemoryBuffer;
    this.basePtr = bridgePtr;
    this.rxOffset = rxOffset;
    this.stopped = false;

    if (isWebUsbSupported()) {
      navigator.usb!.addEventListener('connect', this.handleUsbConnect);
      navigator.usb!.addEventListener('disconnect', this.handleUsbDisconnect);
    }
    if (isWebSerialSupported()) {
      navigator.serial!.addEventListener('connect', this.handleSerialChange);
      navigator.serial!.addEventListener('disconnect', this.handleSerialChange);
    }
    await this.refreshAll(true);

    // Mark bridge ready (jsReady at +16)
    const i32 = new Int32Array(this.memBuffer);
    Atomics.store(i32, (this.basePtr + 16) >> 2, 1);
    void this.rpcLoop();
  }

  destroy(): void {
    this.stopped = true;
    this.rxRunning = false;
    if (isWebUsbSupported()) {
      navigator.usb!.removeEventListener('connect', this.handleUsbConnect);
      navigator.usb!.removeEventListener('disconnect', this.handleUsbDisconnect);
    }
    if (isWebSerialSupported()) {
      navigator.serial!.removeEventListener('connect', this.handleSerialChange);
      navigator.serial!.removeEventListener('disconnect', this.handleSerialChange);
    }
    for (const h of Array.from(this.openHandles.keys())) {
      void this.closeHandle(h);
    }
    void this.closeSerialPort();
  }

  getWifiAdapters(): DetectedUsbAdapter[] {
    return this.allUsbDevices.filter((d) => d.category === 'wifi');
  }

  getNfcAdapters(): DetectedUsbAdapter[] {
    return this.allUsbDevices.filter((d) => d.category === 'nfc');
  }

  getIrAdapters(): DetectedIrAdapter[] {
    const usbIr: DetectedIrAdapter[] = this.allUsbDevices
      .filter((d) => d.category === 'ir')
      .map((d) => ({
        key: `stir4200:${d.key}`,
        locationId: d.locationId,
        backend: 'stir4200',
        name: d.name,
        vid: d.vid,
        pid: d.pid,
        device: d.device,
      }));
    return [...this.serialIrPorts, ...usbIr];
  }

  // Backward-compatible alias for Wi-Fi adapters
  getAdapters(): DetectedUsbAdapter[] {
    return this.getWifiAdapters();
  }

  async refreshAll(notify = true): Promise<void> {
    if (isWebUsbSupported()) {
      try {
        const devices = await navigator.usb!.getDevices();
        const found: DetectedUsbAdapter[] = [];
        devices.forEach((dev, i) => {
          const def = adapterDefFor(dev.vendorId, dev.productId);
          if (!def) return;
          const key = deviceKey(dev, i);
          found.push({
            key,
            locationId: hashLocationId(key),
            vid: dev.vendorId,
            pid: dev.productId,
            name: dev.productName?.trim() || def.name,
            category: def.category,
            device: dev,
          });
        });
        this.allUsbDevices = found;
      } catch {
        // Ignore transient enumeration errors
      }
    }

    if (isWebSerialSupported()) {
      try {
        const ports = await navigator.serial!.getPorts();
        const irPorts: DetectedIrAdapter[] = [];
        ports.forEach((port, i) => {
          const info = port.getInfo();
          const vid = info.usbVendorId ?? 0;
          const pid = info.usbProductId ?? 0;
          const def = SUPPORTED_SERIAL_IR_DEVICES.find((d) => d.vid === vid && d.pid === pid);
          if (!def) return;
          const key = `irdroid:${vid.toString(16).padStart(4, '0')}:${pid.toString(16).padStart(4, '0')}:${i}`;
          irPorts.push({
            key,
            locationId: hashLocationId(key),
            backend: 'irdroid',
            name: def.name,
            vid,
            pid,
            port,
          });
        });
        this.serialIrPorts = irPorts;
      } catch {
        // Ignore
      }
    }

    if (notify) this.onAdaptersChanged?.();
  }

  async requestWifiAdapter(): Promise<DetectedUsbAdapter | null> {
    if (!isWebUsbSupported()) throw new Error('WebUSB is not available in this browser. Use Chrome or Edge.');
    const filters: USBDeviceFilter[] = SUPPORTED_RTL8822BU_DEVICES.map((d) => ({ vendorId: d.vid, productId: d.pid }));
    const dev = await navigator.usb!.requestDevice({ filters });
    await this.refreshAll(true);
    return this.getWifiAdapters().find((a) => a.device === dev) ?? null;
  }

  // Backward-compatible alias
  requestAdapter(): Promise<DetectedUsbAdapter | null> {
    return this.requestWifiAdapter();
  }

  async requestNfcAdapter(): Promise<DetectedUsbAdapter | null> {
    if (!isWebUsbSupported()) throw new Error('WebUSB is not available in this browser. Use Chrome or Edge.');
    const filters: USBDeviceFilter[] = SUPPORTED_NFC_DEVICES.map((d) => ({ vendorId: d.vid, productId: d.pid }));
    const dev = await navigator.usb!.requestDevice({ filters });
    await this.refreshAll(true);
    return this.getNfcAdapters().find((a) => a.device === dev) ?? null;
  }

  async requestIrAdapter(kind: 'irdroid' | 'stir4200'): Promise<DetectedIrAdapter | null> {
    if (kind === 'irdroid') {
      if (!isWebSerialSupported()) throw new Error('Web Serial is not available in this browser. Use Chrome or Edge.');
      const filters = SUPPORTED_SERIAL_IR_DEVICES.map((d) => ({ usbVendorId: d.vid, usbProductId: d.pid }));
      const port = await navigator.serial!.requestPort({ filters });
      await this.refreshAll(true);
      return this.getIrAdapters().find((a) => a.port === port) ?? null;
    }
    if (!isWebUsbSupported()) throw new Error('WebUSB is not available in this browser. Use Chrome or Edge.');
    const filters: USBDeviceFilter[] = SUPPORTED_WEBUSB_IR_DEVICES.map((d) => ({ vendorId: d.vid, productId: d.pid }));
    const dev = await navigator.usb!.requestDevice({ filters });
    await this.refreshAll(true);
    return this.getIrAdapters().find((a) => a.device === dev) ?? null;
  }

  private writeErr(msg: string): void {
    if (!this.memBuffer) return;
    const u8 = new Uint8Array(this.memBuffer);
    const bytes = new TextEncoder().encode(msg.slice(0, 126));
    u8.set(bytes, this.basePtr + 56);
    u8[this.basePtr + 56 + bytes.length] = 0;
  }

  private signalRxError(): void {
    if (!this.memBuffer) return;
    const i32 = new Int32Array(this.memBuffer);
    const rxBase = this.basePtr + this.rxOffset;
    Atomics.store(i32, (rxBase + 8) >> 2, 1);
    Atomics.notify(i32, rxBase >> 2, 1);
  }

  private async rpcLoop(): Promise<void> {
    if (!this.memBuffer) return;
    const i32 = new Int32Array(this.memBuffer);
    const reqSeqIdx = this.basePtr >> 2;
    const respSeqIdx = (this.basePtr + 4) >> 2;
    const opIdx = (this.basePtr + 8) >> 2;
    const resIdx = (this.basePtr + 12) >> 2;
    let handledSeq = Atomics.load(i32, respSeqIdx);

    while (!this.stopped) {
      const reqSeq = Atomics.load(i32, reqSeqIdx);
      if (reqSeq === handledSeq) {
        await waitNotEqualAsync(i32, reqSeqIdx, handledSeq);
        continue;
      }

      const op = Atomics.load(i32, opIdx);
      let result = -1;
      try {
        result = await this.handleRpc(op);
      } catch (err) {
        this.writeErr(err instanceof Error ? err.message : String(err));
        result = -1;
      }
      handledSeq = reqSeq;
      Atomics.store(i32, resIdx, result);
      Atomics.store(i32, respSeqIdx, handledSeq);
      Atomics.notify(i32, respSeqIdx, 1);
    }
  }

  private async handleRpc(op: number): Promise<number> {
    if (!this.memBuffer) return -1;
    const u32 = new Uint32Array(this.memBuffer);
    const u8 = new Uint8Array(this.memBuffer);
    const dv = new DataView(this.memBuffer);

    const devHandle = u32[(this.basePtr + 20) >> 2];
    const arg0 = u32[(this.basePtr + 24) >> 2];
    const arg1 = u32[(this.basePtr + 28) >> 2];
    const arg2 = u32[(this.basePtr + 32) >> 2];
    const arg3 = u32[(this.basePtr + 36) >> 2];
    const dataLen = u32[(this.basePtr + 40) >> 2];
    const dataOff = this.basePtr + 184;

    switch (op) {
      case OP_ENUMERATE: {
        await this.refreshAll(false);
        const count = Math.min(this.allUsbDevices.length, 16);
        u32[(this.basePtr + 52) >> 2] = count;
        const devBase = this.basePtr + 16568;
        const slotSize = 140;
        const enc = new TextEncoder();
        for (let i = 0; i < count; i++) {
          const a = this.allUsbDevices[i];
          const o = devBase + i * slotSize;
          dv.setUint16(o, a.vid, true);
          dv.setUint16(o + 2, a.pid, true);
          dv.setUint32(o + 4, a.locationId, true);
          dv.setUint32(o + 8, a.device.usbVersionMajor >= 3 ? 4 : 3, true);
          const prod = enc.encode(a.name.slice(0, 62));
          u8.fill(0, o + 12, o + 140);
          u8.set(prod, o + 12);
          const vend = enc.encode((a.device.manufacturerName || 'USB').slice(0, 62));
          u8.set(vend, o + 76);
        }
        return count;
      }

      case OP_OPEN: {
        const vid = arg0;
        const pid = arg1;
        const loc = arg2;
        await this.refreshAll(false);
        const match =
          this.allUsbDevices.find((a) => a.vid === vid && a.pid === pid && (loc === 0 || a.locationId === loc)) ??
          this.allUsbDevices.find((a) => a.vid === vid && a.pid === pid);
        if (!match) {
          this.writeErr('USB device not authorized or unplugged');
          return -1;
        }
        // Close any stale handle for this exact physical USBDevice
        for (const [h, entry] of this.openHandles.entries()) {
          if (entry.device === match.device) await this.closeHandle(h);
        }

        const dev = match.device;
        if (!dev.opened) await dev.open();
        if (!dev.configuration) {
          await dev.selectConfiguration(dev.configurations[0]?.configurationValue ?? 1);
        }
        const iface = dev.configuration?.interfaces[0];
        if (!iface) {
          this.writeErr('USB device has no interfaces');
          return -1;
        }
        await dev.claimInterface(iface.interfaceNumber);
        const handle = this.nextHandle++;
        this.openHandles.set(handle, {
          handle,
          device: dev,
          interfaceNumber: iface.interfaceNumber,
          pendingBulkIn: new Map(),
        });

        const alt = iface.alternate;
        const pipesBase = this.basePtr + 18808;
        let pipeCount = 0;
        for (const ep of alt.endpoints) {
          if (pipeCount >= 16) break;
          const isIn = ep.direction === 'in';
          const epAddr = (ep.endpointNumber & 0x0f) | (isIn ? 0x80 : 0x00);
          const xferType = ep.type === 'bulk' ? 2 : ep.type === 'interrupt' ? 3 : ep.type === 'isochronous' ? 1 : 0;
          const o = pipesBase + pipeCount * 8;
          u8[o] = pipeCount + 1;
          u8[o + 1] = epAddr;
          u8[o + 2] = isIn ? 1 : 0;
          u8[o + 3] = xferType;
          dv.setUint16(o + 4, ep.packetSize || 512, true);
          u8[o + 6] = 0;
          u8[o + 7] = 0;
          pipeCount++;
        }
        u32[(this.basePtr + 44) >> 2] = dev.usbVersionMajor >= 3 ? 4 : 3;
        u32[(this.basePtr + 48) >> 2] = pipeCount;
        return handle;
      }

      case OP_CLOSE: {
        await this.closeHandle(devHandle);
        return 0;
      }

      case OP_CONTROL_READ: {
        const entry = this.openHandles.get(devHandle);
        if (!entry) return -1;
        const reqType = arg0;
        const typeStr = (reqType & 0x60) === 0x40 ? 'vendor' : (reqType & 0x60) === 0x20 ? 'class' : 'standard';
        const recStr = (reqType & 0x1f) === 1 ? 'interface' : (reqType & 0x1f) === 2 ? 'endpoint' : 'device';
        const res = await entry.device.controlTransferIn(
          { requestType: typeStr, recipient: recStr, request: arg1, value: arg2, index: arg3 },
          dataLen,
        );
        if (res.status !== 'ok') return -1;
        const got = res.data ? res.data.byteLength : 0;
        if (res.data && got > 0) {
          u8.set(new Uint8Array(res.data.buffer, res.data.byteOffset, got), dataOff);
        }
        return got;
      }

      case OP_CONTROL_WRITE: {
        const entry = this.openHandles.get(devHandle);
        if (!entry) return -1;
        const reqType = arg0;
        const typeStr = (reqType & 0x60) === 0x40 ? 'vendor' : (reqType & 0x60) === 0x20 ? 'class' : 'standard';
        const recStr = (reqType & 0x1f) === 1 ? 'interface' : (reqType & 0x1f) === 2 ? 'endpoint' : 'device';
        const payload = dataLen > 0 ? new Uint8Array(u8.subarray(dataOff, dataOff + dataLen)) : undefined;
        const res = await entry.device.controlTransferOut(
          { requestType: typeStr, recipient: recStr, request: arg1, value: arg2, index: arg3 },
          payload,
        );
        return res.status === 'ok' ? res.bytesWritten : -1;
      }

      case OP_BULK_READ: {
        const entry = this.openHandles.get(devHandle);
        if (!entry) return -1;
        const epNum = arg0;
        const timeoutMs = arg3 || 250;
        // Reuse in-flight transferIn on this endpoint if previous poll timed out (clean for STIr4200 & PaSoRi)
        let pending = entry.pendingBulkIn.get(epNum);
        if (!pending) {
          pending = entry.device.transferIn(epNum, dataLen);
          entry.pendingBulkIn.set(epNum, pending);
        }
        const timed = await Promise.race([
          pending.then((res) => ({ done: true as const, res })),
          new Promise<{ done: false }>((resolve) => setTimeout(() => resolve({ done: false }), timeoutMs)),
        ]);
        if (!timed.done) return 0; // timeout — keep transferIn pending for next poll
        entry.pendingBulkIn.delete(epNum);
        const res = timed.res;
        if (res.status !== 'ok') return -1;
        const got = res.data ? res.data.byteLength : 0;
        if (res.data && got > 0) {
          u8.set(new Uint8Array(res.data.buffer, res.data.byteOffset, got), dataOff);
        }
        return got;
      }

      case OP_BULK_WRITE: {
        const entry = this.openHandles.get(devHandle);
        if (!entry) return -1;
        const epNum = arg0;
        const payload = new Uint8Array(u8.subarray(dataOff, dataOff + dataLen));
        const res = await entry.device.transferOut(epNum, payload);
        return res.status === 'ok' ? res.bytesWritten : -1;
      }

      case OP_CLEAR_HALT: {
        const entry = this.openHandles.get(devHandle);
        if (!entry) return -1;
        await entry.device.clearHalt(arg1 ? 'in' : 'out', arg0);
        return 0;
      }

      case OP_START_RX_LOOP: {
        const entry = this.openHandles.get(devHandle);
        if (!entry) return -1;
        const epNum = arg0;
        const numUrbs = Math.min(Math.max(arg1 || 8, 1), 16);
        const bufSize = Math.min(arg2 || RX_SLOT_BYTES, RX_SLOT_BYTES);
        this.startRxRing(entry, epNum, numUrbs, bufSize);
        return 0;
      }

      case OP_STOP_RX_LOOP: {
        if (this.rxHandle === devHandle || devHandle === 0) {
          this.rxRunning = false;
          this.rxHandle = 0;
          this.rxGeneration++;
        }
        return 0;
      }

      case OP_SERIAL_OPEN: {
        await this.closeSerialPort();
        await this.refreshAll(false);
        const loc = arg2;
        const match =
          this.serialIrPorts.find((p) => loc === 0 || p.locationId === loc) ?? this.serialIrPorts[0];
        if (!match || !match.port) {
          this.writeErr('No authorized USB Infrared Toy / Irdroid serial port');
          return -1;
        }
        await match.port.open({ baudRate: 115200 });
        if (!match.port.writable) {
          await match.port.close().catch(() => {});
          this.writeErr('IR serial port is not writable');
          return -1;
        }
        this.activeSerialPort = match.port;
        this.serialWriter = match.port.writable.getWriter();
        return 0;
      }

      case OP_SERIAL_CLOSE: {
        await this.closeSerialPort();
        return 0;
      }

      case OP_SERIAL_WRITE: {
        if (!this.serialWriter) return -1;
        const bytes = new Uint8Array(u8.subarray(dataOff, dataOff + dataLen));
        await this.serialWriter.write(bytes);
        return bytes.byteLength;
      }

      default:
        return -1;
    }
  }

  private startRxRing(entry: OpenUsbHandle, epNum: number, numUrbs: number, bufSize: number): void {
    this.rxRunning = true;
    this.rxHandle = entry.handle;
    const gen = ++this.rxGeneration;
    if (!this.memBuffer) return;

    const i32 = new Int32Array(this.memBuffer);
    const u32 = new Uint32Array(this.memBuffer);
    const u8 = new Uint8Array(this.memBuffer);

    const rxBase = this.basePtr + this.rxOffset;
    const headIdx = rxBase >> 2;
    const tailIdx = (rxBase + 4) >> 2;
    const lensOff = rxBase + 16;
    const bufsOff = lensOff + RX_RING_SLOTS * 4;

    const pump = async () => {
      while (this.rxRunning && gen === this.rxGeneration && this.openHandles.get(entry.handle) === entry) {
        try {
          const res = await entry.device.transferIn(epNum, bufSize);
          if (!this.rxRunning || gen !== this.rxGeneration) break;
          if (res.status === 'stall') {
            await entry.device.clearHalt('in', epNum).catch(() => {});
            continue;
          }
          if (res.status !== 'ok' || !res.data || res.data.byteLength === 0) continue;

          const head = Atomics.load(i32, headIdx);
          const tail = Atomics.load(i32, tailIdx);
          if (head - tail >= RX_RING_SLOTS - 1) continue;
          const slot = head & (RX_RING_SLOTS - 1);
          const len = Math.min(res.data.byteLength, RX_SLOT_BYTES);
          u8.set(new Uint8Array(res.data.buffer, res.data.byteOffset, len), bufsOff + slot * RX_SLOT_BYTES);
          u32[(lensOff >> 2) + slot] = len;
          Atomics.store(i32, headIdx, head + 1);
          Atomics.notify(i32, headIdx, 1);
        } catch {
          if (this.rxRunning && gen === this.rxGeneration) {
            this.rxRunning = false;
            this.signalRxError();
          }
          break;
        }
      }
    };

    for (let i = 0; i < numUrbs; i++) {
      void pump();
    }
  }

  private async closeHandle(handle: number): Promise<void> {
    if (this.rxHandle === handle) {
      this.rxRunning = false;
      this.rxHandle = 0;
      this.rxGeneration++;
    }
    const entry = this.openHandles.get(handle);
    if (!entry) return;
    this.openHandles.delete(handle);
    entry.pendingBulkIn.clear();
    try {
      if (entry.device.opened) {
        await entry.device.releaseInterface(entry.interfaceNumber).catch(() => {});
        await entry.device.close().catch(() => {});
      }
    } catch {
      // Ignore close errors
    }
  }

  private async closeSerialPort(): Promise<void> {
    const w = this.serialWriter;
    this.serialWriter = null;
    if (w) {
      try {
        w.releaseLock();
      } catch {
        // Ignore
      }
    }
    const p = this.activeSerialPort;
    this.activeSerialPort = null;
    if (p) {
      try {
        await p.close();
      } catch {
        // Ignore
      }
    }
  }
}
