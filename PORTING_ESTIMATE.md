# Ước lượng port Cemu lên Web (WebAssembly + WebGPU)

Phân tích trên commit `a2c58d6` (03/12/2026) của `cemu-project/Cemu`, clone tại `./Cemu`.

## 1. Quy mô code hiện tại (C/C++, đếm dòng)

| Thư mục | Dòng | Ghi chú |
|---|---:|---|
| `src/Cafe` | ~211.500 | Lõi giả lập: CPU, GPU Latte, HLE hệ điều hành Wii U |
| `src/Common` | ~32.500 | Tiện ích, exception handler, precompiled |
| `src/gui` | ~32.100 | Giao diện wxWidgets, **bỏ hẳn trên web** |
| `src/util` | ~19.500 | Fiber, MemMapper, crypto… |
| `src/Cemu` | ~16.800 | |
| `src/input` | ~10.300 | SDL, XInput, DirectInput, Wiimote, DSU… |
| còn lại | ~13.000 | audio, config, imgui, resource |

**Tin tốt:** khoảng 80% code (HLE coreinit/gx2/snd_core/…, filesystem, RPL loader, Latte core, interpreter) là C++ thuần, biên dịch được bằng Emscripten mà gần như không phải sửa.
**Tin xấu:** 20% còn lại là phần quyết định có chơi được hay không.

## 2. Các phần phải viết mới hoặc viết lại

### A. CPU: backend JIT từ PowerPC sang WebAssembly ⭐ (khó nhất)
- Hiện có: `Recompiler/IML` (~6.500 dòng, ngôn ngữ trung gian dùng chung, có register allocator), `BackendX64` (~10.000 dòng), `BackendAArch64` (~1.800 dòng).
- Nhờ có IML, việc cần làm là **viết một backend thứ ba** (`BackendWasm`), chọn qua `#if` trong `PPCRecompiler.cpp` (dòng 238, 296, 618, 689) giống cách AArch64 đang làm.
- Việc cụ thể:
  - Chuyển IML thành bytecode Wasm (mỗi PPC function là một Wasm function, register là local), rồi `WebAssembly.Module` + `Instance` chạy đồng bộ trong Worker.
  - Bảng nhảy `ppcRecompilerDirectJumpTable` chứa `void*`. Trên Wasm đây là **chỉ số trong function table**, khớp tự nhiên với `call_indirect` / `return_call_indirect` (tail call).
  - **Vấn đề lớn:** `WebAssembly.Table` không chia sẻ được giữa các Worker. Mỗi luồng CPU (3 core) phải instantiate cùng một module và giữ chỉ số table đồng bộ với nhau.
  - FPU và paired-single của Espresso phải đúng ngữ nghĩa (làm tròn, NaN), dùng SIMD128.
  - Chi phí compile mỗi block của trình duyệt cao hơn native, nên cần gom nhiều function vào một module.
- Giai đoạn PoC chỉ cần **interpreter** (`Espresso/Interpreter`, ~6.600 dòng): biên dịch thẳng, không phải sửa gì, nhưng rất chậm.
- **Ước lượng: 4–8 tháng/người.**

### B. Bộ nhớ khách 4GB
- `MMU.cpp:133` reserve **4GB liên tục** (`memory_base + guest_addr`). Các vùng thực dùng (MEM2 1GB, TEXT 192MB, OVERLAY 448MB, MEM1, …) rải khắp không gian 32-bit.
- Wasm32 tối đa 4GB, nhưng heap của chính Emscripten cũng nằm trong đó, nên **không vừa**.
- Cách khả thi: build **Memory64** (`-sMEMORY64`), giữ nguyên mô hình `memory_base`. Đổi lại phải chịu bounds check tường minh (chậm hơn khoảng 10–20%), và trình duyệt phải hỗ trợ Memory64 (Chrome và Firefox có; Safari chưa chắc).
- `util/MemMapper` (mmap/mprotect, VirtualAlloc) cần bản Emscripten: chỉ cấp phát, không có bảo vệ trang. Bộ nhớ RWX cho JIT không còn cần.
- **Ước lượng: 2–4 tuần.**

### C. Fiber (luồng khách) ⭐ (rủi ro cao)
- `util/Fiber` dùng `ucontext` hoặc Win32 Fiber. `coreinit_Thread.cpp` chạy mỗi luồng của game trên một fiber, chuyển luồng ngay **giữa** lời gọi HLE, tức là khi trên stack còn frame của code JIT.
- Fiber của Emscripten (`emscripten_fiber_*`) dựa trên **Asyncify**, mà Asyncify không instrument được module Wasm sinh ra lúc chạy, nên **không dùng được cùng JIT**.
- Các hướng đi:
  1. Mỗi luồng khách là một pthread/Worker thật, chuyển quyền bằng `Atomics.wait`/`notify`. Cách này chạy được ngay nhưng mỗi lần chuyển mất hàng chục µs.
  2. Đợi **Wasm stack switching** (JSPI / proposal) ổn định.
- **Ước lượng: 1–2 tháng** (theo hướng 1), cộng thời gian tối ưu.

