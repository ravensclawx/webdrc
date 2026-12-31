// Hardware-accelerated WebCodecs H.264 decoder bridge for host::FfH264 (video_web.cpp).
// Listens zero-polling via Atomics.waitAsync on VideoBridge in WASM linear memory,
// decodes Annex-B Main Profile Level 3.1 H.264 slices with optimizeForLatency: true,
// and copies I420 or NV12 planes back so Lcd::Render composites GamePad OSD overlays.

const MAX_IN_BYTES = 262144;
const MAX_Y_BYTES = 864 * 480;
const MAX_UV_BYTES = 864 * 240;

const OFF_IN_BUF = 48;
const OFF_OUT_Y = OFF_IN_BUF + MAX_IN_BYTES;
const OFF_OUT_UV = OFF_OUT_Y + MAX_Y_BYTES;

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

export function isWebCodecsSupported(): boolean {
  return typeof VideoDecoder !== 'undefined' && typeof EncodedVideoChunk !== 'undefined';
}

export class WebCodecsVideoBridge {
  private memBuffer: ArrayBufferLike | null = null;
  private basePtr = 0;
  private stopped = false;

  private decoder: VideoDecoder | null = null;
  private pendingResolve: ((frame: VideoFrame | null) => void) | null = null;
  private copyScratch = new Uint8Array(MAX_Y_BYTES + MAX_UV_BYTES);
  private timestampUs = 0;
  private decodedCount = 0;

  init(wasmMemoryBuffer: ArrayBufferLike, bridgePtr: number): void {
    this.memBuffer = wasmMemoryBuffer;
    this.basePtr = bridgePtr;
    this.stopped = false;

    const i32 = new Int32Array(this.memBuffer);
    Atomics.store(i32, (this.basePtr + 40) >> 2, isWebCodecsSupported() ? 1 : 0);
    if (isWebCodecsSupported()) {
      void this.loop();
    }
  }

  destroy(): void {
    this.stopped = true;
    this.closeDecoder();
  }

  getDecodedFrameCount(): number {
    return this.decodedCount;
  }

  private ensureDecoder(): VideoDecoder {
    if (this.decoder && this.decoder.state === 'configured') {
      return this.decoder;
    }
    this.closeDecoder();
    const dec = new VideoDecoder({
      output: (frame: VideoFrame) => {
        if (this.pendingResolve) {
          const fn = this.pendingResolve;
          this.pendingResolve = null;
          fn(frame);
        } else {
          frame.close();
        }
      },
      error: (err: DOMException) => {
        console.warn('[WebCodecs] H.264 decoder error:', err);
        if (this.pendingResolve) {
          const fn = this.pendingResolve;
          this.pendingResolve = null;
          fn(null);
        }
      },
    });
    // Wii U GamePad uses H.264 Main Profile (77 = 0x4D), Level 3.1 (31 = 0x1F) Annex-B
    dec.configure({
      codec: 'avc1.4d001f',
      codedWidth: 864,
      codedHeight: 480,
      optimizeForLatency: true,
      hardwareAcceleration: 'prefer-hardware',
    });
    this.decoder = dec;
    return dec;
  }

  private closeDecoder(): void {
    if (this.pendingResolve) {
      const fn = this.pendingResolve;
      this.pendingResolve = null;
      fn(null);
    }
    if (this.decoder) {
      try {
        if (this.decoder.state !== 'closed') this.decoder.close();
      } catch {
        // Ignore
      }
      this.decoder = null;
    }
  }

