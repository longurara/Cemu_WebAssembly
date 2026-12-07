// WebAudio output (TV + GamePad speaker) & real Microphone input (getUserMedia) for Cemu Web.
// Cemu (web/src/platform/WebAudio.cpp) uses lock-free ring buffers in shared wasm memory;
// AudioWorklets read/write directly from SharedArrayBuffer with zero per-block messages.

const WORKLET = `
class CemuAudio extends AudioWorkletProcessor {
  constructor(opts) {
    super();
    this.buffer = opts.processorOptions.buffer;
    this.base = opts.processorOptions.base;
    this.mono = !!opts.processorOptions.mono;
    this.hdr = new Uint32Array(this.buffer, this.base, 10);
    this.dataPtr = 0;
    this.port.onmessage = (e) => {
      if (e.data.stats) this.port.postMessage({ underruns: Atomics.load(this.hdr, 9) });
      if (typeof e.data.mono === "boolean") this.mono = e.data.mono;
    };
  }
  process(inputs, outputs) {
    const out = outputs[0];
    const L = out[0], R = out[1] || out[0];
    const n = L.length;
    const hdr = this.hdr;
    const ptr = Atomics.load(hdr, 7) >>> 0;
    const cap = hdr[0] >>> 0, ch = hdr[1] >>> 0;
    if (!ptr || !cap || !ch) {
      L.fill(0); if (R !== L) R.fill(0);
      return true;
    }
    if (ptr !== this.dataPtr || this.ch !== ch || this.cap !== cap) {
      this.dataPtr = ptr; this.ch = ch; this.cap = cap;
      this.pcm = new Int16Array(this.buffer, ptr, cap * ch);
    }
    const w = Atomics.load(hdr, 3) >>> 0;
    let r = Atomics.load(hdr, 4) >>> 0;
    let avail = (w - r) >>> 0;
    const target = hdr[8] >>> 0;
    if (target && avail > target * 2) { r = (w - target) >>> 0; avail = target; }
    if (!hdr[5] || avail < n) {
      L.fill(0); if (R !== L) R.fill(0);
      if (hdr[5] && avail < n) Atomics.add(hdr, 9, 1);
      if (!hdr[5]) Atomics.store(hdr, 4, w);
      return true;
    }
    const pcm = this.pcm, s = 1 / 32768, right = ch > 1 ? 1 : 0;
    if (this.mono) {
      for (let i = 0; i < n; i++) {
        const idx = ((r + i) % cap) * ch;
        const m = (pcm[idx] + pcm[idx + right]) * 0.5 * s;
        L[i] = m;
        R[i] = m;
      }
    } else {
      for (let i = 0; i < n; i++) {
        const idx = ((r + i) % cap) * ch;
        L[i] = pcm[idx] * s;
        R[i] = pcm[idx + right] * s;
      }
    }
    Atomics.store(hdr, 4, (r + n) >>> 0);
    return true;
  }
}
registerProcessor("cemu-audio", CemuAudio);

class CemuMicCapture extends AudioWorkletProcessor {
  constructor(opts) {
    super();
    this.buffer = opts.processorOptions.buffer;
    this.base = opts.processorOptions.base;
    this.inRate = opts.processorOptions.inRate || 48000;
    this.hdr = new Uint32Array(this.buffer, this.base, 8);
    this.cap = this.hdr[0] >>> 0;
    this.outRate = this.hdr[1] >>> 0 || 32000;
    this.ptr = Atomics.load(this.hdr, 7) >>> 0;
    this.pcm = this.ptr && this.cap ? new Int16Array(this.buffer, this.ptr, this.cap) : null;
    this.step = this.inRate / this.outRate;
    this.frac = 0;
    this.prev = 0;
  }
  process(inputs) {
    const inp = inputs[0];
    if (!this.pcm || !inp || !inp[0] || !inp[0].length) return true;
    const ch = inp[0];
    const len = ch.length;
    const cap = this.cap;
    let w = Atomics.load(this.hdr, 2) >>> 0;
    let pos = this.frac;
    while (pos < len) {
      const idx = pos | 0;
      const t = pos - idx;
      const s0 = idx === 0 ? this.prev : ch[idx - 1];
      const s1 = ch[idx];
      const v = s0 + (s1 - s0) * t;
      const s16 = Math.max(-32768, Math.min(32767, (v * 32767) | 0));
      this.pcm[w % cap] = s16;
      w = (w + 1) >>> 0;
      pos += this.step;
    }
    this.prev = ch[len - 1];
    this.frac = pos - len;
    Atomics.store(this.hdr, 2, w);
    return true;
  }
}
registerProcessor("cemu-mic-capture", CemuMicCapture);
`;

export class CemuAudioOutput {
  constructor(module) {
    this.module = module;
    this.ctx = null;
    this.gain = null;
    this.padGain = null;
    this.node = null;
    this.padNode = null;
    this.volume = +(localStorage.getItem("cemu.volume") ?? 70);
    this.muted = localStorage.getItem("cemu.muted") === "1";
    this.padEnabled = localStorage.getItem("cemu.padAudio") !== "0";
    this.padVolume = +(localStorage.getItem("cemu.padVolume") ?? 70);
    this.padMuted = localStorage.getItem("cemu.padMuted") === "1";
    this.mono = localStorage.getItem("cemu.audioMono") === "1";
    this.delayBlocks = +(localStorage.getItem("cemu.audioDelay") ?? 4);
    this.paused = false;
    this.started = false;
    this.padStarted = false;
    this.micStream = null;
    this.micSrc = null;
    this.micNode = null;
    this.micActive = false;
    this.micVolume = +(localStorage.getItem("cemu.micVolume") ?? 100);
  }

