// Share compiled Wasm JIT WebAssembly.Module objects across all Emscripten pthread workers
// via the Main Thread broker so V8 shares a single NativeModule + TurboFan x86-64 code space
// across all guest CPU threads instead of compiling ~200 MB separately per worker (~2.7 GB total).
if (!ENVIRONMENT_IS_PTHREAD && typeof PThread !== "undefined") {
  var __wjMods = Object.create(null);
  var __wjWaiters = Object.create(null);
  var __wjEpoch = -1;
  var __wjHooked = new WeakSet();
  var __h264Workers = Object.create(null);
  var __wjAttach = function(w) {
    if (!w || __wjHooked.has(w)) return;
    __wjHooked.add(w);
    // Attach direct LocalFS SharedArrayBuffer + dedicated MessagePort + preloaded .wua File handles
    // so pthreads can read /local/ via FileReaderSync / LocalFsWorker without XHR or Service Worker IPC.
    var lfs = globalThis.__cemuLocalFsInit;
    if (lfs && lfs.sab && lfs.worker) {
      try {
        var ch = new MessageChannel();
        lfs.worker.postMessage({ type: "attach", port: ch.port1 }, [ch.port1]);
        w.postMessage({ _lfs: "init", sab: lfs.sab, port: ch.port2, files: lfs.preloadedFiles || null }, [ch.port2]);
      } catch (err) {}
    }
    w.addEventListener("message", function(e) {
      var d = e.data;
      if (!d) return;
      // Spawn WebCodecs H.264 decoder workers on the Main Thread so blocking Atomics.wait in
      // H264AVCDecoder::DecoderThread never deadlocks nested-worker script loading in Chromium.
      if (d._h264 === "create") {
        var failH264 = function() {
          try {
            if (d.sab) {
              var c = new Int32Array(d.sab, 0, 32);
              Atomics.store(c, 17, 1);
              Atomics.compareExchange(c, 0, 1, 3);
              Atomics.notify(c, 0);
            }
          } catch (_) {}
        };
        if (typeof Worker !== "function" || typeof VideoDecoder !== "function" || !d.sab || !d.port) {
          failH264();
          return;
        }
        try {
          var base = (typeof globalThis.__cemuBaseUrl === "string" && globalThis.__cemuBaseUrl) ? globalThis.__cemuBaseUrl : "";
          while (base.length > 0 && base.charAt(base.length - 1) === "/") base = base.slice(0, -1);
          var workerUrl = base
            ? (base + "/h264_webcodecs_worker.js")
            : new URL("h264_webcodecs_worker.js", globalThis.location ? globalThis.location.href : "/").href;
          var hw = new Worker(workerUrl);
          hw.onerror = function() { failH264(); };
          __h264Workers[d.key] = hw;
          hw.postMessage({ type: "init", sab: d.sab, port: d.port }, [d.port]);
        } catch (_) {
          failH264();
        }
        return;
      }
      if (d._h264 === "destroy") {
        var dh = __h264Workers[d.key];
        if (dh) {
          delete __h264Workers[d.key];
          try { dh.terminate(); } catch (_) {}
        }
        return;
      }
      if (!d._wj) return;
      if (d._wj === "put") {
        if (d.epoch !== __wjEpoch) {
          for (var k in __wjWaiters) {
            var wl = __wjWaiters[k];
            for (var i = 0; i < wl.length; i++)
              wl[i].w.postMessage({ _wj: "res", reqId: wl[i].reqId, mod: null });
          }
          __wjMods = Object.create(null);
          __wjWaiters = Object.create(null);
          __wjEpoch = d.epoch;
        }
        if (d.mod) {
          __wjMods[d.id] = d.mod;
          var list = __wjWaiters[d.id];
          if (list) {
            delete __wjWaiters[d.id];
            for (var j = 0; j < list.length; j++)
              list[j].w.postMessage({ _wj: "res", reqId: list[j].reqId, mod: d.mod });
          }
        }
      } else if (d._wj === "get") {
        if (d.epoch === __wjEpoch && __wjMods[d.id]) {
          w.postMessage({ _wj: "res", reqId: d.reqId, mod: __wjMods[d.id] });
        } else if (d.epoch >= __wjEpoch) {
          var q = __wjWaiters[d.id] || (__wjWaiters[d.id] = []);
          q.push({ w: w, reqId: d.reqId });
        } else {
          w.postMessage({ _wj: "res", reqId: d.reqId, mod: null });
        }
      } else if (d._wj === "clear") {
        if (d.epoch > __wjEpoch) {
          for (var ck in __wjWaiters) {
            var cwl = __wjWaiters[ck];
            for (var ci = 0; ci < cwl.length; ci++)
              cwl[ci].w.postMessage({ _wj: "res", reqId: cwl[ci].reqId, mod: null });
          }
          __wjMods = Object.create(null);
          __wjWaiters = Object.create(null);
          __wjEpoch = d.epoch;
        }
      }
    });
  };
  globalThis.__wasmJitClearMods = function(epoch) {
    if (epoch > __wjEpoch) {
      for (var ck in __wjWaiters) {
        var cwl = __wjWaiters[ck];
        for (var ci = 0; ci < cwl.length; ci++)
          cwl[ci].w.postMessage({ _wj: "res", reqId: cwl[ci].reqId, mod: null });
      }
      __wjMods = Object.create(null);
      __wjWaiters = Object.create(null);
      __wjEpoch = epoch;
    }
  };
  if (PThread.unusedWorkers) PThread.unusedWorkers.forEach(__wjAttach);
  if (PThread.runningWorkers) PThread.runningWorkers.forEach(__wjAttach);
  var __origLoadWasm = PThread.loadWasmModuleToWorker;
  if (__origLoadWasm) {
    PThread.loadWasmModuleToWorker = function(worker) {
      __wjAttach(worker);
      return __origLoadWasm.call(PThread, worker);
    };
  }
} else if (ENVIRONMENT_IS_PTHREAD) {
  // Workers instantiate each shared WebAssembly.Module at most once (guarded by WasmJit_IsLoaded),
  // so do not retain duplicate per-worker module references in JS after publish/fetch.
  var __wjPending = Object.create(null);
  var __wjNextReq = 1;
  self.addEventListener("message", function(e) {
    var d = e.data;
    if (!d) return;
    if (d._lfs === "init") {
      globalThis.__cemuLfs = {
        sab: d.sab,
        ctrl: new Int32Array(d.sab, 0, 64),
        u8: new Uint8Array(d.sab),
        port: d.port,
        files: d.files || Object.create(null),
      };
      return;
    }
    if (d._wj !== "res") return;
    var cb = __wjPending[d.reqId];
    if (cb) {
      delete __wjPending[d.reqId];
      cb(d.mod);
    }
  });
  globalThis.__wasmJitPublishMod = function(id, epoch, mod) {
    self.postMessage({ _wj: "put", id: id, epoch: epoch, mod: mod });
  };
  globalThis.__wasmJitClearMods = function(epoch) {
    self.postMessage({ _wj: "clear", epoch: epoch });
  };
  globalThis.__wasmJitGetMod = function(id, epoch) {
    return new Promise(function(resolve) {
      var reqId = __wjNextReq++;
      __wjPending[reqId] = function(mod) {
        resolve(mod);
      };
      self.postMessage({ _wj: "get", id: id, epoch: epoch, reqId: reqId });
    });
  };
}
