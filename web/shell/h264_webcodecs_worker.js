// Dedicated WebCodecs H.264 hardware decoder worker for Cemu Web.
// Spawned lazily by H264AVCDecoder::DecoderThread() only when a game plays H.264 video
// in buffered mode. Uses SharedArrayBuffer + Atomics.notify to return NV12 frames cleanly
// to the calling pthread, with immediate fallback signaling if WebCodecs is unsupported.

const DATA_OFF = 4096;
const DATA_CAP = 8 * 1024 * 1024 - DATA_OFF;

let sab = null;
let ctrl = null;
let sabU8 = null;
let decoder = null;
let hadError = false;
let copyChain = Promise.resolve();
let outputFrames = []; // { sliceIdx, width, height, nv12: Uint8Array }
let scratchBuf = null;
let frameWaiter = null;

function notifyFrameWaiter() {
  if (frameWaiter) {
    const fn = frameWaiter;
    frameWaiter = null;
    fn();
  }
}

function finish(state, queueLen = outputFrames.length) {
  Atomics.store(ctrl, 5, queueLen);
  Atomics.store(ctrl, 0, state);
  Atomics.notify(ctrl, 0);
}

function packFrameToNV12(frame, raw, layout) {
  const rect = frame.visibleRect || { x: 0, y: 0, width: frame.codedWidth, height: frame.codedHeight };
  const x0 = rect.x & ~1;
  const y0 = rect.y & ~1;
  const w = rect.width & ~1;
  const h = rect.height & ~1;
  if (w <= 0 || h <= 0) return null;

  const ySize = w * h;
  const uvH = h >> 1;
  const out = new Uint8Array(ySize + w * uvH);
  const fmt = frame.format;

  if (fmt === "NV12" || fmt === "NV21") {
    const yOff = layout[0].offset;
    const yStride = layout[0].stride;
    const uvOff = layout[1].offset;
    const uvStride = layout[1].stride;
    for (let row = 0; row < h; row++) {
      const src = yOff + (y0 + row) * yStride + x0;
      out.set(raw.subarray(src, src + w), row * w);
    }
    if (fmt === "NV12") {
      for (let row = 0; row < uvH; row++) {
        const src = uvOff + ((y0 >> 1) + row) * uvStride + x0;
        out.set(raw.subarray(src, src + w), ySize + row * w);
      }
    } else {
      for (let row = 0; row < uvH; row++) {
        const src = uvOff + ((y0 >> 1) + row) * uvStride + x0;
        const dst = ySize + row * w;
        for (let col = 0; col < w; col += 2) {
          out[dst + col] = raw[src + col + 1];
          out[dst + col + 1] = raw[src + col];
        }
      }
    }
    return { width: w, height: h, nv12: out };
  }

  if (fmt === "I420" || fmt === "I420A") {
    const yOff = layout[0].offset;
    const yStride = layout[0].stride;
    const uOff = layout[1].offset;
    const uStride = layout[1].stride;
    const vOff = layout[2].offset;
    const vStride = layout[2].stride;
    const halfW = w >> 1;
    const halfX0 = x0 >> 1;
    const halfY0 = y0 >> 1;
    for (let row = 0; row < h; row++) {
      const src = yOff + (y0 + row) * yStride + x0;
      out.set(raw.subarray(src, src + w), row * w);
    }
    for (let row = 0; row < uvH; row++) {
      const uSrc = uOff + (halfY0 + row) * uStride + halfX0;
      const vSrc = vOff + (halfY0 + row) * vStride + halfX0;
      const dst = ySize + row * w;
      for (let col = 0; col < halfW; col++) {
        out[dst + col * 2] = raw[uSrc + col];
        out[dst + col * 2 + 1] = raw[vSrc + col];
      }
    }
    return { width: w, height: h, nv12: out };
  }

  if (fmt === "RGBA" || fmt === "RGBX" || fmt === "BGRA" || fmt === "BGRX") {
    const isBgr = fmt === "BGRA" || fmt === "BGRX";
    const baseOff = layout[0].offset;
    const stride = layout[0].stride;
    for (let row = 0; row < h; row++) {
      const srcRow = baseOff + (y0 + row) * stride + x0 * 4;
      const dstY = row * w;
      for (let col = 0; col < w; col++) {
        const p = srcRow + col * 4;
        const r = raw[p + (isBgr ? 2 : 0)];
        const g = raw[p + 1];
        const b = raw[p + (isBgr ? 0 : 2)];
        out[dstY + col] = Math.max(0, Math.min(255, ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16));
      }
    }
    for (let row = 0; row < uvH; row++) {
      const srcRow = baseOff + (y0 + row * 2) * stride + x0 * 4;
      const dstUV = ySize + row * w;
      for (let col = 0; col < w; col += 2) {
        const p = srcRow + col * 4;
        const r = raw[p + (isBgr ? 2 : 0)];
        const g = raw[p + 1];
        const b = raw[p + (isBgr ? 0 : 2)];
        out[dstUV + col] = Math.max(0, Math.min(255, ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128));
        out[dstUV + col + 1] = Math.max(0, Math.min(255, ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128));
      }
    }
    return { width: w, height: h, nv12: out };
  }

  return null;
}

