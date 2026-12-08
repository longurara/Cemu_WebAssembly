// WebAudio output (TV + GamePad + Portal + BootSound) & real Microphone input (getUserMedia) for Cemu Web.
// Cemu (web/src/platform/WebAudio.cpp) uses 4 lock-free ring buffers in shared wasm memory;
// AudioWorklets read/write directly from SharedArrayBuffer with zero per-block messages,
// supporting Mono, Stereo, 5.1 Surround (with automatic stereo downmix), C++ volume sync,
// and linear resampling when hardware AudioContext sampleRate != guest 48 kHz.

const WORKLET = `
class CemuAudio extends AudioWorkletProcessor {
  constructor(opts) {
    super();
    this.buffer = opts.processorOptions.buffer;
    this.base = opts.processorOptions.base;
    this.mode = opts.processorOptions.mode || "stereo"; // "mono" | "stereo" | "surround"
    this.ctxRate = opts.processorOptions.ctxRate || 48000;
    this.hdr = new Uint32Array(this.buffer, this.base, 10);
    this.dataPtr = 0;
    this.frac = 0;
    this.port.onmessage = (e) => {
      if (e.data.stats) this.port.postMessage({ underruns: Atomics.load(this.hdr, 9) });
      if (typeof e.data.mode === "string") this.mode = e.data.mode;
      if (typeof e.data.mono === "boolean") this.mode = e.data.mono ? "mono" : "stereo";
    };
  }
  process(inputs, outputs) {
    const out = outputs[0];
    const outCh = out.length;
    const n = out[0].length;
    const hdr = this.hdr;
    const ptr = Atomics.load(hdr, 7) >>> 0;
    const cap = hdr[0] >>> 0, ch = hdr[1] >>> 0;
    const inRate = (hdr[2] >>> 0) || 48000;
    if (!ptr || !cap || !ch) {
      for (let c = 0; c < outCh; c++) out[c].fill(0);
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
    const ratio = inRate / this.ctxRate;
    const need = Math.ceil(n * ratio) + 2;
    if (!hdr[5] || avail < need) {
      for (let c = 0; c < outCh; c++) out[c].fill(0);
      if (hdr[5] && avail < need) Atomics.add(hdr, 9, 1);
      if (!hdr[5]) Atomics.store(hdr, 4, w);
      return true;
    }
    const pcm = this.pcm;
    const cppVol = Math.min(100, Atomics.load(hdr, 6) >>> 0) / 100;
    const s = (1 / 32768) * cppVol;
    const exactRate = Math.abs(ratio - 1.0) < 0.001;
    let consumed = 0;
    const sampleFrame = (frameIdx, cIdx) => {
      const i0 = ((r + frameIdx) % cap) * ch;
      if (cIdx < ch) return pcm[i0 + cIdx] * s;
      return pcm[i0] * s;
    };

    if (exactRate) {
      if (this.mode === "surround" && outCh >= 6 && ch >= 6) {
        for (let i = 0; i < n; i++) {
          const base = ((r + i) % cap) * ch;
          for (let c = 0; c < 6; c++) out[c][i] = pcm[base + c] * s;
        }
      } else if (this.mode === "mono") {
        const L = out[0], R = out[1] || out[0];
        const right = ch > 1 ? 1 : 0;
        for (let i = 0; i < n; i++) {
          const idx = ((r + i) % cap) * ch;
          let m = (pcm[idx] + pcm[idx + right]) * 0.5 * s;
          if (ch >= 6) m = (pcm[idx] + pcm[idx + 1] + pcm[idx + 2] + pcm[idx + 4] + pcm[idx + 5]) * 0.25 * s;
          L[i] = m; if (R !== L) R[i] = m;
          for (let c = 2; c < outCh; c++) out[c][i] = 0;
        }
      } else if (ch >= 6) {
        const L = out[0], R = out[1] || out[0];
        for (let i = 0; i < n; i++) {
          const idx = ((r + i) % cap) * ch;
          // Standard ITU 5.1 -> stereo downmix (FL, FR, FC, LFE, BL, BR)
          const fl = pcm[idx], fr = pcm[idx + 1], fc = pcm[idx + 2], bl = pcm[idx + 4], br = pcm[idx + 5];
          L[i] = Math.max(-1, Math.min(1, (fl + 0.707 * fc + 0.707 * bl) * s));
          if (R !== L) R[i] = Math.max(-1, Math.min(1, (fr + 0.707 * fc + 0.707 * br) * s));
          for (let c = 2; c < outCh; c++) out[c][i] = 0;
        }
      } else {
        const L = out[0], R = out[1] || out[0];
        const right = ch > 1 ? 1 : 0;
        for (let i = 0; i < n; i++) {
          const idx = ((r + i) % cap) * ch;
          L[i] = pcm[idx] * s;
          if (R !== L) R[i] = pcm[idx + right] * s;
          for (let c = 2; c < outCh; c++) out[c][i] = 0;
        }
      }
      consumed = n;
    } else {
      // Linear resampler for non-48 kHz output devices (e.g. 44.1 kHz)
      let pos = this.frac;
      const L = out[0], R = out[1] || out[0];
      const right = ch > 1 ? 1 : 0;
      for (let i = 0; i < n; i++) {
        const idx = pos | 0;
        const frac = pos - idx;
        const l0 = sampleFrame(idx, 0), l1 = sampleFrame(idx + 1, 0);
        const r0 = sampleFrame(idx, right), r1 = sampleFrame(idx + 1, right);
        const lv = l0 + (l1 - l0) * frac;
        const rv = r0 + (r1 - r0) * frac;
        if (this.mode === "mono") {
          const m = (lv + rv) * 0.5;
          L[i] = m; if (R !== L) R[i] = m;
        } else {
          L[i] = lv; if (R !== L) R[i] = rv;
        }
        for (let c = 2; c < outCh; c++) out[c][i] = 0;
        pos += ratio;
      }
      consumed = pos | 0;
      this.frac = pos - consumed;
    }
    Atomics.store(hdr, 4, (r + consumed) >>> 0);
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

export async function enumerateAudioDevices() {
  if (!navigator.mediaDevices?.enumerateDevices) return { outputs: [], inputs: [] };
  try {
    const list = await navigator.mediaDevices.enumerateDevices();
    return {
      outputs: list.filter((d) => d.kind === "audiooutput"),
      inputs: list.filter((d) => d.kind === "audioinput"),
    };
  } catch {
    return { outputs: [], inputs: [] };
  }
}

export class CemuAudioOutput {
  constructor(module) {
    this.module = module;
    this.ctx = null;
    this.gain = null;
    this.padGain = null;
    this.portalGain = null;
    this.bootGain = null;
    this.node = null;
    this.padNode = null;
    this.portalNode = null;
    this.bootNode = null;
    this.volume = +(localStorage.getItem("cemu.volume") ?? 70);
    this.muted = localStorage.getItem("cemu.muted") === "1";
    this.padEnabled = localStorage.getItem("cemu.padAudio") !== "0";
    this.padVolume = +(localStorage.getItem("cemu.padVolume") ?? 70);
    this.padMuted = localStorage.getItem("cemu.padMuted") === "1";
    this.portalVolume = +(localStorage.getItem("cemu.portalVolume") ?? 80);
    this.channelMode = localStorage.getItem("cemu.audioMode") || (localStorage.getItem("cemu.audioMono") === "1" ? "mono" : "stereo");
    this.mono = this.channelMode === "mono";
    this.outputDeviceId = localStorage.getItem("cemu.audioOutDevice") || "";
    this.micDeviceId = localStorage.getItem("cemu.micDevice") || "";
    this.delayBlocks = +(localStorage.getItem("cemu.audioDelay") ?? 4);
    this.paused = false;
    this.started = false;
    this.padStarted = false;
    this.portalStarted = false;
    this.bootStarted = false;
    this.micStream = null;
    this.micSrc = null;
    this.micNode = null;
    this.micActive = false;
    this.micVolume = +(localStorage.getItem("cemu.micVolume") ?? 100);
    this._micReqTimer = 0;
    this._lastMicRequested = false;
    this.onMicRequestedChange = null;
  }

  async resume() {
    if (this.ctx) {
      if (this.ctx.state !== "running") await this.ctx.resume();
      return;
    }
    this.ctx = new AudioContext({ sampleRate: 48000, latencyHint: "interactive" });
    if (this.channelMode === "surround" && this.ctx.destination.maxChannelCount >= 6) {
      try { this.ctx.destination.channelCount = 6; } catch {}
    }
    if (this.outputDeviceId && typeof this.ctx.setSinkId === "function") {
      try { await this.ctx.setSinkId(this.outputDeviceId); } catch {}
    }
    const url = URL.createObjectURL(new Blob([WORKLET], { type: "text/javascript" }));
    await this.ctx.audioWorklet.addModule(url);
    URL.revokeObjectURL(url);

    this.gain = this.ctx.createGain();
    this.padGain = this.ctx.createGain();
    this.portalGain = this.ctx.createGain();
    this.bootGain = this.ctx.createGain();
    this.applyVolume();
    this.gain.connect(this.ctx.destination);
    this.padGain.connect(this.ctx.destination);
    this.portalGain.connect(this.ctx.destination);
    this.bootGain.connect(this.ctx.destination);

    this.waitForRing();
    this.waitForPadRing();
    this.waitForPortalRing();
    this.waitForBootRing();
    this._startMicRequestPoller();
  }

  _startMicRequestPoller() {
    if (this._micReqTimer) return;
    this._micReqTimer = setInterval(() => {
      if (!this.module?._cemu_web_is_mic_requested) return;
      const req = !!this.module._cemu_web_is_mic_requested();
      if (req !== this._lastMicRequested) {
        this._lastMicRequested = req;
        this.onMicRequestedChange?.(req);
      }
    }, 500);
  }

  _outputChannelCount() {
    return this.channelMode === "surround" && this.ctx && this.ctx.destination.maxChannelCount >= 6 ? 6 : 2;
  }

  waitForRing() {
    const base = this.module?._cemu_web_audio_ring ? this.module._cemu_web_audio_ring() >>> 0 : 0;
    if (!base) {
      setTimeout(() => this.waitForRing(), 300);
      return;
    }
    const node = new AudioWorkletNode(this.ctx, "cemu-audio", {
      numberOfInputs: 0,
      outputChannelCount: [this._outputChannelCount()],
      processorOptions: { buffer: this.module.HEAPU8.buffer, base, mode: this.channelMode, ctxRate: this.ctx.sampleRate },
    });
    node.connect(this.gain);
    this.node = node;
    this.started = true;
    this.setDelayBlocks(this.delayBlocks);
  }

  waitForPadRing() {
    if (this.padStarted) return;
    const base = this.module?._cemu_web_pad_audio_ring ? this.module._cemu_web_pad_audio_ring() >>> 0 : 0;
    if (!base) {
      setTimeout(() => this.waitForPadRing(), 600);
      return;
    }
    const node = new AudioWorkletNode(this.ctx, "cemu-audio", {
      numberOfInputs: 0,
      outputChannelCount: [2],
      processorOptions: { buffer: this.module.HEAPU8.buffer, base, mode: this.mono ? "mono" : "stereo", ctxRate: this.ctx.sampleRate },
    });
    node.connect(this.padGain);
    this.padNode = node;
    this.padStarted = true;
    this.setDelayBlocks(this.delayBlocks);
    this.applyVolume();
  }

  waitForPortalRing() {
    if (this.portalStarted) return;
    const base = this.module?._cemu_web_portal_audio_ring ? this.module._cemu_web_portal_audio_ring() >>> 0 : 0;
    if (!base) {
      setTimeout(() => this.waitForPortalRing(), 1200);
      return;
    }
    const node = new AudioWorkletNode(this.ctx, "cemu-audio", {
      numberOfInputs: 0,
      outputChannelCount: [2],
      processorOptions: { buffer: this.module.HEAPU8.buffer, base, mode: "mono", ctxRate: this.ctx.sampleRate },
    });
    node.connect(this.portalGain);
    this.portalNode = node;
    this.portalStarted = true;
    this.applyVolume();
  }

  waitForBootRing() {
    if (this.bootStarted) return;
    const base = this.module?._cemu_web_bootsnd_audio_ring ? this.module._cemu_web_bootsnd_audio_ring() >>> 0 : 0;
    if (!base) {
      setTimeout(() => this.waitForBootRing(), 400);
      return;
    }
    const node = new AudioWorkletNode(this.ctx, "cemu-audio", {
      numberOfInputs: 0,
      outputChannelCount: [2],
      processorOptions: { buffer: this.module.HEAPU8.buffer, base, mode: "stereo", ctxRate: this.ctx.sampleRate },
    });
    node.connect(this.bootGain);
    this.bootNode = node;
    this.bootStarted = true;
    this.applyVolume();
  }

  async setOutputDevice(deviceId) {
    this.outputDeviceId = deviceId || "";
    localStorage.setItem("cemu.audioOutDevice", this.outputDeviceId);
    if (this.ctx && typeof this.ctx.setSinkId === "function") {
      try { await this.ctx.setSinkId(this.outputDeviceId); return true; } catch { return false; }
    }
    return false;
  }

  setMicDevice(deviceId) {
    this.micDeviceId = deviceId || "";
    localStorage.setItem("cemu.micDevice", this.micDeviceId);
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
      const audioConstraints = { echoCancellation: true, noiseSuppression: true, autoGainControl: true, channelCount: 1 };
      if (this.micDeviceId) audioConstraints.deviceId = { exact: this.micDeviceId };
      const stream = await navigator.mediaDevices.getUserMedia({ audio: audioConstraints });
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

  setPortalVolume(v) {
    this.portalVolume = Math.max(0, Math.min(100, Math.round(+v || 0)));
    localStorage.setItem("cemu.portalVolume", String(this.portalVolume));
    this.module?._cemu_web_set_portal_volume?.(this.portalVolume);
    this.applyVolume();
  }

  setPaused(p) {
    this.paused = !!p;
    this.applyVolume();
  }

  setChannelMode(mode) {
    this.channelMode = ["mono", "stereo", "surround"].includes(mode) ? mode : "stereo";
    this.mono = this.channelMode === "mono";
    localStorage.setItem("cemu.audioMode", this.channelMode);
    localStorage.setItem("cemu.audioMono", this.mono ? "1" : "0");
    this.node?.port.postMessage({ mode: this.channelMode });
    this.padNode?.port.postMessage({ mode: this.mono ? "mono" : "stereo" });
  }

  setMono(mono) {
    this.setChannelMode(mono ? "mono" : "stereo");
  }

  setDelayBlocks(blocks) {
    this.delayBlocks = Math.max(1, Math.min(12, Math.round(+blocks || 4)));
    localStorage.setItem("cemu.audioDelay", String(this.delayBlocks));
    this.module?._cemu_web_set_audio_delay?.(this.delayBlocks);
  }

  applyVolume() {
    if (this.gain) this.gain.gain.value = (this.paused || this.muted) ? 0 : (this.volume / 100) ** 2;
    if (this.bootGain) this.bootGain.gain.value = (this.paused || this.muted) ? 0 : (this.volume / 100) ** 2;
    if (this.padGain) this.padGain.gain.value = (this.paused || !this.padEnabled || this.padMuted) ? 0 : (this.padVolume / 100) ** 2;
    if (this.portalGain) this.portalGain.gain.value = (this.paused || this.muted) ? 0 : (this.portalVolume / 100) ** 2;
  }

  get state() {
    if (!this.ctx) return "off";
    if (this.ctx.state !== "running") return "suspended";
    return this.started ? "on" : "waiting";
  }
}
