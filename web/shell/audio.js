// WebAudio output for Cemu Web.
// Cemu (web/src/platform/WebAudio.cpp) writes interleaved s16 PCM into a ring buffer in shared wasm
// memory; this worklet reads it directly from the SharedArrayBuffer, no messages per block.

const WORKLET = `
class CemuAudio extends AudioWorkletProcessor {
  constructor(opts) {
    super();
    this.buffer = opts.processorOptions.buffer;
    this.base = opts.processorOptions.base;
    this.hdr = new Uint32Array(this.buffer, this.base, 10);
    this.dataPtr = 0;
    this.port.onmessage = (e) => { if (e.data.stats) this.port.postMessage({ underruns: Atomics.load(this.hdr, 9) }); };
  }
  process(inputs, outputs) {
    const out = outputs[0];
    const L = out[0], R = out[1] || out[0];
    const n = L.length;
    const hdr = this.hdr;
    const ptr = Atomics.load(hdr, 7) >>> 0;
    const cap = hdr[0] >>> 0, ch = hdr[1] >>> 0;
    if (ptr !== this.dataPtr || this.ch !== ch || this.cap !== cap) {
      this.dataPtr = ptr; this.ch = ch; this.cap = cap;
      this.pcm = new Int16Array(this.buffer, ptr, cap * ch);
    }
    const w = Atomics.load(hdr, 3) >>> 0;
    let r = Atomics.load(hdr, 4) >>> 0;
    let avail = (w - r) >>> 0;
    const target = hdr[8] >>> 0;
    // bound latency: drop old audio if we fell far behind (e.g. the tab was in the background)
    if (target && avail > target * 2) { r = (w - target) >>> 0; avail = target; }
    if (!hdr[5] || avail < n) {
      L.fill(0); if (R !== L) R.fill(0);
      if (hdr[5] && avail < n) Atomics.add(hdr, 9, 1);
      if (!hdr[5]) Atomics.store(hdr, 4, w);
      return true;
    }
    const pcm = this.pcm, s = 1 / 32768, right = ch > 1 ? 1 : 0;
    for (let i = 0; i < n; i++) {
      const idx = ((r + i) % cap) * ch;
      L[i] = pcm[idx] * s;
      R[i] = pcm[idx + right] * s;
    }
    Atomics.store(hdr, 4, (r + n) >>> 0);
    return true;
  }
}
registerProcessor("cemu-audio", CemuAudio);
`;

export class CemuAudioOutput {
  constructor(module) {
    this.module = module;
    this.ctx = null;
    this.gain = null;
    this.volume = +(localStorage.getItem("cemu.volume") ?? 70);
    this.muted = localStorage.getItem("cemu.muted") === "1";
    this.started = false;
  }

  // must be called from a user gesture at least once (autoplay policy); safe to call repeatedly
  async resume() {
    if (this.ctx) {
      if (this.ctx.state !== "running") await this.ctx.resume();
      return;
    }
    this.ctx = new AudioContext({ sampleRate: 48000, latencyHint: "interactive" });
    const url = URL.createObjectURL(new Blob([WORKLET], { type: "text/javascript" }));
    await this.ctx.audioWorklet.addModule(url);
    this.gain = this.ctx.createGain();
    this.applyVolume();
    this.gain.connect(this.ctx.destination);
    this.waitForRing();
  }

  waitForRing() {
    const base = this.module && this.module._cemu_web_audio_ring ? this.module._cemu_web_audio_ring() >>> 0 : 0;
    if (!base) {
      setTimeout(() => this.waitForRing(), 300);
      return;
    }
    const node = new AudioWorkletNode(this.ctx, "cemu-audio", {
      numberOfInputs: 0,
      outputChannelCount: [2],
      processorOptions: { buffer: this.module.HEAPU8.buffer, base },
    });
    node.connect(this.gain);
    this.node = node;
    this.started = true;
  }

  setVolume(v) {
    this.volume = v;
    localStorage.setItem("cemu.volume", String(v));
    this.applyVolume();
  }

  setMuted(m) {
    this.muted = m;
    localStorage.setItem("cemu.muted", m ? "1" : "0");
    this.applyVolume();
  }

  applyVolume() {
    if (this.gain) this.gain.gain.value = this.muted ? 0 : (this.volume / 100) ** 2;
  }

  get state() {
    if (!this.ctx) return "off";
    if (this.ctx.state !== "running") return "suspended";
    return this.started ? "on" : "waiting";
  }
}