function enqueueFrameCopy(frame) {
  const sliceIdx = frame.timestamp | 0;
  copyChain = copyChain.then(async () => {
    try {
      const fmt = frame.format;
      if (
        fmt !== "NV12" && fmt !== "NV21" && fmt !== "I420" && fmt !== "I420A" &&
        fmt !== "RGBA" && fmt !== "RGBX" && fmt !== "BGRA" && fmt !== "BGRX"
      ) {
        hadError = true;
        return;
      }
      const need = frame.allocationSize();
      if (!scratchBuf || scratchBuf.byteLength < need) {
        scratchBuf = new Uint8Array(need);
      }
      const view = scratchBuf.subarray(0, need);
      const layout = await frame.copyTo(view);
      const packed = packFrameToNV12(frame, view, layout);
      if (!packed || packed.nv12.byteLength > DATA_CAP) {
        hadError = true;
        return;
      }
      outputFrames.push({
        sliceIdx,
        width: packed.width,
        height: packed.height,
        nv12: packed.nv12,
      });
      notifyFrameWaiter();
    } catch {
      hadError = true;
      notifyFrameWaiter();
    } finally {
      try { frame.close(); } catch {}
    }
  });
}

async function handleConfigure(codecStr, codedWidth, codedHeight) {
  if (typeof VideoDecoder !== "function" || typeof EncodedVideoChunk !== "function") {
    finish(3, 0);
    return;
  }
  try {
    if (decoder) {
      try { decoder.close(); } catch {}
      decoder = null;
    }
    hadError = false;
    outputFrames.length = 0;
    copyChain = Promise.resolve();

    const cfg = {
      codec: codecStr,
      optimizeForLatency: true,
      hardwareAcceleration: "prefer-hardware",
    };
    if (codedWidth > 0 && codedHeight > 0) {
      cfg.codedWidth = codedWidth;
      cfg.codedHeight = codedHeight;
    }
    // Annex-B format (omitting description is standard Annex-B in WebCodecs AVC;
    // also pass avc:{format:'annexb'} where supported by Chromium).
    const cfgAnnex = { ...cfg, avc: { format: "annexb" } };
    let chosen = cfgAnnex;
    let sup = null;
    try {
      sup = await VideoDecoder.isConfigSupported(cfgAnnex);
    } catch {
      sup = null;
    }
    if (!sup || !sup.supported) {
      chosen = cfg;
      try {
        sup = await VideoDecoder.isConfigSupported(cfg);
      } catch {
        sup = null;
      }
    }
    if (!sup || !sup.supported) {
      finish(3, 0);
      return;
    }

    decoder = new VideoDecoder({
      output: (frame) => enqueueFrameCopy(frame),
      error: () => { hadError = true; notifyFrameWaiter(); },
    });
    decoder.configure(chosen);
    finish(2, 0);
  } catch {
    hadError = true;
    finish(3, 0);
  }
}

