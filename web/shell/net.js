// Browser-side WebSocket transport for Cemu Web POSIX sockets (WebNet.cpp).
// Runs entirely lock-free on the browser main thread using two ring buffers
// in shared Wasm linear memory (TX: Wasm->JS->WS, RX: WS->JS->Wasm) and wakes
// the Wasm RX demux thread with Atomics.notify().

export class CemuNetBridge {
  constructor() {
    this.module = null;
    this.ws = null;
    this.shmIdx = 0;
    this.txBufPtr = 0;
    this.txCap = 0;
    this.rxBufPtr = 0;
    this.rxCap = 0;
    this.everOpened = false;
    this.pendingRx = [];
    this.drainTimer = 0;
    this.reconnectTimer = 0;
    this.closed = false;
    this.status = "offline";
    this.onStatusChange = null;
  }

  _setStatus(st) {
    if (this.status === st) return;
    this.status = st;
    this.onStatusChange?.(st);
  }

  getStatus() {
    return this.status;
  }

  attach(module, url) {
    this.module = module;
    if (!module || typeof module._cemu_web_net_shm !== "function") return;
    const shmPtr = module._cemu_web_net_shm();
    if (!shmPtr) return;

    this.shmIdx = shmPtr >> 2;
    const i32 = new Int32Array(module.HEAPU8.buffer);
    this.txBufPtr = i32[this.shmIdx + 6] >>> 0;
    this.txCap = i32[this.shmIdx + 7] >>> 0;
    this.rxBufPtr = i32[this.shmIdx + 8] >>> 0;
    this.rxCap = i32[this.shmIdx + 9] >>> 0;
    let customUrl = (url || "").trim();
    if (customUrl && !/^wss?:\/\//i.test(customUrl)) {
      customUrl = (location.protocol === "https:" ? "wss://" : "ws://") + customUrl;
    }
    this.url =
      customUrl ||
      `${location.protocol === "https:" ? "wss:" : "ws:"}//${location.host}/ws-net`;

    this._setStatus("connecting");
    window.__cemuNetFlush = () => this.flushTx();
    this._connect();
  }

  markOffline(module) {
    this.module = module;
    if (!module || typeof module._cemu_web_net_shm !== "function") return;
    const shmPtr = module._cemu_web_net_shm();
    if (!shmPtr) return;
    this.shmIdx = shmPtr >> 2;
    this.closed = true;
    this._setBridgeState(2);
  }

  _views() {
    const u8 = this.module.HEAPU8;
    const i32 = new Int32Array(u8.buffer);
    return { u8, i32 };
  }

  _setBridgeState(state) {
    const { i32 } = this._views();
    Atomics.store(i32, this.shmIdx + 5, state);
    Atomics.add(i32, this.shmIdx + 4, 1);
    Atomics.notify(i32, this.shmIdx + 4, 1);
  }

  _connect() {
    if (this.closed || !this.module) return;
    let ws;
    try {
      ws = new WebSocket(this.url);
    } catch {
      this._setBridgeState(2);
      return;
    }
    ws.binaryType = "arraybuffer";
    this.ws = ws;

    ws.onopen = () => {
      if (this.ws !== ws) return;
      this.everOpened = true;
      this._setStatus("connected");
      this._setBridgeState(1);
      this.flushTx();
    };

    ws.onmessage = (ev) => {
      if (this.ws !== ws) return;
      if (!(ev.data instanceof ArrayBuffer)) return;
      const bytes = new Uint8Array(ev.data);
      if (bytes.length === 0) return;
      if (this.pendingRx.length > 0 || !this._pushRxFrame(bytes)) {
        this.pendingRx.push(bytes);
        this._scheduleDrainRx();
      }
    };

    ws.onerror = () => {
      // onclose fires right after onerror
    };

    ws.onclose = () => {
      if (this.ws !== ws) return;
      this.ws = null;
      if (!this.everOpened) {
        // Bridge endpoint not available (e.g. static server without /ws-net)
        this._setStatus("offline");
        this._setBridgeState(2);
        return;
      }
      this._setStatus("connecting");
      // Notify Wasm that all remote sockets dropped, then try reconnecting
      const resetMsg = new Uint8Array([0xff]);
      if (this.pendingRx.length > 0 || !this._pushRxFrame(resetMsg)) {
        this.pendingRx.push(resetMsg);
        this._scheduleDrainRx();
      }
      this._setBridgeState(0);
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = setTimeout(() => this._connect(), 1000);
    };
  }

