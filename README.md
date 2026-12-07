# Cemu Web (Cemu_WebAssembly)

An experimental browser port of [Cemu](https://github.com/cemu-project/Cemu) (Wii U emulator) built with **WebAssembly** (Emscripten, pthreads, JSPI, WasmFS) and **WebGPU**.

> **Disclaimer:** This repository does not include or distribute any games, ROMs, system titles, Amiibo dumps, or Wii U keys. Dump your own games and system files (`mlc01` / `cafeLibs`) from a Wii U console you own.

---

## Features

- **PowerPC → WebAssembly JIT Recompiler:** Dynamic Espresso PPC recompiler emitting shared `WebAssembly.Module` batches with block chaining (`BackendWasm.cpp`, `web/src/wasmjit_share.js`), alongside an interpreter fallback (`?nojit`).
- **Custom WebGPU Renderer (`web/src/renderer/WebGPURenderer.cpp`):**
  - Runtime Latte GLSL → WGSL translation via [`naga`](https://github.com/gfx-rs/wgpu) compiled to Wasm (`web/naga-shim`), backed by a **persistent OPFS WGSL shader cache** (`/opfs/cemu/shaderCache/webgpu/<titleId>.wgslcache`) with CRC32 verification and an asynchronous background writer thread.
  - Real **WebGPU occlusion queries** (`WGPUQueryType_Occlusion` batch pool with async readback), GPU texture readbacks, live `LatteBufferCache` streamout (XFB) spans for skinned UBOs & VBs, point-to-quad fused VS+GS shaders, render-target feedback reuse, snorm render targets, and bit-exact integer/array/3D render-target bakes (BotW BC1/BC3/BC5 terrain compression, Wii U Mii Faceline/Mask compression, Xenoblade Chronicles X character skinning).
  - **Smooth Frame Pacing:** Exact 60.00 Hz pacing on web, Worker `OffscreenCanvas` `requestAnimationFrame` VSync with a deadband VBlank-margin PLL (locks cleanly to 59.94/60/119.88/120/180/240 Hz displays without beat-frequency judder), and a 2-frame GPU in-flight cap (`wgpuQueueOnSubmittedWorkDone`).
  - Persistent WebGPU worker across Wii U title switches (e.g. launching titles and system applets from Wii U Menu).
- **Zero-Copy Direct Read & Game Formats:**
  - Supports unpacked RPX/meta folders and compressed **`.wua` (ZArchive)** files (`web/shell/wua.js`, `web/src/zstd_web.c`) directly in the browser.
  - **Direct Read (`/local/` Service Worker + File System Access API):** Mount multi-gigabyte folders or `.wua` files instantaneously without copying into OPFS, or import into browser OPFS storage when preferred (`web/shell/localfs.js`, `web/shell/sw.js`).
  - Auto-detects dumped `mlc01/sys` + `cafeLibs`, stores saves in OPFS (`/opfs/cemu`), and supports switching between Wii U Menu and titles.
- **Native Cemu UI Parity & Web Conveniences:**
  - General / Graphics / Audio / Overlay / Account / Debug settings tabs, Game Profiles, Graphic Packs manager (`web/shell/gfxpacks.js`), Title Manager, Save & Account OPFS tools, NFC/Amiibo menu, Memory Searcher (`web/shell/dialogs.js`), and browser compatibility check banner (`WebGPU` / `SharedArrayBuffer` / `JSPI`).
  - **Pause / Resume Emulation** (`Alt+P`, File menu, statusbar button) synchronizing VSync, guest threads, and WebAudio without deadlock.
  - **1-Click Full Backup & Restore (`.zip`):** Export/import all settings, game profiles, `account.dat`, and optionally all OPFS save data (`web/shell/opfs_tools.js`).
  - Display & controller modes including **TV**, **GamePad Only**, **Separate GamePad View**, **On-Screen Virtual GamePad** (`web/shell/vpad.js`, multi-touch Pointer Events with configurable opacity), and **Wii U Pro / Classic / Wiimote** profiles.
- **Dual Audio Output & Real Microphone Input:**
  - Separate lock-free SharedArrayBuffer AudioWorklet streams for **TV** and **GamePad Speaker** audio (`web/src/platform/WebAudio.cpp`, `web/shell/audio.js`).
  - Real **Microphone capture (`getUserMedia` → 32 kHz mono resampler)** feeding Wii U `mic.rpl` alongside keyboard `Blow Mic` override.
- **Networking (Node.js WebSocket Bridge + OpenSSL HTTPS):**
  - Zero-dependency Node.js server (`web/serve.mjs`) exposes a multiplexed WebSocket ↔ TCP/UDP/DNS bridge at `/ws-net`.
  - Lock-free SharedArrayBuffer ring-buffer transport (`web/shell/net.js`) connected to a full POSIX socket + DNS layer (`web/src/platform/WebNet.cpp`) and `libcurl` built with OpenSSL 3 (`http`, `https`, `nsysnet`, `nlibcurl`).

---

## Project Structure

- `web/` — Web-specific entry point, platform layer, renderer, shell UI, deployment tools, and dev servers:
  - `web/src/main_web.cpp` — Emulator entry, WasmFS/OPFS setup, MLC/title discovery, pause/vsync/input/log hooks.
  - `web/src/renderer/WebGPURenderer.cpp` — WebGPU graphics backend, OPFS WGSL shader cache, occlusion queries, and frame pacer.
  - `web/src/platform/` — Web platform layer (`HttpFS.cpp`, `WebNet.cpp`, `WebAudio.cpp`, `FiberWeb.cpp`, `MemMapperWeb.cpp`, `WindowSystemWeb.cpp`, etc.).
  - `web/naga-shim/` — Rust `naga` GLSL-to-WGSL translator compiled to `wasm32-unknown-unknown`.
  - `web/shell/` — Browser UI (`index.html`, `app.js`, `library.js`, `localfs.js`, `sw.js`, `dialogs.js`, `gfxpacks.js`, `opfs_tools.js`, `wua.js`, `input.js`, `vpad.js`, `audio.js`, `net.js`, `i18n.js`).
  - `web/tools/` — Setup and static-deployment scripts (`setup_cemu.sh`, `build_netlify.mjs`, `publish_wasm_release.mjs`).
  - `web/serve.mjs` — Zero-dependency Node.js dev server with COOP/COEP headers, HTTP `Range`, `/rom/?list`, and `/ws-net` TCP/UDP/DNS bridge.
  - `web/serve.py` — Legacy Python dev server (offline-only, no WebSocket bridge).
- `patches/cemu-web.patch` — Patches applied on top of upstream Cemu (commit `a2c58d6`).
- `wrangler.jsonc` / `netlify.toml` — Static deployment configuration for Cloudflare Workers Static Assets and Netlify (with required `COOP`/`COEP` headers).
- `PORTING_ESTIMATE.md` — Initial porting notes and scope estimate.

---

## Requirements

- **Browser:** Chromium-based browser (Chrome / Edge) with **WebGPU**, **WebAssembly JSPI**, and **SharedArrayBuffer** enabled.
- **Runtime server:** Node.js 18+ (recommended, supports `/ws-net` networking) or Python 3 (static/offline serving only).
- **Build toolchain:**
  - [Emscripten SDK (`emsdk`)](https://emscripten.org/) placed at `./emsdk`
  - Rust toolchain with the `wasm32-unknown-unknown` target
  - CMake & Ninja
  - Emscripten-built dependencies in `./deps` (`fmt`, `glm`, `pugixml`, `rapidjson`, `zstd`, `openssl`, `curl`)

---

## Building

```bash
# 1. Clone upstream Cemu and apply web patches
web/tools/setup_cemu.sh

# 2. Activate Emscripten environment
source web/env.sh

# 3. Configure and build the WebAssembly emulator
emcmake cmake -S web -B build-web -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build-web cemu_web

# 4. Build the naga GLSL -> WGSL shader translator
(cd web/naga-shim && cargo build --release --target wasm32-unknown-unknown)
cp web/naga-shim/target/wasm32-unknown-unknown/release/naga_shim.wasm build-web/
```

---

## Running

Start the Node.js server (no `npm install` required):

```bash
node web/serve.mjs --port 8080 --rom-dir /path/to/your/wiiu-dumps
```

Open `http://localhost:8080/` in your browser. You can also load local folders or `.wua` files directly from the browser UI using **File → Load** without `--rom-dir`.

### Server Options (`web/serve.mjs`)

| Flag | Default | Description |
| --- | --- | --- |
| `--port <N>` | `8080` | HTTP / WebSocket listening port (also reads `PORT` env var) |
| `--host <addr>` | `127.0.0.1` | Bind address (use `0.0.0.0` for LAN access) |
| `--rom-dir <path>` | *(none)* | Expose a local dump folder read-only at `/rom/` |
| `--net-log` | off | Log DNS, TCP, and UDP bridge activity in the terminal |
| `--no-net` | off | Disable the `/ws-net` network bridge (offline mode) |

> A Python fallback (`python web/serve.py --port 8080 --rom-dir <path>`) is also available for static/offline testing.

### Deploying to Cloudflare Workers / Netlify

This repository includes `wrangler.jsonc` (Cloudflare Workers Static Assets), `netlify.toml` (Netlify), and `web/tools/build_netlify.mjs`:

1. Both platforms run `node web/tools/build_netlify.mjs`, which copies `web/shell/` into `dist/`, writes the required `COOP`/`COEP` headers (`dist/_headers`), and downloads the 4 prebuilt runtime binaries (`cemu_web.js`, `cemu_web.wasm`, `naga_shim.wasm`, `zstd_web.wasm`) from the `wasm-latest` GitHub Release into `dist/build/`.
2. Whenever you rebuild the Wasm binaries locally, refresh the release assets **before** pushing to `main`:
   ```bash
   node web/tools/publish_wasm_release.mjs
   ```
3. On static hosting (without `serve.mjs`), users load their own unpacked dumps or `.wua` files via **File → Load** (Direct Read or OPFS import); networking (`/ws-net`) gracefully falls back to offline mode.

### Useful URL Query Flags

- `?nojit` — Disable the PowerPC → Wasm JIT and run on the interpreter.
- `?nonet` — Disable the browser WebSocket network bridge.
- `?nogpu` — Disable WebGPU canvas output (null renderer).
- `?vsync=0|1|2` — Override VSync mode (`0` = Off, `1` = Match display, `2` = Double buffering).
- `?prof=1` — Enable detailed frame-pacing (`p50/p95/p99/max`), WebGPU, and scheduler profiling logs.

---

## Default Controls (Wii U GamePad)

All bindings can be customized in **Options → Input Settings**.

| Wii U GamePad | Default Key |
| --- | --- |
| A / B / X / Y | `X` / `Z` / `S` / `A` |
| L / R | `Q` / `E` |
| ZL / ZR | `1` / `3` |
| `+` / `−` | `Enter` / `Backspace` |
| D-Pad (Up / Down / Left / Right) | `T` / `G` / `F` / `H` |
| Left Stick / Press | Arrow Keys / `V` |
| Right Stick / Press | `I` `K` `J` `L` / `N` |
| GamePad View (hold/toggle) | `Tab` |
| Home | `Home` |
| GamePad Touch | Left Mouse Click / Drag |
| Pause / Resume | `Alt+P` |
| Toggle Log / Fullscreen | `F8` / `F11` (or `Alt+Enter`) |

---

## License

Cemu is licensed under the **MPL-2.0**; this port follows the same license.
