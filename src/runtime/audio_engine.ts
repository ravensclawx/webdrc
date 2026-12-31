// 48 kHz stereo GamePad speaker playback via Web Audio AudioWorklet
// + optional 48 kHz mono microphone capture via getUserMedia.

const WORKLET_CODE = `
class GamePadSpeakerProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.cap = 16384;
    this.bufL = new Float32Array(this.cap);
    this.bufR = new Float32Array(this.cap);
    this.r = 0;
    this.w = 0;
    this.muted = false;
    this.port.onmessage = (ev) => {
      const msg = ev.data;
      if (msg.type === 'pcm') {
        const pcm = msg.samples; // Int16Array interleaved stereo
        const frames = pcm.length >> 1;
        for (let i = 0; i < frames; i++) {
          const nx = (this.w + 1) & (this.cap - 1);
          if (nx === this.r) this.r = (this.r + 1) & (this.cap - 1);
          this.bufL[this.w] = pcm[i * 2] / 32768.0;
          this.bufR[this.w] = pcm[i * 2 + 1] / 32768.0;
          this.w = nx;
        }
      } else if (msg.type === 'mute') {
        this.muted = !!msg.muted;
      } else if (msg.type === 'clear') {
        this.r = this.w = 0;
      }
    };
  }
  process(_inputs, outputs) {
    const out = outputs[0];
    if (!out || out.length === 0) return true;
    const chL = out[0];
    const chR = out[1] || chL;
    for (let i = 0; i < chL.length; i++) {
      if (this.r !== this.w) {
        const l = this.bufL[this.r];
        const r = this.bufR[this.r];
        this.r = (this.r + 1) & (this.cap - 1);
        chL[i] = this.muted ? 0 : l;
        chR[i] = this.muted ? 0 : r;
      } else {
        chL[i] = 0;
        chR[i] = 0;
      }
    }
    return true;
  }
}
registerProcessor('gamepad-speaker', GamePadSpeakerProcessor);
`;

export class AudioEngine {
  private ctx: AudioContext | null = null;
  private worklet: AudioWorkletNode | null = null;
  private enabled = true;
  private ready = false;

  // Microphone capture
  private micStream: MediaStream | null = null;
  private micNode: ScriptProcessorNode | null = null;
  private micSource: MediaStreamAudioSourceNode | null = null;
  private activeMicId = '';

  async ensureStarted(): Promise<void> {
    if (this.ctx) {
      if (this.ctx.state === 'suspended') {
        await this.ctx.resume().catch(() => {});
      }
      return;
    }
    const AudioCtx = window.AudioContext || (window as unknown as { webkitAudioContext: typeof AudioContext }).webkitAudioContext;
    if (!AudioCtx) return;

    const ctx = new AudioCtx({ sampleRate: 48000, latencyHint: 'interactive' });
    this.ctx = ctx;

    if (ctx.audioWorklet) {
      try {
        const blob = new Blob([WORKLET_CODE], { type: 'application/javascript' });
        const url = URL.createObjectURL(blob);
        await ctx.audioWorklet.addModule(url);
        URL.revokeObjectURL(url);
        const node = new AudioWorkletNode(ctx, 'gamepad-speaker', {
          numberOfInputs: 0,
          numberOfOutputs: 1,
          outputChannelCount: [2],
        });
        node.connect(ctx.destination);
        node.port.postMessage({ type: 'mute', muted: !this.enabled });
        this.worklet = node;
        this.ready = true;
      } catch (err) {
        console.warn('[Audio] AudioWorklet init failed:', err);
      }
    }
  }

  setSpeakerEnabled(enabled: boolean): void {
    this.enabled = enabled;
    this.worklet?.port.postMessage({ type: 'mute', muted: !enabled });
  }

  pushSpeakerSamples(interleavedStereo: Int16Array): void {
    if (!this.ready || !this.worklet || interleavedStereo.length === 0) return;
    // Transfer a compact copy so the SharedArrayBuffer backing WASM isn't passed across ports
    const copy = new Int16Array(interleavedStereo.length);
    copy.set(interleavedStereo);
    this.worklet.port.postMessage({ type: 'pcm', samples: copy }, [copy.buffer]);
  }

  clearSpeaker(): void {
    this.worklet?.port.postMessage({ type: 'clear' });
  }

  async updateMicrophone(
    wantActive: boolean,
    deviceId: string,
    onSamples: (mono16: Int16Array) => void,
  ): Promise<void> {
    if (!wantActive || !deviceId) {
      this.stopMicrophone();
      return;
    }
    if (this.micStream && this.activeMicId === deviceId) return;
    this.stopMicrophone();

    try {
      await this.ensureStarted();
      if (!this.ctx || !navigator.mediaDevices?.getUserMedia) return;
      const constraints: MediaStreamConstraints = {
        audio:
          deviceId === 'default'
            ? { channelCount: 1, sampleRate: 48000, echoCancellation: true, noiseSuppression: true }
            : { deviceId: { exact: deviceId }, channelCount: 1, sampleRate: 48000 },
        video: false,
      };
      const stream = await navigator.mediaDevices.getUserMedia(constraints);
      this.micStream = stream;
      this.activeMicId = deviceId;
      this.micSource = this.ctx.createMediaStreamSource(stream);
      this.micNode = this.ctx.createScriptProcessor(1024, 1, 1);
      this.micNode.onaudioprocess = (ev) => {
        const ch = ev.inputBuffer.getChannelData(0);
        const out = new Int16Array(ch.length);
        for (let i = 0; i < ch.length; i++) {
          const s = Math.max(-1, Math.min(1, ch[i]));
          out[i] = s < 0 ? Math.round(s * 32768) : Math.round(s * 32767);
        }
        onSamples(out);
      };
      this.micSource.connect(this.micNode);
      this.micNode.connect(this.ctx.destination);
    } catch (err) {
      console.warn('[Audio] Microphone open failed:', err);
      this.stopMicrophone();
    }
  }

  stopMicrophone(): void {
    if (this.micNode) {
      this.micNode.disconnect();
      this.micNode.onaudioprocess = null;
      this.micNode = null;
    }
    if (this.micSource) {
      this.micSource.disconnect();
      this.micSource = null;
    }
    if (this.micStream) {
      for (const t of this.micStream.getTracks()) t.stop();
      this.micStream = null;
    }
    this.activeMicId = '';
  }

  destroy(): void {
    this.stopMicrophone();
    if (this.worklet) {
      this.worklet.disconnect();
      this.worklet = null;
    }
    if (this.ctx) {
      void this.ctx.close().catch(() => {});
      this.ctx = null;
    }
    this.ready = false;
  }
}