  _ringRead(u8, base, cap, pos, dst) {
    const mask = cap - 1;
    const idx = pos & mask;
    const first = Math.min(dst.length, cap - idx);
    dst.set(u8.subarray(base + idx, base + idx + first), 0);
    if (first < dst.length) {
      dst.set(u8.subarray(base, base + (dst.length - first)), first);
    }
  }

  _ringWrite(u8, base, cap, pos, src) {
    const mask = cap - 1;
    const idx = pos & mask;
    const first = Math.min(src.length, cap - idx);
    u8.set(src.subarray(0, first), base + idx);
    if (first < src.length) {
      u8.set(src.subarray(first), base);
    }
  }

  flushTx() {
    const ws = this.ws;
    if (!ws || ws.readyState !== WebSocket.OPEN || !this.module) return;

    const { u8, i32 } = this._views();
    const cap = this.txCap;
    const base = this.txBufPtr;
    const lenBuf = new Uint8Array(4);
    const lenView = new DataView(lenBuf.buffer);

    while (true) {
      const head = Atomics.load(i32, this.shmIdx + 0) >>> 0;
      const tail = Atomics.load(i32, this.shmIdx + 1) >>> 0;
      const avail = (head - tail) >>> 0;
      if (avail < 4) break;

      this._ringRead(u8, base, cap, tail, lenBuf);
      const msgLen = lenView.getUint32(0, true);
      if (avail < 4 + msgLen) break;

      const frame = new Uint8Array(msgLen);
      if (msgLen > 0) {
        this._ringRead(u8, base, cap, (tail + 4) >>> 0, frame);
      }
      Atomics.store(i32, this.shmIdx + 1, ((tail + 4 + msgLen) >>> 0) | 0);
      // Wake any Wasm sender waiting for TX ring space
      Atomics.notify(i32, this.shmIdx + 1, 1);

      try {
        ws.send(frame);
      } catch {
        break;
      }
    }
  }

  _pushRxFrame(bytes) {
    const { u8, i32 } = this._views();
    const cap = this.rxCap;
    const base = this.rxBufPtr;
    const head = Atomics.load(i32, this.shmIdx + 2) >>> 0;
    const tail = Atomics.load(i32, this.shmIdx + 3) >>> 0;
    const used = (head - tail) >>> 0;
    const need = 4 + bytes.length;
    if (cap - used < need) return false;

    const lenBuf = new Uint8Array(4);
    new DataView(lenBuf.buffer).setUint32(0, bytes.length, true);
    this._ringWrite(u8, base, cap, head, lenBuf);
    this._ringWrite(u8, base, cap, (head + 4) >>> 0, bytes);
    Atomics.store(i32, this.shmIdx + 2, ((head + need) >>> 0) | 0);
    Atomics.add(i32, this.shmIdx + 4, 1);
    Atomics.notify(i32, this.shmIdx + 4, 1);
    return true;
  }

  _scheduleDrainRx() {
    if (this.drainTimer) return;
    this.drainTimer = setTimeout(() => {
      this.drainTimer = 0;
      while (this.pendingRx.length > 0) {
        if (!this._pushRxFrame(this.pendingRx[0])) {
          this._scheduleDrainRx();
          return;
        }
        this.pendingRx.shift();
      }
    }, 2);
  }
}
