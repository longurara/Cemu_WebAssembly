# Cemu Web Porting Estimate (WebAssembly + WebGPU)

Analysis based on commit `a2c58d6` (2026-12-03) of `cemu-project/Cemu`, cloned at `./Cemu`.

## 1. Current Codebase Size (C/C++, Line Count)

| Directory | Lines | Notes |
|---|---:|---|
| `src/Cafe` | ~211,500 | Emulator core: CPU, Latte GPU, Wii U OS HLE |
| `src/Common` | ~32,500 | Utilities, exception handler, precompiled headers |
| `src/gui` | ~32,100 | wxWidgets UI, **dropped entirely on web** |
| `src/util` | ~19,500 | Fibers, MemMapper, crypto, etc. |
| `src/Cemu` | ~16,800 | Core emulator services |
| `src/input` | ~10,300 | SDL, XInput, DirectInput, Wiimote, DSU, etc. |
| Remaining | ~13,000 | Audio, config, ImGui, resources |

**Good news:** Roughly 80% of the codebase (HLE `coreinit`/`gx2`/`snd_core`/etc., filesystem, RPL loader, Latte core, interpreter) is pure C++ and compiles with Emscripten with minimal modifications.
**Bad news:** The remaining 20% determines whether games are actually playable.

## 2. Components Requiring New Implementations or Rewrites

### A. CPU: PowerPC → WebAssembly JIT Backend ⭐ (Hardest)
- Existing components: `Recompiler/IML` (~6,500 lines, shared intermediate language with register allocator), `BackendX64` (~10,000 lines), `BackendAArch64` (~1,800 lines).
- Thanks to IML, we can **implement a third backend** (`BackendWasm`), selected via `#if` guards in `PPCRecompiler.cpp` (lines 238, 296, 618, 689) just like AArch64.
- Specific requirements:
  - Lower IML to WebAssembly bytecode (each PPC function becomes a Wasm function with registers as locals), then compile/instantiate synchronously via `WebAssembly.Module` + `WebAssembly.Instance` inside Workers.
  - `ppcRecompilerDirectJumpTable` stores `void*`. On Wasm this maps naturally to **indices in a function table**, matching `call_indirect` / `return_call_indirect` (tail calls).
  - **Major hurdle:** `WebAssembly.Table` cannot be shared directly across Workers. Each CPU thread (3 cores) must instantiate the same shared module and keep table indices synchronized.
  - Espresso FPU and paired-single instructions must preserve accurate semantics (rounding, NaN), leveraging Wasm SIMD128.
  - Browser per-module compilation overhead is higher than native JIT emission, so multiple functions should be batched into each module.
- For an initial PoC, the **interpreter** (`Espresso/Interpreter`, ~6,600 lines) compiles directly with no changes, though performance is very slow.
- **Estimate: 4–8 person-months.**

### B. 4 GB Guest Address Space
- `MMU.cpp:133` reserves **4 GB of contiguous virtual memory** (`memory_base + guest_addr`). Active regions (MEM2 1 GB, TEXT 192 MB, OVERLAY 448 MB, MEM1, etc.) are spread across the 32-bit address space.
- Wasm32 is capped at 4 GB total, which must also hold Emscripten's own heap, so a direct 1:1 4 GB reservation **does not fit** without address remapping or Memory64.
- Viable approach: build with **Memory64** (`-sMEMORY64`) to keep the flat `memory_base` model (at the cost of explicit bounds checks, ~10–20% slower, requiring Memory64 browser support), or remap guest regions into a compact Wasm32 layout.
- `util/MemMapper` (`mmap`/`mprotect`, `VirtualAlloc`) needs an Emscripten implementation: allocation only, without page protection. RWX memory for JIT code is no longer needed.
- **Estimate: 2–4 weeks.**

### C. Fibers (Guest Threads) ⭐ (High Risk)
- `util/Fiber` relies on `ucontext` or Win32 Fibers. `coreinit_Thread.cpp` runs every guest thread on its own fiber and can context-switch **in the middle** of an HLE call while JIT frames are live on the stack.
- Emscripten's built-in fibers (`emscripten_fiber_*`) depend on **Asyncify**, which cannot instrument dynamically generated Wasm JIT modules and therefore **cannot be combined with a JIT**.
- Viable approaches:
  1. Back each guest thread with a real pthread/Worker and hand off execution via `Atomics.wait`/`Atomics.notify`. Works immediately, with tens of microseconds per switch.
  2. Wait for **Wasm Stack Switching** (JSPI / stack-switching proposal) to stabilize.
- **Estimate: 1–2 months** (Approach 1), plus optimization time.