### D. GPU: renderer WebGPU + bộ dịch shader WGSL ⭐ (lớn nhất về khối lượng)
- Hiện có 3 backend: Vulkan (~14.300 dòng), OpenGL (~5.800), Metal (~7.300 dòng renderer + ~5.400 dòng emitter MSL). Lớp trừu tượng `Renderer.h` có khoảng 60 hàm virtual.
- **Mẫu tốt nhất để làm theo là Metal** (WebGPU có mô hình gần Metal): viết `Renderer/WebGPU` khoảng 8–10k dòng, `LatteDecompilerEmitWGSL` khoảng 5k dòng.
- Những gì WebGPU **thiếu** so với Latte/Metal:
  - **Geometry shader:** Metal giả lập bằng mesh/object shader, nhưng WebGPU không có mesh shader. Phải giả lập bằng **compute pre-pass** sinh vertex buffer.
  - **Streamout/transform feedback:** phải giả lập bằng storage buffer.
  - **Đọc ngược texture/buffer đồng bộ** (`LatteTextureReadback`): WebGPU chỉ có `mapAsync`, nên phải chặn luồng render hoặc đổi luồng xử lý.
  - Logic op, polygon mode, một số định dạng texture, dual-source blend và depth clamp chỉ có ở dạng feature tùy chọn hoặc không có.
  - Tạo pipeline bất đồng bộ: shader stutter nặng hơn bản native, nên cần cache pipeline lưu trong OPFS.
- Chạy được từ Worker qua `OffscreenCanvas`. Dùng Dawn/emdawnwebgpu của Emscripten.
- **Ước lượng: 6–12 tháng/người.**

### E. Build system và nền tảng
- **316 chỗ `#if` theo nền tảng trong 110 file** cần thêm nhánh `__EMSCRIPTEN__`.
- 12 file dùng intrinsic x86 (`_mm_*`, `__rdtsc`, spinlock): đa số chạy được qua lớp SSE→SIMD128 của Emscripten, còn `__rdtsc` thay bằng `performance.now`.
- `Common/ExceptionHandler` (signal, VEH): tắt.
- Phụ thuộc vcpkg: boost, fmt, zlib, zstd, pugixml, rapidjson, libpng và glm đều build được. Bỏ wxWidgets, libusb, dbus, glslang (không cần nếu dùng WGSL); curl và OpenSSL thay bằng `fetch`/WebCrypto hoặc tắt.
- Header COOP/COEP để dùng SharedArrayBuffer.
- **Ước lượng: 1–2 tháng.**

### F. Audio, input, file
- Audio: cubeb/XAudio không có backend web, nên viết `IAudioAPI` dùng **AudioWorklet** (hoặc SDL3 audio). Khoảng 2 tuần.
- Input: SDL3 trên Emscripten, hoặc dùng thẳng Gamepad API + bàn phím; GamePad màn hình thứ 2 thì dùng chuột/cảm ứng. Khoảng 2–3 tuần.
- File game 10–30GB: lưu trong **OPFS** + `FileSystemSyncAccessHandle` (đọc đồng bộ trong Worker; WasmFS có backend OPFS). Người dùng tự import bản dump (WUA/WUD/thư mục) và `keys.txt`. Khoảng 1 tháng.
- Mạng (nsysnet, online, Pretendo): trình duyệt không có socket nên **tắt**.

### G. Giao diện web
- Thay khoảng 32k dòng wxWidgets bằng UI HTML/JS tối giản: danh sách game, import, cài đặt, map tay cầm, graphic pack. ImGui overlay vẫn giữ được.
- **Ước lượng: 1–2 tháng.**

## 3. Tổng hợp

| Hạng mục | Công (tháng/người) | Rủi ro |
|---|---:|---|
| E. Build, nền tảng | 1–2 | Thấp |
| B. Memory64 | 0,5–1 | Trung bình (Safari, hiệu năng) |
| C. Fiber | 1–2 | **Cao** |
| A. JIT PPC→Wasm | 4–8 | **Cao** |
| D. WebGPU + WGSL | 6–12 | **Cao** |
| F. Audio, input, file | 1,5–2 | Thấp |
| G. UI web | 1–2 | Thấp |
| Tối ưu, test tương thích | 3–6 | Trung bình |
| **Tổng** | **~18–35 tháng/người** | |

Tức là khoảng **1,5–3 năm cho một lập trình viên giỏi C++/đồ họa/JIT**, hoặc khoảng 1 năm cho một nhóm 3 người. Kết quả kỳ vọng thực tế: một phần game chạy được trên PC mạnh, chưa phải "mọi game".

## 4. Lộ trình đề xuất (có mốc kiểm chứng)

1. **M1 – Boot không đồ họa (1–2 tháng):** Emscripten + Memory64, interpreter, fiber bằng pthread, renderer null. Mục tiêu: boot một homebrew `.rpx` và thấy log OS chạy trong console trình duyệt.
2. **M2 – Có hình (3–6 tháng):** WebGPU backend tối thiểu (không có GS/streamout), WGSL emitter. Mục tiêu: homebrew 2D hoặc menu game nhẹ hiện hình, dù chậm.
3. **M3 – Có tốc độ (4–8 tháng):** backend JIT Wasm. Mục tiêu: game 2D hoặc nhẹ đạt khoảng 30 FPS.
4. **M4 – Tương thích:** giả lập GS/streamout, audio, input, UI, cache shader và pipeline.

## 5. Rủi ro chặn đường (cần prototype sớm)
1. JIT trên nhiều Worker khi không có shared table: cần thử nghiệm ngay ở M1.
2. Chuyển fiber giữa chừng khi trên stack có frame JIT: đo chi phí của hướng pthread + Atomics.
3. Đọc ngược dữ liệu GPU đồng bộ trên WebGPU.
4. Hiệu năng tổng thể: Memory64 + Wasm chậm hơn native khoảng 1,5–3 lần, trong khi Cemu native đã cần CPU mạnh.

## 6. Pháp lý
Cemu dùng giấy phép MPL-2.0, nên được phép port, miễn công khai các file đã sửa. Không được host game, firmware hay key; người dùng phải tự dump từ máy của mình.