  private async loop(): Promise<void> {
    if (!this.memBuffer) return;
    const i32 = new Int32Array(this.memBuffer);
    const u32 = new Uint32Array(this.memBuffer);
    const u8 = new Uint8Array(this.memBuffer);

    const reqSeqIdx = this.basePtr >> 2;
    const respSeqIdx = (this.basePtr + 4) >> 2;
    const cmdIdx = (this.basePtr + 8) >> 2;
    const respCodeIdx = (this.basePtr + 12) >> 2;
    let handledSeq = Atomics.load(i32, respSeqIdx);

    while (!this.stopped) {
      const reqSeq = Atomics.load(i32, reqSeqIdx);
      if (reqSeq === handledSeq) {
        await waitNotEqualAsync(i32, reqSeqIdx, handledSeq);
        continue;
      }

      const cmd = Atomics.load(i32, cmdIdx);
      let respCode = -1;

      if (cmd === 2) {
        this.closeDecoder();
        this.timestampUs = 0;
        respCode = 1;
      } else if (cmd === 1) {
        const inLen = u32[(this.basePtr + 16) >> 2];
        const isKey = u32[(this.basePtr + 20) >> 2] !== 0;

        try {
          if (inLen > 0 && inLen <= MAX_IN_BYTES) {
            const dec = this.ensureDecoder();
            const sliceCopy = new Uint8Array(inLen);
            sliceCopy.set(u8.subarray(this.basePtr + OFF_IN_BUF, this.basePtr + OFF_IN_BUF + inLen));

            const framePromise = new Promise<VideoFrame | null>((resolve) => {
              this.pendingResolve = resolve;
              setTimeout(() => {
                if (this.pendingResolve === resolve) {
                  this.pendingResolve = null;
                  resolve(null);
                }
              }, 120);
            });

            const chunk = new EncodedVideoChunk({
              type: isKey ? 'key' : 'delta',
              timestamp: this.timestampUs,
              duration: 16683,
              data: sliceCopy,
            });
            this.timestampUs += 16683;
            dec.decode(chunk);

            const frame = await framePromise;
            if (frame) {
              try {
                respCode = await this.copyFrameToWasm(frame, u32, u8);
                if (respCode > 0) this.decodedCount++;
              } finally {
                frame.close();
              }
            }
          }
        } catch (err) {
          console.warn('[WebCodecs] Decode failed:', err);
          this.closeDecoder();
          respCode = -1;
        }
      }

      handledSeq = reqSeq;
      Atomics.store(i32, respCodeIdx, respCode);
      Atomics.store(i32, respSeqIdx, handledSeq);
      Atomics.notify(i32, respSeqIdx, 1);
    }
  }

  private async copyFrameToWasm(frame: VideoFrame, u32: Uint32Array, u8: Uint8Array): Promise<number> {
    const w = Math.min(frame.displayWidth || frame.codedWidth, 864);
    const h = Math.min(frame.displayHeight || frame.codedHeight, 480);
    const fmt = frame.format;

    if (fmt === 'NV12') {
      const size = frame.allocationSize();
      if (size <= this.copyScratch.byteLength) {
        const layout = await frame.copyTo(this.copyScratch.subarray(0, size));
        const yLayout = layout[0];
        const uvLayout = layout[1];
        const yBytes = Math.min(yLayout.stride * h, MAX_Y_BYTES);
        const uvBytes = Math.min(uvLayout.stride * (h >> 1), MAX_UV_BYTES);
        u8.set(this.copyScratch.subarray(yLayout.offset, yLayout.offset + yBytes), this.basePtr + OFF_OUT_Y);
        u8.set(this.copyScratch.subarray(uvLayout.offset, uvLayout.offset + uvBytes), this.basePtr + OFF_OUT_UV);
        u32[(this.basePtr + 24) >> 2] = w;
        u32[(this.basePtr + 28) >> 2] = h;
        u32[(this.basePtr + 32) >> 2] = yLayout.stride;
        u32[(this.basePtr + 36) >> 2] = uvLayout.stride;
        return 2; // NV12
      }
    }

    const size = frame.allocationSize({ format: 'I420' } as VideoFrameCopyToOptions);
    if (size <= this.copyScratch.byteLength) {
      const layout = await frame.copyTo(this.copyScratch.subarray(0, size), {
        format: 'I420',
      } as VideoFrameCopyToOptions);
      const yL = layout[0];
      const uL = layout[1];
      const vL = layout[2];
      const yBytes = Math.min(yL.stride * h, MAX_Y_BYTES);
      const uBytes = Math.min(uL.stride * (h >> 1), MAX_UV_BYTES >> 1);
      const vBytes = Math.min(vL.stride * (h >> 1), MAX_UV_BYTES >> 1);
      u8.set(this.copyScratch.subarray(yL.offset, yL.offset + yBytes), this.basePtr + OFF_OUT_Y);
      u8.set(this.copyScratch.subarray(uL.offset, uL.offset + uBytes), this.basePtr + OFF_OUT_UV);
      u8.set(this.copyScratch.subarray(vL.offset, vL.offset + vBytes), this.basePtr + OFF_OUT_UV + uBytes);
      u32[(this.basePtr + 24) >> 2] = w;
      u32[(this.basePtr + 28) >> 2] = h;
      u32[(this.basePtr + 32) >> 2] = yL.stride;
      u32[(this.basePtr + 36) >> 2] = uL.stride;
      return 1; // I420
    }
    return -1;
  }
}