### D. GPU: WebGPU Renderer + WGSL Shader Translation ⭐ (Largest Scope)
- Existing backends: Vulkan (~14,300 lines), OpenGL (~5,800 lines), Metal (~7,300 lines renderer + ~5,400 lines MSL emitter). The `Renderer.h` interface has ~60 virtual methods.
- **Best reference model is Metal** (WebGPU closely mirrors Metal): write `Renderer/WebGPU` (~8–10k lines) and either a WGSL emitter (`LatteDecompilerEmitWGSL`, ~5k lines) or runtime GLSL → WGSL translation.
- Features **missing** in WebGPU compared to Latte/Metal:
  - **Geometry shaders:** Metal emulates these with mesh/object shaders, which WebGPU lacks. Must be emulated via fused vertex shaders or a **compute pre-pass** generating vertex buffers.
  - **Streamout / transform feedback:** Must be emulated via storage buffers.
  - **Synchronous texture/buffer readback** (`LatteTextureReadback`): WebGPU only exposes `mapAsync`, requiring async readback handling or JSPI suspension on the GPU thread.
  - Logic ops, polygon modes, certain texture formats, dual-source blending, and depth clamping are optional features or unavailable.
  - Asynchronous pipeline creation: shader compilation stutter is heavier than native, making persistent shader caching in OPFS essential.
- Runs on a dedicated Worker via `OffscreenCanvas` using Emscripten's Dawn (`emdawnwebgpu`) port.
- **Estimate: 6–12 person-months.**

### E. Build System & Platform Layer
- **316 platform `#if` branches across 110 files** need `__EMSCRIPTEN__` handling.
- 12 files use x86 intrinsics (`_mm_*`, `__rdtsc`, spinlocks): most map through Emscripten's SSE → SIMD128 layer, while `__rdtsc` can be replaced with `performance.now()`.
- `Common/ExceptionHandler` (POSIX signals, Windows VEH): disabled on web.
- Dependencies: `boost`, `fmt`, `zlib`, `zstd`, `pugixml`, `rapidjson`, `libpng`, and `glm` all build cleanly. Drop `wxWidgets`, `libusb`, `dbus`, and `glslang` (when using WGSL); replace `curl`/`OpenSSL` with `fetch`/WebCrypto, a WebSocket bridge, or stubs.
- Require `COOP`/`COEP` HTTP headers for `SharedArrayBuffer`.
- **Estimate: 1–2 months.**

### F. Audio, Input, Storage & Networking
- **Audio:** Neither `cubeb` nor `XAudio2` has a web backend, so implement `IAudioAPI` over **AudioWorklet** (or SDL3 audio). ~2 weeks.
- **Input:** SDL3 on Emscripten or direct HTML5 Gamepad API + keyboard; GamePad touchscreen via mouse/touch events. ~2–3 weeks.
- **10–30 GB game files:** Store in **OPFS** with `FileSystemSyncAccessHandle` (synchronous Worker reads via WasmFS OPFS backend) or stream directly from user-selected files. Users import their own dumps (WUA/WUD/unpacked folders) and `keys.txt`. ~1 month.
- **Networking (`nsysnet`, online, Pretendo):** Browsers have no raw TCP/UDP sockets, so disable by default or bridge through a WebSocket proxy.

### G. Web UI
- Replace ~32k lines of wxWidgets with a lightweight HTML/JS shell: game library, importer, settings, controller mapping, and graphic packs. ImGui overlays remain optional.
- **Estimate: 1–2 months.**

## 3. Summary

| Component | Effort (person-months) | Risk |
|---|---:|---|
| E. Build & platform layer | 1–2 | Low |
| B. Memory64 / memory model | 0.5–1 | Medium (Safari, performance) |
| C. Fibers | 1–2 | **High** |
| A. PPC → Wasm JIT | 4–8 | **High** |
| D. WebGPU + WGSL | 6–12 | **High** |
| F. Audio, input, storage | 1.5–2 | Low |
| G. Web UI | 1–2 | Low |
| Optimization & compatibility testing | 3–6 | Medium |
| **Total** | **~18–35 person-months** | |

This corresponds to roughly **1.5–3 years for one experienced C++/graphics/JIT engineer**, or ~1 year for a 3-person team. Realistic initial target: a subset of titles playable on fast desktop hardware rather than universal full-library compatibility.

## 4. Suggested Roadmap (with Verification Milestones)

1. **M1 — Headless Boot (1–2 months):** Emscripten + memory model, interpreter, pthread-backed fibers, null renderer. Goal: boot a homebrew `.rpx` and observe Wii U OS logs in the browser console.
2. **M2 — First Graphics (3–6 months):** Minimal WebGPU backend (without GS/streamout) and WGSL translation. Goal: render 2D homebrew or simple game menus, even at low framerate.
3. **M3 — Playable Speed (4–8 months):** Wasm JIT backend. Goal: reach ~30 FPS in 2D or lightweight 3D games.
4. **M4 — Compatibility & Polish:** GS/streamout emulation, audio, input, full web UI, and persistent shader/pipeline caching.

## 5. Blocking Risks (Prototype Early)

1. Multi-worker JIT without shared `WebAssembly.Table`: validate at M1.
2. Mid-HLE fiber context switches with live JIT stack frames: benchmark pthread + `Atomics` handoff overhead.
3. Synchronous GPU readbacks on WebGPU.
4. Overall performance: Wasm overhead is roughly 1.5–3× slower than native, and native Cemu already demands strong CPU performance.

## 6. Legal & Licensing

Cemu is licensed under the **MPL-2.0**, permitting ports provided modified MPL-covered files remain publicly available. Never host or distribute commercial games, system firmware, or keys; users must dump their own files from hardware they own.