async function handleDecode(inLen, sliceIdx, isKey, waitForFrame) {
  if (!decoder || hadError || decoder.state === "closed" || inLen <= 0 || inLen > DATA_CAP) {
    finish(3, 0);
    return;
  }
  try {
    // Copy bitstream out of SharedArrayBuffer (EncodedVideoChunk rejects shared views)
    const bytes = new Uint8Array(inLen);
    bytes.set(sabU8.subarray(DATA_OFF, DATA_OFF + inLen));
    decoder.decode(new EncodedVideoChunk({
      type: isKey ? "key" : "delta",
      timestamp: sliceIdx,
      data: bytes,
    }));
    // Wait for any already-emitted frames to finish copyTo
    await Promise.resolve();
    await copyChain;
    if (waitForFrame && outputFrames.length === 0 && !hadError && decoder.state === "configured") {
      await new Promise((resolve) => {
        if (outputFrames.length > 0 || hadError) return resolve();
        const timer = setTimeout(() => {
          frameWaiter = null;
          resolve();
        }, 250);
        frameWaiter = () => {
          clearTimeout(timer);
          resolve();
        };
      });
      await copyChain;
    }
    if (hadError || decoder.state === "closed") {
      finish(3, 0);
      return;
    }
    if (waitForFrame && outputFrames.length === 0) {
      // Decoder held more frames than Cemu's 5-frame buffer allows; trigger ih264d fallback if early
      finish(3, 0);
      return;
    }
    finish(2, outputFrames.length);
  } catch {
    hadError = true;
    finish(3, 0);
  }
}

async function handleFlush() {
  if (!decoder || hadError || decoder.state === "closed") {
    finish(3, outputFrames.length);
    return;
  }
  try {
    await decoder.flush();
    await copyChain;
    finish(hadError ? 3 : 2, outputFrames.length);
  } catch {
    hadError = true;
    finish(3, outputFrames.length);
  }
}

function handlePopFrame() {
  if (!outputFrames.length) {
    Atomics.store(ctrl, 14, 0);
    finish(2, 0);
    return;
  }
  const f = outputFrames.shift();
  const len = f.nv12.byteLength;
  if (len > DATA_CAP) {
    finish(3, outputFrames.length);
    return;
  }
  sabU8.set(f.nv12, DATA_OFF);
  Atomics.store(ctrl, 6, f.sliceIdx | 0);
  Atomics.store(ctrl, 7, f.width | 0);
  Atomics.store(ctrl, 8, f.height | 0);
  Atomics.store(ctrl, 9, 0); // cropEnable (already cropped via visibleRect)
  Atomics.store(ctrl, 10, 0);
  Atomics.store(ctrl, 11, 0);
  Atomics.store(ctrl, 12, 0);
  Atomics.store(ctrl, 13, 0);
  Atomics.store(ctrl, 14, len | 0);
  finish(2, outputFrames.length);
}

let cmdPort = null;

async function handleCommand() {
  if (!ctrl) return;
  const cmd = Atomics.load(ctrl, 1);
  if (cmd === 1) {
    const codecLen = Math.min(64, Atomics.load(ctrl, 2));
    const cBytes = new Uint8Array(codecLen);
    cBytes.set(sabU8.subarray(DATA_OFF, DATA_OFF + codecLen));
    const codecStr = new TextDecoder().decode(cBytes);
    const codedW = Atomics.load(ctrl, 15);
    const codedH = Atomics.load(ctrl, 16);
    await handleConfigure(codecStr, codedW, codedH);
  } else if (cmd === 2) {
    const inLen = Atomics.load(ctrl, 2);
    const sliceIdx = Atomics.load(ctrl, 3);
    const isKey = Atomics.load(ctrl, 4) !== 0;
    const waitForFrame = Atomics.load(ctrl, 15) !== 0;
    await handleDecode(inLen, sliceIdx, isKey, waitForFrame);
  } else if (cmd === 3) {
    await handleFlush();
  } else if (cmd === 4) {
    handlePopFrame();
  } else if (cmd === 5) {
    try { if (decoder) decoder.close(); } catch {}
    decoder = null;
    outputFrames.length = 0;
    scratchBuf = null;
    finish(2, 0);
  }
}

self.addEventListener("message", async (e) => {
  const msg = e.data;
  if (msg && typeof msg === "object" && msg.type === "init") {
    sab = msg.sab;
    ctrl = new Int32Array(sab, 0, 32);
    sabU8 = new Uint8Array(sab);
    if (msg.port) {
      cmdPort = msg.port;
      cmdPort.onmessage = () => { void handleCommand(); };
      cmdPort.start();
    }
    return;
  }
  await handleCommand();
});