  async resume() {
    if (this.ctx) {
      if (this.ctx.state !== "running") await this.ctx.resume();
      return;
    }
    this.ctx = new AudioContext({ sampleRate: 48000, latencyHint: "interactive" });
    const url = URL.createObjectURL(new Blob([WORKLET], { type: "text/javascript" }));
    await this.ctx.audioWorklet.addModule(url);
    URL.revokeObjectURL(url);

    this.gain = this.ctx.createGain();
    this.padGain = this.ctx.createGain();
    this.applyVolume();
    this.gain.connect(this.ctx.destination);
    this.padGain.connect(this.ctx.destination);

    this.waitForRing();
    this.waitForPadRing();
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
      processorOptions: { buffer: this.module.HEAPU8.buffer, base, mono: this.mono },
    });
    node.connect(this.gain);
    this.node = node;
    this.started = true;
    this.setDelayBlocks(this.delayBlocks);
  }

  waitForPadRing() {
    if (this.padStarted) return;
    const base = this.module && this.module._cemu_web_pad_audio_ring ? this.module._cemu_web_pad_audio_ring() >>> 0 : 0;
    if (!base) {
      setTimeout(() => this.waitForPadRing(), 600);
      return;
    }
    const node = new AudioWorkletNode(this.ctx, "cemu-audio", {
      numberOfInputs: 0,
      outputChannelCount: [2],
      processorOptions: { buffer: this.module.HEAPU8.buffer, base, mono: this.mono },
    });
    node.connect(this.padGain);
    this.padNode = node;
    this.padStarted = true;
    this.applyVolume();
  }

  async setRealMic(on) {
    if (!on) {
      this._stopMic();
      return { active: false, error: null };
    }
    if (this.micActive) return { active: true, error: null };
    if (!navigator.mediaDevices?.getUserMedia) {
      return { active: false, error: "unsupported" };
    }
    try {
      await this.resume();
      const base = this.module?._cemu_web_mic_ring?.() >>> 0;
      if (!base) return { active: false, error: "not_running" };
      const stream = await navigator.mediaDevices.getUserMedia({
        audio: { echoCancellation: true, noiseSuppression: true, autoGainControl: true, channelCount: 1 },
      });
      const src = this.ctx.createMediaStreamSource(stream);
      const micNode = new AudioWorkletNode(this.ctx, "cemu-mic-capture", {
        numberOfInputs: 1,
        numberOfOutputs: 0,
        processorOptions: { buffer: this.module.HEAPU8.buffer, base, inRate: this.ctx.sampleRate },
      });
      src.connect(micNode);
      this.micStream = stream;
      this.micSrc = src;
      this.micNode = micNode;
      this.micActive = true;
      this.module._cemu_web_set_mic_volume?.(this.micVolume);
      this.module._cemu_web_set_mic_active?.(1);
      return { active: true, error: null };
    } catch (err) {
      this._stopMic();
      return { active: false, error: String(err?.name || err?.message || err) };
    }
  }

  _stopMic() {
    this.micActive = false;
    this.module?._cemu_web_set_mic_active?.(0);
    try { this.micSrc?.disconnect(); } catch {}
    try { this.micNode?.disconnect(); } catch {}
    if (this.micStream) {
      for (const track of this.micStream.getTracks()) {
        try { track.stop(); } catch {}
      }
    }
    this.micStream = null;
    this.micSrc = null;
    this.micNode = null;
  }

  setMicVolume(v) {
    this.micVolume = Math.max(0, Math.min(200, Math.round(+v || 100)));
    localStorage.setItem("cemu.micVolume", String(this.micVolume));
    this.module?._cemu_web_set_mic_volume?.(this.micVolume);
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

  setPadEnabled(on) {
    this.padEnabled = !!on;
    localStorage.setItem("cemu.padAudio", this.padEnabled ? "1" : "0");
    this.applyVolume();
  }

  setPadVolume(v) {
    this.padVolume = Math.max(0, Math.min(100, Math.round(+v || 0)));
    localStorage.setItem("cemu.padVolume", String(this.padVolume));
    this.module?._cemu_web_set_pad_volume?.(this.padVolume);
    this.applyVolume();
  }

  setPadMuted(m) {
    this.padMuted = !!m;
    localStorage.setItem("cemu.padMuted", this.padMuted ? "1" : "0");
    this.applyVolume();
  }

  setPaused(p) {
    this.paused = !!p;
    this.applyVolume();
  }

  setMono(mono) {
    this.mono = !!mono;
    localStorage.setItem("cemu.audioMono", this.mono ? "1" : "0");
    this.node?.port.postMessage({ mono: this.mono });
    this.padNode?.port.postMessage({ mono: this.mono });
  }

  setDelayBlocks(blocks) {
    this.delayBlocks = Math.max(1, Math.min(12, Math.round(+blocks || 4)));
    localStorage.setItem("cemu.audioDelay", String(this.delayBlocks));
    this.module?._cemu_web_set_audio_delay?.(this.delayBlocks);
  }

  applyVolume() {
    if (this.gain) this.gain.gain.value = (this.paused || this.muted) ? 0 : (this.volume / 100) ** 2;
    if (this.padGain) this.padGain.gain.value = (this.paused || !this.padEnabled || this.padMuted) ? 0 : (this.padVolume / 100) ** 2;
  }

  get state() {
    if (!this.ctx) return "off";
    if (this.ctx.state !== "running") return "suspended";
    return this.started ? "on" : "waiting";
  }
}
