# Cemu_WebAssembly

Thử nghiệm port [Cemu](https://github.com/cemu-project/Cemu) (giả lập Wii U) lên trình duyệt: WebAssembly (Emscripten, pthreads, JSPI) + WebGPU.

> Dự án không kèm và không phân phối game/ROM. Bạn tự dump game từ máy Wii U của mình.

## Trạng thái
- Mario Kart 8 boot được trong Chrome: màn hình tiêu đề, menu, chọn nhân vật ~60 FPS; vào đua ~35–50 FPS (CPU interpreter).
- Renderer WebGPU tự viết (`web/src/renderer/WebGPURenderer.cpp`), shader GLSL → WGSL qua naga (`web/naga-shim`).
- Còn thiếu: ảnh 3D cuối của màn đua (composite), JIT PowerPC → Wasm, âm thanh, readback GPU, streamout.

## Cấu trúc
- `web/`: code riêng cho bản web (entry, platform layer, renderer WebGPU, HttpFS, shell HTML/JS, dev server).
- `patches/cemu-web.patch`: các sửa đổi trên mã nguồn Cemu gốc (commit `a2c58d6`).
- `PORTING_ESTIMATE.md`: ước lượng khối lượng công việc.

## Build
Cần emsdk (đặt ở `./emsdk`), Rust (target `wasm32-unknown-unknown`), CMake + Ninja, và các thư viện phụ thuộc build cho Emscripten trong `./deps` (fmt, glm, pugixml, rapidjson, zstd, openssl, curl).

```bash
web/tools/setup_cemu.sh            # clone Cemu + áp patch
source web/env.sh
emcmake cmake -S web -B build-web -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build-web cemu_web
(cd web/naga-shim && cargo build --release --target wasm32-unknown-unknown)
cp web/naga-shim/target/wasm32-unknown-unknown/release/naga_shim.wasm build-web/
python web/serve.py --rom-dir <thư mục chứa game đã dump>
```
Mở `http://localhost:8080/`. Phím: X=A, Z=B, S=X, A=Y, Q/E=L/R, 1/3=ZL/ZR, Enter=+, mũi tên=cần trái.

## Giấy phép
Cemu dùng MPL-2.0; phần port này theo cùng giấy phép.
