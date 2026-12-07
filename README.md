# Cemu Web (Cemu_WebAssembly)

An experimental browser port of [Cemu](https://github.com/cemu-project/Cemu) (Wii U emulator) built with **WebAssembly** (Emscripten, pthreads, JSPI, WasmFS) and **WebGPU**.

> **Disclaimer:** This repository does not include or distribute any games, ROMs, system titles, or Wii U keys. Dump your own games and system files (`mlc01` / `cafeLibs`) from a Wii U console you own.

---

## Features

- **PowerPC → WebAssembly JIT Recompiler:** Dynamic Espresso PPC recompiler emitting WebAssembly modules with block chaining (`BackendWasm.cpp`, `web/src/wasmjit_share.js`), alongside an interpreter fallback (`?nojit`).
- **Custom WebGPU Renderer (`web/src/renderer/WebGPURenderer.cpp`):**
  - Runtime Latte GLSL → WGSL translation via [`naga`](https://github.com/gfx-rs/wgpu) compiled to Wasm (`web/naga-shim`).
  - Point-to-quad geometry shader emulation via fused VS+GS vertex shaders.
  - GPU texture readbacks, live `LatteBufferCache` streamout (XFB) spans for skinned UBOs & VBs, render-target feedback reuse, snorm render targets, and synchronous/bit-exact integer & array/3D render-target bakes (BotW BC1/BC3/BC5 terrain compression, Wii U Mii Faceline/Mask compression, Xenoblade Chronicles X character skinning).
  - Persistent WebGPU worker across Wii U title switches (e.g. launching titles and system applets from Wii U Menu).
- **Game Formats & Wii U System Support:**
  - Supports unpacked RPX/meta folders and compressed **`.wua` (ZArchive)** files (`web/shell/wua.js`, `web/src/zstd_web.c`) directly in the browser.
  - Auto-detects dumped `mlc01/sys` + `cafeLibs`, mounts saves in OPFS (`/opfs/cemu`), and supports switching between Wii U Menu and titles (Mii Maker, games, Internet Browser, etc.).
- **Native Cemu UI Parity:**
  - General / Graphics / Audio / Account / Overlay / Debug settings tabs, Game Profiles, Graphic Packs manager (`web/shell/gfxpacks.js`), Title Manager, Save & Account OPFS tools (`web/shell/opfs_tools.js`), NFC/Amiibo menu, and Memory Searcher (`web/shell/dialogs.js`).
  - Display & controller modes including **TV**, **GamePad Only**, **Separate GamePad View**, and **Wii U Pro Controller** (TV-only mode for games that otherwise require GamePad).
- **Audio & Input:** Web Audio API output (`web/src/platform/WebAudio.cpp`, `web/shell/audio.js`), configurable Wii U GamePad / Pro Controller / Classic Controller / Wiimote profiles, mouse-look, GamePad touch & motion/gyro emulation, and TV/GamePad view switching.
- **Networking (Node.js WebSocket Bridge + OpenSSL HTTPS):**
  - Zero-dependency Node.js server (`web/serve.mjs`) exposes a multiplexed WebSocket ↔ TCP/UDP/DNS bridge at `/ws-net`.
  - Lock-free SharedArrayBuffer ring-buffer transport (`web/shell/net.js`) connected to a full POSIX socket + DNS layer (`web/src/platform/WebNet.cpp`) and `libcurl` built with OpenSSL 3 (`http`, `https`, `nsysnet`, `nlibcurl`).

---

## Project Structure

- `web/` — Web-specific entry point, platform layer, renderer, shell UI, and dev servers:
  - `web/src/main_web.cpp` — Emulator entry, WasmFS/OPFS setup, MLC/title discovery, and input/log hooks.
  - `web/src/renderer/WebGPURenderer.cpp` — WebGPU graphics backend.
  - `web/src/platform/` — Web platform layer (`HttpFS.cpp`, `WebNet.cpp`, `WebAudio.cpp`, `FiberWeb.cpp`, `MemMapperWeb.cpp`, `WindowSystemWeb.cpp`, etc.).
  - `web/naga-shim/` — Rust `naga` GLSL-to-WGSL translator compiled to `wasm32-unknown-unknown`.
  - `web/shell/` — Browser UI (`index.html`, `app.js`, `library.js`, `dialogs.js`, `gfxpacks.js`, `opfs_tools.js`, `wua.js`, `input.js`, `audio.js`, `net.js`, `i18n.js`).
  - `web/serve.mjs` — Zero-dependency Node.js dev server with COOP/COEP headers, HTTP `Range`, `/rom/?list`, and `/ws-net` TCP/UDP/DNS bridge.
  - `web/serve.py` — Legacy Python dev server (offline-only, no WebSocket bridge).
- `patches/cemu-web.patch` — Patches applied on top of upstream Cemu (commit `a2c58d6`).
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

Open `http://localhost:8080/` in your browser. You can also import games directly from the browser UI using **File → Load** without `--rom-dir`.

### Server Options (`web/serve.mjs`)

| Flag | Default | Description |
| --- | --- | --- |
| `--port <N>` | `8080` | HTTP / WebSocket listening port (also reads `PORT` env var) |
| `--host <addr>` | `127.0.0.1` | Bind address (use `0.0.0.0` for LAN access) |
| `--rom-dir <path>` | *(none)* | Expose a local dump folder read-only at `/rom/` |
| `--net-log` | off | Log DNS, TCP, and UDP bridge activity in the terminal |
| `--no-net` | off | Disable the `/ws-net` network bridge (offline mode) |

> A Python fallback (`python web/serve.py --port 8080 --rom-dir <path>`) is also available for static/offline testing.

### Deploying to Netlify

This repository includes `netlify.toml` (with the required `COOP`/`COEP` headers for `SharedArrayBuffer`) and `web/tools/build_netlify.mjs`:

1. Import the GitHub repository in **Netlify → Add new site → Import an existing project** — Netlify automatically detects `netlify.toml` (`command = "node web/tools/build_netlify.mjs"`, `publish = "dist"`).
2. During each Netlify deploy, `web/tools/build_netlify.mjs` copies `web/shell/` into `dist/` and fetches the 4 prebuilt runtime files (`cemu_web.js`, `cemu_web.wasm`, `naga_shim.wasm`, `zstd_web.wasm`) from the `wasm-latest` GitHub Release into `dist/build/`.
3. Whenever you rebuild the Wasm binaries locally, refresh the release assets with:
   ```bash
   node web/tools/publish_wasm_release.mjs
   ```
   and trigger a redeploy on Netlify (or push a commit to `main`).
4. On static hosting (without `serve.mjs`), users load their own unpacked dumps or `.wua` files via **File → Load**; networking (`/ws-net`) gracefully falls back to offline mode.

### Useful URL Query Flags

- `?nojit` — Disable the PowerPC → Wasm JIT and run on the interpreter.
- `?nonet` — Disable the browser WebSocket network bridge.
- `?nogpu` — Disable WebGPU canvas output (null renderer).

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
| Toggle Log / Fullscreen | `F8` / `F11` (or `Alt+Enter`) |

---

## License

Cemu is licensed under the **MPL-2.0**; this port follows the same license.
