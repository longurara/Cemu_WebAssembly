// WebGPU renderer backend for Cemu (browser build).
//
// Runs entirely on the Latte (GPU) thread, which is a pthread that owns the OffscreenCanvas.
// Asynchronous WebGPU operations (adapter/device requests) and yielding to the browser event loop
// after each presented frame are done through JSPI (EM_ASYNC_JS).
//
// Shaders: Cemu's Latte decompiler emits Vulkan-flavoured GLSL which is translated to WGSL by
// naga (web/naga-shim, loaded as a separate wasm module in this worker). Bind group layouts are
// derived by parsing the global declarations of the generated WGSL.
//
// Data uploads (buffer cache, textures) are staged through a ring buffer and copied inside the
// command stream so they are ordered correctly relative to recorded draws.
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/Latte/Renderer/RendererCore.h"
#include "Cafe/HW/Latte/Renderer/RendererShader.h"
#include "Cafe/HW/Latte/Renderer/RendererOuputShader.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteAsyncCommands.h"
#include "Cafe/HW/Latte/Core/LatteConst.h"
#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "Cafe/HW/Latte/Core/LatteTextureView.h"
#include "Cafe/HW/Latte/Core/LatteTextureLoader.h"
#include "Cafe/HW/Latte/Core/LatteCachedFBO.h"
#include "Cafe/HW/Latte/Core/LatteQueryObject.h"
#include "Cafe/HW/Latte/Core/LatteTextureReadbackInfo.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/FetchShader.h"
#include "Cafe/HW/Latte/Core/LatteIndices.h"
#include "Cafe/HW/Latte/Core/LatteBufferCache.h"
#include "Cafe/HW/Latte/ISA/RegDefines.h"
#include "Cafe/HW/Latte/ISA/LatteReg.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/GraphicPack/GraphicPack2.h"
#include "Cafe/CafeSystem.h"
#include "interface/WindowSystem.h"
#include "config/ActiveSettings.h"
#include "WebPerfConfig.h"

#include <webgpu/webgpu.h>
#include <emscripten.h>
#include <emscripten/heap.h>
#include <unistd.h>
#include <malloc.h>
#include <zlib.h>
#if defined(__EMSCRIPTEN__) && defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif
#include <unordered_map>
#include <map>
#include <deque>
#include <thread>
#include <condition_variable>
#include "Cafe/HW/Latte/Core/WebZone.h"

extern void LatteTiming_WebNudgePhaseNs(sint64 deltaNs);
extern bool LatteTiming_getCustomVsyncFrequency(sint32& customFrequency);
extern void WebUI_NotifyBootProgress(const char* stageUtf8, int cur, int total);
static std::atomic<bool> s_reloadGfxPacksReq{false};
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_reload_graphic_packs()
{
	s_reloadGfxPacksReq.store(true, std::memory_order_release);
}

// ------------------------------------------------------------------------------------ JS glue

EM_ASYNC_JS(double, wgr_measure_disp_dt, (), {
	if (typeof requestAnimationFrame !== 'function') return 16.6667;
	const dts = [];
	let prev = 0;
	for (let i = 0; i < 8; i++) {
		const ts = await new Promise(resolve => {
			let done = false;
			const tm = setTimeout(() => { if (!done) { done = true; resolve(-1); } }, 200);
			requestAnimationFrame(t => { if (!done) { done = true; clearTimeout(tm); resolve(t); } });
		});
		if (ts < 0) break;
		if (prev > 0) {
			const dt = ts - prev;
			if (dt >= 2.0 && dt <= 50.0) dts.push(dt);
		}
		prev = ts;
	}
	if (!dts.length) return 16.6667;
	dts.sort((a, b) => a - b);
	return dts[dts.length >> 1];
});

EM_ASYNC_JS(void, wgr_yield, (), {
	// yield to the event loop so the OffscreenCanvas frame gets committed (reuse single MessageChannel to avoid 60/s DOM GC churn)
	if (!self._wgrYieldCh) {
		self._wgrYieldCh = new MessageChannel();
		self._wgrYieldCh.port1.onmessage = () => {
			const fn = self._wgrYieldResolve;
			self._wgrYieldResolve = null;
			if (fn) fn();
		};
	}
	await new Promise(r => {
		self._wgrYieldResolve = r;
		self._wgrYieldCh.port2.postMessage(0);
	});
});

EM_ASYNC_JS(double, wgr_yield_vsync, (), {
	const t0 = performance.now();
	if (typeof requestAnimationFrame === 'function') {
		const ok = await new Promise(resolve => {
			let done = false;
			const tm = setTimeout(() => { if (!done) { done = true; resolve(false); } }, 40);
			requestAnimationFrame(() => {
				if (!done) {
					done = true;
					clearTimeout(tm);
					resolve(true);
				}
			});
		});
		return ok ? (performance.now() - t0) : -1.0;
	} else {
		if (!self._wgrYieldCh) {
			self._wgrYieldCh = new MessageChannel();
			self._wgrYieldCh.port1.onmessage = () => {
				const fn = self._wgrYieldResolve;
				self._wgrYieldResolve = null;
				if (fn) fn();
			};
		}
		await new Promise(r => {
			self._wgrYieldResolve = r;
			self._wgrYieldCh.port2.postMessage(0);
		});
		return -1.0;
	}
});

// Screenshot capture bridge (filled on Latte GPU thread, read by main thread)
static std::atomic<int> s_screenshotReq{0}; // 1 = TV, 2 = GamePad
static std::atomic<uint32> s_screenshotSeq{0};
static std::vector<uint8> s_screenshotRgba;
static uint32 s_screenshotW = 0, s_screenshotH = 0;

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_request_screenshot(int padView)
{
	s_screenshotReq.store(padView ? 2 : 1, std::memory_order_release);
}
extern "C" EMSCRIPTEN_KEEPALIVE uint32 cemu_web_screenshot_seq() { return s_screenshotSeq.load(std::memory_order_acquire); }
extern "C" EMSCRIPTEN_KEEPALIVE uint32 cemu_web_screenshot_w() { return s_screenshotW; }
extern "C" EMSCRIPTEN_KEEPALIVE uint32 cemu_web_screenshot_h() { return s_screenshotH; }
extern "C" EMSCRIPTEN_KEEPALIVE const uint8* cemu_web_screenshot_ptr() { return s_screenshotRgba.data(); }

// One-time JS helper & descriptor pool initialization on the GPU worker (zero per-call checks or allocations)
EM_JS(void, wgr_init_js_helpers, (), {
	if (self._wgrRunPassCmds) return;
	self._wgrCurPass = null;
	self._wgrBlendColor = {r: 0, g: 0, b: 0, a: 0};
	self._wgrRunPassCmds = function(p, cmdPtr, wc) {
		var o = WebGPU.Internals.jsObjects;
		var u32 = HEAPU32;
		var i32 = HEAP32;
		var f32 = HEAPF32;
		var i = cmdPtr >>> 2;
		var end = i + wc;
		var lastBufPtr = 0;
		var lastBuf = null;
		var bc = self._wgrBlendColor;
		while (i < end) {
			var op = u32[i++];
			switch (op) {
			case 1:
				p.setPipeline(o[u32[i++]]);
				break;
			case 2: {
				var g = u32[i++];
				var bg = o[u32[i++]];
				var n = u32[i++];
				if (n === 0)
					p.setBindGroup(g, bg);
				else {
					p.setBindGroup(g, bg, u32, i, n);
					i += n;
				}
				break;
			}
			case 3: {
				var slot = u32[i++];
				var bp = u32[i++];
				if (bp !== lastBufPtr) { lastBufPtr = bp; lastBuf = o[bp]; }
				p.setVertexBuffer(slot, lastBuf, u32[i++], u32[i++]);
				break;
			}
			case 4: {
				var ibp = u32[i++];
				var fmt = u32[i++] ? 'uint32' : 'uint16';
				p.setIndexBuffer(o[ibp], fmt, u32[i++]);
				break;
			}
			case 5:
				p.setViewport(f32[i], f32[i + 1], f32[i + 2], f32[i + 3], f32[i + 4], f32[i + 5]);
				i += 6;
				break;
			case 6:
				p.setScissorRect(u32[i], u32[i + 1], u32[i + 2], u32[i + 3]);
				i += 4;
				break;
			case 7:
				p.setStencilReference(u32[i++]);
				break;
			case 8:
				bc.r = f32[i]; bc.g = f32[i + 1]; bc.b = f32[i + 2]; bc.a = f32[i + 3];
				i += 4;
				p.setBlendConstant(bc);
				break;
			case 9:
				p.drawIndexed(u32[i], u32[i + 1], u32[i + 2], i32[i + 3], u32[i + 4]);
				i += 5;
				break;
			case 10:
				p.draw(u32[i], u32[i + 1], u32[i + 2], u32[i + 3]);
				i += 4;
				break;
			case 11:
				p.beginOcclusionQuery(u32[i++]);
				break;
			case 12:
				p.endOcclusionQuery();
				break;
			}
		}
	};
	var caObjs = new Array(8);
	for (var k = 0; k < 8; k++)
		caObjs[k] = { view: null, depthSlice: undefined, loadOp: 'load', storeOp: 'store' };
	var caArrays = new Array(9);
	for (var k = 0; k <= 8; k++)
		caArrays[k] = new Array(k);
	self._wgrPassPool = {
		caObjs: caObjs,
		caArrays: caArrays,
		dsa: { view: null, depthLoadOp: 'load', depthStoreOp: 'store', depthClearValue: 1.0 },
		dsaS: { view: null, depthLoadOp: 'load', depthStoreOp: 'store', depthClearValue: 1.0, stencilLoadOp: 'load', stencilStoreOp: 'store' },
		desc: { colorAttachments: caArrays[0], depthStencilAttachment: undefined, occlusionQuerySet: undefined }
	};
	self._wgrCopyPool = {
		src: { texture: null, mipLevel: 0, origin: { x: 0, y: 0, z: 0 } },
		dst: { texture: null, mipLevel: 0, origin: { x: 0, y: 0, z: 0 } },
		ext: { width: 0, height: 0, depthOrArrayLayers: 1 }
	};
});

// Batched render pass encoder command flush: replaces ~500k/s Wasm->JS WebGPU calls + BigInt marshaling with ~5k/s tight JS loops
EM_JS(void, wgr_flush_pass_cmds, (WGPURenderPassEncoder passPtr, const uint32* ptr, uint32 wordCount, int endPass), {
	var pass = passPtr ? WebGPU.Internals.jsObjects[passPtr >>> 0] : self._wgrCurPass;
	if (!pass) return;
	var wc = wordCount >>> 0;
	if (wc > 0)
		self._wgrRunPassCmds(pass, ptr >>> 0, wc);
	if (endPass) {
		pass.end();
		if (!passPtr) self._wgrCurPass = null;
	}
});

// Zero-GC fused FBO pass switch: optionally flushes & ends previous fast pass, then begins next pass using pre-allocated JS descriptors.
// Eliminates ~15 JS allocations, ~25 growMemViews(), and _emwgpuCreateRenderPassEncoder malloc/free per pass (~3900/s in BotW).
EM_JS(void, wgr_begin_fbo_pass, (WGPUCommandEncoder encPtr, const uint32* cmdPtr, uint32 cmdWords, int endPrev, uint32 colorCount, const uint32* viewPtrs, const uint32* slices, WGPUTextureView depthViewPtr, int hasStencil, WGPUQuerySet occQsPtr), {
	var objs = WebGPU.Internals.jsObjects;
	if (endPrev) {
		var prev = self._wgrCurPass;
		if (prev) {
			var wc = cmdWords >>> 0;
			if (wc > 0)
				self._wgrRunPassCmds(prev, cmdPtr >>> 0, wc);
			prev.end();
			self._wgrCurPass = null;
		}
	}
	var pool = self._wgrPassPool;
	var u32 = HEAPU32;
	var cc = colorCount >>> 0;
	var arr = pool.caArrays[cc];
	var caObjs = pool.caObjs;
	var vBase = viewPtrs >>> 2;
	var sBase = slices >>> 2;
	for (var i = 0; i < cc; i++) {
		var vp = u32[vBase + i];
		if (vp === 0) {
			arr[i] = undefined;
		} else {
			var ca = caObjs[i];
			ca.view = objs[vp];
			var sl = u32[sBase + i];
			ca.depthSlice = (sl === 0xFFFFFFFF) ? undefined : sl;
			arr[i] = ca;
		}
	}
	var desc = pool.desc;
	desc.colorAttachments = arr;
	var dvp = depthViewPtr >>> 0;
	if (dvp === 0) {
		desc.depthStencilAttachment = undefined;
	} else if (hasStencil) {
		pool.dsaS.view = objs[dvp];
		desc.depthStencilAttachment = pool.dsaS;
	} else {
		pool.dsa.view = objs[dvp];
		desc.depthStencilAttachment = pool.dsa;
	}
	desc.occlusionQuerySet = occQsPtr ? objs[occQsPtr >>> 0] : undefined;
	self._wgrCurPass = objs[encPtr >>> 0].beginRenderPass(desc);
});

// Zero-GC fused pass end + copyTextureToTexture (eliminates 5 JS allocations + extra JS crossing on ~1200 copies/s)
EM_JS(void, wgr_copy_tex_to_tex, (WGPUCommandEncoder encPtr, const uint32* cmdPtr, uint32 cmdWords, int endPrev, WGPUTexture srcTex, uint32 srcMip, uint32 sx, uint32 sy, uint32 sz, WGPUTexture dstTex, uint32 dstMip, uint32 dx, uint32 dy, uint32 dz, uint32 w, uint32 h, uint32 d), {
	var objs = WebGPU.Internals.jsObjects;
	if (endPrev) {
		var prev = self._wgrCurPass;
		if (prev) {
			var wc = cmdWords >>> 0;
			if (wc > 0)
				self._wgrRunPassCmds(prev, cmdPtr >>> 0, wc);
			prev.end();
			self._wgrCurPass = null;
		}
	}
	var cp = self._wgrCopyPool;
	cp.src.texture = objs[srcTex >>> 0];
	cp.src.mipLevel = srcMip >>> 0;
	cp.src.origin.x = sx >>> 0; cp.src.origin.y = sy >>> 0; cp.src.origin.z = sz >>> 0;
	cp.dst.texture = objs[dstTex >>> 0];
	cp.dst.mipLevel = dstMip >>> 0;
	cp.dst.origin.x = dx >>> 0; cp.dst.origin.y = dy >>> 0; cp.dst.origin.z = dz >>> 0;
	cp.ext.width = w >>> 0; cp.ext.height = h >>> 0; cp.ext.depthOrArrayLayers = d >>> 0;
	objs[encPtr >>> 0].copyTextureToTexture(cp.src, cp.dst, cp.ext);
});

// GLSL -> WGSL with naga (loaded lazily per worker). Returns malloc'ed string, *isError set on failure
EM_JS(char*, wgr_naga_translate, (const char* src, int len, int stage, int* isError), {
	if (!self.cemuNaga) {
		var url = new URL('naga_shim.wasm', self.location.href).toString();
		var xhr = new XMLHttpRequest();
		xhr.open('GET', url, false);
		xhr.responseType = 'arraybuffer';
		xhr.send(null);
		var mod = new WebAssembly.Module(xhr.response);
		self.cemuNaga = new WebAssembly.Instance(mod, {}).exports;
	}
	var e = self.cemuNaga;
	var p = e.shim_alloc(len);
	new Uint8Array(e.memory.buffer, p, len).set(HEAPU8.subarray(src, src + len));
	var rc = e.shim_translate(p, len, stage);
	e.shim_free(p, len);
	var out = new Uint8Array(e.memory.buffer, e.shim_result_ptr(), e.shim_result_len());
	var outPtr = _malloc(out.length + 1);
	HEAPU8.set(out, outPtr);
	HEAPU8[outPtr + out.length] = 0;
	HEAP32[isError >> 2] = rc;
	return outPtr;
});

namespace
{
	WGPUStringView SV(const char* s) { return WGPUStringView{s, WGPU_STRLEN}; }
	WGPUStringView SV(const std::string& s) { return WGPUStringView{s.data(), s.size()}; }

	constexpr uint32 SAMPLER_BINDING_OFFSET = 100;
	constexpr uint32 UNIFORM_RING_SIZE = 16 * 1024 * 1024;
	constexpr uint32 STAGING_RING_SIZE = 8 * 1024 * 1024;
	constexpr uint32 INDEX_RING_SIZE = 16 * 1024 * 1024;
	constexpr uint32 UBO_BINDING_SIZE = 65536;
	constexpr uint32 SCRATCH_SHRINK_THRESHOLD = 1024 * 1024;

	static uint64 s_liveTexCount = 0;
	static uint64 s_liveTexBytes = 0;
	static uint64 s_liveFeedbackBytes = 0;
	static uint64 s_rbCreated = 0;

	static inline uint64 EstimateTexBytes(uint32 w, uint32 h, uint32 depthOrLayers, uint32 mips, uint32 blockSize, uint32 bytesPerBlock)
	{
		uint64 bw = (w + blockSize - 1) / blockSize;
		uint64 bh = (h + blockSize - 1) / blockSize;
		uint64 base = bw * bh * depthOrLayers * bytesPerBlock;
		return mips > 1 ? (base + base / 3) : base;
	}

	static inline uint64 HashString64(const std::string& s)
	{
		uint64 h = 0xcbf29ce484222325ull;
		for (unsigned char c : s)
			h = (h ^ c) * 0x100000001b3ull;
		return h;
	}

	uint32 AlignUp(uint32 v, uint32 a) { return (v + a - 1) & ~(a - 1); }

	sint32 s_errorLogBudget = 2000;
	void LogErr(const std::string& s)
	{
		if (s_errorLogBudget <= 0)
			return;
		s_errorLogBudget--;
		fprintf(stderr, "[WebGPU] %s\n", s.c_str());
		cemuLog_log(LogType::Force, "[WebGPU] {}", s);
	}

	// ---------------------------------------------------------------- format mapping
	// texture-formats-tier1: r8snorm/rg8snorm/rgba8snorm become render attachments (Smash Bros renders its menu blur into RGBA8 SNORM)
	bool g_snormRenderable = false;
	bool g_hasBC = true;
	bool g_hasD32S8 = false;
	bool g_hasRG11B10Render = false;
	bool g_hasUnorm16 = false;
	bool g_hasDualSrcBlend = false;
	bool g_hasF32Blend = false;

	struct FormatInfo
	{
		WGPUTextureFormat format = WGPUTextureFormat_Undefined;
		TextureDecoder* decoder = nullptr;
		uint32 blockSize = 1; // 4 for BC formats
		uint32 bytesPerBlock = 4;
		bool isDepth = false;
		bool hasStencil = false;
		bool renderable = true;
		uint8 conv16ToF16 = 0; // 1 = unorm16->f16, 2 = snorm16->f16 (only when !g_hasUnorm16)
		enum class Kind { Float, Sint, Uint, Depth } kind = Kind::Float;
	};

	FormatInfo GetFormatInfo(Latte::E_GX2SURFFMT format, bool isDepth)
	{
		using F = Latte::E_GX2SURFFMT;
		FormatInfo fi;
		auto set = [&](WGPUTextureFormat f, TextureDecoder* d, uint32 bpb, FormatInfo::Kind k = FormatInfo::Kind::Float) {
			fi.format = f;
			fi.decoder = d;
			fi.bytesPerBlock = bpb;
			fi.kind = k;
		};
		auto setBC = [&](WGPUTextureFormat f, TextureDecoder* d, uint32 bpb, WGPUTextureFormat swFmt, TextureDecoder* swDec, uint32 swBpb) {
			if (g_hasBC)
			{
				set(f, d, bpb);
				fi.blockSize = 4;
				fi.renderable = false;
			}
			else
			{
				set(swFmt, swDec, swBpb);
				fi.blockSize = 1;
				fi.renderable = false;
			}
		};
		if (isDepth)
		{
			fi.isDepth = true;
			fi.kind = FormatInfo::Kind::Depth;
			switch (format)
			{
			case F::D24_S8_UNORM:
			case F::D24_S8_FLOAT:
				fi.format = WGPUTextureFormat_Depth24PlusStencil8;
				fi.decoder = TextureDecoder_NullData64::getInstance();
				fi.bytesPerBlock = 8;
				fi.hasStencil = true;
				break;
			case F::D32_S8_FLOAT:
				fi.format = g_hasD32S8 ? WGPUTextureFormat_Depth32FloatStencil8 : WGPUTextureFormat_Depth24PlusStencil8;
				fi.decoder = TextureDecoder_NullData64::getInstance();
				fi.bytesPerBlock = 8;
				fi.hasStencil = true;
				break;
			case F::D32_FLOAT:
				fi.format = WGPUTextureFormat_Depth32Float;
				fi.decoder = TextureDecoder_R32_FLOAT::getInstance();
				fi.bytesPerBlock = 4;
				break;
			case F::D16_UNORM:
			default:
				fi.format = WGPUTextureFormat_Depth16Unorm;
				fi.decoder = TextureDecoder_R16_UNORM::getInstance();
				fi.bytesPerBlock = 2;
				break;
			}
			return fi;
		}
		if (format == (F::R16_G16_B16_A16_FLOAT | F::FMT_BIT_SRGB))
			format = F::R16_G16_B16_A16_FLOAT;
		switch (format)
		{
		case F::R32_G32_B32_A32_FLOAT: set(WGPUTextureFormat_RGBA32Float, TextureDecoder_R32_G32_B32_A32_FLOAT::getInstance(), 16); break;
		case F::R32_G32_B32_A32_UINT: set(WGPUTextureFormat_RGBA32Uint, TextureDecoder_R32_G32_B32_A32_UINT::getInstance(), 16, FormatInfo::Kind::Uint); break;
		case F::R16_G16_B16_A16_FLOAT: set(WGPUTextureFormat_RGBA16Float, TextureDecoder_R16_G16_B16_A16_FLOAT::getInstance(), 8); break;
		case F::R16_G16_B16_A16_UINT: set(WGPUTextureFormat_RGBA16Uint, TextureDecoder_R16_G16_B16_A16_UINT::getInstance(), 8, FormatInfo::Kind::Uint); break;
		case F::R16_G16_B16_A16_UNORM: set(g_hasUnorm16 ? WGPUTextureFormat_RGBA16Unorm : WGPUTextureFormat_RGBA16Float, TextureDecoder_R16_G16_B16_A16::getInstance(), 8); fi.conv16ToF16 = g_hasUnorm16 ? 0 : 1; break;
		case F::R16_G16_B16_A16_SNORM: set(g_hasUnorm16 ? WGPUTextureFormat_RGBA16Snorm : WGPUTextureFormat_RGBA16Float, TextureDecoder_R16_G16_B16_A16::getInstance(), 8); fi.conv16ToF16 = g_hasUnorm16 ? 0 : 2; fi.renderable = g_hasUnorm16 ? g_snormRenderable : true; break;
		case F::R8_G8_B8_A8_UNORM: set(WGPUTextureFormat_RGBA8Unorm, TextureDecoder_R8_G8_B8_A8::getInstance(), 4); break;
		case F::R8_G8_B8_A8_SNORM: set(WGPUTextureFormat_RGBA8Snorm, TextureDecoder_R8_G8_B8_A8::getInstance(), 4); fi.renderable = g_snormRenderable; break;
		case F::R8_G8_B8_A8_SRGB: set(WGPUTextureFormat_RGBA8UnormSrgb, TextureDecoder_R8_G8_B8_A8::getInstance(), 4); break;
		case F::R8_G8_B8_A8_UINT: set(WGPUTextureFormat_RGBA8Uint, TextureDecoder_R8_G8_B8_A8::getInstance(), 4, FormatInfo::Kind::Uint); break;
		case F::R8_G8_B8_A8_SINT: set(WGPUTextureFormat_RGBA8Sint, TextureDecoder_R8_G8_B8_A8::getInstance(), 4, FormatInfo::Kind::Sint); break;
		case F::R32_G32_FLOAT: set(WGPUTextureFormat_RG32Float, TextureDecoder_R32_G32_FLOAT::getInstance(), 8); break;
		case F::R32_G32_UINT: set(WGPUTextureFormat_RG32Uint, TextureDecoder_R32_G32_UINT::getInstance(), 8, FormatInfo::Kind::Uint); break;
		case F::R16_G16_UNORM: set(g_hasUnorm16 ? WGPUTextureFormat_RG16Unorm : WGPUTextureFormat_RG16Float, TextureDecoder_R16_G16::getInstance(), 4); fi.conv16ToF16 = g_hasUnorm16 ? 0 : 1; break;
		case F::R16_G16_FLOAT: set(WGPUTextureFormat_RG16Float, TextureDecoder_R16_G16_FLOAT::getInstance(), 4); break;
		case F::R8_G8_UNORM: set(WGPUTextureFormat_RG8Unorm, TextureDecoder_R8_G8::getInstance(), 2); break;
		case F::R8_G8_SNORM: set(WGPUTextureFormat_RG8Snorm, TextureDecoder_R8_G8::getInstance(), 2); fi.renderable = g_snormRenderable; break;
		case F::R4_G4_UNORM: set(WGPUTextureFormat_RGBA8Unorm, TextureDecoder_R4G4_UNORM_To_RGBA8::getInstance(), 4); break;
		case F::R32_FLOAT: set(WGPUTextureFormat_R32Float, TextureDecoder_R32_FLOAT::getInstance(), 4); break;
		case F::R32_UINT: set(WGPUTextureFormat_R32Uint, TextureDecoder_R32_UINT::getInstance(), 4, FormatInfo::Kind::Uint); break;
		case F::R16_FLOAT: set(WGPUTextureFormat_R16Float, TextureDecoder_R16_FLOAT::getInstance(), 2); break;
		case F::R16_UNORM: set(g_hasUnorm16 ? WGPUTextureFormat_R16Unorm : WGPUTextureFormat_R16Float, TextureDecoder_R16_UNORM::getInstance(), 2); fi.conv16ToF16 = g_hasUnorm16 ? 0 : 1; break;
		case F::R16_SNORM: set(g_hasUnorm16 ? WGPUTextureFormat_R16Snorm : WGPUTextureFormat_R16Float, TextureDecoder_R16_SNORM::getInstance(), 2); fi.conv16ToF16 = g_hasUnorm16 ? 0 : 2; fi.renderable = g_hasUnorm16 ? g_snormRenderable : true; break;
		case F::R16_UINT: set(WGPUTextureFormat_R16Uint, TextureDecoder_R16_UINT::getInstance(), 2, FormatInfo::Kind::Uint); break;
		case F::R8_UNORM: set(WGPUTextureFormat_R8Unorm, TextureDecoder_R8::getInstance(), 1); break;
		case F::R8_SNORM: set(WGPUTextureFormat_R8Snorm, TextureDecoder_R8::getInstance(), 1); fi.renderable = g_snormRenderable; break;
		case F::R8_UINT: set(WGPUTextureFormat_R8Uint, TextureDecoder_R8_UINT::getInstance(), 1, FormatInfo::Kind::Uint); break;
		case F::R5_G6_B5_UNORM: set(WGPUTextureFormat_RGBA8Unorm, TextureDecoder_R5G6B5_UNORM_To_RGBA8::getInstance(), 4); break;
		case F::R5_G5_B5_A1_UNORM: set(WGPUTextureFormat_RGBA8Unorm, TextureDecoder_R5_G5_B5_A1_UNORM_swappedRB_To_RGBA8::getInstance(), 4); break;
		case F::A1_B5_G5_R5_UNORM: set(WGPUTextureFormat_RGBA8Unorm, TextureDecoder_A1_B5_G5_R5_UNORM_vulkan_To_RGBA8::getInstance(), 4); break;
		case F::R11_G11_B10_FLOAT: set(WGPUTextureFormat_RG11B10Ufloat, TextureDecoder_R11_G11_B10_FLOAT::getInstance(), 4); fi.renderable = g_hasRG11B10Render; break;
		case F::R4_G4_B4_A4_UNORM: set(WGPUTextureFormat_RGBA8Unorm, TextureDecoder_R4G4B4A4_UNORM_To_RGBA8::getInstance(), 4); break;
		case F::R10_G10_B10_A2_UNORM: set(WGPUTextureFormat_RGB10A2Unorm, TextureDecoder_R10_G10_B10_A2_UNORM::getInstance(), 4); break;
		case F::R10_G10_B10_A2_SNORM: set(g_hasUnorm16 ? WGPUTextureFormat_RGBA16Snorm : WGPUTextureFormat_RGBA16Float, TextureDecoder_R10_G10_B10_A2_SNORM_To_RGBA16::getInstance(), 8); fi.conv16ToF16 = g_hasUnorm16 ? 0 : 2; fi.renderable = g_hasUnorm16 ? g_snormRenderable : true; break;
		case F::R10_G10_B10_A2_SRGB: set(WGPUTextureFormat_RGB10A2Unorm, TextureDecoder_R10_G10_B10_A2_UNORM::getInstance(), 4); break;
		case F::BC1_SRGB: setBC(WGPUTextureFormat_BC1RGBAUnormSrgb, TextureDecoder_BC1::getInstance(), 8, WGPUTextureFormat_RGBA8UnormSrgb, TextureDecoder_BC1_SRGB_uncompress::getInstance(), 4); break;
		case F::BC1_UNORM: setBC(WGPUTextureFormat_BC1RGBAUnorm, TextureDecoder_BC1::getInstance(), 8, WGPUTextureFormat_RGBA8Unorm, TextureDecoder_BC1_UNORM_uncompress::getInstance(), 4); break;
		case F::BC2_UNORM: setBC(WGPUTextureFormat_BC2RGBAUnorm, TextureDecoder_BC2::getInstance(), 16, WGPUTextureFormat_RGBA8Unorm, TextureDecoder_BC2_UNORM_uncompress::getInstance(), 4); break;
		case F::BC2_SRGB: setBC(WGPUTextureFormat_BC2RGBAUnormSrgb, TextureDecoder_BC2::getInstance(), 16, WGPUTextureFormat_RGBA8UnormSrgb, TextureDecoder_BC2_SRGB_uncompress::getInstance(), 4); break;
		case F::BC3_UNORM: setBC(WGPUTextureFormat_BC3RGBAUnorm, TextureDecoder_BC3::getInstance(), 16, WGPUTextureFormat_RGBA8Unorm, TextureDecoder_BC3_UNORM_uncompress::getInstance(), 4); break;
		case F::BC3_SRGB: setBC(WGPUTextureFormat_BC3RGBAUnormSrgb, TextureDecoder_BC3::getInstance(), 16, WGPUTextureFormat_RGBA8UnormSrgb, TextureDecoder_BC3_SRGB_uncompress::getInstance(), 4); break;
		case F::BC4_UNORM: setBC(WGPUTextureFormat_BC4RUnorm, TextureDecoder_BC4::getInstance(), 8, WGPUTextureFormat_RG32Float, TextureDecoder_BC4_UNORM_uncompress::getInstance(), 8); break;
		case F::BC4_SNORM: setBC(WGPUTextureFormat_BC4RSnorm, TextureDecoder_BC4::getInstance(), 8, WGPUTextureFormat_RG32Float, TextureDecoder_BC4_UNORM_uncompress::getInstance(), 8); break;
		case F::BC5_UNORM: setBC(WGPUTextureFormat_BC5RGUnorm, TextureDecoder_BC5::getInstance(), 16, WGPUTextureFormat_RG32Float, TextureDecoder_BC5_UNORM_uncompress::getInstance(), 8); break;
		case F::BC5_SNORM: setBC(WGPUTextureFormat_BC5RGSnorm, TextureDecoder_BC5::getInstance(), 16, WGPUTextureFormat_RG32Float, TextureDecoder_BC5_SNORM_uncompress::getInstance(), 8); break;
		case F::R24_X8_UNORM: set(WGPUTextureFormat_R32Float, TextureDecoder_R24_X8::getInstance(), 4); break;
		case F::X24_G8_UINT: set(WGPUTextureFormat_RGBA8Uint, TextureDecoder_X24_G8_UINT::getInstance(), 4, FormatInfo::Kind::Uint); break;
		case F::R32_X8_FLOAT: set(WGPUTextureFormat_R32Float, TextureDecoder_NullData64::getInstance(), 4); break;
		default:
			LogErr(fmt::format("unsupported color format {:04x}", (uint32)format));
			set(WGPUTextureFormat_RGBA8Unorm, TextureDecoder_NullData32::getInstance(), 4);
			break;
		}
		if (fi.kind != FormatInfo::Kind::Float)
			fi.renderable = true;
		return fi;
	}

	WGPUTextureFormat StripSrgb(WGPUTextureFormat f)
	{
		switch (f)
		{
		case WGPUTextureFormat_RGBA8UnormSrgb: return WGPUTextureFormat_RGBA8Unorm;
		case WGPUTextureFormat_BC1RGBAUnormSrgb: return WGPUTextureFormat_BC1RGBAUnorm;
		case WGPUTextureFormat_BC2RGBAUnormSrgb: return WGPUTextureFormat_BC2RGBAUnorm;
		case WGPUTextureFormat_BC3RGBAUnormSrgb: return WGPUTextureFormat_BC3RGBAUnorm;
		default: return f;
		}
	}

	WGPUTextureFormat AddSrgb(WGPUTextureFormat f)
	{
		switch (f)
		{
		case WGPUTextureFormat_RGBA8Unorm: return WGPUTextureFormat_RGBA8UnormSrgb;
		case WGPUTextureFormat_BC1RGBAUnorm: return WGPUTextureFormat_BC1RGBAUnormSrgb;
		case WGPUTextureFormat_BC2RGBAUnorm: return WGPUTextureFormat_BC2RGBAUnormSrgb;
		case WGPUTextureFormat_BC3RGBAUnorm: return WGPUTextureFormat_BC3RGBAUnormSrgb;
		default: return f;
		}
	}

	// ---------------------------------------------------------------- WGSL resource parsing
	enum class BindKind : uint8 { Uniform, Texture, Sampler, SamplerComparison, Storage };
	struct WgslBinding
	{
		uint32 group;
		uint32 binding;
		BindKind kind;
		WGPUTextureViewDimension viewDim = WGPUTextureViewDimension_2D;
		WGPUTextureSampleType sampleType = WGPUTextureSampleType_Float;
	};

	std::vector<WgslBinding> ParseWgslBindings(const std::string& wgsl)
	{
		std::vector<WgslBinding> out;
		size_t pos = 0;
		while ((pos = wgsl.find("@group(", pos)) != std::string::npos)
		{
			WgslBinding b{};
			b.group = (uint32)atoi(wgsl.c_str() + pos + 7);
			size_t bp = wgsl.find("@binding(", pos);
			if (bp == std::string::npos)
				break;
			b.binding = (uint32)atoi(wgsl.c_str() + bp + 9);
			size_t vp = wgsl.find("var", bp);
			size_t semi = wgsl.find(';', vp);
			if (vp == std::string::npos || semi == std::string::npos)
				break;
			std::string decl = wgsl.substr(vp, semi - vp);
			pos = semi;
			if (decl.rfind("var<uniform>", 0) == 0)
				b.kind = BindKind::Uniform;
			else if (decl.rfind("var<storage", 0) == 0)
				b.kind = BindKind::Storage;
			else
			{
				size_t colon = decl.find(':');
				std::string type = colon == std::string::npos ? "" : decl.substr(colon + 1);
				type.erase(0, type.find_first_not_of(' '));
				if (type == "sampler")
					b.kind = BindKind::Sampler;
				else if (type == "sampler_comparison")
					b.kind = BindKind::SamplerComparison;
				else
				{
					b.kind = BindKind::Texture;
					bool depth = type.find("texture_depth") == 0;
					if (depth)
						b.sampleType = WGPUTextureSampleType_Depth;
					else if (type.find("<i32>") != std::string::npos)
						b.sampleType = WGPUTextureSampleType_Sint;
					else if (type.find("<u32>") != std::string::npos)
						b.sampleType = WGPUTextureSampleType_Uint;
					else
						b.sampleType = WGPUTextureSampleType_Float;
					if (type.find("cube_array") != std::string::npos)
						b.viewDim = WGPUTextureViewDimension_CubeArray;
					else if (type.find("cube") != std::string::npos)
						b.viewDim = WGPUTextureViewDimension_Cube;
					else if (type.find("2d_array") != std::string::npos)
						b.viewDim = WGPUTextureViewDimension_2DArray;
					else if (type.find("3d") != std::string::npos)
						b.viewDim = WGPUTextureViewDimension_3D;
					else if (type.find("1d") != std::string::npos)
						b.viewDim = WGPUTextureViewDimension_1D;
					else
						b.viewDim = WGPUTextureViewDimension_2D;
				}
			}
			out.push_back(b);
		}
		return out;
	}
	// "@location(N) name: vec4<f32>" members of naga's FragmentOutput struct
	void ParseFragmentOutputs(const std::string& wgsl, char* kinds)
	{
		size_t st = wgsl.find("struct FragmentOutput");
		if (st == std::string::npos)
			return;
		size_t end = wgsl.find('}', st);
		size_t pos = st;
		while ((pos = wgsl.find("@location(", pos)) != std::string::npos && pos < end)
		{
			int loc = atoi(wgsl.c_str() + pos + 10);
			size_t lt = wgsl.find('<', pos);
			if (loc >= 0 && loc < 8 && lt != std::string::npos && lt < end)
				kinds[loc] = wgsl[lt + 1]; // f, u or i
			pos++;
		}
	}
	// VS: input @location(N) parameters of main() (and VertexInput struct if present)
	void ParseVertexInputs(const std::string& wgsl, uint32& outMask, char* outKind)
	{
		outMask = 0;
		auto scanRange = [&](size_t st, size_t end) {
			if (st == std::string::npos || end == std::string::npos || end <= st)
				return;
			for (size_t p = st; (p = wgsl.find("@location(", p)) != std::string::npos && p < end; p++)
			{
				int loc = atoi(wgsl.c_str() + p + 10);
				if (loc < 0 || loc >= 32)
					continue;
				outMask |= 1u << loc;
				size_t colon = wgsl.find(':', p);
				if (colon == std::string::npos || colon >= end)
				{
					outKind[loc] = 'u';
					continue;
				}
				size_t ts = colon + 1;
				while (ts < end && (wgsl[ts] == ' ' || wgsl[ts] == '\t' || wgsl[ts] == '\n' || wgsl[ts] == '\r'))
					ts++;
				size_t te = wgsl.find_first_of(",)\n}", ts);
				if (te == std::string::npos || te > end)
					te = end;
				while (te > ts && (wgsl[te - 1] == ' ' || wgsl[te - 1] == '\t' || wgsl[te - 1] == '\r'))
					te--;
				std::string_view ty(wgsl.data() + ts, te - ts);
				if (ty.find("<f") != std::string_view::npos || ty.rfind("f32", 0) == 0 || ty.rfind("f16", 0) == 0 || ty == "vec2f" || ty == "vec3f" || ty == "vec4f")
					outKind[loc] = 'f';
				else if (ty.find("<i") != std::string_view::npos || ty.rfind("i32", 0) == 0 || ty == "vec2i" || ty == "vec3i" || ty == "vec4i")
					outKind[loc] = 'i';
				else
					outKind[loc] = 'u';
			}
		};
		if (size_t st = wgsl.find("struct VertexInput"); st != std::string::npos)
			scanRange(st, wgsl.find('}', st));
		if (size_t st = wgsl.find("\nfn main("); st != std::string::npos)
		{
			size_t open = st + 8; // '('
			int depth = 0;
			size_t close = std::string::npos;
			for (size_t i = open; i < wgsl.size(); i++)
			{
				if (wgsl[i] == '(') depth++;
				else if (wgsl[i] == ')' && --depth == 0) { close = i; break; }
			}
			scanRange(open, close);
		}
	}
	// VS: locations of VertexOutput members, PS: locations of main() parameters
	uint32 ParseIOMask(const std::string& wgsl, bool isVertex)
	{
		size_t st, end;
		if (isVertex)
		{
			st = wgsl.find("struct VertexOutput");
			end = st == std::string::npos ? st : wgsl.find('}', st);
		}
		else
		{
			st = wgsl.find("\nfn main(");
			end = st == std::string::npos ? st : wgsl.find("{", st);
		}
		if (st == std::string::npos || end == std::string::npos)
			return 0;
		uint32 mask = 0;
		for (size_t p = st; (p = wgsl.find("@location(", p)) != std::string::npos && p < end; p++)
		{
			int loc = atoi(wgsl.c_str() + p + 10);
			if (loc >= 0 && loc < 32)
				mask |= 1u << loc;
		}
		return mask;
	}

	// retype float fragment outputs as integer (bitcast), for float shaders writing integer render targets
	// convMask: bit i = output location i to u32, bit 8+i = to i32
	std::string ConvertFragmentOutputs(const std::string& wgsl, uint32 convMask)
	{
		std::string out = wgsl;
		size_t st = out.find("struct FragmentOutput {");
		if (st == std::string::npos)
			return out;
		size_t en = out.find("}", st);
		std::vector<int> memberConv; // per member: 0 none, 1 u32, 2 i32
		size_t p = st;
		while (true)
		{
			size_t lp = out.find("@location(", p);
			if (lp == std::string::npos || lp > en)
				break;
			int loc = atoi(out.c_str() + lp + 10);
			int conv = 0;
			if (loc >= 0 && loc < 8)
				conv = (convMask & (1u << loc)) ? 1 : ((convMask & (1u << (8 + loc))) ? 2 : 0);
			memberConv.push_back(conv);
			size_t le = out.find(",", lp);
			size_t ty = out.find("vec4<f32>", lp);
			if (conv && ty != std::string::npos && ty < le)
			{
				out.replace(ty, 9, conv == 1 ? "vec4<u32>" : "vec4<i32>");
				en = out.find("}", st);
			}
			p = out.find("\n", lp);
			if (p == std::string::npos)
				break;
		}
		// wrap the matching constructor arguments of every "FragmentOutput(" call
		size_t r = 0;
		while ((r = out.find("FragmentOutput(", r)) != std::string::npos)
		{
			if (r > 0 && (isalnum((unsigned char)out[r - 1]) || out[r - 1] == '_'))
			{
				r += 15;
				continue;
			}
			size_t a = r + 15;
			int depth = 0;
			size_t argStart = a;
			int argIndex = 0;
			std::string rebuilt;
			size_t i = a;
			for (; i < out.size(); i++)
			{
				char c = out[i];
				if (c == '(')
					depth++;
				else if (c == ')' || (c == ',' && depth == 0))
				{
					if (c == ')' && depth > 0)
					{
						depth--;
						continue;
					}
					std::string arg = out.substr(argStart, i - argStart);
					int conv = argIndex < (int)memberConv.size() ? memberConv[argIndex] : 0;
					if (conv)
						arg = std::string(conv == 1 ? "bitcast<vec4<u32>>(" : "bitcast<vec4<i32>>(") + arg + ")";
					rebuilt += arg;
					argIndex++;
					if (c == ')')
						break;
					rebuilt += ",";
					argStart = i + 1;
				}
			}
			if (i >= out.size())
				break;
			out.replace(a, i - a, rebuilt);
			r = a + rebuilt.size();
		}
		return out;
	}

	// remove fragment inputs (by location) from main()'s parameter list and their copies into globals
	std::string RemoveFragmentInputs(const std::string& wgsl, uint32 removeMask)
	{
		size_t st = wgsl.find("\nfn main(");
		if (st == std::string::npos)
			return wgsl;
		size_t open = st + 8; // position of '('
		size_t close = wgsl.find(") ->", open);
		if (close == std::string::npos)
			close = wgsl.find(") {", open);
		if (close == std::string::npos)
			return wgsl;
		std::string params = wgsl.substr(open + 1, close - open - 1);
		std::vector<std::string> keep, removedNames;
		size_t p = 0;
		while (p <= params.size())
		{
			size_t c = params.find(", @", p);
			std::string item = params.substr(p, c == std::string::npos ? std::string::npos : c - p);
			bool drop = false;
			size_t lp = item.find("@location(");
			if (lp != std::string::npos)
			{
				int loc = atoi(item.c_str() + lp + 10);
				if (loc >= 0 && loc < 32 && (removeMask & (1u << loc)))
				{
					drop = true;
					size_t colon = item.find(':');
					size_t nameStart = item.rfind(' ', colon);
					if (colon != std::string::npos && nameStart != std::string::npos)
						removedNames.push_back(item.substr(nameStart + 1, colon - nameStart - 1));
				}
			}
			if (!drop && !item.empty())
				keep.push_back(item);
			if (c == std::string::npos)
				break;
			p = c + 2;
		}
		std::string newParams;
		for (size_t i = 0; i < keep.size(); i++)
			newParams += (i ? ", " : "") + keep[i];
		std::string out = wgsl.substr(0, open + 1) + newParams + wgsl.substr(close);
		for (auto& n : removedNames)
		{
			std::string assign = " = " + n + ";";
			size_t a = out.find(assign, st);
			if (a == std::string::npos)
				continue;
			size_t ls = out.rfind('\n', a);
			size_t le = out.find('\n', a);
			if (ls != std::string::npos && le != std::string::npos)
				out.erase(ls, le - ls);
			// the keep-inputs-live term added by KeepFragmentInputsLive reads the parameter directly
			std::string bcFrom = "bitcast<vec4<u32>>(" + n + ")";
			const std::string bcTo = "vec4<u32>(0u)";
			for (size_t q = out.find(bcFrom, st); q != std::string::npos; q = out.find(bcFrom, q + bcTo.size()))
				out.replace(q, bcFrom.size(), bcTo);
		}
		return out;
	}
} // namespace

class WebGPURenderer;
std::atomic_bool s_traceRequest{false};
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_trace_frame() { s_traceRequest = true; }
// debug: hide every draw using a pixel shader (hash split in two 32 bit halves); on=0 removes, clear=1 empties the set
static std::atomic<bool> s_anyDebugActive{false};
static std::mutex s_debugSkipMtx;
static std::unordered_set<uint64> s_debugSkipPS;
static std::atomic<int> s_debugSkipCount{0};
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_skip_ps(uint32 hi, uint32 lo, int on, int clear)
{
	std::lock_guard _l(s_debugSkipMtx);
	if (clear)
		s_debugSkipPS.clear();
	uint64 h = ((uint64)hi << 32) | lo;
	if (on)
		s_debugSkipPS.insert(h);
	else if (!clear)
		s_debugSkipPS.erase(h);
	s_debugSkipCount = (int)s_debugSkipPS.size();
	s_anyDebugActive = true;
}
static std::atomic<uint64> s_debugDumpPS{0};
static std::atomic<uint32> s_debugShowTex{0};
static std::atomic<int> s_debugShowTexFmt{0};
// fmt: WGPUTextureFormat to pick among textures aliasing the same address (0 = first)
static std::atomic<int> s_debugShowTexMip{0}, s_debugShowTexSlice{0};
// debug: read back texels of one guest texture (addr, WGPU format, exact width/height; 0 = any) and print them as hex
static std::atomic<uint32> s_debugReadTex{0};
static std::atomic<int> s_debugReadTexFmt{0}, s_debugReadTexW{0}, s_debugReadTexH{0};
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_read_tex(uint32 physAddr, int fmt, int w, int h) { s_debugReadTexFmt = fmt; s_debugReadTexW = w; s_debugReadTexH = h; s_debugReadTex = physAddr; s_anyDebugActive = true; }
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_show_tex(uint32 physAddr, int fmt) { s_debugShowTexFmt = fmt; s_debugShowTex = physAddr; s_anyDebugActive = true; }
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_show_sub(int mip, int slice) { s_debugShowTexMip = mip; s_debugShowTexSlice = slice; s_anyDebugActive = true; }
static std::atomic<uint32> s_debugShowRectXY{0}, s_debugShowRectWH{0}; // debug: show only this pixel rectangle of the texture (zoom)
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_show_rect(uint32 x, uint32 y, uint32 w, uint32 h) { s_debugShowRectXY = (y << 16) | x; s_debugShowRectWH = (h << 16) | w; s_anyDebugActive = true; }
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_dump_ps(uint32 hi, uint32 lo) { s_debugDumpPS = ((uint64)hi << 32) | lo; s_anyDebugActive = true; }
static std::atomic<int> s_debugDumpPSSkip{0}; // skip this many matching draws before dumping
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_dump_ps_skip(int n) { s_debugDumpPSSkip = n; s_anyDebugActive = true; }
static std::atomic<uint64> s_debugDumpUF{0};
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_dump_uf(uint32 hi, uint32 lo) { s_debugDumpUF = ((uint64)hi << 32) | lo; s_anyDebugActive = true; }
static std::atomic<uint32> s_debugSkipDrawFirst{0xFFFFFFFF}, s_debugSkipDrawLast{0};
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_skip_draws(uint32 first, uint32 last) { s_debugSkipDrawFirst = first; s_debugSkipDrawLast = last; s_anyDebugActive = true; }
static std::atomic<uint32> s_debugDumpDrawIdx{0xFFFFFFFF};
static bool s_debugDumpDrawVS = false;
static std::atomic<uint32> s_debugTexLo{1}, s_debugTexHi{0}, s_debugTexMode{0}; // mode 1: skip draws whose PS t0 is in [lo,hi]; mode 2: dump first such draw
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_tex_draws(uint32 lo, uint32 hi, uint32 mode) { s_debugTexLo = lo; s_debugTexHi = hi; s_debugTexMode = mode; s_anyDebugActive = true; }
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_dump_draw(uint32 idx) { s_debugDumpDrawVS = (idx & 0x80000000) != 0; s_debugDumpDrawIdx = idx & 0x7FFFFFFF; s_anyDebugActive = true; }
static std::atomic<uint32> s_debugXfbRead{0}; // 1 + first vertex: read back 4 streamed out vertices of the next large xfb draw
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_xfb_read(uint32 v) { s_debugXfbRead = v + 1; s_anyDebugActive = true; }
static std::atomic<uint32> s_debugIdentityLut{0}; // debug: overwrite the 3D texture at this address with an identity LUT
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_identity_lut(uint32 physAddr) { s_debugIdentityLut = physAddr; s_anyDebugActive = true; }
static std::atomic<uint32> s_debugDumpUpload{0};
static std::atomic<uint32> s_debugDumpUFRt{0}; // optional: only dump uniforms when CB0 base matches
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_dump_uf_rt(uint32 physAddr) { s_debugDumpUFRt = physAddr; s_anyDebugActive = true; }
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_dump_upload(uint32 physAddr) { s_debugDumpUpload = physAddr; s_anyDebugActive = true; }
static WebGPURenderer* s_wgr = nullptr;

// renderer profiling timers: every emscripten_get_now is a JS call, which cost ~20% of the draw path,
// so they only run when profiling is requested (URL ?prof -> env CEMU_WEB_PROF)
static bool WgrProfEnabled()
{
	static const bool s_enabled = getenv("CEMU_WEB_PROF") != nullptr;
	return s_enabled;
}
#define s_wgrProf WgrProfEnabled()
static inline double WgrNow() { return s_wgrProf ? emscripten_get_now() : 0.0; }

#define EndPass() EndPassAt(__LINE__)

struct WgrScopedTimer
{
	double& acc;
	double start;
	WgrScopedTimer(double& a) : acc(a), start(WgrNow()) {}
	~WgrScopedTimer() { if (s_wgrProf) acc += emscripten_get_now() - start; }
};

// ------------------------------------------------------------------------------------ texture

static uint64 s_viewGeneration = 0; // bumped on debug flag changes to force bind group cache rebuild
static uint64 s_nextViewUid = 1; // monotonic unique ID for every WGPUTextureView (eliminates pointer-reuse aliasing without nuking bind group cache on view destruction)
static uint32 s_deadViewsSinceFlush = 0;
static uint64 s_deadTexBytesSinceFlush = 0;
static bool s_hasF32Filter = false;

static inline bool IsFilterableFormatStatic(WGPUTextureFormat f)
{
	switch (f)
	{
	case WGPUTextureFormat_R16Unorm:
	case WGPUTextureFormat_RG16Unorm:
	case WGPUTextureFormat_RGBA16Unorm:
	case WGPUTextureFormat_R16Snorm:
	case WGPUTextureFormat_RG16Snorm:
	case WGPUTextureFormat_RGBA16Snorm:
		return false;
	case WGPUTextureFormat_R32Float:
	case WGPUTextureFormat_RG32Float:
	case WGPUTextureFormat_RGBA32Float:
		return s_hasF32Filter;
	default:
		return true;
	}
}

struct ViewHandle
{
	WGPUTextureView view = nullptr;
	uint64 uid = 0;
};
// debug: dummy textures for 1 = cube, 2 = 2D array, 4 = PS 2D, 8 = non-BC cube, 16 = BC cube views;
// sampler compare forced to 32 = Always / 64 = Never; 128 = depth test Always (instead of hiding) for PS in the skip set
static std::atomic<int> s_debugFlags{0};
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_flags(int f) { s_debugFlags = f; s_anyDebugActive = true; s_viewGeneration++; }
static std::atomic<uint32> s_debugNullTex{0}; // debug: bind the dummy texture instead of the texture at this address
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_null_tex(uint32 physAddr) { s_debugNullTex = physAddr; s_debugFlags = s_debugFlags | 0x40000000; s_anyDebugActive = true; s_viewGeneration++; }
static std::atomic<uint32> s_debugListTex{0}; // debug: print every cached texture at this address
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_list_tex(uint32 physAddr) { s_debugListTex = physAddr; s_anyDebugActive = true; }
// debug: host pointer of guest physical memory (read it from JS through HEAPU8)
// guards against garbage vertex fetch constants (e.g. stale/ASCII data in SQ_VTX resources)
static inline bool GuestRangeValid(MPTR addr, uint32 size)
{
	if (addr == MPTR_NULL || size > 64u * 1024 * 1024)
		return false;
	const uint8* p = (const uint8*)memory_getPointerFromPhysicalOffset(addr);
	uint64 end = (uint64)(uintptr_t)p + size;
	return p != nullptr && end <= (uint64)emscripten_get_heap_size();
}
extern "C" EMSCRIPTEN_KEEPALIVE uint8* cemu_web_debug_phys_ptr(uint32 phys) { return memory_getPointerFromPhysicalOffset(phys); }

class WebGPUTexture : public LatteTexture
{
  public:
	FormatInfo fi;
	WGPUTexture tex = nullptr;
	uint32 hostWidth = 1;
	uint32 hostHeight = 1;
	uint32 hostMipLevels = 1;
	uint32 hostDepthOrLayers = 1;
	WGPUTextureDimension hostDim = WGPUTextureDimension_2D;
	uint64 writeGen = 1; // bumped by every render pass / copy / clear / upload that writes the texture
	uint64 contentGen = 1; // bumped by every draw that really writes it (non-zero write mask) and every copy / clear / upload
	uint32 boundColorGen = 0; // matches renderer's m_boundFboGen iff currently a color attachment of m_boundFBO
	bool isDepthOrUnfilterable = false;
	// Embedded feedback copy state (avoids per-draw unordered_map lookup on 20k+/s feedback binds)
	WGPUTexture feedbackTex = nullptr;
	uint64 feedbackGen = ~0ull;
	uint64 feedbackPass = ~0ull;
	// 1D copy of row 0 for shaders that declare a 1D sampler over a 2D texture (WebGPU can't view 2D as 1D)
	struct Copy1D
	{
		WGPUTexture tex = nullptr;
		uint64 gen = 0;
	};
	std::unordered_map<uint32, Copy1D> copies1D; // per mip

	WebGPUTexture(Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels, uint32 swizzle, Latte::E_HWTILEMODE tileMode, bool isDepth)
		: LatteTexture(dim, physAddress, physMipAddress, format, width, height, depth, pitch, mipLevels, swizzle, tileMode, isDepth)
	{
		Latte::E_GX2SURFFMT effFmt = overwriteInfo.hasFormatOverwrite ? (Latte::E_GX2SURFFMT)overwriteInfo.format : format;
		fi = GetFormatInfo(effFmt, isDepth);
		isDepthOrUnfilterable = (fi.kind == FormatInfo::Kind::Depth || !IsFilterableFormatStatic(fi.format));
	}
	~WebGPUTexture() override;
	void AllocateOnHost() override;
	LatteTextureView* CreateView(Latte::E_DIM dim, Latte::E_GX2SURFFMT format, sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount) override;
};

class WebGPUTextureView : public LatteTextureView
{
  public:
	WebGPUTextureView(LatteTexture* texture, Latte::E_DIM dim, Latte::E_GX2SURFFMT format, sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount)
		: LatteTextureView(texture, firstMip, mipCount, firstSlice, sliceCount, dim, format) {}
	~WebGPUTextureView() override
	{
		s_deadViewsSinceFlush += (uint32)m_views.size();
		for (auto& it : m_views)
			wgpuTextureViewRelease(it.second.view);
		if (m_rtView)
			wgpuTextureViewRelease(m_rtView);
	}
	WGPUTextureView GetSampleView(WGPUTextureViewDimension viewDim, uint32 swizzleWord, WGPUTexture altTex = nullptr, uint64* outUid = nullptr);
	inline WGPUTextureView GetSampleViewFast(WGPUTextureViewDimension viewDim, uint32 swizzleWord, bool hasSwizzle, uint64* outUid)
	{
		uint64 key = ((uint64)viewDim << 32) | (hasSwizzle ? (swizzleWord & 0x0FFF0000u) : 0u);
		if (key == m_lastViewKey[0] && m_lastView[0])
		{
			m_lastViewLru = 1;
			if (outUid)
				*outUid = m_lastViewUid[0];
			return m_lastView[0];
		}
		if (key == m_lastViewKey[1] && m_lastView[1])
		{
			m_lastViewLru = 0;
			if (outUid)
				*outUid = m_lastViewUid[1];
			return m_lastView[1];
		}
		return GetSampleView(viewDim, swizzleWord, nullptr, outUid);
	}
	WGPUTextureView GetRenderTargetView();
	uint32 GetRenderTargetDepthSlice() const { return m_rtDepthSlice; }

  private:
	uint64 m_lastViewKey[2] = {~0ull, ~0ull};
	WGPUTextureView m_lastView[2] = {nullptr, nullptr};
	uint64 m_lastViewUid[2] = {0, 0};
	uint8 m_lastViewLru = 0;
	std::unordered_map<uint64, ViewHandle> m_views;
	WGPUTextureView m_rtView = nullptr;
	uint32 m_rtDepthSlice = 0; // for 3D render targets
};

class WebGPUFBO : public LatteCachedFBO
{
  public:
	WebGPUFBO(uint64 key) : LatteCachedFBO(key) {}
};

static std::mutex s_psovrMutex;
static std::string s_psovrRuntime;
static bool s_psovrRuntimeSet = false;
static std::atomic<uint32> s_psovrGen{0};
static std::string GetPsOverrideSpec()
{
	std::lock_guard<std::mutex> lock(s_psovrMutex);
	if (s_psovrRuntimeSet)
		return s_psovrRuntime;
	const char* e = getenv("CEMU_WEB_PSOVR");
	return e ? e : "";
}
static char s_psovrBuf[65536];
extern "C" EMSCRIPTEN_KEEPALIVE char* cemu_web_debug_psovr_buf() { return s_psovrBuf; } // JS writes the spec here (no malloc export)
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_debug_set_psovr(const char* spec)
{
	{
		std::lock_guard<std::mutex> lock(s_psovrMutex);
		s_psovrRuntime = spec ? spec : "";
		s_psovrRuntimeSet = true;
	}
	s_psovrGen++;
}

// debug: replaces the fragment output of pixel shaders. spec: "<hash hex>|<wgsl cond>|<wgsl expr>", several separated
// by ";;". The expression may use the registers of main_1 (R0f...) and dbgFC (the fragment position).
// Chrome's D3D12 backend on Intel Xe-LPG passes wrong varyings to pixel shaders that leave some input components
// unread: Smash Bros characters turned green (the fragment's own math was right, the interpolated sem142 term was
// not), and the result changed with unrelated edits that let the compiler drop other reads. Reading every
// component of every float input fixes it, so the first color output gets a negligible 1e-30 * sum(inputs).
// Turned off with CEMU_WEB_NO_KEEPINPUTS.
static const bool s_keepFsInputs = getenv("CEMU_WEB_NO_KEEPINPUTS") == nullptr;
static const bool s_noSrgbOut = getenv("CEMU_WEB_NO_SRGB_OUT") != nullptr;
static const bool s_noFusedGS = getenv("CEMU_WEB_NO_FUSED_GS") != nullptr;
static void KeepFragmentInputsLive(std::string& wgsl)
{
	const size_t st = wgsl.find("struct FragmentOutput");
	if (st == std::string::npos)
		return;
	const size_t se = wgsl.find('}', st);
	const size_t l0 = wgsl.find("@location(", st);
	const size_t c0 = l0 == std::string::npos ? std::string::npos : std::min(wgsl.find(',', l0), se);
	if (l0 == std::string::npos || l0 > se || wgsl.find(": vec4<f32>", l0) > c0)
		return; // the first output is not a float vec4
	const size_t m = wgsl.find("\nfn main(");
	const size_t me = m == std::string::npos ? m : wgsl.find(") -> FragmentOutput", m);
	if (me == std::string::npos)
		return;
	std::string bits;
	for (size_t p = m; (p = wgsl.find("@location(", p)) != std::string::npos && p < me; p++)
	{
		const size_t c = wgsl.find(':', p);
		const size_t ne = wgsl.find_first_of(",)", c); // end of the type (the closing paren of @location comes before ':')
		if (c == std::string::npos || c > me)
			break;
		size_t ns = wgsl.rfind(' ', c);
		std::string name = wgsl.substr(ns + 1, c - ns - 1);
		std::string type = wgsl.substr(c + 2, (ne > me ? me : ne) - c - 2);
		if (type != "vec4<f32>")
			continue;
		if (!bits.empty())
			bits += " ^ ";
		bits += "bitcast<vec4<u32>>(" + name + ")";
	}
	if (bits.empty())
		return;
	const size_t r = wgsl.find("return FragmentOutput(", me);
	if (r == std::string::npos)
		return;
	const size_t a0 = r + 22;
	const size_t a1 = wgsl.find_first_of(",)", a0);
	if (a1 == std::string::npos)
		return;
	const std::string arg = wgsl.substr(a0, a1 - a0);
	// XOR raw bit patterns and mask to bit 0 so every varying lane remains data-dependent
	// without ever propagating NaN/Inf from unused varying lanes (e.g. SM3DW title bloom black box).
	wgsl.replace(a0, a1 - a0, "(" + arg + " + vec4<f32>((" + bits + ") & vec4<u32>(1u)) * 1e-30f)");
}

// WebGPU has no geometry shaders. Games mostly use them to expand a point into a quad (particles, sprites):
// "layout(points) in; layout(triangle_strip, max_vertices = 4) out;" with four EmitVertex() and no loops.
// Such a pair is fused into one vertex shader that is drawn as 6 vertices per instance, instance = input point:
// the VS part runs for point gl_InstanceIndex (its vertex attributes step per instance), the GS part runs
// up to the requested corner and returns at that EmitVertex() with the outputs of that vertex in place.
// GS uniform bindings move to group 0 at binding FUSED_GS_BINDING_BASE + original binding.
static constexpr uint32 FUSED_GS_BINDING_BASE = 100;
static size_t FindStr(const std::string& s, const char* what, size_t from = 0) { return s.find(what, from); }
static void ReplaceAllIn(std::string& s, const std::string& a, const std::string& b, size_t from = 0)
{
	for (size_t p = s.find(a, from); p != std::string::npos; p = s.find(a, p + b.size()))
		s.replace(p, a.size(), b);
}
static bool IsIdentChar(char c) { return isalnum((unsigned char)c) || c == '_'; }
static void ReplaceIdent(std::string& s, const std::string& a, const std::string& b, size_t from = 0)
{
	for (size_t p = s.find(a, from); p != std::string::npos; p = s.find(a, p))
	{
		bool l = p == 0 || !IsIdentChar(s[p - 1]);
		bool r = p + a.size() >= s.size() || !IsIdentChar(s[p + a.size()]);
		if (l && r)
		{
			s.replace(p, a.size(), b);
			p += b.size();
		}
		else
			p += a.size();
	}
}
static bool BuildFusedGsGlsl(std::string vs, std::string gs, std::string& out, std::string& why)
{
	ReplaceAllIn(vs, "\r", "");
	ReplaceAllIn(gs, "\r", "");
	if (gs.find("layout(points) in;") == std::string::npos) { why = "input not points"; return false; }
	if (gs.find("layout (triangle_strip, max_vertices=4) out;") == std::string::npos) { why = "output not a 4 vertex strip"; return false; }
	const size_t gm = gs.find("\nvoid main()\n{");
	const size_t vm = vs.find("\nvoid main()\n{");
	if (gm == std::string::npos || vm == std::string::npos) { why = "no main"; return false; }
	std::string gbody = gs.substr(gm + 14);
	const size_t lastBrace = gbody.rfind('}');
	if (lastBrace == std::string::npos) { why = "bad main"; return false; }
	gbody = gbody.substr(0, lastBrace);
	for (const char* bad : {"for(", "for (", "while(", "while (", "gl_in", "gl_PrimitiveIDIn", "gl_InvocationID", "v2g[1]", "v2g[2]", "texture", "goto", "switch"})
		if (gbody.find(bad) != std::string::npos) { why = std::string("GS body uses ") + bad; return false; }
	int emits = 0;
	for (size_t p = 0; (p = gbody.find("EmitVertex();", p)) != std::string::npos; p += 13)
		emits++;
	if (emits != 4) { why = fmt::format("{} EmitVertex", emits); return false; }
	auto countStr = [](const std::string& s, const char* w) { int n = 0; for (size_t p = 0; (p = s.find(w, p)) != std::string::npos; p++) n++; return n; };
	if (countStr(gs, "UNIFORM_BUFFER_LAYOUT(") > 2 || countStr(gs, "TEXTURE_LAYOUT(") > 2) { why = "GS uses uniform buffers or textures"; return false; }
	// GS uniform block (Vulkan branch): "layout(set = 2, binding = N) uniform ufBlock\n{\n...members...\n};"
	std::string gsDecl;
	std::vector<std::string> renamed;
	if (size_t ub = gs.find("layout(set = 2, binding = "); ub != std::string::npos && ub < gm)
	{
		uint32 binding = (uint32)atoi(gs.c_str() + ub + 26);
		size_t ob = gs.find("{\n", ub), cb = gs.find("};", ub);
		if (ob == std::string::npos || cb == std::string::npos || cb < ob) { why = "GS uniform block"; return false; }
		std::string members = gs.substr(ob + 2, cb - ob - 2);
		ReplaceAllIn(members, "uniform ", "");
		// members that could collide with the VS block get a GS suffix
		for (size_t p = 0; p < members.size();)
		{
			size_t e = members.find('\n', p);
			if (e == std::string::npos) e = members.size();
			std::string line = members.substr(p, e - p);
			size_t semi = line.find(';');
			if (semi != std::string::npos)
			{
				size_t ne = line.find('[');
				if (ne == std::string::npos || ne > semi) ne = semi;
				size_t ns = line.rfind(' ', ne);
				std::string name = line.substr(ns + 1, ne - ns - 1);
				if (name.find("GS") == std::string::npos)
					renamed.push_back(name);
			}
			p = e + 1;
		}
		for (auto& n : renamed)
			ReplaceIdent(members, n, n + "_fgs");
		gsDecl += fmt::format("layout(set = 0, binding = {}, std140) uniform ufBlockFusedGS\n{{\n{}}};\n", FUSED_GS_BINDING_BASE + binding, members);
	}
	// GS outputs (the pixel shader inputs)
	for (size_t p = 0; (p = gs.find("layout(location = ", p)) != std::string::npos && p < gm; p++)
	{
		size_t e = gs.find('\n', p);
		std::string line = gs.substr(p, e - p);
		if (line.find(") out ") == std::string::npos)
			continue;
		gsDecl += line + "\n";
	}
	// GS helper functions the VS does not define (clampFI32, mul_nonIEEE, ...): top level "type name(...)\n{ ... }" blocks
	{
		size_t region = gs.rfind(";\n", gm);
		size_t declEnd = gs.find("passG2PParameter");
		size_t p = gs.find("\n", gs.rfind("out vec4 passG2PParameter", gm));
		if (declEnd == std::string::npos || p == std::string::npos)
			p = region;
		while (p != std::string::npos && p < gm)
		{
			size_t ls = p + 1;
			size_t le = gs.find('\n', ls);
			if (le == std::string::npos || ls >= gm)
				break;
			std::string sig = gs.substr(ls, le - ls);
			size_t paren = sig.find('(');
			if (paren != std::string::npos && (sig.find(';') == std::string::npos || sig.find('{') != std::string::npos) && sig.rfind("#", 0) != 0 && sig.rfind("layout", 0) != 0)
			{
				// function: find its brace-balanced body
				size_t ob = gs.find('{', ls);
				if (ob == std::string::npos || ob > gm)
					break;
				int depth = 0;
				size_t q = ob;
				for (; q < gs.size(); q++)
				{
					if (gs[q] == '{') depth++;
					else if (gs[q] == '}' && --depth == 0) break;
				}
				size_t ns = sig.rfind(' ', paren);
				std::string name = sig.substr(ns == std::string::npos ? 0 : ns + 1, paren - (ns == std::string::npos ? 0 : ns + 1));
				std::string fn = gs.substr(ls, q + 1 - ls);
				bool vsHas = false;
				for (size_t f = vs.find(name + "("); f != std::string::npos; f = vs.find(name + "(", f + 1))
				{
					size_t lineStart = vs.rfind('\n', f);
					std::string vline = vs.substr(lineStart + 1, f - lineStart - 1);
					if (vline.find('=') == std::string::npos && vline.find("return") == std::string::npos && vline.find(' ') != std::string::npos && f < vm)
						vsHas = true;
				}
				if (!vsHas)
					gsDecl += fn + "\n";
				p = gs.find('\n', q);
				continue;
			}
			p = le;
		}
	}
	// VS: ring outputs become a global struct, main becomes cemu_vs_main
	size_t ob = vs.find("V2G_LAYOUT out Vertex");
	size_t cb = ob == std::string::npos ? ob : vs.find("}v2g;", ob);
	if (cb == std::string::npos) { why = "VS has no v2g block"; return false; }
	std::string vmembers = vs.substr(vs.find('{', ob) + 1, cb - vs.find('{', ob) - 1);
	vs.replace(ob, cb + 5 - ob, "struct CemuV2G\n{" + vmembers + "};\nCemuV2G v2g;\nint cemu_pointIndex;");
	size_t vm2 = vs.find("\nvoid main()\n{");
	std::string vsHead = vs.substr(0, vm2);
	std::string vsMain = vs.substr(vm2);
	vsMain.replace(0, 12, "\nvoid cemu_vs_main()");
	for (const char* id : {"gl_VertexID", "gl_VertexIndex"})
		ReplaceIdent(vsMain, id, "cemu_pointIndex");
	for (const char* id : {"gl_InstanceID", "gl_InstanceIndex"})
		ReplaceIdent(vsMain, id, "0");
	// GS body
	ReplaceAllIn(gbody, "v2g[0].", "v2g.");
	ReplaceAllIn(gbody, "EmitVertex();", "if (cemu_emitIdx++ == cemu_corner) return;");
	ReplaceAllIn(gbody, "EndPrimitive();", "");
	for (auto& n : renamed)
		ReplaceIdent(gbody, n, n + "_fgs");
	out = vsHead + "\n" + gsDecl + vsMain +
		  "\nvoid cemu_gs_main(int cemu_corner)\n{\nint cemu_emitIdx = 0;\n" + gbody + "}\n" +
		  "void main()\n{\ncemu_pointIndex = int(gl_InstanceIndex);\ncemu_vs_main();\n"
		  "int c = int(gl_VertexIndex);\nint corner = c < 3 ? c : (c == 3 ? 2 : (c == 4 ? 1 : 3));\n" // strip 0123 -> triangles 012, 213
		  "cemu_gs_main(corner);\n}\n";
	return true;
}

static void ApplyPsOverride(std::string& wgsl, uint64 baseHash, const std::string& all)
{
	for (size_t s0 = 0; s0 < all.size();)
	{
		size_t s1 = all.find(";;", s0);
		if (s1 == std::string::npos)
			s1 = all.size();
		std::string o = all.substr(s0, s1 - s0);
		s0 = s1 + 2;
		size_t c = o.find('|'), c2 = c == std::string::npos ? c : o.find('|', c + 1);
		if (c2 == std::string::npos || strtoull(o.substr(0, c).c_str(), nullptr, 16) != baseHash)
			continue;
		const std::string cond = o.substr(c + 1, c2 - c - 1), expr = o.substr(c2 + 1);
		size_t r = wgsl.rfind("passPixelColor0_ = ");
		size_t e = r == std::string::npos ? r : wgsl.find(";\n", r);
		size_t m = wgsl.find("fn main(");
		size_t me = m == std::string::npos ? m : wgsl.find(") -> FragmentOutput", m);
		size_t call = m == std::string::npos ? m : wgsl.find("main_1();", m);
		if (e == std::string::npos || me == std::string::npos || call == std::string::npos || r > m)
			continue;
		std::string sig = wgsl.substr(m, me - m);
		std::string fc = "FC";
		size_t bp = sig.find("@builtin(position) ");
		if (bp != std::string::npos)
		{
			size_t ns = bp + 19;
			fc = sig.substr(ns, sig.find(':', ns) - ns);
		}
		// edit from the end so earlier offsets stay valid
		wgsl.insert(call, "dbgFC = " + fc + ";\n    ");
		if (bp == std::string::npos)
			wgsl.insert(me, ", @builtin(position) FC: vec4<f32>");
		const std::string orig = wgsl.substr(r + 19, e - (r + 19));
		wgsl.replace(r, e - r, "passPixelColor0_ = select(" + orig + ", " + expr + ", " + cond + ")");
		size_t d = wgsl.find('\n');
		wgsl.insert(d + 1, "var<private> dbgFC: vec4<f32>;\n");
		printf("[WebGPU] debug PS override applied to %016llx\n", (unsigned long long)baseHash);
	}
}

class WebGPUShader : public RendererShader
{
  public:
	WebGPUShader(ShaderType type, uint64 baseHash, uint64 auxHash, bool isGameShader, bool isGfxPack)
		: RendererShader(type, baseHash, auxHash, isGameShader, isGfxPack) {}
	~WebGPUShader() override
	{
		if (cachedUniformOnlyBG)
			wgpuBindGroupRelease(cachedUniformOnlyBG);
		if (module)
			wgpuShaderModuleRelease(module);
		for (auto& v : variants)
			wgpuShaderModuleRelease(v.second);
	}
	void PreponeCompilation(bool) override {}
	bool IsCompiled() override { return true; }
	bool WaitForCompiled() override { return true; }
	WGPUShaderModule module = nullptr;
	std::vector<WgslBinding> bindings;
	char outputKind[8] = {0,0,0,0,0,0,0,0}; // fragment outputs: 0 none, 'f' float, 'u' uint, 'i' sint
	// PS only: zlib-compressed clean WGSL before KeepFragmentInputsLive/psovr (~6-8x smaller in Wasm host heap)
	std::vector<uint8> wgslBaseZ;
	uint32 wgslBaseSize = 0;
	uint64 wgslHash = 0; // hash of currently compiled module WGSL (avoids retaining duplicate wgsl copy)
	uint32 ovrGen = 0;
	bool HasWgslBase() const { return wgslBaseSize > 0; }
	void SetWgslBase(const std::string& s)
	{
		wgslBaseSize = (uint32)s.size();
		if (s.empty())
		{
			std::vector<uint8>().swap(wgslBaseZ);
			return;
		}
		uLongf bound = compressBound((uLong)s.size());
		std::vector<uint8> tmp(bound);
		if (compress2(tmp.data(), &bound, (const Bytef*)s.data(), (uLong)s.size(), Z_BEST_SPEED) == Z_OK && bound < s.size())
		{
			wgslBaseZ.assign(tmp.begin(), tmp.begin() + bound);
		}
		else
		{
			// fallback: store uncompressed if incompressible (signaled by wgslBaseZ.size() == wgslBaseSize)
			wgslBaseZ.assign((const uint8*)s.data(), (const uint8*)s.data() + s.size());
		}
	}
	std::string GetWgslBase() const
	{
		if (wgslBaseSize == 0)
			return {};
		if (wgslBaseZ.size() == wgslBaseSize)
			return std::string((const char*)wgslBaseZ.data(), wgslBaseSize);
		std::string out(wgslBaseSize, '\0');
		uLongf dstLen = wgslBaseSize;
		if (uncompress((Bytef*)out.data(), &dstLen, wgslBaseZ.data(), (uLong)wgslBaseZ.size()) != Z_OK)
			return {};
		out.resize(dstLen);
		return out;
	}
	uint64 BaseHash() const { return m_baseHash; }
	uint32 ioMask = 0; // VS: output locations, PS: input locations
	uint32 inAttrMask = 0; // VS: input @location(N) mask
	char inAttrKind[32] = {}; // VS: per-location scalar kind ('u', 'i', 'f')
	// streamout (VS only): per buffer: index, stride (bytes), first 16 byte group in the xfb texel row, group count
	struct XfbBuf
	{
		uint32 buffer, stride, texelOffset, groups, words; // words: ints written per vertex
		uint32 writeMask[4]; // words the shader actually exports; the others keep the buffer contents (e.g. vertex colors between skinned attributes)
	};
	std::vector<XfbBuf> xfb;
	uint32 xfbT = 0; // total 16 byte groups per vertex
	std::unordered_map<uint64, WGPUShaderModule> variants; // PS variants (key: removed input mask | output conversion mask << 32)
	uint32 uid = 0;
	std::string glsl; // GS, and VS that feed a GS: source kept to build the fused VS+GS shader
	uint32 gsBindingBase = 0; // fused VS+GS: bindings >= this belong to the geometry shader

	// Precomputed binding metadata (populated once per shader) to eliminate per-draw loops and lookups
	struct PreparedBinding
	{
		uint32 bi;
		uint32 binding;
		BindKind kind;
		WGPUTextureSampleType sampleType;
		WGPUTextureViewDimension viewDim;
		sint8 uboIndex;       // >= 0: UBO slot; -1: uniformVars; -2: fused GS uniformVars; -3: none
		uint32 uboMaxSize;    // from shader->list_quickBufferList (0 = unclamped)
		sint8 relUnit;        // relative texture unit (-1 if invalid)
		sint8 pairedTexBi;    // index into bindings for sampler's paired texture (-1 if none)
		sint8 samplerIndex;   // precomputed Latte sampler register index (0..63, or -1 if none/out-of-range)
		bool isDyn;
		bool pairedNonFilter; // paired texture sampleType != Float
	};
	struct FloatTexBinding
	{
		uint8 bi;
		sint8 relUnit;
	};
	struct DynUniformSlot
	{
		uint32 dynPos;     // index in sorted DynOffsets::offset[]
		uint32 binding;
		sint8 uboIndex;    // -1: uniformVars; >= 0: UBO bank index
		uint32 uboMaxSize;
	};
	const LatteDecompilerShader* preparedShader = nullptr;
	uint32 preparedGroup = ~0u;
	std::vector<PreparedBinding> prepared;
	std::vector<FloatTexBinding> floatTexes; // compact list of float texture bindings for O(k) GetDepthAsFloatMask
	std::vector<DynUniformSlot> dynUniforms; // dynamic uniform slots for fast incremental draw-pass updates
	bool hasFloatTex = false;
	bool hasTexOrSampler = false;
	bool allUniformsDyn = true;
	uint32 remappedUboMask = 0;
	WGPUBindGroupLayout cachedBGL0 = nullptr; // fast path for depthMask == 0
	uint32 cachedBGLDepthMask = ~0u;
	WGPUBindGroupLayout cachedBGLDepth = nullptr; // fast path for non-zero depthMask
	WGPUBindGroup cachedUniformOnlyBG = nullptr; // permanent bind group for texture-less all-dynamic-uniform shaders
};

struct WebGPUOccBatch
{
	WGPUQuerySet querySet = nullptr;
	WGPUBuffer resolveBuf = nullptr;
	WGPUBuffer readBuf = nullptr;
	WGPUFuture future{};
	uint32 used = 0;
	uint32 refCount = 0;
	bool submitted = false;
	bool mapping = false;
	bool mapOk = false;
	bool ready = false;
	bool failed = false;
	std::vector<uint64> results;
};

class WebGPUQuery : public LatteQueryObject
{
  public:
	struct SpanRef
	{
		WebGPUOccBatch* batch = nullptr;
		uint32 slot = 0;
	};
	std::vector<SpanRef> spans;
	bool active = false;

	~WebGPUQuery();
	bool getResult(uint64& numSamplesPassed) override;
	void begin() override;
	void end() override;
};

class WebGPUReadback : public LatteTextureReadbackInfo
{
  public:
	WebGPUReadback(LatteTextureView* view);
	~WebGPUReadback() override;
	void StartTransfer() override;
	bool IsFinished() override;
	void ForceFinish() override;
	uint8* GetData() override { return m_data.data(); }
	void RequestMap();
	uint64 m_serial = 0;

  private:
	void Collect();
	std::vector<uint8> m_data;
	WGPUBuffer m_buf = nullptr;
	uint64 m_bufCap = 0;
	WGPUFuture m_future{};
	uint32 m_bufRowPitch = 0;
	uint32 m_rows = 0;
	bool m_active = false; // copy was recorded and data is pending
	bool m_mapRequested = false;
	bool m_mapOk = false;
};

// readbacks whose copy is recorded but not yet submitted. Their buffers are mapped right after the submit:
// requesting the map only when the readback reached the front of Cemu's queue mapped about one per vsync,
// the backlog grew without bound and the next IT_HLE_SYNC_ASYNC_OPERATIONS force-waited thousands of them
static std::vector<WebGPUReadback*> g_rbPendingMap;
static void WebGPUReadback_MapSubmitted(uint64 submittedSerial)
{
	size_t keep = 0;
	for (WebGPUReadback* rb : g_rbPendingMap)
	{
		if (rb->m_serial < submittedSerial)
			rb->RequestMap();
		else
			g_rbPendingMap[keep++] = rb;
	}
	g_rbPendingMap.resize(keep);
}

// ------------------------------------------------------------------------------------ renderer

class WebGPURenderer final : public Renderer
{
  public:
	WebGPURenderer() : Renderer(RendererAPI::Vulkan) { m_selectedDeviceName = "WebGPU"; s_wgr = this; }
	~WebGPURenderer() override
	{
		CloseWgslCache();
		ReleaseOccBatches();
		if (m_encoder)
		{
			wgpuCommandEncoderRelease(m_encoder);
			m_encoder = nullptr;
		}
		FlushPendingDestroys();
		for (auto& rb : m_rbBufPool)
		{
			wgpuBufferDestroy(rb.buf);
			wgpuBufferRelease(rb.buf);
		}
		m_rbBufPool.clear();
		g_rbPendingMap.clear();
		for (int i = 0; i < MAX_INFLIGHT_FRAMES; i++)
			m_frameDoneValid[i] = false;
		if (m_padSurface)
		{
			wgpuSurfaceUnconfigure(m_padSurface);
			wgpuSurfaceRelease(m_padSurface);
			m_padSurface = nullptr;
		}
		if (m_surface)
		{
			wgpuSurfaceUnconfigure(m_surface);
			wgpuSurfaceRelease(m_surface);
			m_surface = nullptr;
		}
		if (m_queue)
		{
			wgpuQueueRelease(m_queue);
			m_queue = nullptr;
		}
		if (m_device)
		{
			wgpuDeviceDestroy(m_device);
			wgpuDeviceRelease(m_device);
			m_device = nullptr;
		}
		if (m_adapter)
		{
			wgpuAdapterRelease(m_adapter);
			m_adapter = nullptr;
		}
		if (m_instance)
		{
			wgpuInstanceRelease(m_instance);
			m_instance = nullptr;
		}
		if (s_wgr == this)
			s_wgr = nullptr;
	}

	WGPUInstance m_instance = nullptr;
	WGPUAdapter m_adapter = nullptr;
	WGPUDevice m_device = nullptr;
	WGPUQueue m_queue = nullptr;
	WGPUSurface m_surface = nullptr;
	WGPUSurface m_padSurface = nullptr;
	uint32 m_surfaceW = 1280, m_surfaceH = 720;
	uint32 m_padSurfaceW = 854, m_padSurfaceH = 480;
	WGPUTextureFormat m_surfaceFormat = WGPUTextureFormat_BGRA8Unorm;
	bool m_hasSwizzle = false;
	bool m_hasDepthClipControl = false;
	bool m_hasBC = false;
	bool m_hasBC3D = false; // BC formats in 3D textures (BotW BC4 volume textures)
	bool m_hasF32Filter = false;
	uint32 m_dynUniformQuota = 4, m_dynStorageQuota = 2; // per stage (VS and PS layouts share the pipeline limit)

	// command recording
	WGPUCommandEncoder m_encoder = nullptr;
	uint64 m_submitSerial = 1; // incremented on each submit of m_encoder
	WGPURenderPassEncoder m_pass = nullptr;
	bool m_fastPass = false; // true when active FBO render pass lives directly in JS self._wgrCurPass (zero WGPU handle alloc)
	inline bool HasPass() const { return m_fastPass || m_pass != nullptr; }
	uint64 m_passSerial = 0;
	uint64 m_statLastPassSerial = 0, m_statProxyPasses = 0, m_statFboPasses = 0;
	std::unordered_set<uint64> m_loggedProxyMismatches;
	double m_tReadbackWait = 0; // ms per report interval spent blocked in WebGPUReadback::ForceFinish
	uint32 m_readbackForced = 0;
	struct PassStateCache
	{
		uint64 serial = ~0ull;
		WGPURenderPipeline pipeline;
		WGPUBindGroup bg[2];
		uint32 dynCount[2];
		uint32 dyn[2][16];
		WGPUBuffer vb[16];
		uint64 vbOff[16], vbSize[16];
		WGPUBuffer ib;
		WGPUIndexFormat ibFmt;
		uint64 ibOff;
		float vp[6];
		sint32 sc[4];
		uint32 stencil;
		uint32 blendRegs[4];
	} m_ps;
	uint32 m_stateSkipped = 0;
	void PSCheck()
	{
		if (m_ps.serial == m_passSerial)
			return;
		memset(&m_ps, 0, sizeof(m_ps));
		m_ps.serial = m_passSerial;
		m_ps.stencil = 0xFFFFFFFF;
		m_ps.vp[2] = -1.0f;
		m_ps.sc[2] = -1;
		m_ps.blendRegs[0] = 0xDEADBEEFu;
		m_ps.blendRegs[1] = 0xDEADBEEFu;
	}
	static constexpr uint32 PASS_CMD_CAP = 16384;
	uint32 m_passCmdBuf[PASS_CMD_CAP];
	uint32 m_passCmdCount = 0;

	inline void FlushPassCmds(bool endPass = false)
	{
		if (m_fastPass)
		{
			if (m_passCmdCount > 0 || endPass)
			{
				double t0 = WgrNow();
				wgr_flush_pass_cmds(nullptr, m_passCmdBuf, m_passCmdCount, endPass ? 1 : 0);
				m_tPassFlush += WgrNow() - t0;
				m_passCmdCount = 0;
				if (endPass)
					m_fastPass = false;
			}
			return;
		}
		if (m_passCmdCount > 0)
		{
			if (m_pass)
			{
				double t0 = WgrNow();
				wgr_flush_pass_cmds(m_pass, m_passCmdBuf, m_passCmdCount, endPass ? 1 : 0);
				m_tPassFlush += WgrNow() - t0;
			}
			m_passCmdCount = 0;
		}
		else if (endPass && m_pass)
		{
			wgpuRenderPassEncoderEnd(m_pass);
		}
	}
	inline void EnsurePassCmdSpace(uint32 words)
	{
		if (m_passCmdCount + words > PASS_CMD_CAP) [[unlikely]]
			FlushPassCmds();
	}

	void PSSetPipeline(WGPURenderPipeline p)
	{
		if (m_ps.pipeline == p) { m_stateSkipped++; return; }
		m_ps.pipeline = p;
		EnsurePassCmdSpace(2);
		uint32* o = m_passCmdBuf + m_passCmdCount;
		o[0] = 1u;
		o[1] = (uint32)(uintptr_t)p;
		m_passCmdCount += 2;
	}
	void PSSetBindGroup(uint32 i, WGPUBindGroup bg, uint32 n, const uint32* offs)
	{
		if (m_ps.bg[i] == bg && m_ps.dynCount[i] == n && (n == 0 || memcmp(m_ps.dyn[i], offs, n * 4) == 0)) { m_stateSkipped++; return; }
		m_ps.bg[i] = bg;
		m_ps.dynCount[i] = n;
		if (n)
			memcpy(m_ps.dyn[i], offs, n * 4);
		EnsurePassCmdSpace(4 + n);
		uint32* o = m_passCmdBuf + m_passCmdCount;
		o[0] = 2u;
		o[1] = i;
		o[2] = (uint32)(uintptr_t)bg;
		o[3] = n;
		if (n)
			memcpy(o + 4, offs, n * 4);
		m_passCmdCount += 4 + n;
	}
	bool PSSetVertexBuffer(uint32 slot, WGPUBuffer b, uint64 off, uint64 size)
	{
		if (slot < 16 && m_ps.vb[slot] == b && m_ps.vbOff[slot] == off && m_ps.vbSize[slot] == size) { m_stateSkipped++; return false; }
		if (slot < 16)
		{
			m_ps.vb[slot] = b;
			m_ps.vbOff[slot] = off;
			m_ps.vbSize[slot] = size;
		}
		EnsurePassCmdSpace(5);
		uint32* o = m_passCmdBuf + m_passCmdCount;
		o[0] = 3u;
		o[1] = slot;
		o[2] = (uint32)(uintptr_t)b;
		o[3] = (uint32)off;
		o[4] = (uint32)size;
		m_passCmdCount += 5;
		return true;
	}
	void PSSetIndexBuffer(WGPUBuffer b, WGPUIndexFormat f, uint64 off)
	{
		if (m_ps.ib == b && m_ps.ibFmt == f && m_ps.ibOff == off) { m_stateSkipped++; return; }
		m_ps.ib = b;
		m_ps.ibFmt = f;
		m_ps.ibOff = off;
		EnsurePassCmdSpace(4);
		uint32* o = m_passCmdBuf + m_passCmdCount;
		o[0] = 4u;
		o[1] = (uint32)(uintptr_t)b;
		o[2] = (f == WGPUIndexFormat_Uint32) ? 1u : 0u;
		o[3] = (uint32)off;
		m_passCmdCount += 4;
	}
	void PSSetViewport(float x, float y, float w, float h, float mn, float mx)
	{
		if (m_ps.vp[0] == x && m_ps.vp[1] == y && m_ps.vp[2] == w && m_ps.vp[3] == h && m_ps.vp[4] == mn && m_ps.vp[5] == mx) { m_stateSkipped++; return; }
		m_ps.vp[0] = x; m_ps.vp[1] = y; m_ps.vp[2] = w; m_ps.vp[3] = h; m_ps.vp[4] = mn; m_ps.vp[5] = mx;
		EnsurePassCmdSpace(7);
		uint32* o = m_passCmdBuf + m_passCmdCount;
		o[0] = 5u;
		memcpy(o + 1, m_ps.vp, 24);
		m_passCmdCount += 7;
	}
	void PSSetScissor(sint32 x, sint32 y, sint32 w, sint32 h)
	{
		if (m_ps.sc[0] == x && m_ps.sc[1] == y && m_ps.sc[2] == w && m_ps.sc[3] == h) { m_stateSkipped++; return; }
		m_ps.sc[0] = x; m_ps.sc[1] = y; m_ps.sc[2] = w; m_ps.sc[3] = h;
		EnsurePassCmdSpace(5);
		uint32* o = m_passCmdBuf + m_passCmdCount;
		o[0] = 6u;
		o[1] = (uint32)x; o[2] = (uint32)y; o[3] = (uint32)w; o[4] = (uint32)h;
		m_passCmdCount += 5;
	}
	void PSSetStencilRef(uint32 r)
	{
		if (m_ps.stencil == r) { m_stateSkipped++; return; }
		m_ps.stencil = r;
		EnsurePassCmdSpace(2);
		uint32* o = m_passCmdBuf + m_passCmdCount;
		o[0] = 7u;
		o[1] = r;
		m_passCmdCount += 2;
	}
	void PSSetBlendRegs(const uint32* regs4)
	{
		if (m_ps.blendRegs[0] == regs4[0] && m_ps.blendRegs[1] == regs4[1] && m_ps.blendRegs[2] == regs4[2] && m_ps.blendRegs[3] == regs4[3]) { m_stateSkipped++; return; }
		m_ps.blendRegs[0] = regs4[0]; m_ps.blendRegs[1] = regs4[1]; m_ps.blendRegs[2] = regs4[2]; m_ps.blendRegs[3] = regs4[3];
		EnsurePassCmdSpace(5);
		uint32* o = m_passCmdBuf + m_passCmdCount;
		o[0] = 8u;
		o[1] = regs4[0]; o[2] = regs4[1]; o[3] = regs4[2]; o[4] = regs4[3];
		m_passCmdCount += 5;
	}
	inline void PSDrawIndexed(uint32 indexCount, uint32 instanceCount, uint32 firstIndex, sint32 baseVertex, uint32 firstInstance)
	{
		EnsurePassCmdSpace(6);
		uint32* o = m_passCmdBuf + m_passCmdCount;
		o[0] = 9u;
		o[1] = indexCount;
		o[2] = instanceCount;
		o[3] = firstIndex;
		o[4] = (uint32)baseVertex;
		o[5] = firstInstance;
		m_passCmdCount += 6;
	}
	inline void PSDraw(uint32 vertexCount, uint32 instanceCount, uint32 firstVertex, uint32 firstInstance)
	{
		EnsurePassCmdSpace(5);
		uint32* o = m_passCmdBuf + m_passCmdCount;
		o[0] = 10u;
		o[1] = vertexCount;
		o[2] = instanceCount;
		o[3] = firstVertex;
		o[4] = firstInstance;
		m_passCmdCount += 5;
	}
	WebGPUFBO* m_boundFBO = nullptr;
	uint32 m_boundFboGen = 1;
	uint64 m_boundFboFormatHash = 0;
	uint8 m_boundFboAliasMask = 0;
	bool m_boundFboSmallOnly = false;
	WebGPUFBO* m_passFBO = nullptr;

	// buffers
	WGPUBuffer m_bufferCache = nullptr;
	uint32 m_bufferCacheSize = 0;
	WGPUBuffer m_uniformRing = nullptr;
	uint32 m_uniformRingPos = 0;
	WGPUBuffer m_stagingRing = nullptr;
	uint32 m_stagingRingPos = 0;
	static constexpr uint32 BC_UPLOAD_RING_SIZE = 4 * 1024 * 1024;
	WGPUBuffer m_bcUploadRing = nullptr;
	uint32 m_bcUploadRingPos = 0;
	WGPUBuffer m_indexRing = nullptr;
	uint32 m_indexRingPos = 0;
	uint32 m_uniformAlign = 256;

	// state
	struct VertexBinding
	{
		uint32 offset = 0;
		uint32 size = 0;
		uint32 stride = 0;
		bool valid = false;
	} m_vertexBindings[LATTE_MAX_VERTEX_BUFFERS];
	LatteTextureView* m_boundTextures[LATTE_NUM_MAX_TEX_UNITS * 3]{};
	float m_viewport[6]{0, 0, 1, 1, 0, 1};
	sint32 m_scissor[4]{0, 0, 1, 1};
	bool m_drawSequenceSkip = false;
	bool m_seqSynced = false;
	bool m_seqPipeValid = false;
	bool m_seqBgValid[2] = {false, false};
	bool m_seqBgHasFeedback[2] = {false, false};
	WebGPUShader* m_seqShader[2] = {nullptr, nullptr};
	WGPUBindGroup m_seqBg[2] = {nullptr, nullptr};
	uint32 m_seqDepthMask[2] = {0, 0};
	WGPURenderPipeline m_seqPipeline = nullptr;
	WGPUPrimitiveTopology m_seqTopology = WGPUPrimitiveTopology_Undefined;
	WGPUIndexFormat m_seqStripFormat = WGPUIndexFormat_Undefined;

	// frame output
	WGPUTexture m_frameTexture = nullptr;
	WGPUTextureView m_frameView = nullptr;
	WGPUTexture m_padFrameTexture = nullptr;
	WGPUTextureView m_padFrameView = nullptr;
	WGPURenderPipeline m_blitPipeline = nullptr;
	WGPURenderPipeline m_blitPipelineRGBA8 = nullptr; // screenshot capture target
	WGPUBuffer m_blitParamsBuf = nullptr;
	WGPUSampler m_blitSamplerLinear = nullptr;
	WGPUSampler m_blitSamplerNearest = nullptr;
	WGPUBindGroupLayout m_blitBGL = nullptr;
	WGPUTexture m_dummyTex2D[4]{}; // float, sint, uint, depth
	std::map<std::pair<int, int>, ViewHandle> m_dummyViews;

	// vertex buffer slot of a pipeline. Layouts WebGPU can not express (unaligned offsets / stride) are
	// repacked on the CPU from guest memory into the vertex ring at draw time.
	struct RepackAttr
	{
		uint32 srcOffset, dstOffset, size;
		uint8 compSize = 4; // for RECTS emulation: component size in bytes
		bool isFloat = false;
	};
	size_t m_maxVbSlots = 8; // clamped from adapterLimits.maxVertexBuffers (8..16)
	struct MergedSrc
	{
		uint32 bufferIndex;
		uint32 srcStride;
		std::vector<RepackAttr> repack;
	};
	struct SlotInfo
	{
		uint32 bufferIndex;
		uint32 srcStride;
		uint32 dstStride;
		bool instance;
		std::vector<RepackAttr> repack; // empty: bind the buffer cache directly
		std::vector<MergedSrc> merged; // non-empty: several guest buffers interleaved into this slot
		uint32 extraOffset = 0; // byte offset added when binding split out-of-stride attributes directly
		bool isZeroDummy = false; // bind m_zeroVB to satisfy VS inputs absent from fetchShader
	};
	struct CachedPipeline
	{
		WGPURenderPipeline pipeline = nullptr;
		std::vector<SlotInfo> slots;
	};

	// caches
	std::unordered_map<uint64, CachedPipeline> m_pipelines;
	sint32 m_pendingPipelines = 0;
	std::unordered_map<uint64, WGPUSampler> m_samplers;
	struct SamplerRegCacheEntry { uint32 w0 = 0, w1 = 0; WGPUSampler sampler = nullptr; };
	SamplerRegCacheEntry m_samplerRegCache[64][4];
	std::unordered_map<uint64, WGPUBindGroupLayout> m_bglCache;
	WGPUBindGroupLayout m_emptyBGL = nullptr;
	uint32 m_shaderUidCounter = 1;

	// stats
	uint64 m_swapCount = 0;
	uint64 m_drawCount = 0;
	uint64 m_submittedDraws = 0;
	std::vector<uint8> m_uploadBuffer;
	std::vector<uint8> m_uniformScratch;

	// ---------------------------------------------------------------- init
	void Initialize() override
	{
		Renderer::Initialize();
		WGPUInstanceFeatureName instFeatures[] = {WGPUInstanceFeatureName_TimedWaitAny};
		WGPUInstanceDescriptor idesc = WGPU_INSTANCE_DESCRIPTOR_INIT;
		idesc.requiredFeatureCount = 1;
		idesc.requiredFeatures = instFeatures;
		m_instance = wgpuCreateInstance(&idesc);

		WGPURequestAdapterOptions aopt = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
		if (const char* pp = getenv("CEMU_WEB_POWER_PREF"); pp && strcmp(pp, "low-power") == 0)
			aopt.powerPreference = WGPUPowerPreference_LowPower;
		else
			aopt.powerPreference = WGPUPowerPreference_HighPerformance;
		WGPURequestAdapterCallbackInfo acb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
		acb.mode = WGPUCallbackMode_WaitAnyOnly;
		acb.callback = [](WGPURequestAdapterStatus s, WGPUAdapter a, WGPUStringView msg, void* ud, void*) {
			*(WGPUAdapter*)ud = a;
			if (s != WGPURequestAdapterStatus_Success)
				fprintf(stderr, "[WebGPU] adapter request failed: %.*s\n", (int)msg.length, msg.data);
		};
		acb.userdata1 = &m_adapter;
		WGPUFutureWaitInfo wi = {wgpuInstanceRequestAdapter(m_instance, &aopt, acb), false};
		wgpuInstanceWaitAny(m_instance, 1, &wi, UINT64_MAX);
		if (!m_adapter)
		{
			fprintf(stderr, "[WebGPU] no adapter\n");
			return;
		}

		// Populate real GPU vendor & device name for Graphic Pack vendorFilter and UI info
		{
			WGPUAdapterInfo ainfo = WGPU_ADAPTER_INFO_INIT;
			if (wgpuAdapterGetInfo(m_adapter, &ainfo) == WGPUStatus_Success)
			{
				auto toStr = [](WGPUStringView sv) -> std::string {
					if (!sv.data || sv.length == 0) return {};
					return std::string(sv.data, sv.length == WGPU_STRLEN ? strlen(sv.data) : sv.length);
				};
				std::string vend = toStr(ainfo.vendor);
				std::string dev = toStr(ainfo.device);
				std::string desc = toStr(ainfo.description);
				std::string allLow = vend + " " + dev + " " + desc;
				for (char& c : allLow) c = (char)tolower((unsigned char)c);
				if (ainfo.vendorID == 0x10DE || allLow.find("nvidia") != std::string::npos)
					m_vendor = GfxVendor::Nvidia;
				else if (ainfo.vendorID == 0x1002 || allLow.find("amd") != std::string::npos || allLow.find("radeon") != std::string::npos)
					m_vendor = GfxVendor::AMD;
				else if (ainfo.vendorID == 0x8086 || allLow.find("intel") != std::string::npos)
					m_vendor = GfxVendor::Intel;
				else if (ainfo.vendorID == 0x106B || allLow.find("apple") != std::string::npos)
					m_vendor = GfxVendor::Apple;
				else if (allLow.find("mesa") != std::string::npos)
					m_vendor = GfxVendor::Mesa;
				if (!desc.empty()) m_selectedDeviceName = desc;
				else if (!dev.empty()) m_selectedDeviceName = vend.empty() ? dev : (vend + " " + dev);
				else if (!vend.empty()) m_selectedDeviceName = "WebGPU (" + vend + ")";
				printf("[WebGPU] adapter: %s (vendor=%d id=0x%x)\n", m_selectedDeviceName.c_str(), (int)m_vendor, ainfo.vendorID);
				wgpuAdapterInfoFreeMembers(ainfo);
			}
		}

		std::vector<WGPUFeatureName> features;
		auto tryFeature = [&](WGPUFeatureName f) {
			if (wgpuAdapterHasFeature(m_adapter, f))
			{
				features.push_back(f);
				return true;
			}
			return false;
		};
		m_hasBC = tryFeature(WGPUFeatureName_TextureCompressionBC);
		g_hasBC = m_hasBC;
		m_hasBC3D = m_hasBC && tryFeature(WGPUFeatureName_TextureCompressionBCSliced3D);
		g_hasD32S8 = tryFeature(WGPUFeatureName_Depth32FloatStencil8);
		m_hasF32Filter = tryFeature(WGPUFeatureName_Float32Filterable);
		s_hasF32Filter = m_hasF32Filter;
		g_hasF32Blend = tryFeature(WGPUFeatureName_Float32Blendable);
		g_snormRenderable = tryFeature(WGPUFeatureName_TextureFormatsTier1);
		printf("[WebGPU] texture-formats-tier1 (snorm/unorm16 render targets): %d\n", (int)g_snormRenderable);
		g_hasUnorm16 = g_snormRenderable || tryFeature(WGPUFeatureName_Unorm16TextureFormats);
		g_hasRG11B10Render = g_snormRenderable || tryFeature(WGPUFeatureName_RG11B10UfloatRenderable);
		m_hasSwizzle = tryFeature(WGPUFeatureName_TextureComponentSwizzle);
		g_hasDualSrcBlend = tryFeature(WGPUFeatureName_DualSourceBlending);
		m_hasDepthClipControl = tryFeature(WGPUFeatureName_DepthClipControl);

		WGPULimits adapterLimits = WGPU_LIMITS_INIT;
		wgpuAdapterGetLimits(m_adapter, &adapterLimits);
		WGPULimits limits = WGPU_LIMITS_INIT;
		limits.maxSampledTexturesPerShaderStage = std::min<uint32>(adapterLimits.maxSampledTexturesPerShaderStage, 32);
		limits.maxSamplersPerShaderStage = std::min<uint32>(adapterLimits.maxSamplersPerShaderStage, 32);
		limits.maxUniformBuffersPerShaderStage = std::min<uint32>(adapterLimits.maxUniformBuffersPerShaderStage, 16);
		limits.maxDynamicUniformBuffersPerPipelineLayout = adapterLimits.maxDynamicUniformBuffersPerPipelineLayout;
		limits.maxDynamicStorageBuffersPerPipelineLayout = adapterLimits.maxDynamicStorageBuffersPerPipelineLayout;
		m_dynUniformQuota = std::max<uint32>(1, adapterLimits.maxDynamicUniformBuffersPerPipelineLayout / 2);
		m_dynStorageQuota = adapterLimits.maxDynamicStorageBuffersPerPipelineLayout / 2;
		limits.maxBufferSize = adapterLimits.maxBufferSize;
		limits.maxStorageBufferBindingSize = adapterLimits.maxStorageBufferBindingSize;
		limits.maxInterStageShaderVariables = adapterLimits.maxInterStageShaderVariables;
		limits.maxColorAttachmentBytesPerSample = adapterLimits.maxColorAttachmentBytesPerSample;
		limits.maxVertexAttributes = adapterLimits.maxVertexAttributes;
		limits.maxVertexBuffers = adapterLimits.maxVertexBuffers;
		m_uniformAlign = std::max<uint32>(adapterLimits.minUniformBufferOffsetAlignment, 16);

		WGPUDeviceDescriptor ddesc = WGPU_DEVICE_DESCRIPTOR_INIT;
		ddesc.requiredFeatureCount = features.size();
		ddesc.requiredFeatures = features.data();
		ddesc.requiredLimits = &limits;
		ddesc.uncapturedErrorCallbackInfo.callback = [](const WGPUDevice*, WGPUErrorType type, WGPUStringView msg, void*, void*) {
			LogErr(fmt::format("error {}: {}", (int)type, std::string_view(msg.data, msg.length == WGPU_STRLEN ? strlen(msg.data) : msg.length)));
		};
		ddesc.deviceLostCallbackInfo.mode = WGPUCallbackMode_AllowSpontaneous;
		ddesc.deviceLostCallbackInfo.callback = [](const WGPUDevice*, WGPUDeviceLostReason reason, WGPUStringView msg, void*, void*) {
			fprintf(stderr, "[WebGPU] device lost (%d): %.*s\n", (int)reason, (int)(msg.length == WGPU_STRLEN ? strlen(msg.data) : msg.length), msg.data);
		};
		WGPURequestDeviceCallbackInfo dcb = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
		dcb.mode = WGPUCallbackMode_WaitAnyOnly;
		dcb.callback = [](WGPURequestDeviceStatus s, WGPUDevice d, WGPUStringView msg, void* ud, void*) {
			*(WGPUDevice*)ud = d;
			if (s != WGPURequestDeviceStatus_Success)
				fprintf(stderr, "[WebGPU] device request failed: %.*s\n", (int)(msg.length == WGPU_STRLEN ? strlen(msg.data) : msg.length), msg.data);
		};
		dcb.userdata1 = &m_device;
		wi = {wgpuAdapterRequestDevice(m_adapter, &ddesc, dcb), false};
		wgpuInstanceWaitAny(m_instance, 1, &wi, UINT64_MAX);
		if (!m_device)
			return;
		m_queue = wgpuDeviceGetQueue(m_device);
		m_maxVbSlots = std::clamp<size_t>(limits.maxVertexBuffers, 8, 16);
		printf("[WebGPU] device ready (BC:%d swizzle:%d f32filter:%d unorm16:%d d32s8:%d rg11b10:%d maxVB:%zu)\n",
			m_hasBC, m_hasSwizzle, m_hasF32Filter, (int)g_hasUnorm16, (int)g_hasD32S8, (int)g_hasRG11B10Render, m_maxVbSlots);

		// surface on the transferred canvas
		WGPUEmscriptenSurfaceSourceCanvasHTMLSelector canvasSrc = WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
		canvasSrc.selector = SV("#canvas");
		WGPUSurfaceDescriptor sdesc = WGPU_SURFACE_DESCRIPTOR_INIT;
		sdesc.nextInChain = &canvasSrc.chain;
		m_surface = wgpuInstanceCreateSurface(m_instance, &sdesc);
		WGPUSurfaceCapabilities caps = WGPU_SURFACE_CAPABILITIES_INIT;
		if (m_surface && wgpuSurfaceGetCapabilities(m_surface, m_adapter, &caps) == WGPUStatus_Success && caps.formatCount > 0)
			m_surfaceFormat = caps.formats[0];
		ConfigureSurface();

		// optional second surface for Separate GamePad view (#padCanvas)
		if (getenv("CEMU_WEB_PAD_CANVAS"))
		{
			WGPUEmscriptenSurfaceSourceCanvasHTMLSelector padSrc = WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
			padSrc.selector = SV("#padCanvas");
			WGPUSurfaceDescriptor pdesc = WGPU_SURFACE_DESCRIPTOR_INIT;
			pdesc.nextInChain = &padSrc.chain;
			m_padSurface = wgpuInstanceCreateSurface(m_instance, &pdesc);
			if (m_padSurface)
				ConfigurePadSurface();
		}

		// buffers
		m_uniformRing = CreateBuffer(UNIFORM_RING_SIZE + UBO_BINDING_SIZE, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst, "uniformRing");
		m_stagingRing = CreateBuffer(STAGING_RING_SIZE, WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst, "stagingRing");
		m_bcUploadRing = CreateBuffer(BC_UPLOAD_RING_SIZE, WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst, "bcUploadRing");
		m_indexRing = CreateBuffer(INDEX_RING_SIZE, WGPUBufferUsage_Index | WGPUBufferUsage_CopyDst, "indexRing");
		m_vertexRing = CreateBuffer(VERTEX_RING_SIZE, WGPUBufferUsage_Vertex | WGPUBufferUsage_CopyDst, "vertexRing");
		m_zeroVB = CreateBuffer(64, WGPUBufferUsage_Vertex, "zeroVB");
		CreateBlitPipeline();
		CreateDummyTextures();
		WGPUBindGroupLayoutDescriptor eb = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
		m_emptyBGL = wgpuDeviceCreateBindGroupLayout(m_device, &eb);
		wgr_init_js_helpers();
		LatteIndices_invalidateAll();
		m_dispDtMs = wgr_measure_disp_dt();
		printf("[WebGPU] display refresh ~%.2f Hz (%.2f ms)\n", 1000.0 / std::max(1.0, m_dispDtMs), m_dispDtMs);
	}

	void Shutdown() override
	{
		CloseWgslCache();
		Submit();
		LatteIndices_invalidateAll();
		Renderer::Shutdown();
	}

	void ConfigureSurface(uint32 w = 0, uint32 h = 0)
	{
		if (!m_surface)
			return;
		if (w == 0 || h == 0)
		{
			int pw = 1280, ph = 720;
			WindowSystem::GetWindowPhysSize(pw, ph);
			w = (uint32)std::clamp(pw, 64, 7680);
			h = (uint32)std::clamp(ph, 64, 4320);
		}
		m_surfaceW = w;
		m_surfaceH = h;
		WGPUSurfaceConfiguration cfg = WGPU_SURFACE_CONFIGURATION_INIT;
		cfg.device = m_device;
		cfg.format = m_surfaceFormat;
		cfg.usage = WGPUTextureUsage_RenderAttachment;
		cfg.width = m_surfaceW;
		cfg.height = m_surfaceH;
		cfg.alphaMode = WGPUCompositeAlphaMode_Opaque;
		cfg.presentMode = WGPUPresentMode_Fifo;
		wgpuSurfaceConfigure(m_surface, &cfg);
	}

	void ConfigurePadSurface(uint32 w = 0, uint32 h = 0)
	{
		if (!m_padSurface)
			return;
		if (w == 0 || h == 0)
		{
			int pw = 854, ph = 480;
			WindowSystem::GetPadWindowPhysSize(pw, ph);
			w = (uint32)std::clamp(pw, 64, 3840);
			h = (uint32)std::clamp(ph, 64, 2160);
		}
		m_padSurfaceW = w;
		m_padSurfaceH = h;
		WGPUSurfaceConfiguration cfg = WGPU_SURFACE_CONFIGURATION_INIT;
		cfg.device = m_device;
		cfg.format = m_surfaceFormat;
		cfg.usage = WGPUTextureUsage_RenderAttachment;
		cfg.width = m_padSurfaceW;
		cfg.height = m_padSurfaceH;
		cfg.alphaMode = WGPUCompositeAlphaMode_Opaque;
		cfg.presentMode = WGPUPresentMode_Fifo;
		wgpuSurfaceConfigure(m_padSurface, &cfg);
	}

	WGPUBuffer CreateBuffer(uint64 size, WGPUBufferUsage usage, const char* label)
	{
		WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
		bd.size = size;
		bd.usage = usage;
		bd.label = SV(label);
		return wgpuDeviceCreateBuffer(m_device, &bd);
	}

	WGPUShaderModule CreateModule(const std::string& wgsl, const char* label)
	{
		WGPUShaderSourceWGSL src = WGPU_SHADER_SOURCE_WGSL_INIT;
		src.code = SV(wgsl);
		WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
		md.nextInChain = &src.chain;
		md.label = SV(label);
		return wgpuDeviceCreateShaderModule(m_device, &md);
	}

	void CreateBlitPipeline()
	{
		static const char* code = R"(
@group(0) @binding(0) var tex: texture_2d<f32>;
@group(0) @binding(1) var smp: sampler;
struct BlitParams {
	upsideDown: f32,
	gammaPow: f32,
	encodeSrgb: f32,
	filterMode: f32,
};
@group(0) @binding(2) var<uniform> bp: BlitParams;
struct VO { @builtin(position) pos: vec4f, @location(0) uv: vec2f };
@vertex fn vs(@builtin(vertex_index) i: u32) -> VO {
	var p = array<vec2f, 3>(vec2f(-1.0, -1.0), vec2f(3.0, -1.0), vec2f(-1.0, 3.0));
	var o: VO;
	o.pos = vec4f(p[i], 0.0, 1.0);
	o.uv = vec2f((p[i].x + 1.0) * 0.5, (1.0 - p[i].y) * 0.5);
	return o;
}
fn sampleTex(uv: vec2f) -> vec3f {
	if (bp.filterMode < 0.5) {
		return textureSample(tex, smp, uv).rgb;
	}
	let dims = vec2f(textureDimensions(tex, 0));
	let coord = uv * dims - vec2f(0.5);
	let f = fract(coord);
	if (bp.filterMode > 1.5) {
		let h = f * f * (3.0 - 2.0 * f);
		return textureSample(tex, smp, (floor(coord) + h + vec2f(0.5)) / dims).rgb;
	}
	let invDims = vec2f(1.0) / dims;
	let f2 = f * f;
	let f3 = f2 * f;
	let w0 = f2 - 0.5 * (f3 + f);
	let w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
	let w3 = 0.5 * (f3 - f2);
	let w2 = 1.0 - w0 - w1 - w3;
	let s0 = w0 + w1;
	let s1 = w2 + w3;
	let t0 = (floor(coord) - vec2f(0.5) + w1 / max(s0, vec2f(1e-5))) * invDims;
	let t1 = (floor(coord) + vec2f(1.5) + w3 / max(s1, vec2f(1e-5))) * invDims;
	let c00 = textureSample(tex, smp, vec2f(t0.x, t0.y)).rgb;
	let c10 = textureSample(tex, smp, vec2f(t1.x, t0.y)).rgb;
	let c01 = textureSample(tex, smp, vec2f(t0.x, t1.y)).rgb;
	let c11 = textureSample(tex, smp, vec2f(t1.x, t1.y)).rgb;
	return mix(mix(c00, c10, s1.x), mix(c01, c11, s1.x), s1.y);
}
@fragment fn fs(v: VO) -> @location(0) vec4f {
	let uv = vec2f(v.uv.x, select(v.uv.y, 1.0 - v.uv.y, bp.upsideDown > 0.5));
	var c = clamp(sampleTex(uv), vec3f(0.0), vec3f(1.0));
	if (bp.encodeSrgb > 0.5) {
		c = select(1.055 * pow(c, vec3f(1.0 / 2.4)) - 0.055, c * 12.92, c <= vec3f(0.0031308));
	}
	if (abs(bp.gammaPow - 1.0) > 0.001) {
		c = pow(max(c, vec3f(0.0)), vec3f(bp.gammaPow));
	}
	return vec4f(c, 1.0);
}
)";
		WGPUShaderModule mod = CreateModule(code, "blit");
		WGPUBindGroupLayoutEntry e[3] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
		e[0].binding = 0;
		e[0].visibility = WGPUShaderStage_Fragment;
		e[0].texture.sampleType = WGPUTextureSampleType_Float;
		e[0].texture.viewDimension = WGPUTextureViewDimension_2D;
		e[1].binding = 1;
		e[1].visibility = WGPUShaderStage_Fragment;
		e[1].sampler.type = WGPUSamplerBindingType_Filtering;
		e[2].binding = 2;
		e[2].visibility = WGPUShaderStage_Fragment;
		e[2].buffer.type = WGPUBufferBindingType_Uniform;
		e[2].buffer.minBindingSize = 16;
		WGPUBindGroupLayoutDescriptor bgld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
		bgld.entryCount = 3;
		bgld.entries = e;
		m_blitBGL = wgpuDeviceCreateBindGroupLayout(m_device, &bgld);
		WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
		pld.bindGroupLayoutCount = 1;
		pld.bindGroupLayouts = &m_blitBGL;
		WGPUPipelineLayout pl = wgpuDeviceCreatePipelineLayout(m_device, &pld);
		WGPUColorTargetState ct = WGPU_COLOR_TARGET_STATE_INIT;
		ct.format = m_surfaceFormat;
		ct.writeMask = WGPUColorWriteMask_All;
		WGPUFragmentState fs = WGPU_FRAGMENT_STATE_INIT;
		fs.module = mod;
		fs.entryPoint = SV("fs");
		fs.targetCount = 1;
		fs.targets = &ct;
		WGPURenderPipelineDescriptor rpd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
		rpd.layout = pl;
		rpd.vertex.module = mod;
		rpd.vertex.entryPoint = SV("vs");
		rpd.fragment = &fs;
		m_blitPipeline = wgpuDeviceCreateRenderPipeline(m_device, &rpd);
		ct.format = WGPUTextureFormat_RGBA8Unorm;
		m_blitPipelineRGBA8 = wgpuDeviceCreateRenderPipeline(m_device, &rpd);
		m_blitParamsBuf = CreateBuffer(512, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst, "blitParams");
		WGPUSamplerDescriptor sd = WGPU_SAMPLER_DESCRIPTOR_INIT;
		sd.magFilter = WGPUFilterMode_Linear;
		sd.minFilter = WGPUFilterMode_Linear;
		m_blitSamplerLinear = wgpuDeviceCreateSampler(m_device, &sd);
		sd.magFilter = WGPUFilterMode_Nearest;
		sd.minFilter = WGPUFilterMode_Nearest;
		m_blitSamplerNearest = wgpuDeviceCreateSampler(m_device, &sd);
		m_customOutParamsBuf = CreateBuffer(512, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst, "customOutParams");
	}

	struct CustomOutPipe
	{
		WGPURenderPipeline pipe = nullptr;
		WGPUBindGroupLayout bgl = nullptr;
		bool hasUbo = false;
	};
	WGPUBuffer m_customOutParamsBuf = nullptr;
	std::unordered_map<uint64, CustomOutPipe> m_customOutPipes;

	CustomOutPipe* GetCustomOutputPipe(WebGPUShader* vs, WebGPUShader* ps, WGPUTextureFormat targetFmt)
	{
		if (!vs || !ps || !vs->module || !ps->module)
			return nullptr;
		uint64 key = ((uint64)vs->uid << 32) ^ (uint64)ps->uid ^ ((uint64)targetFmt << 56);
		if (auto it = m_customOutPipes.find(key); it != m_customOutPipes.end())
			return it->second.pipe ? &it->second : nullptr;
		bool hasTex = false, hasSmp = false, hasUbo = false;
		for (const auto& b : ps->bindings)
		{
			if (b.group != 0) continue;
			if (b.kind == BindKind::Texture && b.binding == 0) hasTex = true;
			else if ((b.kind == BindKind::Sampler || b.kind == BindKind::SamplerComparison) && b.binding == SAMPLER_BINDING_OFFSET) hasSmp = true;
			else if (b.kind == BindKind::Uniform && b.binding == 1) hasUbo = true;
		}
		if (!hasTex || !hasSmp)
		{
			m_customOutPipes[key] = {};
			return nullptr;
		}
		std::vector<WGPUBindGroupLayoutEntry> bge;
		{
			WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
			e.binding = 0;
			e.visibility = WGPUShaderStage_Fragment;
			e.texture.sampleType = WGPUTextureSampleType_Float;
			e.texture.viewDimension = WGPUTextureViewDimension_2D;
			bge.push_back(e);
		}
		{
			WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
			e.binding = SAMPLER_BINDING_OFFSET;
			e.visibility = WGPUShaderStage_Fragment;
			e.sampler.type = WGPUSamplerBindingType_Filtering;
			bge.push_back(e);
		}
		if (hasUbo)
		{
			WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
			e.binding = 1;
			e.visibility = WGPUShaderStage_Fragment;
			e.buffer.type = WGPUBufferBindingType_Uniform;
			bge.push_back(e);
		}
		WGPUBindGroupLayoutDescriptor bgld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
		bgld.entryCount = bge.size();
		bgld.entries = bge.data();
		WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(m_device, &bgld);
		WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
		pld.bindGroupLayoutCount = 1;
		pld.bindGroupLayouts = &bgl;
		WGPUPipelineLayout pl = wgpuDeviceCreatePipelineLayout(m_device, &pld);
		WGPUColorTargetState ct = WGPU_COLOR_TARGET_STATE_INIT;
		ct.format = targetFmt;
		ct.writeMask = WGPUColorWriteMask_All;
		WGPUFragmentState fs = WGPU_FRAGMENT_STATE_INIT;
		fs.module = ps->module;
		fs.entryPoint = SV("main");
		fs.targetCount = 1;
		fs.targets = &ct;
		WGPURenderPipelineDescriptor rpd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
		rpd.layout = pl;
		rpd.vertex.module = vs->module;
		rpd.vertex.entryPoint = SV("main");
		rpd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
		rpd.fragment = &fs;
		WGPURenderPipeline pipe = wgpuDeviceCreateRenderPipeline(m_device, &rpd);
		wgpuPipelineLayoutRelease(pl);
		CustomOutPipe entry{pipe, bgl, hasUbo};
		auto [it, _] = m_customOutPipes.emplace(key, entry);
		return it->second.pipe ? &it->second : nullptr;
	}

	void CreateDummyTextures()
	{
		WGPUTextureFormat fmts[4] = {WGPUTextureFormat_RGBA8Unorm, WGPUTextureFormat_RGBA8Sint, WGPUTextureFormat_RGBA8Uint, WGPUTextureFormat_Depth16Unorm};
		for (int i = 0; i < 4; i++)
		{
			WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
			td.size = {1, 1, 6};
			td.format = fmts[i];
			td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst | (i == 3 ? WGPUTextureUsage_RenderAttachment : 0);
			m_dummyTex2D[i] = wgpuDeviceCreateTexture(m_device, &td);
			if (i == 3)
				continue; // no 1D/3D depth textures
			td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
			td.size = {1, 1, 1};
			td.dimension = WGPUTextureDimension_1D;
			m_dummyTex1D[i] = wgpuDeviceCreateTexture(m_device, &td);
			td.dimension = WGPUTextureDimension_3D;
			m_dummyTex3D[i] = wgpuDeviceCreateTexture(m_device, &td);
		}
	}
	WGPUTexture m_dummyTex1D[4]{};
	WGPUTexture m_dummyTex3D[4]{};

	WGPUTextureView GetDummyView(WGPUTextureSampleType st, WGPUTextureViewDimension dim, uint64* outUid = nullptr)
	{
		int idx = st == WGPUTextureSampleType_Sint ? 1 : st == WGPUTextureSampleType_Uint ? 2 : st == WGPUTextureSampleType_Depth ? 3 : 0;
		auto key = std::make_pair(idx, (int)dim);
		auto it = m_dummyViews.find(key);
		if (it != m_dummyViews.end())
		{
			if (outUid)
				*outUid = it->second.uid;
			return it->second.view;
		}
		WGPUTextureViewDescriptor vd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
		WGPUTextureViewDimension d = dim;
		WGPUTexture src = m_dummyTex2D[idx];
		if ((d == WGPUTextureViewDimension_1D || d == WGPUTextureViewDimension_3D) && idx != 3)
			src = d == WGPUTextureViewDimension_1D ? m_dummyTex1D[idx] : m_dummyTex3D[idx];
		else if (d == WGPUTextureViewDimension_1D || d == WGPUTextureViewDimension_3D)
			d = WGPUTextureViewDimension_2D;
		vd.dimension = d;
		vd.arrayLayerCount = (d == WGPUTextureViewDimension_Cube || d == WGPUTextureViewDimension_CubeArray) ? 6 : 1;
		WGPUTextureView v = wgpuTextureCreateView(src, &vd);
		uint64 uid = ++s_nextViewUid;
		m_dummyViews[key] = {v, uid};
		if (outUid)
			*outUid = uid;
		return v;
	}

	// ---------------------------------------------------------------- command stream
	WGPUCommandEncoder Encoder()
	{
		if (!m_encoder)
		{
			WGPUCommandEncoderDescriptor ed = WGPU_COMMAND_ENCODER_DESCRIPTOR_INIT;
			m_encoder = wgpuDeviceCreateCommandEncoder(m_device, &ed);
		}
		return m_encoder;
	}

	std::unordered_map<uint32, uint32> m_endPassSites; // web profiling: which call sites close render passes
	void EndPassAt(uint32 site)
	{
		if (HasPass())
		{
			if (m_occOpenInPass)
			{
				EnsurePassCmdSpace(1);
				m_passCmdBuf[m_passCmdCount++] = 12u;
				m_occOpenInPass = false;
			}
			FlushPassCmds(true);
			if (s_wgrProf) [[unlikely]]
				m_endPassSites[site]++;
			if (m_pass)
			{
				wgpuRenderPassEncoderRelease(m_pass);
				m_pass = nullptr;
			}
			m_fastPass = false;
			m_passFBO = nullptr;
			m_passOccBatch = nullptr;
			// write proxy attachments back into the real color buffers
			for (auto& cb : m_passCopyBacks)
			{
				wgr_copy_tex_to_tex(Encoder(), nullptr, 0, 0, cb.proxy, 0, 0, 0, 0, cb.dst, cb.mip, 0, 0, cb.slice, cb.w, cb.h, 1);
			}
			m_passCopyBacks.clear();
		}
	}

	// WebGPU requires all attachments of a pass to have the same size, GPU7 (like Vulkan) does not.
	// Color buffers whose size differs from the pass size are rendered through a proxy texture.
	struct PassCopyBack
	{
		WGPUTexture proxy;
		WGPUTexture dst;
		uint32 mip, slice, w, h;
	};
	std::vector<PassCopyBack> m_passCopyBacks;
	struct ProxyTex
	{
		WGPUTexture tex;
		WGPUTextureView view;
		uint64 viewUid = 0;
	};
	std::unordered_map<uint64, ProxyTex> m_proxyTextures;
	uint32 m_passW = 1, m_passH = 1;

	ProxyTex& GetProxy(WGPUTextureFormat fmt, uint32 w, uint32 h, uint32 index)
	{
		uint64 key = (uint64)fmt | ((uint64)w << 16) | ((uint64)h << 32) | ((uint64)index << 48);
		auto it = m_proxyTextures.find(key);
		if (it != m_proxyTextures.end())
			return it->second;
		WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
		td.size = {w, h, 1};
		td.format = fmt;
		td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst;
		ProxyTex p;
		p.tex = wgpuDeviceCreateTexture(m_device, &td);
		p.view = wgpuTextureCreateView(p.tex, nullptr);
		p.viewUid = ++s_nextViewUid;
		return m_proxyTextures[key] = p;
	}

	// WebGPU forbids sampling the depth texture that is the pass's depth attachment: sample a copy instead
	// a texture that is also a color attachment of the current pass can not be sampled in it (WebGPU usage scope rules):
	// sample a copy of the whole texture instead (feedback copy state is embedded directly on WebGPUTexture)
	uint32 m_feedbackCopiesMade = 0, m_feedbackCopiesReused = 0;
	std::unordered_map<WebGPUTexture*, uint32> m_feedbackByTex;
	std::map<std::pair<uint64, uint32>, uint32> m_feedbackByShader; // (shader hash, stage*100 + unit) -> feedback binds
	void DropFeedbackCopy(WebGPUTexture* t)
	{
		if (!m_feedbackByTex.empty()) [[unlikely]]
			m_feedbackByTex.erase(t);
		if (t->feedbackTex)
		{
			uint64 fbBytes = EstimateTexBytes(t->hostWidth, t->hostHeight, t->hostDepthOrLayers, t->hostMipLevels, t->fi.blockSize, t->fi.bytesPerBlock);
			s_liveFeedbackBytes = s_liveFeedbackBytes >= fbBytes ? s_liveFeedbackBytes - fbBytes : 0;
			DeferDestroyTexture(t->feedbackTex);
			t->feedbackTex = nullptr;
			t->feedbackGen = ~0ull;
			t->feedbackPass = ~0ull;
		}
	}
	inline bool IsBoundColorAttachment(const WebGPUTexture* t) const
	{
		return m_boundFBO && t->boundColorGen == m_boundFboGen;
	}
	// WebGPU forbids sampling a subresource that is a color attachment of the current pass, but other mips/slices
	// of the same texture may be sampled freely. Mip chain generation (render mip N while sampling mip N-1) and
	// array/atlas updates hit this constantly in BotW: copying the whole texture for those cost ~300 extra
	// render passes per frame. Returns true only if the sampled range really overlaps a bound attachment.
	uint32 m_feedbackSkipped = 0;
	bool SampledRangeOverlapsAttachment(WebGPUTextureView* view, WGPUTextureViewDimension viewDim)
	{
		auto* t = (WebGPUTexture*)view->baseTexture;
		if (!m_boundFBO || !t->tex)
			return true;
		uint32 texMips = t->hostMipLevels;
		uint32 mip0 = std::min<uint32>(std::min<uint32>(view->firstMip, 15), texMips - 1);
		uint32 mipN = std::clamp<uint32>(view->numMip, 1, texMips - mip0);
		const bool is3D = t->hostDim == WGPUTextureDimension_3D;
		uint32 layers = is3D ? 1 : t->hostDepthOrLayers;
		uint32 sl0 = std::min<uint32>(view->firstSlice, layers - 1);
		uint32 slN = (viewDim == WGPUTextureViewDimension_2D || viewDim == WGPUTextureViewDimension_1D) ? 1 : layers - sl0; // arrays/cubes: assume the rest
		for (int i = 0; i < 8; i++)
		{
			LatteTextureView* av = m_boundFBO->colorBuffer[i].texture;
			if (!av || av->baseTexture != view->baseTexture)
				continue;
			uint32 am = std::min<uint32>(av->firstMip, texMips - 1);
			if (am < mip0 || am >= mip0 + mipN)
				continue;
			uint32 as = std::min<uint32>(av->firstSlice, layers - 1);
			if (is3D || (as >= sl0 && as < sl0 + slN))
			{
				static std::unordered_set<uint64> s_logged;
				uint64 k = ((uint64)t->physAddress << 8) ^ ((uint64)i << 4) ^ (uint64)viewDim;
				if (s_logged.size() < 24 && s_logged.insert(k).second)
					printf("[trace]fbk tex %08x fmt %d %ux%u L%u mips %u | sampled mip %u+%u slice %u+%u dim %d | attachment %d mip %u slice %u | draw %u\n", (uint32)t->physAddress, (int)t->fi.format, t->width, t->height, layers, texMips, mip0, mipN, sl0, slN, (int)viewDim, i, am, as, m_frameDraw);
				return true;
			}
		}
		return false;
	}

	WGPUTexture GetFeedbackCopy(WebGPUTexture* t)
	{
		WGPUTexture& c = t->feedbackTex;
		// nothing was drawn or written since the last copy (several samplers of one draw, or consecutive draws that
		// only sample it): the copy is still exact, so keep the render pass going
		// within one render pass, keep sampling the copy taken when the pass started instead of ending the pass for a
		// fresh copy before every draw. BotW's terrain shader reads its own pixel of the G-buffer target it writes
		// (~600 draws per frame); a fresh copy per draw cost ~5000 extra render passes per second (15 -> 20 fps).
		// Only differs where two draws of one pass touch the same pixel. ?fbkexact restores the exact behaviour.
		static const bool s_stale = getenv("CEMU_WEB_FBK_EXACT") == nullptr;
		if (c && (t->feedbackGen == t->contentGen || (s_stale && t->feedbackPass + 1 == m_passSerial)))
		{
			m_feedbackCopiesReused++;
			return c;
		}
		uint32 mips = t->hostMipLevels;
		if (!c)
		{
			WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
			td.size = {t->hostWidth, t->hostHeight, t->hostDepthOrLayers};
			td.dimension = t->hostDim;
			td.format = t->fi.format;
			td.mipLevelCount = mips;
			td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
			c = wgpuDeviceCreateTexture(m_device, &td);
			if (c)
				s_liveFeedbackBytes += EstimateTexBytes(t->hostWidth, t->hostHeight, t->hostDepthOrLayers, mips, t->fi.blockSize, t->fi.bytesPerBlock);
		}
		EndPass();
		WGPUCommandEncoder enc = Encoder();
		for (uint32 m = 0; m < mips; m++)
		{
			uint32 d = t->hostDepthOrLayers;
			if (t->hostDim == WGPUTextureDimension_3D)
				d = std::max<uint32>(1, d >> m);
			wgr_copy_tex_to_tex(enc, nullptr, 0, 0, t->tex, m, 0, 0, 0, c, m, 0, 0, 0, std::max<uint32>(1, t->hostWidth >> m), std::max<uint32>(1, t->hostHeight >> m), d);
		}
		m_feedbackCopiesMade++;
		if (s_wgrProf) [[unlikely]]
			m_feedbackByTex[t]++;
		t->feedbackGen = t->contentGen;
		t->feedbackPass = m_passSerial;
		return c;
	}

	// shader declares texture_1d but the texture is 2D (e.g. BotW's 12x1 light parameter texture, written as a
	// render target): sample a 1D copy of row 0 of the viewed mip, refreshed when the texture was written
	WGPUTextureView Get1DCopyView(WebGPUTextureView* view, uint32 swizzleWord, uint64* outUid = nullptr)
	{
		auto* t = (WebGPUTexture*)view->baseTexture;
		if (!t->tex || t->fi.isDepth || t->fi.blockSize != 1)
			return nullptr;
		uint32 mip = std::min<uint32>(view->firstMip, t->hostMipLevels - 1);
		uint32 w = std::max<uint32>(1, t->hostWidth >> mip);
		if (w > 8192)
			return nullptr;
		auto& c = t->copies1D[mip];
		if (!c.tex)
		{
			WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
			td.size = {w, 1, 1};
			td.dimension = WGPUTextureDimension_1D;
			td.format = t->fi.format;
			td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
			WGPUTextureFormat vf[2] = {td.format, StripSrgb(td.format)};
			td.viewFormatCount = vf[0] == vf[1] ? 1 : 2;
			td.viewFormats = vf;
			c.tex = wgpuDeviceCreateTexture(m_device, &td);
		}
		if (c.gen != t->writeGen)
		{
			EndPass();
			WGPUTexelCopyTextureInfo a = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
			a.texture = t->tex;
			a.mipLevel = mip;
			a.origin = {0, 0, std::min<uint32>(view->firstSlice, t->hostDepthOrLayers - 1)};
			WGPUTexelCopyTextureInfo b = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
			b.texture = c.tex;
			WGPUExtent3D ext = {w, 1, 1};
			wgpuCommandEncoderCopyTextureToTexture(Encoder(), &a, &b, &ext);
			c.gen = t->writeGen;
		}
		return view->GetSampleView(WGPUTextureViewDimension_1D, swizzleWord, c.tex, outUid);
	}

	WGPUTextureView GetDepthReadCopy(LatteTextureView* view, WGPUTextureViewDimension viewDim = WGPUTextureViewDimension_2D, uint64* outUid = nullptr)
	{
		auto* t = (WebGPUTexture*)view->baseTexture;
		uint32 mip, slice, w, h;
		GetAttachmentInfo(view, mip, slice, w, h);
		uint32 copyLayers = 1;
		uint32 baseSlice = slice;
		if (viewDim == WGPUTextureViewDimension_2DArray)
		{
			copyLayers = std::clamp<uint32>(view->numSlice, 1, t->hostDepthOrLayers - baseSlice);
		}
		else if (viewDim == WGPUTextureViewDimension_Cube)
		{
			if (t->hostDepthOrLayers < 6)
				return nullptr;
			baseSlice = std::min<uint32>(baseSlice, t->hostDepthOrLayers - 6);
			copyLayers = 6;
		}
		ProxyTex& p = GetDepthCopyTex(t->fi.format, w, h, copyLayers, viewDim);
		EndPass();
		WGPUTexelCopyTextureInfo a = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
		a.texture = t->tex;
		a.mipLevel = mip;
		a.origin = {0, 0, baseSlice};
		WGPUTexelCopyTextureInfo b = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
		b.texture = p.tex;
		WGPUExtent3D ext = {w, h, copyLayers};
		wgpuCommandEncoderCopyTextureToTexture(Encoder(), &a, &b, &ext);
		if (outUid)
			*outUid = p.viewUid;
		return p.view;
	}

	ProxyTex& GetDepthCopyTex(WGPUTextureFormat fmt, uint32 w, uint32 h, uint32 layers = 1, WGPUTextureViewDimension viewDim = WGPUTextureViewDimension_2D)
	{
		uint64 key = ((uint64)fmt & 0xFF) | ((uint64)(w & 0xFFFF) << 8) | ((uint64)(h & 0xFFFF) << 24) | ((uint64)(layers & 0x3FF) << 40) | ((uint64)((uint32)viewDim & 0xF) << 50) | (0xDull << 60);
		auto it = m_proxyTextures.find(key);
		if (it != m_proxyTextures.end())
			return it->second;
		WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
		td.size = {w, h, layers};
		td.format = fmt;
		td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
		ProxyTex p;
		p.tex = wgpuDeviceCreateTexture(m_device, &td);
		WGPUTextureViewDescriptor vd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
		vd.aspect = WGPUTextureAspect_DepthOnly;
		vd.dimension = viewDim;
		vd.arrayLayerCount = layers;
		p.view = wgpuTextureCreateView(p.tex, &vd);
		p.viewUid = ++s_nextViewUid;
		return m_proxyTextures[key] = p;
	}

	static void GetAttachmentInfo(LatteTextureView* view, uint32& mip, uint32& slice, uint32& w, uint32& h)
	{
		auto* t = (WebGPUTexture*)view->baseTexture;
		uint32 texMips = t->hostMipLevels;
		mip = std::min<uint32>(view->firstMip, texMips - 1);
		slice = std::min<uint32>(view->firstSlice, t->hostDepthOrLayers - 1);
		w = std::max<uint32>(1, t->hostWidth >> mip);
		h = std::max<uint32>(1, t->hostHeight >> mip);
	}

	// Deferred GPU resource destruction: call .destroy() right AFTER wgpuQueueSubmit() so Dawn immediately
	// reclaims D3D12 GPU memory once the in-flight submit's fence finishes, without waiting for V8 GC.
	std::vector<WGPUTexture> m_pendingDestroyTex;
	std::vector<WGPUBuffer> m_pendingDestroyBuf;

	void DeferDestroyTexture(WGPUTexture t)
	{
		if (!t)
			return;
		if (!m_encoder)
		{
			wgpuTextureDestroy(t);
			wgpuTextureRelease(t);
		}
		else
			m_pendingDestroyTex.push_back(t);
	}

	void DeferDestroyBuffer(WGPUBuffer b)
	{
		if (!b)
			return;
		if (!m_encoder)
		{
			wgpuBufferDestroy(b);
			wgpuBufferRelease(b);
		}
		else
			m_pendingDestroyBuf.push_back(b);
	}

	void FlushPendingDestroys()
	{
		for (WGPUTexture t : m_pendingDestroyTex)
		{
			wgpuTextureDestroy(t);
			wgpuTextureRelease(t);
		}
		m_pendingDestroyTex.clear();
		for (WGPUBuffer b : m_pendingDestroyBuf)
		{
			wgpuBufferDestroy(b);
			wgpuBufferRelease(b);
		}
		m_pendingDestroyBuf.clear();
	}

	// Reusable MapRead buffer pool: avoids creating/leaking ~100 MapRead GPU buffers per second
	struct PooledReadbackBuf { WGPUBuffer buf; uint64 size; };
	std::vector<PooledReadbackBuf> m_rbBufPool;

	WGPUBuffer AcquireReadbackBuffer(uint64 needSize, uint64& outCap)
	{
		size_t best = SIZE_MAX;
		uint64 maxReuse = std::max<uint64>(needSize * 2, 65536);
		for (size_t i = 0; i < m_rbBufPool.size(); i++)
		{
			if (m_rbBufPool[i].size >= needSize && m_rbBufPool[i].size <= maxReuse)
			{
				if (best == SIZE_MAX || m_rbBufPool[i].size < m_rbBufPool[best].size)
					best = i;
			}
		}
		if (best != SIZE_MAX)
		{
			WGPUBuffer b = m_rbBufPool[best].buf;
			outCap = m_rbBufPool[best].size;
			m_rbBufPool[best] = m_rbBufPool.back();
			m_rbBufPool.pop_back();
			return b;
		}
		WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
		bd.size = needSize;
		bd.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
		outCap = needSize;
		s_rbCreated++;
		return wgpuDeviceCreateBuffer(m_device, &bd);
	}

	void ReleaseReadbackBuffer(WGPUBuffer buf, uint64 cap)
	{
		if (!buf)
			return;
		if (cap <= 2ull * 1024 * 1024 && m_rbBufPool.size() < 16)
		{
			m_rbBufPool.push_back({buf, cap});
			return;
		}
		wgpuBufferDestroy(buf);
		wgpuBufferRelease(buf);
	}

	void Submit()
	{
		EndPass();
		if (!m_encoder)
		{
			FlushPendingDestroys();
			return;
		}
		ResolveCurOccBatch();
		WGPUCommandBuffer cb = wgpuCommandEncoderFinish(m_encoder, nullptr);
		FlushUniforms();
		m_bcUploadMirror.Flush(m_queue, m_bcUploadRing);
		m_indexMirror.Flush(m_queue, m_indexRing);
		m_vertexMirror.Flush(m_queue, m_vertexRing);
		wgpuQueueSubmit(m_queue, 1, &cb);
		m_submitSerial++;
		m_submitsInReport++;
		MapSubmittedOccBatches();
		if (!g_rbPendingMap.empty())
			WebGPUReadback_MapSubmitted(m_submitSerial);
		ClearBufferCacheUse();
		m_seqBgValid[0] = m_seqBgValid[1] = false;
		wgpuCommandBufferRelease(cb);
		wgpuCommandEncoderRelease(m_encoder);
		m_encoder = nullptr;
		FlushPendingDestroys();
	}

	// reserve space in a ring buffer; submits pending work when wrapping so that queue-ordered writes stay safe
	// uniform data is staged in a CPU mirror of the ring and written with one writeBuffer before each submit
	std::vector<uint8> m_uniformMirror;
	uint32 m_uniformDirtyBegin = 0xFFFFFFFF, m_uniformDirtyEnd = 0;
	uint32 m_uniformGen = 1; // bumped whenever the ring wraps (old offsets become invalid)
	struct UniformDedup { uint64 key = 0; uint64 fp = 0; uint32 off = 0, size = 0, gen = 0; };
	struct UniformDedupSet { UniformDedup way[2]; uint8 lru = 0; };
	static constexpr uint32 UNIFORM_DEDUP_SETS = 4096;
	UniformDedupSet m_uniformDedup[UNIFORM_DEDUP_SETS];
	static inline uint64 FastUniformFp(const uint8* p, uint32 n)
	{
		uint64 a = 0, b = 0, c = 0;
		if (n >= 16)
		{
			memcpy(&a, p, 8);
			memcpy(&b, p + ((n >> 1) & ~7u), 8);
			memcpy(&c, p + n - 8, 8);
		}
		else if (n >= 8)
		{
			memcpy(&a, p, 8);
		}
		else if (n >= 4)
		{
			uint32 v;
			memcpy(&v, p, 4);
			a = v;
		}
		return a ^ (b * 0x9E3779B97F4A7C15ull) ^ (c * 0xBF58476D1CE4E5B9ull);
	}
	uint32 m_uniformReused = 0, m_uniformUploaded = 0;
	uint64 m_uniformCmpBytes = 0, m_uniformCopyBytes = 0, m_uniformFlushBytes = 0;
	double m_tUni = 0, m_tIdx = 0;

	// CPU mirror of a GPU ring buffer: per-draw writes become memcpys, flushed with one writeBuffer before each submit
	// (each wgpuQueueWriteBuffer is a JS call plus an IPC message, far too slow to issue per draw)
	struct MirroredRing
	{
		std::vector<uint8> mirror;
		uint32 dirtyBegin = 0xFFFFFFFF, dirtyEnd = 0;
		void Write(uint32 off, const void* data, uint32 size, uint32 ringSize)
		{
			if (mirror.empty())
				mirror.resize(ringSize, 0);
			memcpy(mirror.data() + off, data, size);
			dirtyBegin = std::min(dirtyBegin, off);
			dirtyEnd = std::max(dirtyEnd, off + size);
		}
		void Flush(WGPUQueue q, WGPUBuffer buf)
		{
			if (dirtyBegin >= dirtyEnd)
				return;
			uint32 b = dirtyBegin & ~3u, e = std::min<uint32>(AlignUp(dirtyEnd, 4), (uint32)mirror.size());
			wgpuQueueWriteBuffer(q, buf, b, mirror.data() + b, e - b);
			dirtyBegin = 0xFFFFFFFF;
			dirtyEnd = 0;
		}
	};
	MirroredRing m_indexMirror, m_vertexMirror, m_bcUploadMirror;

	void FlushUniforms()
	{
		if (m_uniformDirtyBegin >= m_uniformDirtyEnd)
			return;
		uint32 b = m_uniformDirtyBegin & ~3u, e = AlignUp(m_uniformDirtyEnd, 4);
		wgpuQueueWriteBuffer(m_queue, m_uniformRing, b, m_uniformMirror.data() + b, e - b);
		m_uniformFlushBytes += e - b;
		m_uniformDirtyBegin = 0xFFFFFFFF;
		m_uniformDirtyEnd = 0;
	}

	static inline bool FastMemEq(const uint8* a, const uint8* b, uint32 n)
	{
#if defined(__EMSCRIPTEN__) && defined(__wasm_simd128__)
		while (n >= 64)
		{
			v128_t d0 = wasm_v128_xor(wasm_v128_load(a), wasm_v128_load(b));
			v128_t d1 = wasm_v128_xor(wasm_v128_load(a + 16), wasm_v128_load(b + 16));
			v128_t d2 = wasm_v128_xor(wasm_v128_load(a + 32), wasm_v128_load(b + 32));
			v128_t d3 = wasm_v128_xor(wasm_v128_load(a + 48), wasm_v128_load(b + 48));
			if (wasm_v128_any_true(wasm_v128_or(wasm_v128_or(d0, d1), wasm_v128_or(d2, d3))))
				return false;
			a += 64;
			b += 64;
			n -= 64;
		}
		while (n >= 16)
		{
			if (wasm_v128_any_true(wasm_v128_xor(wasm_v128_load(a), wasm_v128_load(b))))
				return false;
			a += 16;
			b += 16;
			n -= 16;
		}
#endif
		return n == 0 || memcmp(a, b, n) == 0;
	}

	// returns ring offset of the data, reusing an identical earlier upload of the same source when possible
	uint32 StageUniform(uint64 dedupKey, const void* data, uint32 size, bool allowReuse)
	{
		if (m_uniformMirror.empty()) [[unlikely]]
			m_uniformMirror.resize(UNIFORM_RING_SIZE + UBO_BINDING_SIZE, 0);
		uint32 setIdx = (uint32)((dedupKey ^ (dedupKey >> 12) ^ (dedupKey >> 24)) & (UNIFORM_DEDUP_SETS - 1));
		UniformDedupSet& set = m_uniformDedup[setIdx];
		const uint64 fp = allowReuse ? FastUniformFp((const uint8*)data, size) : 0ull;
		int replaceWay = -1;
		if (allowReuse)
		{
			for (int w = 0; w < 2; w++)
			{
				UniformDedup& e = set.way[w];
				if (e.gen == m_uniformGen && e.key == dedupKey)
				{
					replaceWay = w;
					if (e.size >= size && e.fp == fp)
					{
						m_uniformCmpBytes += size;
						if (FastMemEq(m_uniformMirror.data() + e.off, (const uint8*)data, size))
						{
							set.lru = (uint8)(w ^ 1);
							m_uniformReused++;
							return e.off;
						}
					}
					break;
				}
			}
		}
		uint32 before = m_uniformRingPos;
		uint32 off = RingAlloc(m_uniformRingPos, UNIFORM_RING_SIZE, size, m_uniformAlign);
		if (off < before || off == 0)
			m_uniformGen++;
		memcpy(m_uniformMirror.data() + off, data, size);
		m_uniformCopyBytes += size;
		m_uniformDirtyBegin = std::min(m_uniformDirtyBegin, off);
		m_uniformDirtyEnd = std::max(m_uniformDirtyEnd, off + size);
		if (allowReuse)
		{
			if (replaceWay < 0)
			{
				if (set.way[0].gen != m_uniformGen)
					replaceWay = 0;
				else if (set.way[1].gen != m_uniformGen)
					replaceWay = 1;
				else
					replaceWay = set.lru;
			}
			set.way[replaceWay] = {dedupKey, fp, off, size, m_uniformGen};
			set.lru = (uint8)(replaceWay ^ 1);
		}
		m_uniformUploaded++;
		return off;
	}

	uint32 RingAlloc(uint32& pos, uint32 ringSize, uint32 size, uint32 align)
	{
		uint32 p = AlignUp(pos, align);
		if (p + size > ringSize)
		{
			Submit();
			p = 0;
		}
		pos = p + size;
		return p;
	}

	// copy data into a GPU buffer at the current point of the command stream
	void StagedBufferWrite(WGPUBuffer dst, uint64 dstOffset, const void* data, uint32 size)
	{
		uint32 sizeAligned = AlignUp(size, 4);
		m_uploadBytes += sizeAligned;
		WGPUBuffer srcBuf = m_bcUploadRing;
		uint32 off = 0;
		bool oneShot = sizeAligned > BC_UPLOAD_RING_SIZE / 2;
		if (oneShot)
		{
			srcBuf = CreateBuffer(sizeAligned, WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst, "stagingTmp");
			if (size == sizeAligned)
				wgpuQueueWriteBuffer(m_queue, srcBuf, 0, data, size);
			else
			{
				m_uploadBuffer.resize(sizeAligned);
				memcpy(m_uploadBuffer.data(), data, size);
				memset(m_uploadBuffer.data() + size, 0, sizeAligned - size);
				wgpuQueueWriteBuffer(m_queue, srcBuf, 0, m_uploadBuffer.data(), sizeAligned);
				if (m_uploadBuffer.capacity() > SCRATCH_SHRINK_THRESHOLD)
					std::vector<uint8>().swap(m_uploadBuffer);
			}
		}
		else
		{
			off = RingAlloc(m_bcUploadRingPos, BC_UPLOAD_RING_SIZE, sizeAligned, 4);
			m_bcUploadMirror.Write(off, data, size, BC_UPLOAD_RING_SIZE);
			if (sizeAligned > size)
			{
				static const uint32 kZero = 0;
				m_bcUploadMirror.Write(off + size, &kZero, sizeAligned - size, BC_UPLOAD_RING_SIZE);
			}
		}
		EndPass();
		wgpuCommandEncoderCopyBufferToBuffer(Encoder(), srcBuf, off, dst, dstOffset, sizeAligned);
		if (oneShot)
			DeferDestroyBuffer(srcBuf);
	}

	// ---------------------------------------------------------------- misc interface
	bool IsPadWindowActive() override { return WindowSystem::IsPadWindowOpen() && m_padSurface != nullptr; }
	bool GetVRAMInfo(int& usageInMB, int& totalInMB) const override
	{
		usageInMB = totalInMB = 0;
		return false;
	}
	void ClearColorbuffer(bool padView) override
	{
		if (!m_device)
			return;
		if (padView && !IsPadWindowActive())
			return;
		if (!BeginFrame(!padView))
			return;
		WGPUTextureView tv = padView ? m_padFrameView : m_frameView;
		if (!tv)
			return;
		EndPass();
		WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
		ca.view = tv;
		ca.loadOp = WGPULoadOp_Clear;
		ca.storeOp = WGPUStoreOp_Store;
		ca.clearValue = {0, 0, 0, 1};
		WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
		rpd.colorAttachmentCount = 1;
		rpd.colorAttachments = &ca;
		WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(Encoder(), &rpd);
		wgpuRenderPassEncoderEnd(pass);
		wgpuRenderPassEncoderRelease(pass);
	}
	void DrawEmptyFrame(bool mainWindow) override
	{
		if (!m_device)
			return;
		if (!mainWindow && !IsPadWindowActive())
			return;
		if (!BeginFrame(mainWindow))
			return;
		SwapBuffers(mainWindow, !mainWindow);
	}

	bool BeginFrame(bool mainWindow) override
	{
		if (mainWindow)
		{
			if (!m_surface)
				return false;
			if (m_frameView)
				return true;
			int pw = 1280, ph = 720;
			WindowSystem::GetWindowPhysSize(pw, ph);
			uint32 wantW = (uint32)std::clamp(pw, 64, 7680);
			uint32 wantH = (uint32)std::clamp(ph, 64, 4320);
			if (wantW != m_surfaceW || wantH != m_surfaceH)
			{
				Flush(false);
				ConfigureSurface(wantW, wantH);
			}
			WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
			wgpuSurfaceGetCurrentTexture(m_surface, &st);
			if (!st.texture || (st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal && st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal))
			{
				if (st.texture) wgpuTextureRelease(st.texture);
				Flush(false);
				ConfigureSurface(wantW, wantH);
				st = WGPU_SURFACE_TEXTURE_INIT;
				wgpuSurfaceGetCurrentTexture(m_surface, &st);
				if (!st.texture)
					return false;
			}
			m_frameTexture = st.texture;
			m_frameView = wgpuTextureCreateView(st.texture, nullptr);
			return true;
		}
		else
		{
			if (!m_padSurface || !WindowSystem::IsPadWindowOpen())
				return false;
			if (m_padFrameView)
				return true;
			int pw = 854, ph = 480;
			WindowSystem::GetPadWindowPhysSize(pw, ph);
			uint32 wantW = (uint32)std::clamp(pw, 64, 3840);
			uint32 wantH = (uint32)std::clamp(ph, 64, 2160);
			if (wantW != m_padSurfaceW || wantH != m_padSurfaceH)
			{
				Flush(false);
				ConfigurePadSurface(wantW, wantH);
			}
			WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
			wgpuSurfaceGetCurrentTexture(m_padSurface, &st);
			if (!st.texture || (st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal && st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal))
			{
				if (st.texture) wgpuTextureRelease(st.texture);
				Flush(false);
				ConfigurePadSurface(wantW, wantH);
				st = WGPU_SURFACE_TEXTURE_INIT;
				wgpuSurfaceGetCurrentTexture(m_padSurface, &st);
				if (!st.texture)
					return false;
			}
			m_padFrameTexture = st.texture;
			m_padFrameView = wgpuTextureCreateView(st.texture, nullptr);
			return true;
		}
	}

	void DrawBackbufferQuad(LatteTextureView* texView, RendererOutputShader* shader, bool useLinearTexFilter, sint32 imageX, sint32 imageY, sint32 imageWidth, sint32 imageHeight, bool padView, bool clearBackground) override
	{
		if (!m_device)
			return;
		if (padView && !IsPadWindowActive())
			return;
		if (!BeginFrame(!padView))
			return;
		const uint32 dstW = padView ? m_padSurfaceW : m_surfaceW;
		const uint32 dstH = padView ? m_padSurfaceH : m_surfaceH;
		WGPUTextureView targetView = padView ? m_padFrameView : m_frameView;
		auto* view = (WebGPUTextureView*)texView;
		WGPUTextureView srcView = nullptr, dbgView = nullptr;
		bool showingRect = false;
		if (!padView)
		{
		if (uint32 lutAddr = s_debugIdentityLut.exchange(0))
		{
			auto packF = [](float v, int mbits) -> uint32 {
				if (v <= 0.0f) return 0;
				uint32 b; memcpy(&b, &v, 4);
				int e = (int)((b >> 23) & 0xFF) - 127 + 15;
				if (e <= 0) return 0;
				return ((uint32)e << mbits) | ((b >> (23 - mbits)) & ((1u << mbits) - 1));
			};
			for (LatteTexture* t : LatteTexture::GetAllTextures())
			{
				auto* wt = (WebGPUTexture*)t;
				if (!t || t->physAddress != lutAddr || !wt->tex || wt->hostDim != WGPUTextureDimension_3D || wt->fi.format != WGPUTextureFormat_RG11B10Ufloat)
					continue;
				uint32 n = wt->width, d = wt->hostDepthOrLayers;
				std::vector<uint32> px(n * n * d);
				for (uint32 z = 0; z < d; z++)
					for (uint32 y = 0; y < n; y++)
						for (uint32 x = 0; x < n; x++)
							px[(z * n + y) * n + x] = packF(x / float(n - 1), 6) | (packF(y / float(n - 1), 6) << 11) | (packF(z / float(d - 1), 5) << 22);
				WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
				dst.texture = wt->tex;
				WGPUTexelCopyBufferLayout lay = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
				lay.bytesPerRow = n * 4;
				lay.rowsPerImage = n;
				WGPUExtent3D ext = {n, n, d};
				wgpuQueueWriteTexture(m_queue, &dst, px.data(), px.size() * 4, &lay, &ext);
				printf("[WebGPU] debug identity LUT written to %08x (%ux%ux%u)\n", lutAddr, n, n, d);
			}
		}
		DebugReadTexPoll();
		if (uint32 la = s_debugListTex.exchange(0))
		{
			for (LatteTexture* t : LatteTexture::GetAllTextures())
			{
				if (!t || t->physAddress != la)
					continue;
				auto* wt = (WebGPUTexture*)t;
				printf("[trace]tex %p %08x mip %08x fmt %04x host %d %ux%ux%u pitch %u mips %u swz %08x tile %d dim %d gpu %d hostMips %u lastAccessFrame %u frame %u\n", (void*)t, t->physAddress, t->physMipAddress,
					(uint32)t->format, (int)wt->fi.format, t->width, t->height, t->depth, t->pitch, t->mipLevels, t->swizzle, (int)t->tileMode, (int)t->dim, (int)t->isUpdatedOnGPU,
					wt->tex ? wgpuTextureGetMipLevelCount(wt->tex) : 0, t->lastAccessFrameCount, LatteGPUState.frameCounter);
			}
		}
		if (uint32 dbg = s_debugReadTex.exchange(0))
			DebugReadTexStart(dbg);
		if (uint32 dbg = s_debugShowTex.load())
		{
			// debug: present one mip/slice of a guest texture (by physical address) instead of the scan buffer
			WebGPUTexture* best = nullptr;
			for (LatteTexture* t : LatteTexture::GetAllTextures())
			{
				auto* wt = (WebGPUTexture*)t;
				if (t && t->physAddress == dbg && wt->tex && wt->hostDim == WGPUTextureDimension_2D && !wt->fi.isDepth &&
					(s_debugShowTexFmt == 0 || (int)wt->fi.format == s_debugShowTexFmt) && (!best || wt->width > best->width))
					best = wt; // largest texture aliasing the address
			}
			for (LatteTexture* t : {(LatteTexture*)best})
			{
				auto* wt = (WebGPUTexture*)t;
				if (t)
				{
					WGPUTextureViewDescriptor vd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
					vd.dimension = WGPUTextureViewDimension_2D;
					vd.baseMipLevel = std::min<uint32>(s_debugShowTexMip, wgpuTextureGetMipLevelCount(wt->tex) - 1);
					vd.mipLevelCount = 1;
					vd.baseArrayLayer = std::min<uint32>(s_debugShowTexSlice, wt->hostDepthOrLayers - 1);
					vd.arrayLayerCount = 1;
					WGPUTextureComponentSwizzleDescriptor aswz = WGPU_TEXTURE_COMPONENT_SWIZZLE_DESCRIPTOR_INIT;
					if ((s_debugFlags & 16384) && m_hasSwizzle) // debug: show the alpha channel as grey
					{
						aswz.swizzle.r = aswz.swizzle.g = aswz.swizzle.b = WGPUComponentSwizzle_A;
						aswz.swizzle.a = WGPUComponentSwizzle_One;
						vd.nextInChain = &aswz.chain;
					}
					dbgView = srcView = wgpuTextureCreateView(wt->tex, &vd);
					useLinearTexFilter = false;
					static uint64 s_lastShown = 0;
					uint64 shownKey = ((uint64)dbg << 16) ^ (s_debugShowTexMip << 8) ^ s_debugShowTexSlice ^ ((uint64)s_debugShowTexFmt << 48);
					if (shownKey != s_lastShown && (s_lastShown = shownKey))
						printf("[WebGPU] debug show %08x fmt %d %ux%u mips %u layers %u tile %d\n", dbg, (int)wt->fi.format, wt->width, wt->height,
						   wgpuTextureGetMipLevelCount(wt->tex), wt->hostDepthOrLayers, (int)wt->tileMode);
					break;
				}
			}
		}
		if (!srcView && s_debugShowRectWH.load() && view && view->baseTexture)
		{
			// debug: show a magnified pixel rectangle of the scan buffer (cemu_web_debug_show_rect)
			auto* wt = (WebGPUTexture*)view->baseTexture;
			static WGPUTexture s_rectTex = nullptr;
			static uint32 s_rectKey = 0;
			uint32 rxy = s_debugShowRectXY.load(), rwh = s_debugShowRectWH.load();
			uint32 rx = std::min<uint32>(rxy & 0xFFFF, wt->width - 1), ry = std::min<uint32>(rxy >> 16, wt->height - 1);
			uint32 rw = std::min<uint32>(rwh & 0xFFFF, wt->width - rx), rh = std::min<uint32>(rwh >> 16, wt->height - ry);
			uint32 key = (rw | (rh << 16)) ^ ((uint32)wt->fi.format << 24);
			if (!s_rectTex || key != s_rectKey)
			{
				if (s_rectTex)
					wgpuTextureRelease(s_rectTex);
				WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
				td.size = {rw, rh, 1};
				td.format = wt->fi.format;
				td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
				s_rectTex = wgpuDeviceCreateTexture(m_device, &td);
				s_rectKey = key;
			}
			EndPass();
			WGPUTexelCopyTextureInfo cs = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT, cd = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
			cs.texture = wt->tex;
			cs.origin = {rx, ry, 0};
			cd.texture = s_rectTex;
			WGPUExtent3D ext = {rw, rh, 1};
			wgpuCommandEncoderCopyTextureToTexture(Encoder(), &cs, &cd, &ext);
			dbgView = srcView = wgpuTextureCreateView(s_rectTex, nullptr);
			showingRect = true;
			useLinearTexFilter = false;
		}
		} // end !padView debug helpers
		if (!srcView)
			srcView = view->GetSampleView(WGPUTextureViewDimension_2D, 0x0688 << 16); // identity swizzle (x,y,z,w)
		EndPass();

		// Compute blit params (upside-down, sRGB encoding, gamma, upscale/downscale filter)
		bool dstSRGB = (padView ? LatteGPUState.drcBufferUsesSRGB : LatteGPUState.tvBufferUsesSRGB) && (!dbgView || showingRect) && !s_noSrgbOut && !(s_debugFlags & 0x200000);
		if (dstSRGB && view && view->baseTexture && HAS_FLAG(view->format, Latte::E_GX2SURFFMT::FMT_BIT_SRGB))
		{
			WGPUTextureFormat hf = ((WebGPUTexture*)view->baseTexture)->fi.format;
			if (StripSrgb(hf) == hf)
				dstSRGB = false;
		}
		if (!padView)
		{
			static Latte::E_GX2SURFFMT s_loggedScanFmt = (Latte::E_GX2SURFFMT)0xFFFF;
			static float s_loggedGamma = -100.0f;
			if (view && (view->format != s_loggedScanFmt || LatteGPUState.tvGamma != s_loggedGamma))
			{
				s_loggedScanFmt = view->format;
				s_loggedGamma = LatteGPUState.tvGamma;
				printf("[WebGPU] tv gamma (app) %.3f\n", LatteGPUState.tvGamma);
				printf("[WebGPU] scan source latte fmt %04x host fmt %d tvSRGB %d -> encode %d\n", (uint32)view->format, view->baseTexture ? (int)((WebGPUTexture*)view->baseTexture)->fi.format : -1, (int)LatteGPUState.tvBufferUsesSRGB, (int)dstSRGB);
			}
		}
		const auto& cfg = GetConfig();
		float gammaPow = 1.0f;
		if (cfg.overrideAppGammaPreference.GetValue() || fabsf(cfg.userDisplayGamma.GetValue() - 2.2f) > 0.001f)
		{
			float targetG = cfg.overrideAppGammaPreference.GetValue() ? cfg.overrideGammaValue.GetValue() : 2.2f;
			float dispG = cfg.userDisplayGamma.GetValue();
			if (dispG <= 0.05f) dispG = 2.2f;
			gammaPow = std::clamp(targetG / dispG, 0.1f, 4.0f);
		}
		float filterMode = 0.0f;
		if (!dbgView || showingRect)
		{
			sint32 srcW = view && view->baseTexture ? (sint32)((WebGPUTexture*)view->baseTexture)->hostWidth : (sint32)dstW;
			sint32 srcH = view && view->baseTexture ? (sint32)((WebGPUTexture*)view->baseTexture)->hostHeight : (sint32)dstH;
			bool downscaling = (imageWidth <= srcW || imageHeight <= srcH);
			sint32 sf = downscaling ? cfg.downscale_filter.GetValue() : cfg.upscale_filter.GetValue();
			if (GetWebPerfConfig().lowEndBlit.load(std::memory_order_relaxed) && (sf == kBicubicFilter || sf == kBicubicHermiteFilter))
				sf = kLinearFilter; // avoid 16-tap cubic shader on low-end GPUs
			if (sf == kNearestNeighborFilter)
			{
				useLinearTexFilter = false;
				filterMode = 0.0f;
			}
			else if (sf == kLinearFilter)
			{
				useLinearTexFilter = true;
				filterMode = 0.0f;
			}
			else if (sf == kBicubicFilter)
			{
				useLinearTexFilter = true;
				filterMode = 1.0f;
			}
			else if (sf == kBicubicHermiteFilter)
			{
				useLinearTexFilter = true;
				filterMode = 2.0f;
			}
		}
		float blitParams[4] = {
			ActiveSettings::RenderUpsideDownEnabled() ? 1.0f : 0.0f,
			gammaPow,
			dstSRGB ? 1.0f : 0.0f,
			filterMode,
		};
		const uint64 bpOffset = padView ? 256 : 0;
		wgpuQueueWriteBuffer(m_queue, m_blitParamsBuf, bpOffset, blitParams, sizeof(blitParams));

		auto runBlitPass = [&](WGPUTextureView outView, WGPURenderPipeline pipe, bool clearBg, bool allowDebugGrid) {
			WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
			ca.view = outView;
			ca.loadOp = clearBg || (allowDebugGrid && m_debugShow.size()) ? WGPULoadOp_Clear : WGPULoadOp_Load;
			ca.storeOp = WGPUStoreOp_Store;
			ca.clearValue = {0, 0, 0, 1};
			WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
			rpd.colorAttachmentCount = 1;
			rpd.colorAttachments = &ca;
			WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(Encoder(), &rpd);
			wgpuRenderPassEncoderSetPipeline(pass, pipe);
			auto blit = [&](WGPUTextureView v, float x, float y, float w, float h) {
				WGPUBindGroupEntry be[3] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
				be[0].binding = 0;
				be[0].textureView = v;
				be[1].binding = 1;
				be[1].sampler = useLinearTexFilter ? m_blitSamplerLinear : m_blitSamplerNearest;
				be[2].binding = 2;
				be[2].buffer = m_blitParamsBuf;
				be[2].offset = bpOffset;
				be[2].size = 16;
				WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
				bgd.layout = m_blitBGL;
				bgd.entryCount = 3;
				bgd.entries = be;
				WGPUBindGroup bg = wgpuDeviceCreateBindGroup(m_device, &bgd);
				wgpuRenderPassEncoderSetBindGroup(pass, 0, bg, 0, nullptr);
				wgpuRenderPassEncoderSetViewport(pass, x, y, w, h, 0.0f, 1.0f);
				wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
				wgpuBindGroupRelease(bg);
			};
			if (!allowDebugGrid || m_debugShow.empty())
			{
				if (srcView)
				{
					float x = std::clamp<float>(imageX, 0, (float)dstW), y = std::clamp<float>(imageY, 0, (float)dstH);
					float w = std::clamp<float>(imageWidth, 1, (float)dstW - x), h = std::clamp<float>(imageHeight, 1, (float)dstH - y);
					blit(srcView, x, y, w, h);
				}
			}
			else
			{
				if (srcView)
					blit(srcView, 0, 0, 640, 360);
				for (size_t i = 0; i < m_debugShow.size() && i < 3; i++)
				{
					if (!m_debugShow[i].tex)
						continue;
					WGPUTextureViewDescriptor dvd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
					dvd.dimension = WGPUTextureViewDimension_2D;
					dvd.mipLevelCount = 1;
					dvd.arrayLayerCount = 1;
					WGPUTextureView dv = wgpuTextureCreateView(m_debugShow[i].tex, &dvd);
					blit(dv, (float)(((i + 1) & 1) * 640), (float)(((i + 1) >> 1) * 360), 640, 360);
					wgpuTextureViewRelease(dv);
				}
			}
			wgpuRenderPassEncoderEnd(pass);
			wgpuRenderPassEncoderRelease(pass);
		};

		auto runCustomBlitPass = [&](WGPUTextureView outView, WGPUTextureFormat targetFmt, bool clearBg) -> bool {
			if (!shader || !srcView || dbgView)
				return false;
			auto* cvs = (WebGPUShader*)shader->GetVertexShader();
			auto* cps = (WebGPUShader*)shader->GetFragmentShader();
			CustomOutPipe* cop = GetCustomOutputPipe(cvs, cps, targetFmt);
			if (!cop || !cop->pipe)
				return false;
			RendererOutputShader::OutputUniformVariables uv = shader->FillUniformBlockBuffer(*texView, {(int)dstW, (int)dstH}, padView);
			const uint64 uboOff = padView ? 256 : 0;
			wgpuQueueWriteBuffer(m_queue, m_customOutParamsBuf, uboOff, &uv, sizeof(uv));
			WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
			ca.view = outView;
			ca.loadOp = clearBg ? WGPULoadOp_Clear : WGPULoadOp_Load;
			ca.storeOp = WGPUStoreOp_Store;
			ca.clearValue = {0, 0, 0, 1};
			WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
			rpd.colorAttachmentCount = 1;
			rpd.colorAttachments = &ca;
			WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(Encoder(), &rpd);
			wgpuRenderPassEncoderSetPipeline(pass, cop->pipe);
			std::vector<WGPUBindGroupEntry> be;
			{
				WGPUBindGroupEntry e = WGPU_BIND_GROUP_ENTRY_INIT;
				e.binding = 0;
				e.textureView = srcView;
				be.push_back(e);
			}
			{
				WGPUBindGroupEntry e = WGPU_BIND_GROUP_ENTRY_INIT;
				e.binding = SAMPLER_BINDING_OFFSET;
				e.sampler = useLinearTexFilter ? m_blitSamplerLinear : m_blitSamplerNearest;
				be.push_back(e);
			}
			if (cop->hasUbo)
			{
				WGPUBindGroupEntry e = WGPU_BIND_GROUP_ENTRY_INIT;
				e.binding = 1;
				e.buffer = m_customOutParamsBuf;
				e.offset = uboOff;
				e.size = 64;
				be.push_back(e);
			}
			WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
			bgd.layout = cop->bgl;
			bgd.entryCount = be.size();
			bgd.entries = be.data();
			WGPUBindGroup bg = wgpuDeviceCreateBindGroup(m_device, &bgd);
			wgpuRenderPassEncoderSetBindGroup(pass, 0, bg, 0, nullptr);
			float x = std::clamp<float>(imageX, 0, (float)dstW), y = std::clamp<float>(imageY, 0, (float)dstH);
			float w = std::clamp<float>(imageWidth, 1, (float)dstW - x), h = std::clamp<float>(imageHeight, 1, (float)dstH - y);
			wgpuRenderPassEncoderSetViewport(pass, x, y, w, h, 0.0f, 1.0f);
			wgpuRenderPassEncoderDraw(pass, 6, 1, 0, 0);
			wgpuBindGroupRelease(bg);
			wgpuRenderPassEncoderEnd(pass);
			wgpuRenderPassEncoderRelease(pass);
			return true;
		};

		if (!(!padView && !m_debugShow.empty()) && runCustomBlitPass(targetView, m_surfaceFormat, clearBackground))
		{
			// rendered with graphic pack custom output shader
		}
		else
		{
			runBlitPass(targetView, m_blitPipeline, clearBackground, !padView);
		}

		// Optional crisp screenshot readback (requested via F12 / menu)
		int wantShot = s_screenshotReq.load(std::memory_order_acquire);
		if (((wantShot == 1 && !padView) || (wantShot == 2 && padView)) && s_screenshotReq.compare_exchange_strong(wantShot, 0))
		{
			WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
			td.size = {dstW, dstH, 1};
			td.format = WGPUTextureFormat_RGBA8Unorm;
			td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
			WGPUTexture shotTex = wgpuDeviceCreateTexture(m_device, &td);
			WGPUTextureView shotView = wgpuTextureCreateView(shotTex, nullptr);
			if (!runCustomBlitPass(shotView, WGPUTextureFormat_RGBA8Unorm, true))
				runBlitPass(shotView, m_blitPipelineRGBA8, true, false);
			uint32 rowStride = (dstW * 4 + 255) & ~255u;
			uint64 bufSize = (uint64)rowStride * dstH;
			WGPUBuffer shotBuf = CreateBuffer(bufSize, WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead, "screenshot");
			WGPUTexelCopyTextureInfo csrc = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
			csrc.texture = shotTex;
			WGPUTexelCopyBufferInfo cdst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
			cdst.buffer = shotBuf;
			cdst.layout.bytesPerRow = rowStride;
			cdst.layout.rowsPerImage = dstH;
			WGPUExtent3D ext = {dstW, dstH, 1};
			wgpuCommandEncoderCopyTextureToBuffer(Encoder(), &csrc, &cdst, &ext);
			Submit();
			struct MapState { bool ok = false; } ms;
			WGPUBufferMapCallbackInfo mcb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
			mcb.mode = WGPUCallbackMode_WaitAnyOnly;
			mcb.userdata1 = &ms;
			mcb.callback = [](WGPUMapAsyncStatus st, WGPUStringView, void* ud, void*) {
				((MapState*)ud)->ok = (st == WGPUMapAsyncStatus_Success);
			};
			WGPUFutureWaitInfo fwi = {wgpuBufferMapAsync(shotBuf, WGPUMapMode_Read, 0, bufSize, mcb), false};
			wgpuInstanceWaitAny(m_instance, 1, &fwi, UINT64_MAX);
			if (ms.ok)
			{
				const uint8* mapped = (const uint8*)wgpuBufferGetConstMappedRange(shotBuf, 0, bufSize);
				if (mapped)
				{
					s_screenshotRgba.resize((size_t)dstW * dstH * 4);
					for (uint32 y = 0; y < dstH; y++)
						memcpy(s_screenshotRgba.data() + (size_t)y * dstW * 4, mapped + (size_t)y * rowStride, (size_t)dstW * 4);
					s_screenshotW = dstW;
					s_screenshotH = dstH;
					s_screenshotSeq.fetch_add(1, std::memory_order_release);
				}
				wgpuBufferUnmap(shotBuf);
			}
			wgpuTextureViewRelease(shotView);
			wgpuTextureDestroy(shotTex);
			wgpuTextureRelease(shotTex);
			wgpuBufferDestroy(shotBuf);
			wgpuBufferRelease(shotBuf);
		}
		if (dbgView)
			wgpuTextureViewRelease(dbgView);
	}

	void SwapBuffers(bool swapTV, bool swapDRC) override
	{
		if (m_trace)
		{
			m_trace = false;
			puts("[trace] end");
		}
		m_frameDraw = 0;
		if (s_traceRequest.exchange(false))
		{
			m_trace = true;
			m_traceDraw = 0;
			puts("[trace] begin");
		}
		if (s_debugFlags & 8192)
			m_trace = true; // debug: continuous trace (e.g. across a level load)
		if (m_swapCount % 60 == 0)
			EvictStaleTexturesIfOverBudget();
		m_swapCount++;
		const uint32_t zonePrev = g_webZone;
		g_webZone = 0x2001;
		Submit();
		if (s_wgrProf)
		{
			double subNow = emscripten_get_now();
			if (m_lastSubmitNow > 0.0)
			{
				double sdt = subNow - m_lastSubmitNow;
				if (sdt >= 0.0 && sdt < 2000.0 && m_submitDts.size() < 256)
					m_submitDts.push_back((float)sdt);
			}
			m_lastSubmitNow = subNow;
		}
		g_webZone = 0x2002;
		if (m_frameView)
		{
			wgpuTextureViewRelease(m_frameView);
			wgpuTextureRelease(m_frameTexture);
			m_frameView = nullptr;
			m_frameTexture = nullptr;
		}
		if (m_padFrameView)
		{
			wgpuTextureViewRelease(m_padFrameView);
			wgpuTextureRelease(m_padFrameTexture);
			m_padFrameView = nullptr;
			m_padFrameTexture = nullptr;
		}
		{
			WgrScopedTimer _t(m_tYield);
			g_webZone = 0x2003;
			const int vsyncMode = GetConfig().vsync.GetValue();
			const uint32 maxInflight = (vsyncMode >= 2) ? 1u : (uint32)MAX_INFLIGHT_FRAMES;
			// Cap GPU queue depth so heavy GPU scenes cannot pile up commands inside Dawn IPC and trigger multi-frame stalls.
			if (m_queue && m_instance)
			{
				uint32 slot = m_frameDoneIdx % maxInflight;
				if (m_frameDoneValid[slot])
				{
					WGPUFutureWaitInfo wi = {m_frameDoneFuts[slot], false};
					if (wgpuInstanceWaitAny(m_instance, 1, &wi, 0) != WGPUWaitStatus_Success)
						wgpuInstanceWaitAny(m_instance, 1, &wi, UINT64_MAX);
					m_frameDoneValid[slot] = false;
				}
				WGPUQueueWorkDoneCallbackInfo wcb = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
				wcb.mode = WGPUCallbackMode_WaitAnyOnly;
				wcb.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void*, void*) {};
				m_frameDoneFuts[slot] = wgpuQueueOnSubmittedWorkDone(m_queue, wcb);
				m_frameDoneValid[slot] = true;
				m_frameDoneIdx = (slot + 1) % maxInflight;
			}
			if (vsyncMode >= 1)
			{
				double waitMs = wgr_yield_vsync();
				if (waitMs >= 0.0)
				{
					m_lastRafWaitMs = waitMs;
					// Gentle deadband VBlank-margin PLL: on integer refresh multiples (59.94/60/119.88/120/180/240 Hz),
					// keep Submit() centered safely away from VBlank edges so zero frames slip across a VBlank boundary.
					if (m_dispDtMs >= 2.0 && m_dispDtMs <= 35.0)
					{
						sint32 customHz = 0;
						double targetHz = (LatteTiming_getCustomVsyncFrequency(customHz) && customHz > 0) ? (double)customHz : 60.0;
						double targetMs = 1000.0 / targetHz;
						double div = std::max(1.0, std::round(targetMs / m_dispDtMs));
						if (std::abs(targetMs / div - m_dispDtMs) <= 0.8)
						{
							double safeMargin = std::min(m_dispDtMs * 0.25, 3.0);
							double nudgeMs = 0.0;
							if (waitMs < safeMargin)
								nudgeMs = -(safeMargin - waitMs) * 0.12; // pull earlier -> increase margin before VBlank
							else if (waitMs > m_dispDtMs - safeMargin && waitMs < m_dispDtMs + 2.0)
								nudgeMs = (waitMs - (m_dispDtMs - safeMargin)) * 0.12; // push later -> stay clear of previous VBlank
							if (nudgeMs != 0.0)
								LatteTiming_WebNudgePhaseNs((sint64)(nudgeMs * 1e6));
						}
					}
				}
			}
			else
			{
				wgr_yield(); // let the browser present the canvas frame
			}
			g_webZone = 0x2004;
		}
		if (s_wgrProf)
		{
			double swapNow = emscripten_get_now();
			if (m_lastSwapNow > 0.0)
			{
				double dt = swapNow - m_lastSwapNow;
				if (dt >= 0.0 && dt < 2000.0 && m_swapDts.size() < 256)
					m_swapDts.push_back((float)dt);
			}
			m_lastSwapNow = swapNow;
		}
		if (s_reloadGfxPacksReq.exchange(false, std::memory_order_acq_rel))
		{
			for (auto& kv : m_customOutPipes)
			{
				if (kv.second.pipe) wgpuRenderPipelineRelease(kv.second.pipe);
				if (kv.second.bgl) wgpuBindGroupLayoutRelease(kv.second.bgl);
			}
			m_customOutPipes.clear();
			for (const auto& gp : GraphicPack2::GetActiveGraphicPacks())
			{
				if (!gp || gp->RequiresRestart(false, true))
					continue;
				if (gp->HasShaders() || gp->HasPatches() || gp->HasCustomVSyncFrequency())
				{
					if (gp->Reload())
					{
						for (const auto& cs : gp->GetCustomShaders())
						{
							LatteConst::ShaderType st = LatteConst::ShaderType::Pixel;
							if (cs.type == GraphicPack2::GP_SHADER_TYPE::VERTEX) st = LatteConst::ShaderType::Vertex;
							else if (cs.type == GraphicPack2::GP_SHADER_TYPE::GEOMETRY) st = LatteConst::ShaderType::Geometry;
							LatteAsyncCommands_queueDeleteShader(cs.shader_base_hash, cs.shader_aux_hash, st);
						}
					}
				}
			}
			printf("[WebGPU] reloaded active graphic pack shaders/patches\n");
		}
		ReportTimers();
		g_webZone = zonePrev;
	}

	void ReportTimers()
	{
		double now = emscripten_get_now();
		if (now - m_tLastReport >= 1000.0)
		{
			if (!s_wgrProf)
			{
				if (m_newShaders > 0)
					printf("[WebGPU] shaders 0 (%u new)\n", m_newShaders);
				m_newPipelines = m_newShaders = m_pipelineWaits = 0;
				m_uploadBytes = 0;
				m_reportDraws = 0;
				m_submitsInReport = 0;
				m_readbackForced = 0;
				m_feedbackCopiesMade = m_feedbackCopiesReused = 0;
				m_bcDirectUploads = m_bcStagedUploads = 0;
				m_bgHits = m_bgMisses = m_uniformReused = m_uniformUploaded = m_stateSkipped = 0;
				m_statLastPassSerial = m_passSerial;
				m_statFboPasses = m_statProxyPasses = 0;
				m_feedbackByTex.clear();
				m_feedbackByShader.clear();
				m_endPassSites.clear();
				m_xfbDraws = 0;
				m_tLastReport = now;
				return;
			}
			if (!m_swapDts.empty())
			{
				std::sort(m_swapDts.begin(), m_swapDts.end());
				size_t n = m_swapDts.size();
				float mn = m_swapDts[0];
				float p50 = m_swapDts[n / 2];
				float p95 = m_swapDts[std::min(n - 1, (n * 95) / 100)];
				float p99 = m_swapDts[std::min(n - 1, (n * 99) / 100)];
				float mx = m_swapDts[n - 1];
				uint32 jank20 = 0, jank25 = 0;
				for (float d : m_swapDts)
				{
					if (d > 20.0f) jank20++;
					if (d > 25.0f) jank25++;
				}
				printf("[WebGPU] frame pace (%zu frames, vsync=%d, disp=%.2fms, wait=%.2fms): min=%.2fms p50=%.2fms p95=%.2fms p99=%.2fms max=%.2fms jank>20ms=%u >25ms=%u submits=%u\n",
					n, GetConfig().vsync.GetValue(), m_dispDtMs, m_lastRafWaitMs,
					mn, p50, p95, p99, mx, jank20, jank25, m_submitsInReport);
				m_swapDts.clear();
			}
			if (!m_submitDts.empty())
			{
				std::sort(m_submitDts.begin(), m_submitDts.end());
				size_t sn = m_submitDts.size();
				uint32 sj20 = 0;
				for (float d : m_submitDts) if (d > 20.0f) sj20++;
				printf("[WebGPU] frame pace (emu submit, %zu frames): min=%.2fms p50=%.2fms p95=%.2fms p99=%.2fms max=%.2fms jank>20ms=%u\n",
					sn, m_submitDts[0], m_submitDts[sn / 2], m_submitDts[std::min(sn - 1, (sn * 95) / 100)],
					m_submitDts[std::min(sn - 1, (sn * 99) / 100)], m_submitDts[sn - 1], sj20);
				m_submitDts.clear();
			}
			m_submitsInReport = 0;
			printf("[WebGPU] ms/s: beginSeq %.0f draw %.0f (pipelines %.0f, %u new, %u waited) shaders %.0f (%u new) yield %.0f uploads %.1f MB draws %u\n", m_tBegin, m_tDraw, m_tPipeline, m_newPipelines, m_pipelineWaits, m_tShader, m_newShaders, m_tYield, m_uploadBytes / 1e6, m_reportDraws);
			extern std::atomic<uint32> g_rbStarted, g_rbCollected, g_rbOk, g_rbSkipped, g_rbInitiated;
			printf("[WebGPU] readback forced %u wait %.0f ms/s started %u collected %u ok %u skipped %u initiated %u\n", m_readbackForced, m_tReadbackWait, g_rbStarted.load(), g_rbCollected.load(), g_rbOk.load(), g_rbSkipped.load(), g_rbInitiated.load());
			m_readbackForced = 0;
			m_tReadbackWait = 0;
			extern double g_webCPIdleMs, g_webCPSemWaitMs, g_webCPFlipWaitMs, g_webCPWaitRegMemMs;
			extern std::atomic<uint64> g_webDrawDoneWaitUs, g_webDrawDoneCalls, g_webVsyncWaitUs;
			static uint64 s_lastDD = 0, s_lastDDCalls = 0, s_lastVs = 0;
			uint64 dd = g_webDrawDoneWaitUs.load(), ddc = g_webDrawDoneCalls.load(), vs = g_webVsyncWaitUs.load();
			printf("[WebGPU] gpu thread waits ms/s: no commands %.0f waitRegMem %.0f semaphore %.0f flip %.0f | game waits ms/s: GX2DrawDone %.0f (%llu calls) GX2WaitForVsync %.0f\n", g_webCPIdleMs, g_webCPWaitRegMemMs, g_webCPSemWaitMs, g_webCPFlipWaitMs,
				(double)(dd - s_lastDD) / 1000.0, (unsigned long long)(ddc - s_lastDDCalls), (double)(vs - s_lastVs) / 1000.0);
			printf("[WebGPU] passes/s: %llu (fbo passes %llu, proxied attachments %llu, feedback copies %u reused %u)\n", (unsigned long long)(m_passSerial - m_statLastPassSerial), (unsigned long long)m_statFboPasses, (unsigned long long)m_statProxyPasses, m_feedbackCopiesMade, m_feedbackCopiesReused);
			m_feedbackCopiesMade = m_feedbackCopiesReused = 0;
			printf("[WebGPU] passes buffer cache uploads/s: direct %u, in command stream %u\n", m_bcDirectUploads, m_bcStagedUploads);
			m_bcDirectUploads = m_bcStagedUploads = 0;
			{
				std::vector<std::pair<uint32, WebGPUTexture*>> v;
				for (auto& [t, n] : m_feedbackByTex)
					v.emplace_back(n, t);
				std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
				std::string str;
				char tmp[128];
				for (size_t k = 0; k < v.size() && k < 8; k++)
				{
					snprintf(tmp, sizeof(tmp), " %08x/f%d/%ux%ux%u/m%u=%u", (uint32)v[k].second->physAddress, (int)v[k].second->fi.format, v[k].second->width, v[k].second->height, v[k].second->hostDepthOrLayers, v[k].second->hostMipLevels, v[k].first);
					str += tmp;
				}
				if (!str.empty())
					printf("[WebGPU] passes feedback by texture:%s\n", str.c_str());
				m_feedbackByTex.clear();
				std::vector<std::pair<uint32, std::pair<uint64, uint32>>> vs;
				for (auto& [k, n] : m_feedbackByShader)
					vs.emplace_back(n, k);
				std::sort(vs.begin(), vs.end(), [](auto& a, auto& b) { return a.first > b.first; });
				str.clear();
				for (size_t k = 0; k < vs.size() && k < 8; k++)
				{
					snprintf(tmp, sizeof(tmp), " %016llx/s%u/u%u=%u", (unsigned long long)vs[k].second.first, vs[k].second.second / 100, vs[k].second.second % 100, vs[k].first);
					str += tmp;
				}
				if (!str.empty())
					printf("[WebGPU] passes feedback by shader:%s\n", str.c_str());
				m_feedbackByShader.clear();
			}
			{
				std::vector<std::pair<uint32, uint32>> v(m_endPassSites.begin(), m_endPassSites.end());
				std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
				std::string line = "[WebGPU] passes closed at line:";
				for (size_t k = 0; k < v.size() && k < 10; k++)
					line += fmt::format(" {}={}", v[k].first, v[k].second);
				puts(line.c_str());
				m_endPassSites.clear();
			}
			m_statLastPassSerial = m_passSerial;
			m_statFboPasses = m_statProxyPasses = 0;
			s_lastDD = dd;
			s_lastDDCalls = ddc;
			s_lastVs = vs;
			g_webCPIdleMs = g_webCPSemWaitMs = g_webCPFlipWaitMs = g_webCPWaitRegMemMs = 0;
			printf("[WebGPU] draw breakdown ms/s: sync %.0f getPipeline %.0f bindGroups %.0f vertex+draw %.0f | bg cache hits %u misses %u | uniforms reused %u uploaded %u | state calls skipped %u\n", m_tSync, m_tGetPipe, m_tBind, m_tVtx, m_bgHits, m_bgMisses, m_uniformReused, m_uniformUploaded, m_stateSkipped);
			printf("[WebGPU] detail: indices %.0f ms, uniforms %.0f ms (cmp %.1f MB copy %.1f MB flush %.1f MB) | beginSeq(sh %.0f fbo %.0f tex %.0f apply %.0f) | vtx(beginPass %.0f flush %.0f repack %.0f/%u)\n",
				m_tIdx, m_tUni, m_uniformCmpBytes / 1e6, m_uniformCopyBytes / 1e6, m_uniformFlushBytes / 1e6,
				m_tBeginSh, m_tBeginFbo, m_tBeginTex, m_tBeginApply,
				m_tVtxBeginPass, m_tPassFlush, m_tVtxRepack, m_vtxRepackCount);
			{
				extern std::atomic<uint32> g_webFibersLive, g_webFibersPeak, g_webFibersCreated;
				struct mallinfo mi = mallinfo();
				printf("[WebGPU] mem: wasmHeap %.1f MB (live %.1f free %.1f) | fibers %u/%u (created %u) | tex %llu (%.1f MB) fbk %.1f MB | pipes %zu bgl %zu bg %u | rbPool %zu (created %llu)\n",
					(double)(uintptr_t)sbrk(0) / (1024.0 * 1024.0), mi.uordblks / (1024.0 * 1024.0), mi.fordblks / (1024.0 * 1024.0),
					g_webFibersLive.load(std::memory_order_relaxed), g_webFibersPeak.load(std::memory_order_relaxed), g_webFibersCreated.load(std::memory_order_relaxed),
					(unsigned long long)s_liveTexCount,
					s_liveTexBytes / (1024.0 * 1024.0), s_liveFeedbackBytes / (1024.0 * 1024.0),
					m_pipelines.size(), m_bglCache.size(), m_bgCacheCount, m_rbBufPool.size(), (unsigned long long)s_rbCreated);
			}
			m_tIdx = m_tUni = 0;
			m_tBeginSh = m_tBeginFbo = m_tBeginTex = m_tBeginApply = 0;
			m_tVtxBeginPass = m_tVtxRepack = m_tPassFlush = 0;
			m_vtxRepackCount = 0;
			m_uniformCmpBytes = m_uniformCopyBytes = m_uniformFlushBytes = 0;
			m_bgHits = m_bgMisses = m_uniformReused = m_uniformUploaded = m_stateSkipped = 0;
			m_tBegin = m_tDraw = m_tPipeline = m_tShader = m_tYield = 0;
			m_tSync = m_tGetPipe = m_tBind = m_tVtx = 0;
			m_newPipelines = m_newShaders = m_pipelineWaits = 0;
			m_uploadBytes = 0;
			m_reportDraws = 0;
			m_tLastReport = now;
			if (m_xfbDraws || m_xfbSkipped)
				printf("[WebGPU] streamout draws %u skipped %u\n", m_xfbDraws, m_xfbSkipped);
			m_xfbDraws = 0;
			if (m_rtStatsEnabled)
			{
				std::string line = "[WebGPU] RT draws:";
				for (auto& it : m_rtStats)
					line += fmt::format(" [fmt {} {}x{}{}]={}", (it.first >> 40) & 0xFFFF, (it.first >> 20) & 0xFFFFF, it.first & 0xFFFFF, (it.first >> 63) ? " +D" : "", it.second);
				puts(line.c_str());
				m_rtStats.clear();
				puts(fmt::format("[WebGPU] skipped: seq {} sp5 {} rects {} gs {} noshader {} fbo {} pipeline {} sp8 {} | rects drawn {} dummyTex(noview) {} dummyTex(incompatible) {}", m_skip[0], m_skip[1], m_skip[2], m_skip[3], m_skip[4], m_skip[5], m_skip[6], m_skip[7], m_skip[2], m_skip[8], m_skip[9]).c_str());
				memset(m_skip, 0, sizeof(m_skip));
			}
		}
	}

	void Flush(bool waitIdle) override
	{
		Submit();
		if (waitIdle && m_queue && m_instance)
		{
			WGPUQueueWorkDoneCallbackInfo wcb = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
			wcb.mode = WGPUCallbackMode_WaitAnyOnly;
			wcb.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void*, void*) {};
			WGPUFutureWaitInfo wi = {wgpuQueueOnSubmittedWorkDone(m_queue, wcb), false};
			wgpuInstanceWaitAny(m_instance, 1, &wi, UINT64_MAX);
		}
	}
	void NotifyLatteCommandProcessorIdle() override { Submit(); }
	bool ImguiBegin(bool mainWindow) override { return false; }
	void ImguiEnd() override {}
	ImTextureID GenerateTexture(const std::vector<uint8>& data, const Vector2i& size) override { return nullptr; }
	void DeleteTexture(ImTextureID id) override {}
	void DeleteFontTextures() override {}
	void AppendOverlayDebugInfo() override {}

	// ---------------------------------------------------------------- render targets
	void renderTarget_setViewport(float x, float y, float width, float height, float nearZ, float farZ, bool halfZ) override
	{
		m_viewport[0] = x;
		m_viewport[1] = y;
		m_viewport[2] = width;
		m_viewport[3] = height;
		m_viewport[4] = nearZ;
		m_viewport[5] = farZ;
	}
	void renderTarget_setScissor(sint32 scissorX, sint32 scissorY, sint32 scissorWidth, sint32 scissorHeight) override
	{
		m_scissor[0] = scissorX;
		m_scissor[1] = scissorY;
		m_scissor[2] = scissorWidth;
		m_scissor[3] = scissorHeight;
	}
	LatteCachedFBO* rendertarget_createCachedFBO(uint64 key) override { return new WebGPUFBO(key); }
	void rendertarget_deleteCachedFBO(LatteCachedFBO* fbo) override
	{
		if (m_passFBO == fbo)
			EndPass();
		if (m_boundFBO == fbo)
		{
			m_boundFBO = nullptr;
			m_boundFboGen++;
			if (m_boundFboGen == 0)
				m_boundFboGen = 1;
			m_boundFboFormatHash = 0;
			m_boundFboAliasMask = 0;
			m_boundFboSmallOnly = false;
		}
		// the caller (LatteMRT::DeleteCachedFBO) deletes the object
	}
	void rendertarget_bindFramebufferObject(LatteCachedFBO* cfbo) override
	{
		m_boundFBO = (WebGPUFBO*)cfbo;
		m_boundFboGen++;
		if (m_boundFboGen == 0) [[unlikely]]
		{
			m_boundFboGen = 1;
			for (LatteTexture* t : LatteTexture::GetAllTextures())
				if (t)
					((WebGPUTexture*)t)->boundColorGen = 0;
		}
		if (!m_boundFBO)
		{
			m_boundFboFormatHash = 0;
			m_boundFboAliasMask = 0;
			m_boundFboSmallOnly = false;
			return;
		}
		m_boundFboAliasMask = AliasedColorMask(m_boundFBO);
		uint64 h = 0xcbf29ce484222325ull;
		auto mix = [&](uint64 v) { h = (h ^ v) * 0x100000001b3ull; };
		bool small = false, large = false, mustWait = false;
		const bool hasDepth = m_boundFBO->depthBuffer.texture != nullptr;
		for (int i = 0; i < 8; i++)
		{
			auto* cv = m_boundFBO->colorBuffer[i].texture;
			if (cv)
			{
				auto* bt = (WebGPUTexture*)cv->baseTexture;
				bt->boundColorGen = m_boundFboGen;
				mix((uint64)bt->fi.format);
				uint32 mw = std::max<uint32>(1, bt->width >> cv->firstMip), mh = std::max<uint32>(1, bt->height >> cv->firstMip);
				(mw <= 64 && mh <= 64 ? small : large) = true;
				// Never skip one-shot offscreen texture bakes (integer GPU BCn compression, array/cube/3D slices,
				// or <=512x512 non-depth render-to-texture splats like BotW terrain material tiles).
				if (bt->fi.kind == FormatInfo::Kind::Uint || bt->fi.kind == FormatInfo::Kind::Sint ||
					bt->hostDepthOrLayers > 1 || bt->hostDim == WGPUTextureDimension_3D ||
					(!hasDepth && mw <= 512 && mh <= 512))
					mustWait = true;
			}
			else
				mix(0);
		}
		mix(m_boundFBO->depthBuffer.texture ? (uint64)((WebGPUTexture*)m_boundFBO->depthBuffer.texture->baseTexture)->fi.format : 0);
		mix(m_boundFboAliasMask);
		m_boundFboFormatHash = h;
		m_boundFboSmallOnly = (small && !large) || mustWait;
	}

	bool IsFBORenderable(WebGPUFBO* fbo)
	{
		for (uint32 i = 0; i < 8; i++)
			if (fbo->colorBuffer[i].texture && !((WebGPUTextureView*)fbo->colorBuffer[i].texture)->GetRenderTargetView())
				return false;
		if (fbo->depthBuffer.texture && !((WebGPUTextureView*)fbo->depthBuffer.texture)->GetRenderTargetView())
			return false;
		return true;
	}

	// color buffers that alias a later color buffer of the same FBO (same texture view). WebGPU can not bind one
	// subresource twice; on hardware the higher numbered target is written last and wins, so drop the lower ones.
	static uint8 AliasedColorMask(LatteCachedFBO* fbo)
	{
		uint8 mask = 0;
		for (int i = 0; i < 8; i++)
		{
			auto* a = fbo->colorBuffer[i].texture;
			if (!a)
				continue;
			for (int j = i + 1; j < 8; j++)
			{
				auto* b = fbo->colorBuffer[j].texture;
				if (b && (b == a || (b->baseTexture == a->baseTexture && b->firstMip == a->firstMip && b->firstSlice == a->firstSlice)))
				{
					mask |= 1 << i;
					break;
				}
			}
		}
		return mask;
	}

	void BeginPassForFBO(WebGPUFBO* fbo)
	{
		if (m_fastPass && m_passFBO == fbo)
			return;
		uint8 aliasMask = (fbo == m_boundFBO) ? m_boundFboAliasMask : AliasedColorMask(fbo);
		// Fuse closing the previous fast pass into wgr_begin_fbo_pass unless an XFB pass or proxy copybacks must run first
		if (m_pass || !m_passCopyBacks.empty())
			EndPass();
		else if (m_fastPass && m_occOpenInPass)
		{
			EnsurePassCmdSpace(1);
			m_passCmdBuf[m_passCmdCount++] = 12u;
			m_occOpenInPass = false;
		}
		// pass size: the depth buffer if present (depth can not be proxied), else the first color buffer
		uint32 mip, slice, w, h;
		bool haveRef = false;
		if (fbo->depthBuffer.texture)
		{
			GetAttachmentInfo(fbo->depthBuffer.texture, mip, slice, m_passW, m_passH);
			haveRef = true;
		}
		uint32 viewPtrs[8]{};
		uint32 slices[8] = {WGPU_DEPTH_SLICE_UNDEFINED, WGPU_DEPTH_SLICE_UNDEFINED, WGPU_DEPTH_SLICE_UNDEFINED, WGPU_DEPTH_SLICE_UNDEFINED,
		                    WGPU_DEPTH_SLICE_UNDEFINED, WGPU_DEPTH_SLICE_UNDEFINED, WGPU_DEPTH_SLICE_UNDEFINED, WGPU_DEPTH_SLICE_UNDEFINED};
		uint32 colorCount = 0;
		for (uint32 i = 0; i < 8; i++)
		{
			if (fbo->colorBuffer[i].texture && !((aliasMask >> i) & 1))
			{
				GetAttachmentInfo(fbo->colorBuffer[i].texture, mip, slice, w, h);
				if (!haveRef)
				{
					m_passW = w;
					m_passH = h;
					haveRef = true;
				}
				auto* bt = (WebGPUTexture*)fbo->colorBuffer[i].texture->baseTexture;
				WGPUTextureView tv = ((WebGPUTextureView*)fbo->colorBuffer[i].texture)->GetRenderTargetView();
				bt->writeGen++;
				if (bt->hostDim == WGPUTextureDimension_3D)
					slices[i] = ((WebGPUTextureView*)fbo->colorBuffer[i].texture)->GetRenderTargetDepthSlice();
				if (w != m_passW || h != m_passH)
				{
					if (s_wgrProf && m_loggedProxyMismatches.size() < 24)
					{
						uint64 pkey = ((uint64)(uint32)bt->physAddress << 32) | ((uint64)(w & 0xFFFF) << 16) | (m_passW & 0xFFFF);
						if (m_loggedProxyMismatches.insert(pkey).second)
							printf("[WebGPU] proxy RT c%u %08x fmt %d guest %ux%u host %ux%u (rt=%d ov=%d mips=%u) vs pass %ux%u\n",
								i, (uint32)bt->physAddress, (int)bt->fi.format, bt->width, bt->height, w, h,
								(int)bt->webCreatedAsRT, (int)bt->overwriteInfo.hasResolutionOverwrite, bt->mipLevels, m_passW, m_passH);
					}
					if (m_fastPass)
						EndPass(); // close previous pass before encoding proxy copy
					ProxyTex& proxy = GetProxy(bt->fi.format, m_passW, m_passH, i);
					PassCopyBack cb{proxy.tex, bt->tex, mip, slice, std::min(w, m_passW), std::min(h, m_passH)};
					wgr_copy_tex_to_tex(Encoder(), nullptr, 0, 0, bt->tex, mip, 0, 0, slice, proxy.tex, 0, 0, 0, 0, cb.w, cb.h, 1);
					m_passCopyBacks.push_back(cb);
					m_statProxyPasses++;
					tv = proxy.view;
					slices[i] = WGPU_DEPTH_SLICE_UNDEFINED;
				}
				viewPtrs[i] = (uint32)(uintptr_t)tv;
				colorCount = i + 1;
			}
		}
		WGPUTextureView depthView = nullptr;
		int hasStencil = 0;
		if (fbo->depthBuffer.texture)
		{
			auto* dt = (WebGPUTexture*)fbo->depthBuffer.texture->baseTexture;
			depthView = ((WebGPUTextureView*)fbo->depthBuffer.texture)->GetRenderTargetView();
			hasStencil = dt->fi.hasStencil ? 1 : 0;
		}
		WebGPUOccBatch* occBatch = nullptr;
		WGPUQuerySet occQs = nullptr;
		if (m_activeOccQuery)
		{
			occBatch = AcquireCurOccBatch();
			if (occBatch)
				occQs = occBatch->querySet;
		}
		const int endPrev = m_fastPass ? 1 : 0;
		if (endPrev && s_wgrProf) [[unlikely]]
			m_endPassSites[__LINE__]++;
		wgr_begin_fbo_pass(Encoder(), m_passCmdBuf, m_passCmdCount, endPrev, colorCount, viewPtrs, slices, depthView, hasStencil, occQs);
		if (endPrev)
			m_passCmdCount = 0;
		m_fastPass = true;
		m_passSerial++;
		m_statFboPasses++;
		m_passFBO = fbo;
		m_passOccBatch = occBatch;
		if (m_activeOccQuery)
			OccBeginInCurrentPass(m_activeOccQuery);
	}

	// ---------------------------------------------------------------- textures
	void* texture_acquireTextureUploadBuffer(uint32 size) override
	{
		if (m_uploadBuffer.size() < size)
			m_uploadBuffer.resize(size);
		return m_uploadBuffer.data();
	}
	void texture_releaseTextureUploadBuffer(uint8* mem) override
	{
		if (m_uploadBuffer.capacity() > SCRATCH_SHRINK_THRESHOLD)
			std::vector<uint8>().swap(m_uploadBuffer);
	}

	TextureDecoder* texture_chooseDecodedFormat(Latte::E_GX2SURFFMT format, bool isDepth, Latte::E_DIM dim, uint32 width, uint32 height) override
	{
		return GetFormatInfo(format, isDepth).decoder;
	}

	void texture_loadSlice(LatteTexture* hostTexture, sint32 width, sint32 height, sint32 depth, void* pixelData, sint32 sliceIndex, sint32 mipIndex, uint32 compressedImageSize) override
	{
		auto* t = (WebGPUTexture*)hostTexture;
		t->writeGen++;
		t->contentGen++;
		if (m_trace)
			printf("[trace] upload %d/%ux%u@%08x mip%d slice%d\n", (int)t->fi.format, t->width, t->height, t->physAddress, mipIndex, sliceIndex);
		if (s_debugDumpUpload.load() && s_debugDumpUpload.load() == t->physAddress && mipIndex == 0 && sliceIndex == 0)
		{
			// debug: print decoded rows (first bytes + bytes at 3/4 and 7/8 of the row)
			uint32 rb = ((width + t->fi.blockSize - 1) / t->fi.blockSize) * t->fi.bytesPerBlock;
			printf("[trace]upl %08x fmt %d %dx%d rowBytes %u\n", t->physAddress, (int)t->fi.format, width, height, rb);
			for (sint32 y = 0; y < std::min<sint32>(height, 8); y++)
			{
				const uint8* r = (const uint8*)pixelData + y * rb;
				printf("[trace]upl row%d: %02x %02x %02x %02x | %02x %02x | %02x %02x\n", y, r[0], r[1], r[rb / 4], r[rb / 2], r[rb * 3 / 4], r[rb * 3 / 4 + 1], r[rb * 7 / 8], r[rb - 1]);
			}
		}
		if (!t->tex)
			return;
		if (t->webMipSkip > 0)
		{
			if (mipIndex < (sint32)t->webMipSkip)
				return;
			mipIndex -= (sint32)t->webMipSkip;
			if (mipIndex >= (sint32)t->hostMipLevels)
				return;
		}
		if (t->fi.isDepth)
		{
			// WebGPU forbids buffer-to-depth copies directly: upload to a temporary color texture and draw into depth.
			if (t->hostDim != WGPUTextureDimension_2D || (t->fi.format != WGPUTextureFormat_Depth32Float && t->fi.format != WGPUTextureFormat_Depth16Unorm))
				return;
			WGPUTextureFormat tmpFmt = (t->fi.format == WGPUTextureFormat_Depth32Float) ? WGPUTextureFormat_R32Float : (g_hasUnorm16 ? WGPUTextureFormat_R16Unorm : WGPUTextureFormat_R32Float);
			uint32 bpp = (tmpFmt == WGPUTextureFormat_R32Float) ? 4u : 2u;
			uint32 uw = std::max<uint32>(1, (uint32)width), uh = std::max<uint32>(1, (uint32)height);
			uint32 rowBytes = uw * bpp;
			uint32 rowPitch = AlignUp(rowBytes, 256);
			std::vector<uint8> tmpBuf((size_t)rowPitch * uh, 0);
			if (t->fi.format == WGPUTextureFormat_Depth16Unorm && tmpFmt == WGPUTextureFormat_R32Float)
			{
				const uint16* src16 = (const uint16*)pixelData;
				for (uint32 y = 0; y < uh; y++)
				{
					float* dstF = (float*)(tmpBuf.data() + (size_t)y * rowPitch);
					for (uint32 x = 0; x < uw; x++)
						dstF[x] = (float)src16[y * uw + x] / 65535.0f;
				}
			}
			else
			{
				for (uint32 y = 0; y < uh; y++)
					memcpy(tmpBuf.data() + (size_t)y * rowPitch, (const uint8*)pixelData + (size_t)y * rowBytes, rowBytes);
			}
			WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
			td.size = {uw, uh, 1};
			td.format = tmpFmt;
			td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
			WGPUTexture tmpTex = wgpuDeviceCreateTexture(m_device, &td);
			WGPUTexelCopyTextureInfo dstInfo = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
			dstInfo.texture = tmpTex;
			WGPUTexelCopyBufferLayout lay = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
			lay.bytesPerRow = rowPitch;
			lay.rowsPerImage = uh;
			WGPUExtent3D ext = {uw, uh, 1};
			wgpuQueueWriteTexture(m_queue, &dstInfo, tmpBuf.data(), tmpBuf.size(), &lay, &ext);
			EndPass();
			WGPUTextureViewDescriptor svd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
			svd.dimension = WGPUTextureViewDimension_2D;
			svd.mipLevelCount = 1;
			svd.arrayLayerCount = 1;
			svd.format = tmpFmt;
			WGPUTextureView srcView = wgpuTextureCreateView(tmpTex, &svd);
			WGPUTextureViewDescriptor dvd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
			dvd.dimension = WGPUTextureViewDimension_2D;
			dvd.baseMipLevel = std::min<uint32>((uint32)mipIndex, t->hostMipLevels - 1);
			dvd.mipLevelCount = 1;
			dvd.baseArrayLayer = std::min<uint32>((uint32)sliceIndex, t->hostDepthOrLayers - 1);
			dvd.arrayLayerCount = 1;
			WGPUTextureView dstView = wgpuTextureCreateView(t->tex, &dvd);
			WGPURenderPipeline pipeline = GetColorToDepthPipeline(t->fi.format);
			WGPUBindGroupEntry be = WGPU_BIND_GROUP_ENTRY_INIT;
			be.binding = 0;
			be.textureView = srcView;
			WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
			bgd.layout = m_c2dBGL;
			bgd.entryCount = 1;
			bgd.entries = &be;
			WGPUBindGroup bg = wgpuDeviceCreateBindGroup(m_device, &bgd);
			WGPURenderPassDepthStencilAttachment da = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
			da.view = dstView;
			da.depthLoadOp = WGPULoadOp_Load;
			da.depthStoreOp = WGPUStoreOp_Store;
			da.depthClearValue = 1.0f;
			WGPURenderPassDescriptor rp = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
			rp.depthStencilAttachment = &da;
			uint32 dw = std::max<uint32>(1, t->hostWidth >> dvd.baseMipLevel), dh = std::max<uint32>(1, t->hostHeight >> dvd.baseMipLevel);
			WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(Encoder(), &rp);
			wgpuRenderPassEncoderSetPipeline(pass, pipeline);
			wgpuRenderPassEncoderSetBindGroup(pass, 0, bg, 0, nullptr);
			wgpuRenderPassEncoderSetViewport(pass, 0, 0, (float)dw, (float)dh, 0.0f, 1.0f);
			wgpuRenderPassEncoderSetScissorRect(pass, 0, 0, std::min(uw, dw), std::min(uh, dh));
			wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
			wgpuRenderPassEncoderEnd(pass);
			wgpuRenderPassEncoderRelease(pass);
			m_passSerial++;
			wgpuBindGroupRelease(bg);
			wgpuTextureViewRelease(srcView);
			wgpuTextureViewRelease(dstView);
			DeferDestroyTexture(tmpTex);
			return;
		}
		uint32 bw = (width + t->fi.blockSize - 1) / t->fi.blockSize;
		uint32 bh = (height + t->fi.blockSize - 1) / t->fi.blockSize;
		uint32 rowBytes = bw * t->fi.bytesPerBlock;
		uint32 rowPitch = AlignUp(rowBytes, 256);
		uint32 total = rowPitch * bh;
		m_uploadBytes += total;
		WGPUBuffer srcBuf = m_stagingRing;
		uint32 off = 0;
		bool oneShot = total > STAGING_RING_SIZE / 2;
		if (oneShot)
			srcBuf = CreateBuffer(total, WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst, "stagingTmp");
		else
			off = RingAlloc(m_stagingRingPos, STAGING_RING_SIZE, total, 256);
		if (t->fi.conv16ToF16)
		{
			auto f32ToF16 = [](float f) -> uint16 {
				uint32 b;
				memcpy(&b, &f, 4);
				uint16 sign = (uint16)((b >> 16) & 0x8000u);
				int exp = (int)((b >> 23) & 0xFFu) - 127 + 15;
				uint32 mant = b & 0x7FFFFFu;
				if (exp <= 0)
					return sign;
				if (exp >= 31)
					return (uint16)(sign | 0x7BFFu);
				return (uint16)(sign | ((uint16)exp << 10) | (uint16)(mant >> 13));
			};
			m_uniformScratch.resize(total);
			const uint32 wordsPerRow = rowBytes / 2;
			const bool isSnorm = (t->fi.conv16ToF16 == 2);
			for (uint32 y = 0; y < bh; y++)
			{
				const uint16* srcRow = (const uint16*)((const uint8*)pixelData + (size_t)y * rowBytes);
				uint16* dstRow = (uint16*)(m_uniformScratch.data() + (size_t)y * rowPitch);
				if (isSnorm)
				{
					for (uint32 i = 0; i < wordsPerRow; i++)
						dstRow[i] = f32ToF16(std::max(-1.0f, (float)(sint16)srcRow[i] / 32767.0f));
				}
				else
				{
					for (uint32 i = 0; i < wordsPerRow; i++)
						dstRow[i] = f32ToF16((float)srcRow[i] / 65535.0f);
				}
			}
			wgpuQueueWriteBuffer(m_queue, srcBuf, off, m_uniformScratch.data(), total);
			if (m_uniformScratch.capacity() > SCRATCH_SHRINK_THRESHOLD)
				std::vector<uint8>().swap(m_uniformScratch);
		}
		else if (rowPitch == rowBytes)
			wgpuQueueWriteBuffer(m_queue, srcBuf, off, pixelData, std::min<uint32>(total, compressedImageSize ? AlignUp(compressedImageSize, 4) : total));
		else
		{
			m_uniformScratch.resize(total);
			for (uint32 y = 0; y < bh; y++)
				memcpy(m_uniformScratch.data() + y * rowPitch, (uint8*)pixelData + y * rowBytes, rowBytes);
			wgpuQueueWriteBuffer(m_queue, srcBuf, off, m_uniformScratch.data(), total);
			if (m_uniformScratch.capacity() > SCRATCH_SHRINK_THRESHOLD)
				std::vector<uint8>().swap(m_uniformScratch);
		}
		EndPass();
		WGPUTexelCopyBufferInfo src = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
		src.buffer = srcBuf;
		src.layout.offset = off;
		src.layout.bytesPerRow = rowPitch;
		src.layout.rowsPerImage = bh;
		WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
		dst.texture = t->tex;
		dst.mipLevel = mipIndex;
		dst.origin = {0, 0, (uint32)sliceIndex};
		dst.aspect = t->fi.isDepth ? WGPUTextureAspect_DepthOnly : WGPUTextureAspect_All;
		// copy extent must be block aligned and within the (physical) mip size
		uint32 mipW = std::max<uint32>(1, t->hostWidth >> mipIndex), mipH = std::max<uint32>(1, t->hostHeight >> mipIndex);
		WGPUExtent3D ext = {bw * t->fi.blockSize, bh * t->fi.blockSize, 1};
		if (t->fi.blockSize == 1)
		{
			ext.width = std::min<uint32>(ext.width, mipW);
			ext.height = std::min<uint32>(ext.height, mipH);
		}
		wgpuCommandEncoderCopyBufferToTexture(Encoder(), &src, &dst, &ext);
		if (oneShot)
			DeferDestroyBuffer(srcBuf);
	}

	void ClearTexture(LatteTexture* hostTexture, sint32 sliceIndex, sint32 mipIndex, bool color, float r, float g, float b, float a, bool clearDepth, bool clearStencil, float depthValue, uint32 stencilValue)
	{
		auto* t = (WebGPUTexture*)hostTexture;
		if (!t->tex || !t->fi.renderable || (t->hostDim != WGPUTextureDimension_2D && !(t->hostDim == WGPUTextureDimension_3D && !t->fi.isDepth)))
			return;
		if (t->webMipSkip > 0)
		{
			if (mipIndex < (sint32)t->webMipSkip)
				return;
			mipIndex -= (sint32)t->webMipSkip;
			if (mipIndex >= (sint32)t->hostMipLevels)
				return;
		}
		EndPass();
		WGPUTextureViewDescriptor vd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
		vd.dimension = WGPUTextureViewDimension_2D;
		vd.baseMipLevel = mipIndex;
		vd.mipLevelCount = 1;
		vd.baseArrayLayer = t->hostDim == WGPUTextureDimension_3D ? 0 : sliceIndex;
		vd.arrayLayerCount = 1;
		if (t->hostDim == WGPUTextureDimension_3D)
			vd.dimension = WGPUTextureViewDimension_3D;
		WGPUTextureView v = wgpuTextureCreateView(t->tex, &vd);
		WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
		WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
		WGPURenderPassDepthStencilAttachment da = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
		da.depthClearValue = 1.0f; // INIT leaves NaN which the JS bindings reject even with LoadOp_Load
		if (t->fi.isDepth)
		{
			da.view = v;
			da.depthLoadOp = clearDepth ? WGPULoadOp_Clear : WGPULoadOp_Load;
			da.depthStoreOp = WGPUStoreOp_Store;
			da.depthClearValue = std::clamp(depthValue, 0.0f, 1.0f);
			if (t->fi.hasStencil)
			{
				da.stencilLoadOp = clearStencil ? WGPULoadOp_Clear : WGPULoadOp_Load;
				da.stencilStoreOp = WGPUStoreOp_Store;
				da.stencilClearValue = stencilValue;
			}
			rpd.depthStencilAttachment = &da;
		}
		else
		{
			ca.view = v;
			if (t->hostDim == WGPUTextureDimension_3D)
				ca.depthSlice = sliceIndex;
			ca.loadOp = WGPULoadOp_Clear;
			ca.storeOp = WGPUStoreOp_Store;
			ca.clearValue = {r, g, b, a};
			rpd.colorAttachmentCount = 1;
			rpd.colorAttachments = &ca;
		}
		WGPURenderPassEncoder p = wgpuCommandEncoderBeginRenderPass(Encoder(), &rpd);
		wgpuRenderPassEncoderEnd(p);
		wgpuRenderPassEncoderRelease(p);
		wgpuTextureViewRelease(v);
	}

	void NoteSmallWrite(const char* what, LatteTexture* tex, sint32 mip, LatteTexture* src = nullptr)
	{
		auto* d = (WebGPUTexture*)tex;
		d->writeGen++;
		d->contentGen++;
		uint32 mw = std::max<uint32>(1, d->width >> mip), mh = std::max<uint32>(1, d->height >> mip);
		if (mw > 8 || mh > 8)
			return;
		if (!m_loggedSmallRT.insert(((uint64)d->physAddress << 8) | (uint64)(mip & 0xF) | 0x80).second)
			return;
		auto* s = (WebGPUTexture*)src;
		printf("[WebGPU] small RT %s %08x fmt %d %ux%u mip %d src %08x fmt %d %ux%u\n", what, (uint32)d->physAddress, (int)d->fi.format, mw, mh, mip, s ? (uint32)s->physAddress : 0, s ? (int)s->fi.format : -1, s ? s->width : 0, s ? s->height : 0);
	}
	void texture_clearSlice(LatteTexture* hostTexture, sint32 sliceIndex, sint32 mipIndex) override
	{
		NoteSmallWrite("clear", hostTexture, mipIndex);
		ClearTexture(hostTexture, sliceIndex, mipIndex, true, 0, 0, 0, 0, true, true, 0.0f, 0);
	}
	void texture_clearColorSlice(LatteTexture* hostTexture, sint32 sliceIndex, sint32 mipIndex, float r, float g, float b, float a) override
	{
		NoteSmallWrite("clearColor", hostTexture, mipIndex);
		ClearTexture(hostTexture, sliceIndex, mipIndex, true, r, g, b, a, false, false, 0, 0);
	}
	void texture_clearDepthSlice(LatteTexture* hostTexture, uint32 sliceIndex, sint32 mipIndex, bool clearDepth, bool clearStencil, float depthValue, uint32 stencilValue) override
	{
		if (m_trace)
			printf("[trace] clearDepth %08x %ux%u d%d s%d val %g\n", hostTexture->physAddress, hostTexture->width, hostTexture->height, (int)clearDepth, (int)clearStencil, depthValue);
		ClearTexture(hostTexture, sliceIndex, mipIndex, false, 0, 0, 0, 0, clearDepth, clearStencil, depthValue, stencilValue);
	}

	LatteTexture* texture_createTextureEx(Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels, uint32 swizzle, Latte::E_HWTILEMODE tileMode, bool isDepth) override
	{
		return new WebGPUTexture(dim, physAddress, physMipAddress, format, width, height, depth, pitch, mipLevels, swizzle, tileMode, isDepth);
	}

	void texture_setLatteTexture(LatteTextureView* textureView, uint32 textureUnit) override
	{
		if (textureUnit < std::size(m_boundTextures))
			m_boundTextures[textureUnit] = textureView;
	}

	void texture_copyImageSubData(LatteTexture* src, sint32 srcMip, sint32 effectiveSrcX, sint32 effectiveSrcY, sint32 srcSlice, LatteTexture* dst, sint32 dstMip, sint32 effectiveDstX, sint32 effectiveDstY, sint32 dstSlice, sint32 effectiveCopyWidth, sint32 effectiveCopyHeight, sint32 srcDepth) override
	{
		auto* s = (WebGPUTexture*)src;
		auto* d = (WebGPUTexture*)dst;
		NoteSmallWrite("copyImage", dst, dstMip, src);
		if (m_trace)
			printf("[trace] copyImage %d/%ux%u mip%d -> %d/%ux%u mip%d (%dx%d)\n", (int)s->fi.format, s->width, s->height, srcMip, (int)d->fi.format, d->width, d->height, dstMip, effectiveCopyWidth, effectiveCopyHeight);
		if (!s->tex || !d->tex)
			return;
		if (s->webMipSkip > 0)
		{
			if (srcMip < (sint32)s->webMipSkip)
				return;
			srcMip -= (sint32)s->webMipSkip;
			effectiveSrcX >>= s->webMipSkip;
			effectiveSrcY >>= s->webMipSkip;
			effectiveCopyWidth = std::max(1, effectiveCopyWidth >> s->webMipSkip);
			effectiveCopyHeight = std::max(1, effectiveCopyHeight >> s->webMipSkip);
		}
		if (d->webMipSkip > 0)
		{
			if (dstMip < (sint32)d->webMipSkip)
				return;
			dstMip -= (sint32)d->webMipSkip;
			effectiveDstX >>= d->webMipSkip;
			effectiveDstY >>= d->webMipSkip;
		}
		if (srcMip >= (sint32)s->hostMipLevels || dstMip >= (sint32)d->hostMipLevels)
			return;
		if (StripSrgb(s->fi.format) != StripSrgb(d->fi.format))
		{
			// size-compatible formats (e.g. RGBA32Uint texels <-> BC3 blocks): bounce through the staging buffer
			if (s->fi.bytesPerBlock != d->fi.bytesPerBlock || s->fi.isDepth || d->fi.isDepth)
			{
				LogErr(fmt::format("copyImageSubData incompatible formats {} -> {}", (int)s->fi.format, (int)d->fi.format));
				return;
			}
			CopyViaBuffer(s, srcMip, effectiveSrcX, effectiveSrcY, srcSlice, d, dstMip, effectiveDstX, effectiveDstY, dstSlice, effectiveCopyWidth, effectiveCopyHeight, std::max(1, srcDepth));
			return;
		}
		if (s->fi.isDepth)
		{
			// depth copies must cover whole subresources on both sides
			auto mipW = [](WebGPUTexture* t, uint32 m) { return std::max<uint32>(1, t->hostWidth >> m); };
			auto mipH = [](WebGPUTexture* t, uint32 m) { return std::max<uint32>(1, t->hostHeight >> m); };
			if (effectiveSrcX != 0 || effectiveSrcY != 0 || effectiveDstX != 0 || effectiveDstY != 0 ||
				(uint32)effectiveCopyWidth != mipW(s, srcMip) || (uint32)effectiveCopyHeight != mipH(s, srcMip) ||
				(uint32)effectiveCopyWidth != mipW(d, dstMip) || (uint32)effectiveCopyHeight != mipH(d, dstMip))
				return;
		}
		uint32 copyW = (uint32)effectiveCopyWidth;
		uint32 copyH = (uint32)effectiveCopyHeight;
		{
			uint32 sw, sh, dw, dh;
			PhysicalMipSize(s, srcMip, sw, sh);
			PhysicalMipSize(d, dstMip, dw, dh);
			uint32 maxW = std::min(sw - std::min<uint32>(sw, (uint32)effectiveSrcX), dw - std::min<uint32>(dw, (uint32)effectiveDstX));
			uint32 maxH = std::min(sh - std::min<uint32>(sh, (uint32)effectiveSrcY), dh - std::min<uint32>(dh, (uint32)effectiveDstY));
			copyW = std::min(s->fi.blockSize > 1 ? AlignUp(copyW, s->fi.blockSize) : copyW, maxW);
			copyH = std::min(s->fi.blockSize > 1 ? AlignUp(copyH, s->fi.blockSize) : copyH, maxH);
			if (copyW == 0 || copyH == 0)
				return;
		}
		uint32 copyD = (uint32)std::max(1, srcDepth);
		if (m_fastPass && m_passCopyBacks.empty())
		{
			if (m_occOpenInPass)
			{
				EnsurePassCmdSpace(1);
				m_passCmdBuf[m_passCmdCount++] = 12u;
				m_occOpenInPass = false;
			}
			if (s_wgrProf) [[unlikely]]
				m_endPassSites[__LINE__]++;
			wgr_copy_tex_to_tex(Encoder(), m_passCmdBuf, m_passCmdCount, 1, s->tex, srcMip, (uint32)effectiveSrcX, (uint32)effectiveSrcY, (uint32)srcSlice, d->tex, dstMip, (uint32)effectiveDstX, (uint32)effectiveDstY, (uint32)dstSlice, copyW, copyH, copyD);
			m_passCmdCount = 0;
			m_fastPass = false;
			m_passFBO = nullptr;
			m_passOccBatch = nullptr;
		}
		else
		{
			EndPass();
			wgr_copy_tex_to_tex(Encoder(), nullptr, 0, 0, s->tex, srcMip, (uint32)effectiveSrcX, (uint32)effectiveSrcY, (uint32)srcSlice, d->tex, dstMip, (uint32)effectiveDstX, (uint32)effectiveDstY, (uint32)dstSlice, copyW, copyH, copyD);
		}
	}

	// mip size in texels, rounded up to whole blocks (the "physical" size WebGPU validates copies against)
	static void PhysicalMipSize(WebGPUTexture* t, uint32 mip, uint32& w, uint32& h)
	{
		w = std::max<uint32>(1, t->hostWidth >> mip);
		h = std::max<uint32>(1, t->hostHeight >> mip);
		w = AlignUp(w, t->fi.blockSize);
		h = AlignUp(h, t->fi.blockSize);
	}

	// copy between formats with equal bytes per block. Offsets/extent are in source texels (like vkCmdCopyImage).
	void CopyViaBuffer(WebGPUTexture* s, sint32 srcMip, sint32 srcX, sint32 srcY, sint32 srcSlice, WebGPUTexture* d, sint32 dstMip, sint32 dstX, sint32 dstY, sint32 dstSlice, sint32 width, sint32 height, sint32 layers)
	{
		uint32 sb = s->fi.blockSize, db = d->fi.blockSize;
		uint32 blocksW = (width + sb - 1) / sb, blocksH = (height + sb - 1) / sb;
		uint32 sw, sh, dw, dh;
		PhysicalMipSize(s, srcMip, sw, sh);
		PhysicalMipSize(d, dstMip, dw, dh);
		// clamp to both textures
		blocksW = std::min(blocksW, std::min((sw - std::min<uint32>(sw, srcX)) / sb, (dw - std::min<uint32>(dw, dstX)) / db));
		blocksH = std::min(blocksH, std::min((sh - std::min<uint32>(sh, srcY)) / sb, (dh - std::min<uint32>(dh, dstY)) / db));
		if (blocksW == 0 || blocksH == 0 || (srcX % sb) || (srcY % sb) || (dstX % db) || (dstY % db))
			return;
		// depth aspects can only be copied as whole subresources: read the full source mip into the buffer and
		// address the sub-rectangle through the buffer offset when writing the destination
		const bool fullSrc = s->fi.isDepth;
		uint32 copyW = fullSrc ? sw / sb : blocksW, copyH = fullSrc ? sh / sb : blocksH;
		uint32 rowPitch = AlignUp(copyW * s->fi.bytesPerBlock, 256);
		uint32 total = rowPitch * copyH * layers;
		WGPUBuffer stgBuf = m_stagingRing;
		uint32 off = 0;
		bool oneShot = total > STAGING_RING_SIZE / 2;
		if (oneShot)
			stgBuf = CreateBuffer(total, WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst, "stagingTmp");
		else
			off = RingAlloc(m_stagingRingPos, STAGING_RING_SIZE, total, 256);
		EndPass();
		WGPUTexelCopyTextureInfo a = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
		a.texture = s->tex;
		a.mipLevel = srcMip;
		a.origin = {fullSrc ? 0u : (uint32)srcX, fullSrc ? 0u : (uint32)srcY, (uint32)srcSlice};
		if (s->fi.isDepth)
			a.aspect = WGPUTextureAspect_DepthOnly;
		WGPUTexelCopyBufferInfo buf = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
		buf.buffer = stgBuf;
		buf.layout.offset = off;
		buf.layout.bytesPerRow = rowPitch;
		buf.layout.rowsPerImage = copyH;
		WGPUExtent3D se = {copyW * sb, copyH * sb, (uint32)layers};
		wgpuCommandEncoderCopyTextureToBuffer(Encoder(), &a, &buf, &se);
		if (fullSrc)
			buf.layout.offset = off + (uint32)(srcY / sb) * rowPitch + (uint32)(srcX / sb) * s->fi.bytesPerBlock;
		WGPUTexelCopyTextureInfo b = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
		b.texture = d->tex;
		b.mipLevel = dstMip;
		b.origin = {(uint32)dstX, (uint32)dstY, (uint32)dstSlice};
		WGPUExtent3D de = {blocksW * db, blocksH * db, (uint32)layers};
		wgpuCommandEncoderCopyBufferToTexture(Encoder(), &buf, &b, &de);
		if (oneShot)
			DeferDestroyBuffer(stgBuf);
	}

	// color (R32F / R16 / ...) -> depth texture: full-screen pass that writes the red channel as frag_depth
	WGPUBindGroupLayout m_c2dBGL = nullptr;
	WGPUShaderModule m_c2dModule = nullptr;
	std::unordered_map<uint32, WGPURenderPipeline> m_c2dPipelines; // per depth format

	WGPURenderPipeline GetColorToDepthPipeline(WGPUTextureFormat depthFormat)
	{
		if (auto it = m_c2dPipelines.find((uint32)depthFormat); it != m_c2dPipelines.end())
			return it->second;
		if (!m_c2dModule)
		{
			static const char* code = R"(
@group(0) @binding(0) var src: texture_2d<f32>;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
	var p = array<vec2f, 3>(vec2f(-1.0, -1.0), vec2f(3.0, -1.0), vec2f(-1.0, 3.0));
	return vec4f(p[i], 0.0, 1.0);
}
@fragment fn fs(@builtin(position) pos: vec4f) -> @builtin(frag_depth) f32 {
	let size = vec2i(textureDimensions(src, 0));
	let c = min(vec2i(pos.xy), size - vec2i(1, 1));
	return clamp(textureLoad(src, c, 0).r, 0.0, 1.0);
}
)";
			m_c2dModule = CreateModule(code, "colorToDepth");
			WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
			e.binding = 0;
			e.visibility = WGPUShaderStage_Fragment;
			e.texture.sampleType = WGPUTextureSampleType_UnfilterableFloat;
			e.texture.viewDimension = WGPUTextureViewDimension_2D;
			WGPUBindGroupLayoutDescriptor bgld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
			bgld.entryCount = 1;
			bgld.entries = &e;
			m_c2dBGL = wgpuDeviceCreateBindGroupLayout(m_device, &bgld);
		}
		WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
		pld.bindGroupLayoutCount = 1;
		pld.bindGroupLayouts = &m_c2dBGL;
		WGPUPipelineLayout pl = wgpuDeviceCreatePipelineLayout(m_device, &pld);
		WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
		ds.format = depthFormat;
		ds.depthWriteEnabled = WGPUOptionalBool_True;
		ds.depthCompare = WGPUCompareFunction_Always;
		WGPUFragmentState fs = WGPU_FRAGMENT_STATE_INIT;
		fs.module = m_c2dModule;
		fs.entryPoint = SV("fs");
		fs.targetCount = 0;
		WGPURenderPipelineDescriptor rpd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
		rpd.label = SV("colorToDepth");
		rpd.layout = pl;
		rpd.vertex.module = m_c2dModule;
		rpd.vertex.entryPoint = SV("vs");
		rpd.fragment = &fs;
		rpd.depthStencil = &ds;
		WGPURenderPipeline p = wgpuDeviceCreateRenderPipeline(m_device, &rpd);
		wgpuPipelineLayoutRelease(pl);
		return m_c2dPipelines[(uint32)depthFormat] = p;
	}

	void CopyColorToDepth(WebGPUTexture* s, sint32 srcMip, sint32 srcSlice, WebGPUTexture* d, sint32 dstMip, sint32 dstSlice, sint32 width, sint32 height)
	{
		if (!s || !d || !s->tex || !d->tex)
			return;
		if (!(wgpuTextureGetUsage(d->tex) & WGPUTextureUsage_RenderAttachment) || wgpuTextureGetDimension(d->tex) != WGPUTextureDimension_2D || wgpuTextureGetDimension(s->tex) != WGPUTextureDimension_2D)
			return;
		srcMip = std::min<sint32>(srcMip, (sint32)wgpuTextureGetMipLevelCount(s->tex) - 1);
		dstMip = std::min<sint32>(dstMip, (sint32)wgpuTextureGetMipLevelCount(d->tex) - 1);
		srcSlice = std::min<sint32>(srcSlice, (sint32)s->hostDepthOrLayers - 1);
		dstSlice = std::min<sint32>(dstSlice, (sint32)d->hostDepthOrLayers - 1);
		uint32 dw = std::max<uint32>(1, wgpuTextureGetWidth(d->tex) >> dstMip), dh = std::max<uint32>(1, wgpuTextureGetHeight(d->tex) >> dstMip);
		uint32 w = std::min<uint32>((uint32)width, dw), h = std::min<uint32>((uint32)height, dh);
		if (!w || !h)
			return;
		WGPURenderPipeline pipeline = GetColorToDepthPipeline(d->fi.format);
		EndPass();
		WGPUTextureViewDescriptor svd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
		svd.dimension = WGPUTextureViewDimension_2D;
		svd.baseMipLevel = srcMip;
		svd.mipLevelCount = 1;
		svd.baseArrayLayer = srcSlice;
		svd.arrayLayerCount = 1;
		svd.format = StripSrgb(s->fi.format);
		WGPUTextureView srcView = wgpuTextureCreateView(s->tex, &svd);
		WGPUTextureViewDescriptor dvd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
		dvd.dimension = WGPUTextureViewDimension_2D;
		dvd.baseMipLevel = dstMip;
		dvd.mipLevelCount = 1;
		dvd.baseArrayLayer = dstSlice;
		dvd.arrayLayerCount = 1;
		WGPUTextureView dstView = wgpuTextureCreateView(d->tex, &dvd);
		WGPUBindGroupEntry be = WGPU_BIND_GROUP_ENTRY_INIT;
		be.binding = 0;
		be.textureView = srcView;
		WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
		bgd.layout = m_c2dBGL;
		bgd.entryCount = 1;
		bgd.entries = &be;
		WGPUBindGroup bg = wgpuDeviceCreateBindGroup(m_device, &bgd);
		WGPURenderPassDepthStencilAttachment da = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
		da.view = dstView;
		da.depthLoadOp = WGPULoadOp_Load;
		da.depthStoreOp = WGPUStoreOp_Store;
		da.depthClearValue = 1.0f; // the default (NaN) is rejected by the JS binding even with LoadOp_Load
		if (d->fi.hasStencil)
		{
			da.stencilLoadOp = WGPULoadOp_Load;
			da.stencilStoreOp = WGPUStoreOp_Store;
		}
		WGPURenderPassDescriptor rp = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
		rp.depthStencilAttachment = &da;
		WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(Encoder(), &rp);
		wgpuRenderPassEncoderSetPipeline(pass, pipeline);
		wgpuRenderPassEncoderSetBindGroup(pass, 0, bg, 0, nullptr);
		wgpuRenderPassEncoderSetViewport(pass, 0, 0, (float)dw, (float)dh, 0.0f, 1.0f);
		wgpuRenderPassEncoderSetScissorRect(pass, 0, 0, w, h);
		wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
		wgpuRenderPassEncoderEnd(pass);
		wgpuRenderPassEncoderRelease(pass);
		m_passSerial++;
		wgpuBindGroupRelease(bg);
		wgpuTextureViewRelease(srcView);
		wgpuTextureViewRelease(dstView);
		m_colorToDepthCopies++;
	}
	uint64 m_colorToDepthCopies = 0;

	// depth -> color texture (handles D24S8/D32S8/D32F/D16 -> any renderable float/unorm color target)
	WGPUBindGroupLayout m_d2cBGL = nullptr;
	WGPUShaderModule m_d2cModule = nullptr;
	std::unordered_map<uint32, WGPURenderPipeline> m_d2cPipelines;

	WGPURenderPipeline GetDepthToColorPipeline(WGPUTextureFormat colorFormat)
	{
		if (auto it = m_d2cPipelines.find((uint32)colorFormat); it != m_d2cPipelines.end())
			return it->second;
		if (!m_d2cModule)
		{
			static const char* code = R"(
@group(0) @binding(0) var src: texture_depth_2d;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
	var p = array<vec2f, 3>(vec2f(-1.0, -1.0), vec2f(3.0, -1.0), vec2f(-1.0, 3.0));
	return vec4f(p[i], 0.0, 1.0);
}
@fragment fn fs(@builtin(position) pos: vec4f) -> @location(0) vec4f {
	let size = vec2i(textureDimensions(src, 0));
	let c = min(vec2i(pos.xy), size - vec2i(1, 1));
	let d = textureLoad(src, c, 0);
	return vec4f(d, d, d, 1.0);
}
)";
			m_d2cModule = CreateModule(code, "depthToColor");
			WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
			e.binding = 0;
			e.visibility = WGPUShaderStage_Fragment;
			e.texture.sampleType = WGPUTextureSampleType_Depth;
			e.texture.viewDimension = WGPUTextureViewDimension_2D;
			WGPUBindGroupLayoutDescriptor bgld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
			bgld.entryCount = 1;
			bgld.entries = &e;
			m_d2cBGL = wgpuDeviceCreateBindGroupLayout(m_device, &bgld);
		}
		WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
		pld.bindGroupLayoutCount = 1;
		pld.bindGroupLayouts = &m_d2cBGL;
		WGPUPipelineLayout pl = wgpuDeviceCreatePipelineLayout(m_device, &pld);
		WGPUColorTargetState ct = WGPU_COLOR_TARGET_STATE_INIT;
		ct.format = colorFormat;
		ct.writeMask = WGPUColorWriteMask_All;
		WGPUFragmentState fs = WGPU_FRAGMENT_STATE_INIT;
		fs.module = m_d2cModule;
		fs.entryPoint = SV("fs");
		fs.targetCount = 1;
		fs.targets = &ct;
		WGPURenderPipelineDescriptor rpd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
		rpd.label = SV("depthToColor");
		rpd.layout = pl;
		rpd.vertex.module = m_d2cModule;
		rpd.vertex.entryPoint = SV("vs");
		rpd.fragment = &fs;
		WGPURenderPipeline p = wgpuDeviceCreateRenderPipeline(m_device, &rpd);
		wgpuPipelineLayoutRelease(pl);
		return m_d2cPipelines[(uint32)colorFormat] = p;
	}

	void CopyDepthToColor(WebGPUTexture* s, sint32 srcMip, sint32 srcSlice, WebGPUTexture* d, sint32 dstMip, sint32 dstSlice, sint32 width, sint32 height)
	{
		if (!s || !d || !s->tex || !d->tex || !d->fi.renderable || d->fi.kind != FormatInfo::Kind::Float)
			return;
		if (wgpuTextureGetDimension(s->tex) != WGPUTextureDimension_2D || wgpuTextureGetDimension(d->tex) != WGPUTextureDimension_2D)
			return;
		srcMip = std::min<sint32>(srcMip, (sint32)s->hostMipLevels - 1);
		dstMip = std::min<sint32>(dstMip, (sint32)d->hostMipLevels - 1);
		srcSlice = std::min<sint32>(srcSlice, (sint32)s->hostDepthOrLayers - 1);
		dstSlice = std::min<sint32>(dstSlice, (sint32)d->hostDepthOrLayers - 1);
		uint32 dw = std::max<uint32>(1, d->hostWidth >> dstMip), dh = std::max<uint32>(1, d->hostHeight >> dstMip);
		uint32 w = std::min<uint32>((uint32)width, dw), h = std::min<uint32>((uint32)height, dh);
		if (!w || !h)
			return;
		WGPURenderPipeline pipeline = GetDepthToColorPipeline(d->fi.format);
		EndPass();
		WGPUTextureViewDescriptor svd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
		svd.dimension = WGPUTextureViewDimension_2D;
		svd.baseMipLevel = srcMip;
		svd.mipLevelCount = 1;
		svd.baseArrayLayer = srcSlice;
		svd.arrayLayerCount = 1;
		svd.aspect = WGPUTextureAspect_DepthOnly;
		WGPUTextureView srcView = wgpuTextureCreateView(s->tex, &svd);
		WGPUTextureViewDescriptor dvd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
		dvd.dimension = WGPUTextureViewDimension_2D;
		dvd.baseMipLevel = dstMip;
		dvd.mipLevelCount = 1;
		dvd.baseArrayLayer = dstSlice;
		dvd.arrayLayerCount = 1;
		WGPUTextureView dstView = wgpuTextureCreateView(d->tex, &dvd);
		WGPUBindGroupEntry be = WGPU_BIND_GROUP_ENTRY_INIT;
		be.binding = 0;
		be.textureView = srcView;
		WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
		bgd.layout = m_d2cBGL;
		bgd.entryCount = 1;
		bgd.entries = &be;
		WGPUBindGroup bg = wgpuDeviceCreateBindGroup(m_device, &bgd);
		WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
		ca.view = dstView;
		ca.loadOp = WGPULoadOp_Load;
		ca.storeOp = WGPUStoreOp_Store;
		WGPURenderPassDescriptor rp = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
		rp.colorAttachmentCount = 1;
		rp.colorAttachments = &ca;
		WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(Encoder(), &rp);
		wgpuRenderPassEncoderSetPipeline(pass, pipeline);
		wgpuRenderPassEncoderSetBindGroup(pass, 0, bg, 0, nullptr);
		wgpuRenderPassEncoderSetViewport(pass, 0, 0, (float)dw, (float)dh, 0.0f, 1.0f);
		wgpuRenderPassEncoderSetScissorRect(pass, 0, 0, w, h);
		wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
		wgpuRenderPassEncoderEnd(pass);
		wgpuRenderPassEncoderRelease(pass);
		m_passSerial++;
		wgpuBindGroupRelease(bg);
		wgpuTextureViewRelease(srcView);
		wgpuTextureViewRelease(dstView);
	}

	LatteTextureReadbackInfo* texture_createReadback(LatteTextureView* textureView) override { return new WebGPUReadback(textureView); }

	void surfaceCopy_copySurfaceWithFormatConversion(LatteTexture* sourceTexture, sint32 srcMip, sint32 srcSlice, LatteTexture* destinationTexture, sint32 dstMip, sint32 dstSlice, sint32 width, sint32 height) override
	{
		auto* s = (WebGPUTexture*)sourceTexture;
		auto* d = (WebGPUTexture*)destinationTexture;
		LatteTexture_scaleToEffectiveSize(sourceTexture, &width, &height, srcMip);
		NoteSmallWrite("surfaceCopy", destinationTexture, dstMip, sourceTexture);
		if (m_trace)
			printf("[trace] surfaceCopy %d/%ux%u -> %d/%ux%u (%dx%d)\n", (int)s->fi.format, s->width, s->height, (int)d->fi.format, d->width, d->height, width, height);
		if (s->tex && d->tex && StripSrgb(s->fi.format) == StripSrgb(d->fi.format))
			texture_copyImageSubData(sourceTexture, srcMip, 0, 0, srcSlice, destinationTexture, dstMip, 0, 0, dstSlice, width, height, 1);
		// depth -> color with same texel size (D32/D16): fast buffer bounce
		else if (s->tex && d->tex && s->fi.isDepth && !s->fi.hasStencil && !d->fi.isDepth && s->fi.blockSize == 1 && d->fi.blockSize == 1 && s->fi.bytesPerBlock == d->fi.bytesPerBlock)
			CopyViaBuffer(s, srcMip, 0, 0, srcSlice, d, dstMip, 0, 0, dstSlice, width, height, 1);
		// depth (including D24S8 / D32S8) -> color: shader pass reading depth aspect
		else if (s->tex && d->tex && s->fi.isDepth && !d->fi.isDepth && d->fi.renderable && d->fi.kind == FormatInfo::Kind::Float)
			CopyDepthToColor(s, srcMip, srcSlice, d, dstMip, dstSlice, width, height);
		// color -> depth: buffer-to-depth copies are not allowed in WebGPU, write frag_depth in a small pass
		else if (s->tex && d->tex && !s->fi.isDepth && d->fi.isDepth && s->fi.blockSize == 1 && s->fi.kind == FormatInfo::Kind::Float && s->dim != Latte::E_DIM::DIM_1D)
			CopyColorToDepth(s, srcMip, srcSlice, d, dstMip, dstSlice, width, height);
		// same-bpp color <-> color (e.g. RGBA8Unorm <-> R32Uint / RG16Unorm): bounce via staging buffer
		else if (s->tex && d->tex && !s->fi.isDepth && !d->fi.isDepth && s->fi.bytesPerBlock == d->fi.bytesPerBlock)
			CopyViaBuffer(s, srcMip, 0, 0, srcSlice, d, dstMip, 0, 0, dstSlice, width, height, 1);
		else
			LogErr(fmt::format("surfaceCopy {} ({}x{}) {} -> {} ({}x{}) {} not implemented", (int)s->fi.format, s->width, s->height, (int)sourceTexture->format, (int)d->fi.format, d->width, d->height, (int)destinationTexture->format));
	}

	// ---------------------------------------------------------------- buffers
	void bufferCache_init(const sint32 bufferSize) override
	{
		m_bufferCacheSize = (uint32)bufferSize;
		m_bufferCache = CreateBuffer((uint64)bufferSize + UBO_BINDING_SIZE, WGPUBufferUsage_Vertex | WGPUBufferUsage_Index | WGPUBufferUsage_Uniform | WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc, "bufferCache");
	}
	// 4KB pages of the buffer cache that commands recorded in the current (not yet submitted) encoder read or
	// write. An upload to untouched pages can go through queue.writeBuffer directly: it lands before the encoder's
	// commands, which never look at those bytes. Otherwise the upload must be ordered into the command stream,
	// which ends the render pass. 4KB matches CACHE_PAGE_SIZE (only 4KB bitset for a 128MB cache) and avoids
	// false-positive pass splits between unrelated small buffers sharing a 64KB block.
	static constexpr uint32 BC_PAGE_SHIFT = 12;
	std::vector<uint64> m_bcUsed;
	bool m_bcAnyUsed = false;
	uint32 m_bcDirectUploads = 0, m_bcStagedUploads = 0;
	void MarkBufferCacheUse(uint64 offset, uint64 size)
	{
		if (size == 0)
			return;
		uint64 p0 = offset >> BC_PAGE_SHIFT, p1 = (offset + size - 1) >> BC_PAGE_SHIFT;
		if (m_bcUsed.size() * 64 <= p1)
			m_bcUsed.resize(p1 / 64 + 1, 0);
		for (uint64 p = p0; p <= p1; p++)
			m_bcUsed[p >> 6] |= 1ull << (p & 63);
		m_bcAnyUsed = true;
	}
	bool BufferCacheRangeUsed(uint64 offset, uint64 size)
	{
		if (!m_bcAnyUsed)
			return false;
		uint64 p0 = offset >> BC_PAGE_SHIFT, p1 = (offset + size - 1) >> BC_PAGE_SHIFT;
		for (uint64 p = p0; p <= p1; p++)
			if ((p >> 6) < m_bcUsed.size() && (m_bcUsed[p >> 6] >> (p & 63)) & 1)
				return true;
		return false;
	}
	void ClearBufferCacheUse()
	{
		if (m_bcAnyUsed)
			std::fill(m_bcUsed.begin(), m_bcUsed.end(), 0);
		m_bcAnyUsed = false;
	}
	void BufferCacheWrite(uint32 start, const void* data, uint32 size)
	{
		uint32 sizeAligned = AlignUp(size, 4);
		static const bool s_direct = getenv("CEMU_WEB_NO_DIRECT_BC") == nullptr;
		if (s_direct && !BufferCacheRangeUsed(start, sizeAligned) && (uint64)start + sizeAligned <= (uint64)m_bufferCacheSize + UBO_BINDING_SIZE)
		{
			m_bcDirectUploads++;
			if (size == sizeAligned)
				wgpuQueueWriteBuffer(m_queue, m_bufferCache, start, data, size);
			else
			{
				m_uploadBuffer.resize(sizeAligned);
				memcpy(m_uploadBuffer.data(), data, size);
				memset(m_uploadBuffer.data() + size, 0, sizeAligned - size);
				wgpuQueueWriteBuffer(m_queue, m_bufferCache, start, m_uploadBuffer.data(), sizeAligned);
			}
			return;
		}
		m_bcStagedUploads++;
		StagedBufferWrite(m_bufferCache, start, data, size);
		MarkBufferCacheUse(start, sizeAligned);
	}
	void bufferCache_upload(uint8* buffer, sint32 size, uint32 bufferOffset) override
	{
		if (size <= 0)
			return;
		uint32 start = bufferOffset & ~3u;
		uint32 pre = bufferOffset - start;
		if (pre == 0)
			BufferCacheWrite(start, buffer, size);
		else
		{
			// keep 4 byte alignment: rewrite the leading bytes from guest-independent cache content is not possible,
			// so we widen the upload using the bytes before 'buffer' (they belong to the same guest range)
			BufferCacheWrite(start, buffer - pre, size + pre);
		}
	}
	void bufferCache_copy(uint32 srcOffset, uint32 dstOffset, uint32 size) override
	{
		// WebGPU forbids copies within the same buffer: bounce through the staging ring in chunks
		uint32 sizeAligned = AlignUp(size, 4);
		if (sizeAligned == 0)
			return;
		const uint32 maxChunk = STAGING_RING_SIZE / 2;
		uint32 copied = 0;
		EndPass();
		while (copied < sizeAligned)
		{
			uint32 chunk = std::min(sizeAligned - copied, maxChunk);
			uint32 off = RingAlloc(m_stagingRingPos, STAGING_RING_SIZE, chunk, 4);
			wgpuCommandEncoderCopyBufferToBuffer(Encoder(), m_bufferCache, srcOffset + copied, m_stagingRing, off, chunk);
			wgpuCommandEncoderCopyBufferToBuffer(Encoder(), m_stagingRing, off, m_bufferCache, dstOffset + copied, chunk);
			copied += chunk;
		}
		MarkBufferCacheUse(srcOffset, sizeAligned);
		MarkBufferCacheUse(dstOffset, sizeAligned);
	}
	void bufferCache_copyStreamoutToMainBuffer(uint32 srcOffset, uint32 dstOffset, uint32 size) override
	{
		if (!m_xfbRing || size == 0)
			return;
		uint32 sz = AlignUp(size, 4);
		if ((srcOffset & 3) || (dstOffset & 3) || dstOffset + sz > m_bufferCacheSize + UBO_BINDING_SIZE)
			return;
		EndPass();
		wgpuCommandEncoderCopyBufferToBuffer(Encoder(), m_xfbRing, srcOffset, m_bufferCache, dstOffset, sz);
		MarkBufferCacheUse(dstOffset, sz);
	}

	void buffer_bindVertexBuffers(std::span<BindBufferParam> bindings) override
	{
		for (auto& b : bindings)
		{
			if (b.index >= LATTE_MAX_VERTEX_BUFFERS)
				continue;
			m_vertexBindings[b.index] = {b.bindOffset, b.bindSize, b.stride, true};
		}
	}
	void buffer_bindUniformBuffer(LatteConst::ShaderType shaderType, uint32 bufferIndex, uint32 offset, uint32 size) override {}

	// ---------------------------------------------------------------- shaders
	// profiling (ms per second, printed from SwapBuffers)
	double m_tShader = 0, m_tPipeline = 0, m_tDraw = 0, m_tBegin = 0, m_tYield = 0, m_tLastReport = 0;
	double m_tSync = 0, m_tGetPipe = 0, m_tBind = 0, m_tVtx = 0;
	double m_tBeginSh = 0, m_tBeginFbo = 0, m_tBeginTex = 0, m_tBeginApply = 0;
	double m_tVtxBeginPass = 0, m_tVtxRepack = 0, m_tPassFlush = 0;
	uint32 m_vtxRepackCount = 0;
	uint32 m_newPipelines = 0, m_newShaders = 0, m_reportDraws = 0;
	static constexpr int MAX_INFLIGHT_FRAMES = 2;
	WGPUFuture m_frameDoneFuts[MAX_INFLIGHT_FRAMES]{};
	bool m_frameDoneValid[MAX_INFLIGHT_FRAMES]{};
	uint32 m_frameDoneIdx = 0;
	double m_dispDtMs = 16.6667;
	double m_lastRafWaitMs = 0.0;
	double m_lastSwapNow = 0.0;
	double m_lastSubmitNow = 0.0;
	std::vector<float> m_swapDts;
	std::vector<float> m_submitDts;
	uint32 m_submitsInReport = 0;
	bool m_rtStatsEnabled = getenv("CEMU_WEB_RTSTATS") != nullptr;
	bool m_xfbActive = false;
	uint32 m_xfbDraws = 0, m_xfbSkipped = 0;
	WGPUTexture m_xfbTex = nullptr;
	WGPUTextureView m_xfbView = nullptr;
	WGPUBuffer m_xfbRing = nullptr;
	sint32 m_xfbRingOffset[4] = {-1, -1, -1, -1};
	std::vector<LatteStreamoutLiveSpan> m_xfbSpansScratch;
	std::unordered_map<uint32, WGPUShaderModule> m_xfbFS;
	static constexpr uint32 XFB_TEX_WIDTH = 4096;

	WGPUShaderModule GetXfbFS(uint32 T)
	{
		auto it = m_xfbFS.find(T);
		if (it != m_xfbFS.end())
			return it->second;
		std::string src = "struct I {\n  @builtin(position) p: vec4<f32>,\n";
		for (uint32 k = 0; k < T; k++)
			src += fmt::format("  @location({}) @interpolate(flat) x{}: vec4<i32>,\n", 15 - k, k);
		src += "}\n@fragment fn main(i: I) -> @location(0) vec4<u32> {\n";
		src += fmt::format("  let t = u32(i.p.y) / 16u;\n  var r = i.x0;\n");
		for (uint32 k = 1; k < T; k++)
			src += fmt::format("  if (t == {}u) {{ r = i.x{}; }}\n", k, k);
		src += "  return bitcast<vec4<u32>>(r);\n}\n";
		WGPUShaderModule m = CreateModule(src, "xfb_fs");
		m_xfbFS[T] = m;
		return m;
	}

	// streamout gather: the xfb pass wrote vertex L = instance * 16 + vertexIndex of 16 byte group g to texel
	// (L & 4095, (L >> 12) + g * 16). Copy the words of one streamout buffer into the ring in streamout order
	// (instance major, then vertex) with the buffer's stride
	WGPUComputePipeline m_xfbGather = nullptr;
	WGPUBindGroupLayout m_xfbGatherBGL = nullptr;
	WGPUBindGroup m_xfbGatherBG = nullptr;
	struct XfbGatherParams
	{
		uint32 count, baseInstance, baseVertex, stride, texelOffset, words, dstWord, total;
		uint32 writeMask[4];
	};
	void XfbGather(const XfbGatherParams& prm)
	{
		if (!m_xfbGather)
		{
			const char* src = R"(
struct P { count: u32, baseInstance: u32, baseVertex: u32, stride: u32, texelOffset: u32, words: u32, dstWord: u32, total: u32, mask: vec4<u32> }
@group(0) @binding(0) var t: texture_2d<u32>;
@group(0) @binding(1) var<storage, read_write> o: array<u32>;
@group(0) @binding(2) var<uniform> p: P;
@compute @workgroup_size(64) fn main(@builtin(global_invocation_id) id: vec3<u32>) {
  let i = id.x + id.y * 4194240u;
  if (i >= p.total) { return; }
  let e = i / p.words;
  let w = i % p.words;
  if (((p.mask[w >> 5u] >> (w & 31u)) & 1u) == 0u) { return; } // word not exported by the shader: keep the buffer contents
  let inst = e / p.count;
  let v = e % p.count;
  let L = (p.baseInstance + inst) * 16u + p.baseVertex + v;
  let g = w / 4u;
  let tx = textureLoad(t, vec2<u32>(L & 4095u, (L >> 12u) + (p.texelOffset + g) * 16u), 0);
  o[p.dstWord + e * p.stride + w] = tx[w % 4u];
}
)";
			WGPUBindGroupLayoutEntry bge[3] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
			bge[0].binding = 0;
			bge[0].visibility = WGPUShaderStage_Compute;
			bge[0].texture.sampleType = WGPUTextureSampleType_Uint;
			bge[0].texture.viewDimension = WGPUTextureViewDimension_2D;
			bge[1].binding = 1;
			bge[1].visibility = WGPUShaderStage_Compute;
			bge[1].buffer.type = WGPUBufferBindingType_Storage;
			bge[2].binding = 2;
			bge[2].visibility = WGPUShaderStage_Compute;
			bge[2].buffer.type = WGPUBufferBindingType_Uniform;
			bge[2].buffer.hasDynamicOffset = true;
			WGPUBindGroupLayoutDescriptor bgld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
			bgld.entryCount = 3;
			bgld.entries = bge;
			m_xfbGatherBGL = wgpuDeviceCreateBindGroupLayout(m_device, &bgld);
			WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
			pld.bindGroupLayoutCount = 1;
			pld.bindGroupLayouts = &m_xfbGatherBGL;
			WGPUPipelineLayout pl = wgpuDeviceCreatePipelineLayout(m_device, &pld);
			WGPUComputePipelineDescriptor cd = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
			cd.layout = pl;
			cd.compute.module = CreateModule(src, "xfb_gather");
			cd.compute.entryPoint = SV("main");
			m_xfbGather = wgpuDeviceCreateComputePipeline(m_device, &cd);
			wgpuPipelineLayoutRelease(pl);
		}
		if (!m_xfbGatherBG)
		{
			WGPUBindGroupEntry be[3] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
			be[0].binding = 0;
			be[0].textureView = m_xfbView;
			be[1].binding = 1;
			be[1].buffer = m_xfbRing;
			be[1].size = WGPU_WHOLE_SIZE;
			be[2].binding = 2;
			be[2].buffer = m_uniformRing;
			be[2].offset = 0;
			be[2].size = sizeof(prm);
			WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
			bd.layout = m_xfbGatherBGL;
			bd.entryCount = 3;
			bd.entries = be;
			m_xfbGatherBG = wgpuDeviceCreateBindGroup(m_device, &bd);
		}
		uint32 uoff = StageUniform(0, &prm, sizeof(prm), false);
		EndPass();
		WGPUComputePassEncoder cp = wgpuCommandEncoderBeginComputePass(Encoder(), nullptr);
		wgpuComputePassEncoderSetPipeline(cp, m_xfbGather);
		wgpuComputePassEncoderSetBindGroup(cp, 0, m_xfbGatherBG, 1, &uoff);
		uint32 groups = (prm.total + 63) / 64;
		wgpuComputePassEncoderDispatchWorkgroups(cp, std::min<uint32>(groups, 65535), (groups + 65534) / 65535, 1);
		wgpuComputePassEncoderEnd(cp);
		wgpuComputePassEncoderRelease(cp);
	}

	void BeginXfbPass()
	{
		EndPass();
		if (!m_xfbTex)
		{
			WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
			td.size = {XFB_TEX_WIDTH, 128, 1};
			td.format = WGPUTextureFormat_RGBA32Uint;
			td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc | WGPUTextureUsage_TextureBinding;
			m_xfbTex = wgpuDeviceCreateTexture(m_device, &td);
			m_xfbView = wgpuTextureCreateView(m_xfbTex, nullptr);
			m_xfbRing = CreateBuffer(8 * 1024 * 1024 + 4096, WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst | WGPUBufferUsage_Storage, "xfbRing");
		}
		WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
		ca.view = m_xfbView;
		ca.loadOp = WGPULoadOp_Clear;
		ca.storeOp = WGPUStoreOp_Store;
		ca.clearValue = {0, 0, 0, 0};
		WGPURenderPassDescriptor rp = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
		rp.colorAttachmentCount = 1;
		rp.colorAttachments = &ca;
		m_pass = wgpuCommandEncoderBeginRenderPass(Encoder(), &rp);
		m_passSerial++;
		m_passFBO = nullptr;
		m_passW = XFB_TEX_WIDTH;
		m_passH = 128;
	}

	bool m_trace = false; // log every draw of one frame (requested from the page)
	uint32 m_traceDraw = 0;
	uint32 m_frameDraw = 0; // draws reaching the cull check this frame (for cemu_web_debug_skip_draws)
	std::string m_traceTex;
	std::string TraceRT()
	{
		std::string r;
		if (!m_boundFBO)
			return "nofbo";
		for (int i = 0; i < 8; i++)
			if (m_boundFBO->colorBuffer[i].texture)
			{
				auto* bt = (WebGPUTexture*)m_boundFBO->colorBuffer[i].texture->baseTexture;
				auto* cv = m_boundFBO->colorBuffer[i].texture;
				r += fmt::format("c{}:{}/{}x{}@{:08x}m{}", i, (int)bt->fi.format, bt->width, bt->height, (uint32)bt->physAddress, cv->firstMip);
				if (bt->hostDepthOrLayers > 1)
					r += fmt::format("s{}/{}", cv->firstSlice, bt->hostDepthOrLayers);
				r += " ";
			}
		if (m_boundFBO->depthBuffer.texture)
		{
			auto* bt = (WebGPUTexture*)m_boundFBO->depthBuffer.texture->baseTexture;
			auto* dv = m_boundFBO->depthBuffer.texture;
			r += fmt::format("d:{}/{}x{}@{:08x}", (int)bt->fi.format, bt->width, bt->height, (uint32)bt->physAddress);
			if (bt->hostDepthOrLayers > 1 || dv->firstSlice)
				r += fmt::format("s{}/{}", dv->firstSlice, bt->hostDepthOrLayers);
		}
		return r;
	}
	std::map<uint64, uint32> m_rtStats;
	std::unordered_set<uint64> m_loggedDummy;
	std::unordered_set<uint64> m_loggedSmallRT;
	std::unordered_map<uint64, WGPUFuture> m_pipelineFutures;
	bool m_waitPipeline = false;
	uint32 m_pipelineWaits = 0;
	uint32 m_skip[10] = {}; // 0 seq 1 special5 2 rects 3 gs 4 noshader 5 fbo 6 pipeline 7 special8
	// CEMU_WEB_SHOWFMT="fmt:width,fmt:width,..." shows the last color buffers of those formats/widths
	struct DebugShow
	{
		uint32 format, width;
		WGPUTexture tex;
	};
	std::vector<DebugShow> m_debugShow = ParseDebugShow();
	static std::vector<DebugShow> ParseDebugShow()
	{
		std::vector<DebugShow> r;
		const char* e = getenv("CEMU_WEB_SHOWFMT");
		while (e && *e)
		{
			DebugShow d{(uint32)atoi(e), 1280, nullptr};
			const char* colon = strchr(e, ':');
			const char* comma = strchr(e, ',');
			if (colon && (!comma || colon < comma))
				d.width = (uint32)atoi(colon + 1);
			r.push_back(d);
			e = comma ? comma + 1 : nullptr;
		}
		return r;
	}
	double m_uploadBytes = 0;

	// ---- debug texel readback (cemu_web_debug_read_tex)
	WGPUBuffer m_dbgReadBuf = nullptr;
	WGPUFuture m_dbgReadFuture{};
	bool m_dbgReadMapped = false, m_dbgReadPending = false;
	uint64 m_dbgReadSerial = 0;
	uint32 m_dbgReadRowPitch = 0, m_dbgReadRowBytes = 0, m_dbgReadRows = 0, m_dbgReadAddr = 0;
	void DebugReadTexStart(uint32 addr)
	{
		if (m_dbgReadPending)
			return;
		WebGPUTexture* best = nullptr;
		for (LatteTexture* t : LatteTexture::GetAllTextures())
		{
			auto* wt = (WebGPUTexture*)t;
			if (t && t->physAddress == addr && wt->tex && wt->hostDim == WGPUTextureDimension_2D && !wt->fi.isDepth && wt->fi.blockSize == 1 &&
				(s_debugReadTexFmt == 0 || (int)wt->fi.format == s_debugReadTexFmt) && (s_debugReadTexW == 0 || (int)wt->width == s_debugReadTexW) &&
				(s_debugReadTexH == 0 || (int)wt->height == s_debugReadTexH))
				best = wt;
		}
		if (!best)
		{
			printf("[trace]rdt %08x not found\n", addr);
			return;
		}
		uint32 w = std::min<uint32>(wgpuTextureGetWidth(best->tex), 64), h = std::min<uint32>(wgpuTextureGetHeight(best->tex), 16);
		m_dbgReadRowBytes = w * best->fi.bytesPerBlock;
		m_dbgReadRowPitch = AlignUp(m_dbgReadRowBytes, 256);
		m_dbgReadRows = h;
		m_dbgReadAddr = addr;
		WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
		bd.size = (uint64)m_dbgReadRowPitch * h;
		bd.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
		m_dbgReadBuf = wgpuDeviceCreateBuffer(m_device, &bd);
		EndPass();
		WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
		src.texture = best->tex;
		src.origin = {(wgpuTextureGetWidth(best->tex) - w) / 2, (wgpuTextureGetHeight(best->tex) - h) / 2, 0}; // centre of the texture
		WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
		dst.buffer = m_dbgReadBuf;
		dst.layout.bytesPerRow = m_dbgReadRowPitch;
		dst.layout.rowsPerImage = h;
		WGPUExtent3D ext = {w, h, 1};
		wgpuCommandEncoderCopyTextureToBuffer(Encoder(), &src, &dst, &ext);
		m_dbgReadSerial = m_submitSerial;
		m_dbgReadPending = true;
		m_dbgReadMapped = false;
		printf("[trace]rdt %08x fmt %d %ux%u (tex %ux%u) bpp %u\n", addr, (int)best->fi.format, w, h, best->width, best->height, best->fi.bytesPerBlock);
	}
	void DebugReadTexPoll()
	{
		if (!m_dbgReadPending)
			return;
		if (!m_dbgReadMapped)
		{
			if (m_submitSerial == m_dbgReadSerial)
				return;
			WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
			cb.mode = WGPUCallbackMode_WaitAnyOnly;
			cb.callback = [](WGPUMapAsyncStatus, WGPUStringView, void*, void*) {};
			m_dbgReadFuture = wgpuBufferMapAsync(m_dbgReadBuf, WGPUMapMode_Read, 0, WGPU_WHOLE_MAP_SIZE, cb);
			m_dbgReadMapped = true;
		}
		WGPUFutureWaitInfo wi = {m_dbgReadFuture, false};
		wgpuInstanceWaitAny(m_instance, 1, &wi, 0);
		if (!wi.completed)
			return;
		const uint8* d = (const uint8*)wgpuBufferGetConstMappedRange(m_dbgReadBuf, 0, WGPU_WHOLE_MAP_SIZE);
		for (uint32 y = 0; d && y < m_dbgReadRows; y++)
		{
			std::string ln = fmt::format("[trace]rdt row{}:", y);
			for (uint32 x = 0; x < std::min<uint32>(m_dbgReadRowBytes, 64); x += 4)
				ln += fmt::format(" {:08x}", *(const uint32*)(d + y * m_dbgReadRowPitch + x));
			puts(ln.c_str());
		}
		wgpuBufferUnmap(m_dbgReadBuf);
		wgpuBufferRelease(m_dbgReadBuf);
		m_dbgReadBuf = nullptr;
		m_dbgReadPending = false;
	}

	// ---------------------------------------------------------------- persistent WGSL shader cache (OPFS)
	struct WgslCacheKey
	{
		uint64 h1 = 0;
		uint64 h2 = 0;
		uint32 srcLen = 0;
		uint32 stage = 0;
		bool operator==(const WgslCacheKey& o) const = default;
	};
	struct WgslCacheKeyHash
	{
		size_t operator()(const WgslCacheKey& k) const noexcept
		{
			return (size_t)(k.h1 ^ (k.h2 * 0x9e3779b97f4a7c15ull) ^ ((uint64)k.srcLen << 1) ^ k.stage);
		}
	};
	static constexpr char WGSL_CACHE_MAGIC[8] = {'W', 'G', 'S', 'L', 'C', '0', '0', '1'};
	static constexpr uint32 WGSL_CACHE_VERSION = 1;
	struct WgslCacheFileHeader
	{
		char magic[8];
		uint32 version;
		uint32 reserved;
	};
	struct WgslCacheRecHeader
	{
		uint64 h1;
		uint64 h2;
		uint32 srcLen;
		uint32 stage;
		uint32 wgslLen;
		uint32 payloadCrc;
	};
	std::unordered_map<WgslCacheKey, std::string, WgslCacheKeyHash> m_wgslCache;
	std::string m_wgslCachePath;
	std::mutex m_wgslWriteMtx;
	std::condition_variable m_wgslWriteCv;
	std::vector<uint8> m_wgslWriteBuf;
	bool m_wgslWriterStop = false;
	std::thread m_wgslWriterThread;
	uint64 m_wgslCacheTitleId = 0xFFFFFFFFFFFFFFFFull;
	bool m_wgslCacheDisabled = false;
	uint32 m_wgslCacheHits = 0;
	uint32 m_wgslCacheMisses = 0;

	static WgslCacheKey MakeWgslCacheKey(int stage, const std::string& src)
	{
		uint64 h1 = 0xcbf29ce484222325ull;
		uint64 h2 = 0x84222325cbf29ce4ull ^ ((uint64)(uint32)stage * 0x9e3779b97f4a7c15ull);
		const unsigned char* p = (const unsigned char*)src.data();
		size_t n = src.size();
		for (size_t i = 0; i < n; i++)
		{
			uint64 b = p[i];
			h1 = (h1 ^ b) * 0x100000001b3ull;
			h2 = ((h2 << 7) | (h2 >> 57)) ^ (b + 0x9e3779b97f4a7c15ull + (i * 131ull));
			h2 *= 0xbf58476d1ce4e5b9ull;
		}
		return WgslCacheKey{h1, h2, (uint32)n, (uint32)stage};
	}

	void StartWgslWriter(const std::string& pathStr)
	{
		StopWgslWriter();
		m_wgslCachePath = pathStr;
		m_wgslWriterStop = false;
		m_wgslWriterThread = std::thread([this]() {
			FILE* fp = nullptr;
			std::vector<uint8> batch;
			while (true)
			{
				{
					std::unique_lock lk(m_wgslWriteMtx);
					m_wgslWriteCv.wait_for(lk, std::chrono::seconds(3), [this]() {
						return m_wgslWriterStop || m_wgslWriteBuf.size() >= 32768;
					});
					if (!m_wgslWriteBuf.empty())
						batch.swap(m_wgslWriteBuf);
					if (batch.empty() && m_wgslWriterStop)
						break;
				}
				if (!batch.empty())
				{
					if (!fp && !m_wgslCachePath.empty())
						fp = fopen(m_wgslCachePath.c_str(), "ab");
					if (fp)
					{
						fwrite(batch.data(), 1, batch.size(), fp);
						fflush(fp);
					}
					batch.clear();
				}
			}
			if (fp)
			{
				fflush(fp);
				fclose(fp);
			}
		});
	}

	void StopWgslWriter()
	{
		if (m_wgslWriterThread.joinable())
		{
			{
				std::lock_guard lk(m_wgslWriteMtx);
				m_wgslWriterStop = true;
			}
			m_wgslWriteCv.notify_all();
			m_wgslWriterThread.join();
		}
		m_wgslWriteBuf.clear();
		m_wgslCachePath.clear();
	}

	void CloseWgslCache()
	{
		StopWgslWriter();
		if (m_wgslCacheHits || m_wgslCacheMisses)
		{
			printf("[WebGPU] shader cache summary: %u hits, %u translated (%zu entries)\n",
				m_wgslCacheHits, m_wgslCacheMisses, m_wgslCache.size());
		}
		m_wgslCache.clear();
		m_wgslCacheTitleId = 0xFFFFFFFFFFFFFFFFull;
		m_wgslCacheHits = 0;
		m_wgslCacheMisses = 0;
	}

	void EnsureWgslCacheOpen()
	{
		if (m_wgslCacheDisabled)
			return;
		if (getenv("CEMU_WEB_NO_SHADER_CACHE"))
		{
			m_wgslCacheDisabled = true;
			return;
		}
		uint64 tid = CafeSystem::GetForegroundTitleId();
		if (m_wgslCacheTitleId == tid)
			return;
		if (m_wgslCacheTitleId != 0xFFFFFFFFFFFFFFFFull)
			CloseWgslCache();
		m_wgslCacheTitleId = tid;

		fs::path dir = ActiveSettings::GetUserDataPath("shaderCache/webgpu");
		std::error_code ec;
		fs::create_directories(dir, ec);
		std::string fname = tid ? fmt::format("{:016x}.wgslcache", tid) : std::string("common.wgslcache");
		fs::path path = dir / fname;
		std::string pathStr = path.string();

		bool needRewrite = false;
		size_t validEnd = 0;
		if (FILE* rf = fopen(pathStr.c_str(), "rb"))
		{
			WgslCacheFileHeader hdr{};
			if (fread(&hdr, sizeof(hdr), 1, rf) == 1 &&
				memcmp(hdr.magic, WGSL_CACHE_MAGIC, sizeof(WGSL_CACHE_MAGIC)) == 0 &&
				hdr.version == WGSL_CACHE_VERSION)
			{
				validEnd = sizeof(hdr);
				WgslCacheRecHeader rec{};
				while (fread(&rec, sizeof(rec), 1, rf) == 1)
				{
					if (rec.wgslLen == 0 || rec.wgslLen > 4u * 1024u * 1024u)
					{
						needRewrite = true;
						break;
					}
					std::string wgsl(rec.wgslLen, '\0');
					if (fread(wgsl.data(), 1, rec.wgslLen, rf) != rec.wgslLen)
					{
						needRewrite = true;
						break;
					}
					uint32 calcCrc = (uint32)crc32(0, (const Bytef*)wgsl.data(), rec.wgslLen);
					if (calcCrc != rec.payloadCrc)
					{
						needRewrite = true;
						break;
					}
					WgslCacheKey key{rec.h1, rec.h2, rec.srcLen, rec.stage};
					m_wgslCache.emplace(key, std::move(wgsl));
					validEnd += sizeof(rec) + rec.wgslLen;
				}
			}
			else
			{
				needRewrite = true;
				validEnd = 0;
			}
			fclose(rf);
		}
		else
		{
			needRewrite = true;
		}

		if (needRewrite)
		{
			if (validEnd > 0)
			{
				// Truncate cleanly to the last verified record
				truncate(pathStr.c_str(), (off_t)validEnd);
			}
			else if (FILE* wf = fopen(pathStr.c_str(), "wb"))
			{
				WgslCacheFileHeader hdr{};
				memcpy(hdr.magic, WGSL_CACHE_MAGIC, sizeof(WGSL_CACHE_MAGIC));
				hdr.version = WGSL_CACHE_VERSION;
				hdr.reserved = 0;
				fwrite(&hdr, sizeof(hdr), 1, wf);
				fflush(wf);
				fclose(wf);
			}
		}
		StartWgslWriter(pathStr);

		if (!m_wgslCache.empty())
		{
			printf("[WebGPU] shader cache: loaded %zu cached WGSL shaders (%s)\n", m_wgslCache.size(), fname.c_str());
			WebUI_NotifyBootProgress("Loaded cached WGSL shaders", (int)m_wgslCache.size(), (int)m_wgslCache.size());
			WebUI_NotifyBootProgress("", 0, 0);
		}
	}

	bool WgslCacheLookup(int stage, const std::string& src, std::string& outWgsl)
	{
		EnsureWgslCacheOpen();
		if (m_wgslCacheDisabled || m_wgslCache.empty())
		{
			m_wgslCacheMisses++;
			return false;
		}
		auto it = m_wgslCache.find(MakeWgslCacheKey(stage, src));
		if (it != m_wgslCache.end())
		{
			outWgsl = it->second;
			m_wgslCacheHits++;
			return true;
		}
		m_wgslCacheMisses++;
		return false;
	}

	void WgslCacheStore(int stage, const std::string& src, const std::string& wgsl)
	{
		if (m_wgslCacheDisabled || wgsl.empty() || wgsl.size() > 4u * 1024u * 1024u)
			return;
		WgslCacheKey key = MakeWgslCacheKey(stage, src);
		auto [it, inserted] = m_wgslCache.emplace(key, wgsl);
		if (!inserted)
			return;
		WgslCacheRecHeader rec{};
		rec.h1 = key.h1;
		rec.h2 = key.h2;
		rec.srcLen = key.srcLen;
		rec.stage = key.stage;
		rec.wgslLen = (uint32)wgsl.size();
		rec.payloadCrc = (uint32)crc32(0, (const Bytef*)wgsl.data(), rec.wgslLen);
		bool wake = false;
		{
			std::lock_guard lk(m_wgslWriteMtx);
			size_t oldSz = m_wgslWriteBuf.size();
			m_wgslWriteBuf.resize(oldSz + sizeof(rec) + rec.wgslLen);
			memcpy(m_wgslWriteBuf.data() + oldSz, &rec, sizeof(rec));
			memcpy(m_wgslWriteBuf.data() + oldSz + sizeof(rec), wgsl.data(), rec.wgslLen);
			wake = m_wgslWriteBuf.size() >= 32768;
		}
		if (wake)
			m_wgslWriteCv.notify_one();
	}

	RendererShader* shader_create(RendererShader::ShaderType type, uint64 baseHash, uint64 auxHash, const std::string& source, bool compileAsync, bool isGfxPackSource) override
	{
		WgrScopedTimer _t(m_tShader);
		m_newShaders++;
		auto* sh = new WebGPUShader(type, baseHash, auxHash, !isGfxPackSource, isGfxPackSource);
		sh->uid = m_shaderUidCounter++;
		if (type == RendererShader::ShaderType::kGeometry || (type == RendererShader::ShaderType::kVertex && source.find("V2G_LAYOUT out Vertex") != std::string::npos))
			sh->glsl = source;
		if (type == RendererShader::ShaderType::kGeometry)
		{
			static int s_gsDumped = 0;
			if (getenv("CEMU_WEB_DUMP_GS") && s_gsDumped++ < 6)
			{
				size_t p = 0;
				while (p < source.size())
				{
					size_t e = source.find('\n', p);
					if (e == std::string::npos) e = source.size();
					printf("[trace]gss %016llx %s\n", (unsigned long long)baseHash, source.substr(p, e - p).c_str());
					p = e + 1;
				}
			}
			return sh; // no geometry shaders on WebGPU
		}
		if (!sh->glsl.empty())
			return sh; // VS feeding a GS: only used through the fused VS+GS shader (GetFusedGS)
		int isError = 0;
		int stage = type == RendererShader::ShaderType::kVertex ? 0 : 1;
		std::string wgsl;
		if (!WgslCacheLookup(stage, source, wgsl))
		{
			char* out = wgr_naga_translate(source.data(), (int)source.size(), stage, &isError);
			wgsl = out ? out : "";
			free(out);
			if (!isError && !wgsl.empty())
				WgslCacheStore(stage, source, wgsl);
		}
		if (isError)
		{
			LogErr(fmt::format("shader {:016x}_{:016x} translation failed: {}", baseHash, auxHash, wgsl.substr(0, 300)));
			{
				std::string err = wgsl.substr(0, 1500);
				for (char& c : err)
					if (c == '\n')
						c = '|';
				printf("[trace]shaderfail %016llx %s | xfb %d\n", (unsigned long long)baseHash, err.c_str(), (int)(source.find("XfbBlock") != std::string::npos));
				if (getenv("CEMU_WEB_DUMP_FAILED_SHADERS"))
				{
					size_t p = 0;
					int n = 0;
					while (p < source.size())
					{
						size_t e = source.find('\n', p);
						if (e == std::string::npos)
							e = source.size();
						printf("[trace]src %016llx %d: %.*s\n", (unsigned long long)baseHash, n++, (int)(e - p), source.data() + p);
						p = e + 1;
					}
				}
			}
			// show the GLSL lines involved (sampler declarations and texture calls) to diagnose frontend gaps
			{
				size_t p = 0;
				int shown = 0;
				while (p < source.size() && shown < 40)
				{
					size_t e = source.find('\n', p);
					if (e == std::string::npos)
						e = source.size();
					std::string_view line(source.data() + p, e - p);
					if (line.find("sampler") != std::string_view::npos || line.find("texture") != std::string_view::npos)
					{
						printf("[WebGPU]   glsl: %.*s\n", (int)std::min<size_t>(line.size(), 240), line.data());
						shown++;
					}
					p = e + 1;
				}
			}
			return sh;
		}
		sh->bindings = ParseWgslBindings(wgsl);
		sh->ioMask = ParseIOMask(wgsl, type == RendererShader::ShaderType::kVertex);
		if (type == RendererShader::ShaderType::kVertex)
			ParseVertexInputs(wgsl, sh->inAttrMask, sh->inAttrKind);
		if (type == RendererShader::ShaderType::kVertex && source.find(" out XfbBlock") != std::string::npos)
		{
			// same layout rules as rewrite_xfb in the naga shim
			size_t p = 0;
			while ((p = source.find("XFB_BLOCK_LAYOUT(", p)) != std::string::npos)
			{
				size_t le = source.find('\n', p);
				std::string line = source.substr(p, le == std::string::npos ? std::string::npos : le - p);
				p += 17;
				if (line.find(" out XfbBlock") == std::string::npos)
					continue;
				if (getenv("CEMU_WEB_DUMP_FAILED_SHADERS"))
				{
					for (size_t q = 0; (q = source.find('\n', q)) != std::string::npos && q + 1 < source.size(); q++)
					{
						size_t qe = source.find('\n', q + 1);
						std::string_view ln(source.data() + q + 1, (qe == std::string::npos ? source.size() : qe) - q - 1);
						printf("[trace]xfbsrc %016llx: %.*s\n", (unsigned long long)baseHash, (int)std::min<size_t>(ln.size(), 200), ln.data());
					}
				}
				uint32 b = 0, stride = 0;
				if (sscanf(line.c_str(), "XFB_BLOCK_LAYOUT(%u, %u", &b, &stride) != 2)
					continue;
				size_t ap = source.find(" int sb", p);
				size_t lb = ap == std::string::npos ? ap : source.find('[', ap);
				uint32 n = lb == std::string::npos ? stride / 4 : (uint32)atoi(source.c_str() + lb + 1);
				uint32 g = (n + 3) / 4;
				WebGPUShader::XfbBuf xb{b, stride, sh->xfbT, g, n, {0, 0, 0, 0}};
				if (getenv("CEMU_WEB_XFB_MASK")) // experimental: copy only the words the shader exports (sbN[idx] = ...)
				{
					const std::string pat = fmt::format("sb{}[", b);
					for (size_t q = 0; (q = source.find(pat, q)) != std::string::npos; q += pat.size())
					{
						if (q > 0 && (isalnum((unsigned char)source[q - 1]) || source[q - 1] == '_'))
							continue;
						const char* np = source.c_str() + q + pat.size();
						if (!isdigit((unsigned char)*np))
							continue;
						char* ep = nullptr;
						unsigned long idx = strtoul(np, &ep, 10);
						if (*ep != ']' || strncmp(ep + 1, " = ", 3) != 0)
							continue;
						if (idx < 128)
							xb.writeMask[idx >> 5] |= 1u << (idx & 31);
					}
					if (n > 128 || (xb.writeMask[0] | xb.writeMask[1] | xb.writeMask[2] | xb.writeMask[3]) == 0)
						xb.writeMask[0] = xb.writeMask[1] = xb.writeMask[2] = xb.writeMask[3] = 0xFFFFFFFF; // unknown: copy all
				}
				else
					xb.writeMask[0] = xb.writeMask[1] = xb.writeMask[2] = xb.writeMask[3] = 0xFFFFFFFF; // like Cemu: copy the whole range
				sh->xfb.push_back(xb);
				sh->xfbT += g;
			}
		}
		if (type == RendererShader::ShaderType::kFragment)
			ParseFragmentOutputs(wgsl, sh->outputKind);
		else
		{
			// games render a depth pre-pass and then shade with depth func EQUAL using a different vertex shader
			// that computes the same position. Without invariance the host compiler may round differently
			// (e.g. fused multiply-add in one shader only), EQUAL fails on random pixels and those stay unshaded.
			// Cemu's Metal backend marks the position [[invariant]] for the same reason.
			for (size_t p = 0; (p = wgsl.find("@builtin(position)", p)) != std::string::npos; p += 18)
			{
				if (wgsl.compare(p + 18, 11, " @invariant") != 0)
					wgsl.insert(p + 18, " @invariant");
			}
		}
		// mul_nonIEEE (0 * anything = 0): naga emits an if/return function, a branchless select() is simpler
		if (size_t f = wgsl.find("fn mul_nonIEEE("); f != std::string::npos)
		{
			size_t fe = wgsl.find("\n}\n", f);
			if (fe != std::string::npos)
				wgsl.replace(f, fe + 3 - f, "fn mul_nonIEEE(a: f32, b: f32) -> f32 {\n    return select(a * b, 0f, (a == 0f) || (b == 0f));\n}\n");
		}
		// GPU7 shaders sample textures inside (emulated) non-uniform control flow, which WGSL rejects by default
		wgsl.insert(0, "diagnostic(off, derivative_uniformity);\n");
		// naga prints FLT_MAX with a rounded mantissa that WGSL rejects as out of range
		for (size_t p = 0; (p = wgsl.find("340282350000000000000000000000000000000f", p)) != std::string::npos;)
			wgsl.replace(p, 40, "3.4028234e38f");
		// debug: CEMU_WEB_PSOVR / cemu_web_debug_set_psovr() replace the fragment output of one pixel shader (e.g. to show varyings)
		if (stage == 1)
		{
			// save clean WGSL (zlib-compressed) before KeepFragmentInputsLive so integer RT variants stay bit-exact;
			// compresses ~6-8x in Wasm host heap (~30 MB saved on BotW)
			sh->SetWgslBase(wgsl);
			sh->ovrGen = s_psovrGen.load();
			if (s_keepFsInputs)
				KeepFragmentInputsLive(wgsl);
			ApplyPsOverride(wgsl, baseHash, GetPsOverrideSpec());
			sh->wgslHash = HashString64(wgsl);
		}
		sh->module = CreateModule(wgsl, "latte");
		return sh;
	}

	// ---------------------------------------------------------------- streamout
	void streamout_setupXfbBuffer(uint32 bufferIndex, sint32 ringBufferOffset, uint32 rangeAddr, uint32 rangeSize) override
	{
		if (bufferIndex < 4)
			m_xfbRingOffset[bufferIndex] = ringBufferOffset;
	}
	void streamout_begin() override {}
	void streamout_rendererFinishDrawcall() override
	{
		for (auto& o : m_xfbRingOffset)
			o = -1;
	}

	// ---------------------------------------------------------------- draw
	void draw_beginSequence() override
	{
		WgrScopedTimer _t(m_tBegin);
		m_drawSequenceSkip = false;
		m_seqSynced = false;
		m_seqPipeValid = false;
		m_seqBgValid[0] = m_seqBgValid[1] = false;
		bool streamoutEnable = LatteGPUState.contextRegister[mmVGT_STRMOUT_EN] != 0;
		double tb0 = WgrNow();
		LatteSHRC_UpdateActiveShaders();
		double tb1 = WgrNow();
		m_tBeginSh += tb1 - tb0;
		if (LatteGPUState.activeShaderHasError)
		{
			m_drawSequenceSkip = true;
			return;
		}
		LatteGPUState.requiresTextureBarrier = false;
		while (true)
		{
			LatteGPUState.repeatTextureInitialization = false;
			double tf0 = WgrNow();
			if (!LatteMRT::UpdateCurrentFBO())
			{
				m_tBeginFbo += WgrNow() - tf0;
				m_drawSequenceSkip = true;
				return;
			}
			double tf1 = WgrNow();
			m_tBeginFbo += tf1 - tf0;
			LatteTexture_updateTextures();
			m_tBeginTex += WgrNow() - tf1;
			if (!LatteGPUState.repeatTextureInitialization)
				break;
		}
		double ta0 = WgrNow();
		LatteMRT::ApplyCurrentState();
		LatteRenderTarget_updateViewport();
		LatteRenderTarget_updateScissorBox();
		m_tBeginApply += WgrNow() - ta0;
		bool rasterizerEnable = LatteGPUState.contextNew.PA_CL_CLIP_CNTL.get_DX_RASTERIZATION_KILL() == false;
		if (!LatteGPUState.contextNew.PA_CL_VTE_CNTL.get_VPORT_X_OFFSET_ENA())
			rasterizerEnable = true;
		if (!rasterizerEnable && !streamoutEnable)
			m_drawSequenceSkip = true;
		m_xfbActive = false;
		if (streamoutEnable)
		{
			// emulated: VS outputs are rendered into a 1 pixel high texture and copied into the streamout ring
			m_drawSequenceSkip = false;
			m_xfbActive = true;
		}
	}

	void draw_endSequence() override
	{
		LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
		if (pixelShader)
			LatteRenderTarget_trackUpdates();
		LatteTextureReadback_Update();
	}

	struct XfbRemapCopy { uint32 cacheOff; uint32 dstOff; uint32 len; };
	std::vector<XfbRemapCopy> m_xfbRemapScratch;

	// uniform var block (uniform registers / remapped uniforms / helpers), returns ring offset or -1
	sint32 UploadUniformVars(LatteDecompilerShader* shader)
	{
		if (shader->resourceMapping.uniformVarsBufferBindingPoint < 0)
			return -1;
		uint32 rangeSize = shader->uniform.uniformRangeSize;
		uint32 alignedSize = AlignUp(std::max<uint32>(rangeSize, 16), 16);
		m_uniformScratch.resize(alignedSize);
		if (!(shader->uniform.loc_uniformRegister == 0 && shader->uniform.count_uniformRegister * 16u >= alignedSize))
			memset(m_uniformScratch.data(), 0, alignedSize);
		float* uniformBuf = (float*)m_uniformScratch.data();
		auto GET = [&](size_t index) { return uniformBuf + (index / 4); };
		for (auto& entry : shader->uniform.list_ufTexRescale)
		{
			float* xyScale = LatteTexture_getEffectiveTextureScale(shader->shaderType, entry.texUnit);
			memcpy(GET(entry.uniformLocation), xyScale, sizeof(float) * 2);
		}
		if (shader->uniform.loc_alphaTestRef >= 0)
			*GET(shader->uniform.loc_alphaTestRef) = LatteGPUState.contextNew.SX_ALPHA_REF.get_ALPHA_TEST_REF();
		if (shader->uniform.loc_pointSize >= 0)
		{
			float pointWidth = (float)LatteGPUState.contextNew.PA_SU_POINT_SIZE.get_WIDTH() / 8.0f;
			*GET(shader->uniform.loc_pointSize) = pointWidth == 0.0f ? 1.0f / 8.0f : pointWidth;
		}
		if (shader->uniform.loc_remapped >= 0)
			LatteBufferCache_LoadRemappedUniforms(shader, GET(shader->uniform.loc_remapped), true, (1 << LATTE_NUM_MAX_UNIFORM_BUFFERS) - 1);
		if (shader->uniform.loc_uniformRegister >= 0)
		{
			sint32 aluConst = shader->shaderType == LatteConst::ShaderType::Vertex ? 0x400 : 0;
			uint32* regData = (uint32*)(LatteGPUState.contextRegister + mmSQ_ALU_CONSTANT0_0 + aluConst);
			memcpy(GET(shader->uniform.loc_uniformRegister), regData, shader->uniform.count_uniformRegister * 16);
		}
		if (shader->uniform.loc_windowSpaceToClipSpaceTransform >= 0)
		{
			sint32 vw, vh;
			LatteRenderTarget_GetCurrentVirtualViewportSize(&vw, &vh);
			float* v = GET(shader->uniform.loc_windowSpaceToClipSpaceTransform);
			v[0] = 2.0f / (float)vw;
			v[1] = 2.0f / (float)vh;
		}
		if (shader->uniform.loc_fragCoordScale >= 0)
			LatteMRT::GetCurrentFragCoordScale(GET(shader->uniform.loc_fragCoordScale));
		uint32 size = (uint32)m_uniformScratch.size();
		if (s_anyDebugActive.load(std::memory_order_relaxed)) [[unlikely]]
		{
			if (s_debugDumpUF.load() && s_debugDumpUF.load() == shader->baseHash && s_debugDumpUFRt.load())
				printf("[trace]ufrt cb0 %08x\n", LatteGPUState.contextRegister[mmCB_COLOR0_BASE]);
			if (s_debugDumpUF.load() && s_debugDumpUF.load() == shader->baseHash &&
				(s_debugDumpUFRt.load() == 0 || s_debugDumpUFRt.load() == LatteGPUState.contextRegister[mmCB_COLOR0_BASE]))
			{
				s_debugDumpUF = 0;
				printf("[trace]uf remapped@%d reg@%d size %u dx9 %d\n", shader->uniform.loc_remapped, shader->uniform.loc_uniformRegister, size, (int)LatteGPUState.contextNew.SQ_CONFIG.get_DX9_CONSTS());
				{
					uint32 ubStart = shader->shaderType == LatteConst::ShaderType::Vertex ? mmSQ_VTX_UNIFORM_BLOCK_START : mmSQ_PS_UNIFORM_BLOCK_START;
					for (auto& g : shader->list_remappedUniformEntries_bufferGroups)
					{
						MPTR pa = LatteGPUState.contextRegister[ubStart + g.kcacheBankIdOffset / 4];
						std::string ln = fmt::format("[trace]uf group buf {} phys {:08x} size {:x}:", g.bufferId, pa, LatteGPUState.contextRegister[ubStart + g.kcacheBankIdOffset / 4 + 1]);
						for (auto& e : g.entries)
							ln += fmt::format(" {}->{}", e.indexOffset / 16, e.mappedIndexOffset / 16);
						puts(ln.c_str());
					}
					for (auto& e : shader->list_remappedUniformEntries_register)
						printf("[trace]uf reg %u->%u\n", e.indexOffset / 16, e.mappedIndexOffset / 16);
				}
				for (uint32 i = 0; i + 16 <= size; i += 16)
				{
					float* f = (float*)(m_uniformScratch.data() + i);
					printf("[trace]uf %u: %g %g %g %g\n", i / 16, f[0], f[1], f[2], f[3]);
				}
			}
		}
		m_xfbRemapScratch.clear();
		if (shader->uniform.loc_remapped >= 0 && !LatteGPUState.contextNew.SQ_CONFIG.get_DX9_CONSTS() && LatteBufferCache_HasAnyLiveStreamout())
		{
			uint32 ubStart = shader->shaderType == LatteConst::ShaderType::Vertex ? mmSQ_VTX_UNIFORM_BLOCK_START : (shader->shaderType == LatteConst::ShaderType::Pixel ? mmSQ_PS_UNIFORM_BLOCK_START : mmSQ_GS_UNIFORM_BLOCK_START);
			for (auto& bg : shader->list_remappedUniformEntries_bufferGroups)
			{
				MPTR pa = LatteGPUState.contextRegister[ubStart + bg.kcacheBankIdOffset / 4];
				if (pa == MPTR_NULL || bg.entries.empty())
					continue;
				uint32 rawSz = LatteGPUState.contextRegister[ubStart + bg.kcacheBankIdOffset / 4 + 1];
				uint32 grpSize = rawSz == 0xFFFFFFFF ? 65536u : std::min<uint32>(rawSz + 1, 65536u);
				if (!LatteBufferCache_HasLiveStreamout(pa, std::max<uint32>(grpSize, 16u)))
					continue;
				for (auto& e : bg.entries)
				{
					MPTR ea = pa + e.indexOffset;
					uint32 dstOff = (uint32)shader->uniform.loc_remapped + e.mappedIndexOffset;
					if (dstOff + 16 > size)
						continue;
					LatteBufferCache_GetLiveStreamoutSpans(ea, 16, m_xfbSpansScratch);
					for (const auto& sp : m_xfbSpansScratch)
					{
						uint32 rel = sp.physAddr - ea;
						uint32 len = sp.size & ~3u;
						if ((sp.cacheOffset & 3) || (rel & 3) || len < 4 || dstOff + rel + len > size)
							continue;
						if (!m_xfbRemapScratch.empty() &&
							m_xfbRemapScratch.back().cacheOff + m_xfbRemapScratch.back().len == sp.cacheOffset &&
							m_xfbRemapScratch.back().dstOff + m_xfbRemapScratch.back().len == dstOff + rel)
							m_xfbRemapScratch.back().len += len;
						else
							m_xfbRemapScratch.push_back({sp.cacheOffset, dstOff + rel, len});
					}
				}
			}
		}
		uint32 off = StageUniform((uint64)(uintptr_t)shader, m_uniformScratch.data(), size, m_xfbRemapScratch.empty());
		if (!m_xfbRemapScratch.empty())
		{
			EndPass();
			for (const auto& c : m_xfbRemapScratch)
			{
				if ((uint64)c.cacheOff + c.len <= (uint64)m_bufferCacheSize)
				{
					wgpuCommandEncoderCopyBufferToBuffer(Encoder(), m_bufferCache, c.cacheOff, m_uniformRing, off + c.dstOff, c.len);
					MarkBufferCacheUse(c.cacheOff, c.len);
				}
			}
		}
		return (sint32)off;
	}

	// uniform buffer (constant bank) read directly from guest memory
	sint32 UploadUniformBuffer(LatteDecompilerShader* shader, uint32 index, uint32 shaderMaxSize = 0)
	{
		uint32 regBase = shader->shaderType == LatteConst::ShaderType::Vertex ? mmSQ_VTX_UNIFORM_BLOCK_START : (shader->shaderType == LatteConst::ShaderType::Pixel ? mmSQ_PS_UNIFORM_BLOCK_START : mmSQ_GS_UNIFORM_BLOCK_START);
		MPTR physAddr = LatteGPUState.contextRegister[regBase + index * 7 + 0];
		uint32 size = LatteGPUState.contextRegister[regBase + index * 7 + 1] + 1;
		if (shaderMaxSize > 0 && size > shaderMaxSize)
			size = shaderMaxSize;
		size = std::min<uint32>(AlignUp(size, 16), UBO_BINDING_SIZE);
		if (physAddr == MPTR_NULL)
		{
			static const std::vector<uint8> zeros(UBO_BINDING_SIZE, 0);
			return (sint32)StageUniform(0xFFFFFFFFull << 32, zeros.data(), size, true);
		}
		// Query ONLY live streamout 16-byte spans currently resident in g_gpuBufferCache so stale/evicted
		// streamout ranges can never overwrite fresh GPU bone/vertex data with unrelated bufferCache memory.
		LatteBufferCache_GetLiveStreamoutSpans(physAddr, size, m_xfbSpansScratch);
		bool xfbOverlap = !m_xfbSpansScratch.empty();
		uint32 off = StageUniform(((uint64)1 << 63) | physAddr, memory_getPointerFromPhysicalOffset(physAddr), size, !xfbOverlap);
		if (xfbOverlap)
		{
			EndPass();
			for (const auto& sp : m_xfbSpansScratch)
			{
				uint32 rel = sp.physAddr - physAddr;
				uint32 copyLen = sp.size & ~3u;
				if ((sp.cacheOffset & 3) || (rel & 3) || copyLen < 4 || rel + copyLen > size || (uint64)sp.cacheOffset + copyLen > (uint64)m_bufferCacheSize)
					continue;
				wgpuCommandEncoderCopyBufferToBuffer(Encoder(), m_bufferCache, sp.cacheOffset, m_uniformRing, off + rel, copyLen);
				MarkBufferCacheUse(sp.cacheOffset, copyLen);
			}
		}
		return (sint32)off;
	}

	WGPUSampler GetSampler(LatteDecompilerShader* shader, uint32 relTexUnit, WebGPUTexture* baseTexture, bool comparison, bool nonFiltering)
	{
		uint32 stageSamplerIndex = shader->textureUnitSamplerAssignment[relTexUnit];
		uint32 samplerIndex = 0;
		uint32 rawW0 = 0, rawW1 = 0;
		const sint8 anisoOverride = baseTexture ? baseTexture->overwriteInfo.anisotropicLevel : (sint8)-1;
		const uint32 flagIdx = (comparison ? 2u : 0u) | (nonFiltering ? 1u : 0u);
		const bool canCache = (stageSamplerIndex != LATTE_DECOMPILER_SAMPLER_NONE) && anisoOverride < 0 && !s_anyDebugActive.load(std::memory_order_relaxed);
		if (canCache)
		{
			samplerIndex = stageSamplerIndex + LatteDecompiler_getTextureSamplerBaseIndex(shader->shaderType);
			if (samplerIndex < 64)
			{
				const _LatteRegisterSetSampler* sw = LatteGPUState.contextNew.SQ_TEX_SAMPLER + samplerIndex;
				rawW0 = sw->WORD0.getRawValue();
				rawW1 = sw->WORD1.getRawValue();
				auto& ce = m_samplerRegCache[samplerIndex][flagIdx];
				if (ce.sampler && ce.w0 == rawW0 && ce.w1 == rawW1)
					return ce.sampler;
			}
		}
		WGPUSamplerDescriptor sd = WGPU_SAMPLER_DESCRIPTOR_INIT;
		if (stageSamplerIndex != LATTE_DECOMPILER_SAMPLER_NONE)
		{
			samplerIndex = stageSamplerIndex + LatteDecompiler_getTextureSamplerBaseIndex(shader->shaderType);
			const _LatteRegisterSetSampler* sw = LatteGPUState.contextNew.SQ_TEX_SAMPLER + samplerIndex;
			using SW0 = Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0;
			auto filterMip = sw->WORD0.get_MIP_FILTER();
			sd.mipmapFilter = filterMip == SW0::E_Z_FILTER::LINEAR ? WGPUMipmapFilterMode_Linear : WGPUMipmapFilterMode_Nearest;
			if (filterMip == SW0::E_Z_FILTER::NONE)
			{
				sd.lodMinClamp = 0.0f;
				sd.lodMaxClamp = 0.25f;
			}
			else
			{
				sd.lodMinClamp = (float)sw->WORD1.get_MIN_LOD() / 64.0f;
				sd.lodMaxClamp = std::max(sd.lodMinClamp, (float)sw->WORD1.get_MAX_LOD() / 64.0f);
			}
			auto fmin = sw->WORD0.get_XY_MIN_FILTER();
			auto fmag = sw->WORD0.get_XY_MAG_FILTER();
			sd.minFilter = (fmin == SW0::E_XY_FILTER::POINT || fmin == SW0::E_XY_FILTER::ANISO_POINT) ? WGPUFilterMode_Nearest : WGPUFilterMode_Linear;
			sd.magFilter = (fmag == SW0::E_XY_FILTER::POINT || fmag == SW0::E_XY_FILTER::ANISO_POINT) ? WGPUFilterMode_Nearest : WGPUFilterMode_Linear;
			static const WGPUAddressMode clampTable[] = {
				WGPUAddressMode_Repeat, WGPUAddressMode_MirrorRepeat, WGPUAddressMode_ClampToEdge, WGPUAddressMode_ClampToEdge,
				WGPUAddressMode_ClampToEdge, WGPUAddressMode_ClampToEdge, WGPUAddressMode_ClampToEdge, WGPUAddressMode_ClampToEdge};
			sd.addressModeU = clampTable[(size_t)sw->WORD0.get_CLAMP_X() & 7];
			sd.addressModeV = clampTable[(size_t)sw->WORD0.get_CLAMP_Y() & 7];
			sd.addressModeW = clampTable[(size_t)sw->WORD0.get_CLAMP_Z() & 7];
			uint32 maxAniso = (uint32)sw->WORD0.get_MAX_ANISO_RATIO();
			if (anisoOverride >= 0)
				maxAniso = (uint32)anisoOverride;
			if (GetWebPerfConfig().disableAniso.load(std::memory_order_relaxed))
				maxAniso = 0;
			if (maxAniso > 0 && sd.minFilter == WGPUFilterMode_Linear && sd.magFilter == WGPUFilterMode_Linear && sd.mipmapFilter == WGPUMipmapFilterMode_Linear)
				sd.maxAnisotropy = (uint16)std::min<uint32>(1u << maxAniso, 16);
			if (comparison)
			{
				static const WGPUCompareFunction cmp[] = {WGPUCompareFunction_Never, WGPUCompareFunction_Less, WGPUCompareFunction_Equal, WGPUCompareFunction_LessEqual,
														   WGPUCompareFunction_Greater, WGPUCompareFunction_NotEqual, WGPUCompareFunction_GreaterEqual, WGPUCompareFunction_Always};
				sd.compare = cmp[(size_t)sw->WORD0.get_DEPTH_COMPARE_FUNCTION() & 7];
			}
		}
		else if (comparison)
			sd.compare = WGPUCompareFunction_LessEqual;
		if (comparison && (s_debugFlags & 32))
			sd.compare = WGPUCompareFunction_Always; // debug: every shadow lookup passes
		if (comparison && (s_debugFlags & 64))
			sd.compare = WGPUCompareFunction_Never;
		if (nonFiltering)
		{
			sd.minFilter = sd.magFilter = WGPUFilterMode_Nearest;
			sd.mipmapFilter = WGPUMipmapFilterMode_Nearest;
			sd.maxAnisotropy = 1;
		}
		uint64 key = (uint64)sd.addressModeU | ((uint64)sd.addressModeV << 4) | ((uint64)sd.addressModeW << 8) | ((uint64)sd.minFilter << 12) | ((uint64)sd.magFilter << 14) |
					 ((uint64)sd.mipmapFilter << 16) | ((uint64)sd.compare << 18) | ((uint64)sd.maxAnisotropy << 22) | ((uint64)(uint32)(sd.lodMinClamp * 64.0f) << 32) | ((uint64)(uint32)(sd.lodMaxClamp * 64.0f) << 48);
		auto it = m_samplers.find(key);
		WGPUSampler s = (it != m_samplers.end()) ? it->second : (m_samplers[key] = wgpuDeviceCreateSampler(m_device, &sd));
		if (canCache && samplerIndex < 64)
			m_samplerRegCache[samplerIndex][flagIdx] = {rawW0, rawW1, s};
		return s;
	}

	// depthMask: bit i = texture binding i (index into sh->bindings) holds a depth texture read as float
	WGPUBindGroupLayout GetBGL(WebGPUShader* sh, uint32 group, WGPUShaderStage visibility, uint32 depthMask = 0)
	{
		if (!sh)
			return m_emptyBGL;
		if (sh->preparedGroup == group)
		{
			if (depthMask == 0 && sh->cachedBGL0)
				return sh->cachedBGL0;
			if (depthMask != 0 && sh->cachedBGLDepth && sh->cachedBGLDepthMask == depthMask)
				return sh->cachedBGLDepth;
		}
		uint64 key = (((uint64)sh->uid << 8) | group) ^ ((uint64)depthMask * 0x9E3779B97F4A7C15ull);
		auto it = m_bglCache.find(key);
		if (it != m_bglCache.end())
		{
			if (sh->preparedGroup == group)
			{
				if (depthMask == 0)
					sh->cachedBGL0 = it->second;
				else
				{
					sh->cachedBGLDepthMask = depthMask;
					sh->cachedBGLDepth = it->second;
				}
			}
			return it->second;
		}
		std::vector<WGPUBindGroupLayoutEntry> entries;
		uint32 dynU = 0, dynS = 0;
		for (size_t bi = 0; bi < sh->bindings.size(); bi++)
		{
			auto& b = sh->bindings[bi];
			if (b.group != group)
				continue;
			WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
			e.binding = b.binding;
			e.visibility = visibility;
			switch (b.kind)
			{
			case BindKind::Uniform:
				e.buffer.type = WGPUBufferBindingType_Uniform;
				e.buffer.hasDynamicOffset = dynU++ < m_dynUniformQuota;
				break;
			case BindKind::Storage:
				e.buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
				e.buffer.hasDynamicOffset = dynS++ < m_dynStorageQuota;
				break;
			case BindKind::Texture:
				e.texture.sampleType = b.sampleType;
				if (bi < 32 && (depthMask & (1u << bi)))
					e.texture.sampleType = WGPUTextureSampleType_UnfilterableFloat;
				e.texture.viewDimension = b.viewDim;
				break;
			case BindKind::Sampler:
			{
				// non-filtering if paired texture is depth/int
				bool nonFilter = false;
				for (size_t ti = 0; ti < sh->bindings.size(); ti++)
				{
					auto& t = sh->bindings[ti];
					if (t.kind == BindKind::Texture && t.group == group && t.binding + SAMPLER_BINDING_OFFSET == b.binding)
						nonFilter = t.sampleType != WGPUTextureSampleType_Float || (ti < 32 && (depthMask & (1u << ti)));
				}
				e.sampler.type = nonFilter ? WGPUSamplerBindingType_NonFiltering : WGPUSamplerBindingType_Filtering;
				break;
			}
			case BindKind::SamplerComparison:
				e.sampler.type = WGPUSamplerBindingType_Comparison;
				break;
			}
			entries.push_back(e);
		}
		WGPUBindGroupLayoutDescriptor d = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
		d.entryCount = entries.size();
		d.entries = entries.data();
		WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(m_device, &d);
		m_bglCache[key] = bgl;
		if (sh->preparedGroup == group)
		{
			if (depthMask == 0)
				sh->cachedBGL0 = bgl;
			else
			{
				sh->cachedBGLDepthMask = depthMask;
				sh->cachedBGLDepth = bgl;
			}
		}
		return bgl;
	}

	// Precompute per-binding lookup tables once per WebGPUShader to eliminate nested loops in CreateStageBindGroup
	void PrepareShaderBindings(LatteDecompilerShader* shader, WebGPUShader* sh, uint32 group)
	{
		if (sh->preparedShader == shader && sh->preparedGroup == group)
			return;
		sh->preparedShader = shader;
		sh->preparedGroup = group;
		sh->cachedBGL0 = nullptr;
		sh->cachedBGLDepthMask = ~0u;
		sh->cachedBGLDepth = nullptr;
		if (sh->cachedUniformOnlyBG)
		{
			wgpuBindGroupRelease(sh->cachedUniformOnlyBG);
			sh->cachedUniformOnlyBG = nullptr;
		}
		sh->prepared.clear();
		sh->floatTexes.clear();
		sh->dynUniforms.clear();
		sh->hasFloatTex = false;
		sh->hasTexOrSampler = false;
		sh->allUniformsDyn = true;
		sh->remappedUboMask = 0;
		for (const auto& bg : shader->list_remappedUniformEntries_bufferGroups)
			if (bg.bufferId < 32)
				sh->remappedUboMask |= 1u << bg.bufferId;
		uint32 uboSizes[LATTE_NUM_MAX_UNIFORM_BUFFERS]{};
		for (const auto& qb : shader->list_quickBufferList)
			if (qb.index < LATTE_NUM_MAX_UNIFORM_BUFFERS)
				uboSizes[qb.index] = qb.size;
		sint32 texBase = shader->resourceMapping.getTextureBaseBindingPoint();
		sint32 texCount = shader->resourceMapping.getTextureCount();
		uint32 dynU = 0, dynS = 0;
		for (size_t bi = 0; bi < sh->bindings.size(); bi++)
		{
			auto& b = sh->bindings[bi];
			if (b.group != group)
				continue;
			WebGPUShader::PreparedBinding pb{};
			pb.bi = (uint32)bi;
			pb.binding = b.binding;
			pb.kind = b.kind;
			pb.sampleType = b.sampleType;
			pb.viewDim = b.viewDim;
			pb.uboIndex = -3;
			pb.uboMaxSize = 0;
			pb.relUnit = -1;
			pb.pairedTexBi = -1;
			pb.samplerIndex = -1;
			if (b.kind == BindKind::Uniform || b.kind == BindKind::Storage)
			{
				if (sh->gsBindingBase && b.binding >= sh->gsBindingBase)
					pb.uboIndex = -2;
				else if ((sint32)b.binding == shader->resourceMapping.uniformVarsBufferBindingPoint)
					pb.uboIndex = -1;
				else
				{
					for (uint32 i = 0; i < LATTE_NUM_MAX_UNIFORM_BUFFERS; i++)
						if (shader->resourceMapping.uniformBuffersBindingPoint[i] == (sint32)b.binding)
						{
							pb.uboIndex = (sint8)i;
							pb.uboMaxSize = uboSizes[i];
						}
				}
				pb.isDyn = b.kind == BindKind::Uniform ? (dynU++ < m_dynUniformQuota) : (dynS++ < m_dynStorageQuota);
				if (!pb.isDyn || pb.uboIndex == -2)
					sh->allUniformsDyn = false;
				else
					sh->dynUniforms.push_back({0, pb.binding, pb.uboIndex, pb.uboMaxSize});
			}
			else
			{
				sh->hasTexOrSampler = true;
				bool isSampler = b.kind != BindKind::Texture;
				uint32 texBinding = isSampler ? b.binding - SAMPLER_BINDING_OFFSET : b.binding;
				sint32 rel = texBase >= 0 ? (sint32)texBinding - texBase : -1;
				if (rel >= 0 && rel < texCount)
					pb.relUnit = (sint8)shader->resourceMapping.getRelativeTextureUnitFromRelativeBindingPoint(rel);
				if (!isSampler)
				{
					if (bi < 32 && b.sampleType == WGPUTextureSampleType_Float && pb.relUnit >= 0)
					{
						sh->hasFloatTex = true;
						sh->floatTexes.push_back({(uint8)bi, pb.relUnit});
					}
				}
				else
				{
					uint32 relU = pb.relUnit >= 0 ? (uint32)pb.relUnit : 0u;
					uint32 stageSmpIdx = shader->textureUnitSamplerAssignment[relU];
					if (stageSmpIdx != LATTE_DECOMPILER_SAMPLER_NONE)
					{
						uint32 fullIdx = stageSmpIdx + LatteDecompiler_getTextureSamplerBaseIndex(shader->shaderType);
						if (fullIdx < 64)
							pb.samplerIndex = (sint8)fullIdx;
					}
					for (size_t ti = 0; ti < sh->bindings.size(); ti++)
					{
						auto& t = sh->bindings[ti];
						if (t.kind == BindKind::Texture && t.group == group && t.binding == texBinding)
						{
							pb.pairedTexBi = (sint8)(ti < 32 ? ti : -1);
							pb.pairedNonFilter = t.sampleType != WGPUTextureSampleType_Float;
						}
					}
				}
			}
			sh->prepared.push_back(pb);
		}
		std::sort(sh->dynUniforms.begin(), sh->dynUniforms.end(), [](const auto& a, const auto& b) { return a.binding < b.binding; });
		for (size_t i = 0; i < sh->dynUniforms.size(); i++)
			sh->dynUniforms[i].dynPos = (uint32)i;
		if (sh->dynUniforms.size() > 16)
			sh->allUniformsDyn = false;
	}

	// float formats WebGPU can only sample as unfilterable-float
	bool IsFilterableFormat(WGPUTextureFormat f) const
	{
		return IsFilterableFormatStatic(f);
	}

	// which float texture bindings of this stage currently have a depth or unfilterable texture bound
	// (they are declared unfilterable-float with a non-filtering sampler)
	uint32 GetDepthAsFloatMask(LatteDecompilerShader* shader, WebGPUShader* sh, uint32 group)
	{
		if (!shader || !sh)
			return 0;
		PrepareShaderBindings(shader, sh, group);
		if (!sh->hasFloatTex)
			return 0;
		uint32 texUnitBase = shader->shaderType == LatteConst::ShaderType::Vertex ? LATTE_CEMU_VS_TEX_UNIT_BASE : (shader->shaderType == LatteConst::ShaderType::Pixel ? LATTE_CEMU_PS_TEX_UNIT_BASE : LATTE_CEMU_GS_TEX_UNIT_BASE);
		uint32 mask = 0;
		for (const auto& ft : sh->floatTexes)
		{
			LatteTextureView* view = m_boundTextures[ft.relUnit + texUnitBase];
			if (view && ((WebGPUTexture*)view->baseTexture)->isDepthOrUnfilterable)
				mask |= 1u << ft.bi;
		}
		return mask;
	}

	struct DynOffsets
	{
		uint32 count = 0;
		uint32 binding[16];
		uint32 offset[16];
		void add(uint32 b, uint32 o)
		{
			if (count >= 16)
				return;
			uint32 i = count++;
			while (i > 0 && binding[i - 1] > b)
			{
				binding[i] = binding[i - 1];
				offset[i] = offset[i - 1];
				i--;
			}
			binding[i] = b;
			offset[i] = o;
		}
	};
	struct BgCacheSlot
	{
		uint64 key = 0;
		WGPUBindGroup bg = nullptr;
	};
	static constexpr uint32 BG_CACHE_CAP = 16384;
	std::vector<BgCacheSlot> m_bgCacheSlots;
	uint32 m_bgCacheCount = 0;
	DynOffsets m_seqDyn[2];
	uint64 m_lastBgKey[2] = {0, 0};
	WGPUBindGroup m_lastBgVal[2] = {nullptr, nullptr};
	uint64 m_bgCacheGeneration = 0;
	uint32 m_samplerCacheGen = 0;
	uint32 m_bgHits = 0, m_bgMisses = 0;
	WGPUBindGroup m_emptyBG = nullptr;

	void EvictStaleTexturesIfOverBudget()
	{
		const int budgetMB = GetWebPerfConfig().texCacheBudgetMB.load(std::memory_order_relaxed);
		if (budgetMB <= 0)
			return;
		const uint64 budgetBytes = (uint64)budgetMB * 1024ull * 1024ull;
		if (s_liveTexBytes <= budgetBytes)
			return;
		const uint64 targetBytes = (budgetBytes * 85ull) / 100ull;
		const uint32 nowTick = GetTickCount();
		const uint32 nowFrame = LatteGPUState.frameCounter;
		std::vector<std::pair<uint32, LatteTexture*>> candidates;
		const auto& allTex = LatteTexture::GetAllTextures();
		candidates.reserve(256);
		for (LatteTexture* lt : allTex)
		{
			if (!lt || lt->isUpdatedOnGPU || lt->isDepth || lt->webCreatedAsRT || lt->enableReadback)
				continue;
			if (lt->lockCount > 0 || lt->overwriteInfo.hasResolutionOverwrite)
				continue;
			auto* wt = (WebGPUTexture*)lt;
			if (!wt->tex || wt->boundColorGen == m_boundFboGen)
				continue;
			uint32 ageMs = nowTick - lt->lastAccessTick;
			uint32 ageFrames = nowFrame - lt->lastAccessFrameCount;
			if (ageMs < 15000 || ageFrames < 300)
				continue;
			bool boundNow = false;
			for (auto* bv : m_boundTextures)
			{
				if (bv && bv->baseTexture == lt)
				{
					boundNow = true;
					break;
				}
			}
			if (boundNow)
				continue;
			candidates.emplace_back(ageMs, lt);
		}
		if (candidates.empty())
			return;
		std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
		uint32 evicted = 0;
		for (auto& [age, lt] : candidates)
		{
			if (s_liveTexBytes <= targetBytes || evicted >= 64)
				break;
			LatteTexture_Delete(lt);
			evicted++;
		}
	}

	void CheckBindGroupCache()
	{
		if (m_bgCacheSlots.empty()) [[unlikely]]
			m_bgCacheSlots.resize(BG_CACHE_CAP);
		const uint32 curSmpGen = GetWebPerfConfig().samplerConfigGen.load(std::memory_order_relaxed);
		const bool smpChanged = (curSmpGen != m_samplerCacheGen);
		const int budgetMB = GetWebPerfConfig().texCacheBudgetMB.load(std::memory_order_relaxed);
		const uint64 deadTexThresh = (budgetMB > 0) ? (16ull * 1024 * 1024) : (32ull * 1024 * 1024);
		const uint32 deadViewThresh = (budgetMB > 0) ? 1024u : 2048u;
		// Monotonic view UIDs eliminate stale pointer collisions without flushing on every view destruction;
		// flush only when debug/sampler flags change, table load reaches 75%, or dead views/textures exceed budget.
		if (smpChanged || m_bgCacheGeneration != s_viewGeneration || m_bgCacheCount >= 12288 ||
			s_deadTexBytesSinceFlush >= deadTexThresh || s_deadViewsSinceFlush >= deadViewThresh) [[unlikely]]
		{
			FlushPassCmds(); // flush any buffered setBindGroup commands before releasing cached bind groups
			if (smpChanged)
			{
				memset(m_samplerRegCache, 0, sizeof(m_samplerRegCache));
				m_samplerCacheGen = curSmpGen;
			}
			for (auto& s : m_bgCacheSlots)
			{
				if (s.bg)
				{
					wgpuBindGroupRelease(s.bg);
					s.bg = nullptr;
					s.key = 0;
				}
			}
			m_bgCacheCount = 0;
			m_lastBgVal[0] = m_lastBgVal[1] = nullptr;
			m_seqBgValid[0] = m_seqBgValid[1] = false;
			m_bgCacheGeneration = s_viewGeneration;
			s_deadViewsSinceFlush = 0;
			s_deadTexBytesSinceFlush = 0;
		}
	}

	WGPUBindGroup GetUniformOnlyBindGroup(WebGPUShader* sh, uint32 group, WGPUShaderStage visibility)
	{
		if (sh->cachedUniformOnlyBG)
			return sh->cachedUniformOnlyBG;
		WGPUBindGroupLayout bgl = GetBGL(sh, group, visibility, 0);
		m_bgEntriesScratch.clear();
		m_bgEntriesScratch.reserve(sh->prepared.size());
		for (const auto& pb : sh->prepared)
		{
			WGPUBindGroupEntry e = WGPU_BIND_GROUP_ENTRY_INIT;
			e.binding = pb.binding;
			e.buffer = m_uniformRing;
			e.offset = 0;
			e.size = UBO_BINDING_SIZE;
			m_bgEntriesScratch.push_back(e);
		}
		WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
		d.layout = bgl;
		d.entryCount = m_bgEntriesScratch.size();
		d.entries = m_bgEntriesScratch.data();
		sh->cachedUniformOnlyBG = wgpuDeviceCreateBindGroup(m_device, &d);
		return sh->cachedUniformOnlyBG;
	}

	std::vector<WGPUBindGroupEntry> m_bgEntriesScratch;
	// Returns a borrowed WGPUBindGroup owned by m_bgCacheSlots (caller must NOT release it; CheckBindGroupCache runs once per draw before VS+PS)
	WGPUBindGroup CreateStageBindGroup(LatteDecompilerShader* shader, WebGPUShader* sh, uint32 group, WGPUShaderStage visibility, uint32 depthMask, DynOffsets& dyn, bool* outHasFeedback = nullptr)
	{
		if (outHasFeedback)
			*outHasFeedback = false;
		dyn.count = 0;
		if (!sh)
			return nullptr;
		PrepareShaderBindings(shader, sh, group);
		uint32 nonDynOff[16];
		uint32 nonDynCount = 0;
		uint32 texUnitBase = shader->shaderType == LatteConst::ShaderType::Vertex ? LATTE_CEMU_VS_TEX_UNIT_BASE : (shader->shaderType == LatteConst::ShaderType::Pixel ? LATTE_CEMU_PS_TEX_UNIT_BASE : LATTE_CEMU_GS_TEX_UNIT_BASE);
		uint32 texRegBase = shader->shaderType == LatteConst::ShaderType::Vertex ? Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS : (shader->shaderType == LatteConst::ShaderType::Pixel ? Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS : Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_GS);
		WGPUBindGroupLayout bgl = GetBGL(sh, group, visibility, depthMask);
		uint64 key = 0xcbf29ce484222325ull ^ (uint64)(uintptr_t)bgl;
		auto mixk = [&](uint64 v) { key = (key ^ v) * 0x100000001b3ull; key ^= key >> 29; };
		const bool anyDebug = s_anyDebugActive.load(std::memory_order_relaxed);
		const bool hasSwz = m_hasSwizzle;
		auto resolveTexView = [&](const WebGPUShader::PreparedBinding& pb, uint64& tvUidOut) -> WGPUTextureView {
			WGPUTextureView tv = nullptr;
			tvUidOut = 0;
			const bool depthAsFloat = pb.bi < 32 && (depthMask & (1u << pb.bi));
			LatteTextureView* view = pb.relUnit >= 0 ? m_boundTextures[pb.relUnit + texUnitBase] : nullptr;
			if (view)
			{
				auto* bt = (WebGPUTexture*)view->baseTexture;
				bool compatible = (pb.sampleType == WGPUTextureSampleType_Depth) == (bt->fi.kind == FormatInfo::Kind::Depth);
				if (pb.sampleType == WGPUTextureSampleType_Sint)
					compatible = bt->fi.kind == FormatInfo::Kind::Sint;
				else if (pb.sampleType == WGPUTextureSampleType_Uint)
					compatible = bt->fi.kind == FormatInfo::Kind::Uint;
				else if (pb.sampleType == WGPUTextureSampleType_Float)
					compatible = bt->fi.kind == FormatInfo::Kind::Float || (depthAsFloat && bt->fi.kind == FormatInfo::Kind::Depth);
				bool isBoundDepth = depthAsFloat && m_boundFBO && m_boundFBO->depthBuffer.texture && m_boundFBO->depthBuffer.texture->baseTexture == view->baseTexture;
				if (compatible && isBoundDepth)
				{
					if (outHasFeedback)
						*outHasFeedback = true;
					if (pb.viewDim == WGPUTextureViewDimension_2D || pb.viewDim == WGPUTextureViewDimension_2DArray || pb.viewDim == WGPUTextureViewDimension_Cube)
						tv = GetDepthReadCopy(view, pb.viewDim, &tvUidOut);
				}
				else if (compatible)
				{
					uint32 word4 = LatteGPUState.contextRegister[texRegBase + pb.relUnit * 7 + 4];
					if (pb.viewDim == WGPUTextureViewDimension_1D && bt->hostDim == WGPUTextureDimension_2D)
						tv = Get1DCopyView((WebGPUTextureView*)view, word4, &tvUidOut);
					else if (!bt->fi.isDepth && IsBoundColorAttachment(bt) && SampledRangeOverlapsAttachment((WebGPUTextureView*)view, pb.viewDim))
					{
						if (outHasFeedback)
							*outHasFeedback = true;
						if (s_wgrProf) [[unlikely]]
							m_feedbackByShader[{shader->baseHash, (uint32)shader->shaderType * 100 + (uint32)pb.relUnit}]++;
						tv = ((WebGPUTextureView*)view)->GetSampleView(pb.viewDim, word4, GetFeedbackCopy(bt), &tvUidOut);
					}
					else if (!anyDebug) [[likely]]
						tv = ((WebGPUTextureView*)view)->GetSampleViewFast(pb.viewDim, word4, hasSwz, &tvUidOut);
					else
						tv = ((WebGPUTextureView*)view)->GetSampleView(pb.viewDim, word4, nullptr, &tvUidOut);
				}
			}
			if (tv && view && !depthAsFloat && pb.sampleType == WGPUTextureSampleType_Float && ((WebGPUTexture*)view->baseTexture)->isDepthOrUnfilterable) [[unlikely]]
			{
				auto* bt = (WebGPUTexture*)view->baseTexture;
				if (m_loggedDummy.insert(0xBAD0000000000000ull ^ (shader->baseHash << 8) ^ pb.binding).second)
					LogErr(fmt::format("unfilterable mismatch: shader {:016x} type {} binding {} bi {} mask {:x} tex {:08x} fmt {}", shader->baseHash, (int)shader->shaderType, pb.binding, pb.bi, depthMask, (uint32)bt->physAddress, (int)bt->fi.format));
			}
			if (anyDebug) [[unlikely]]
			{
				if (int df = s_debugFlags.load())
				{
					bool cube = pb.viewDim == WGPUTextureViewDimension_Cube || pb.viewDim == WGPUTextureViewDimension_CubeArray;
					if (cube && view && (df & 8) && ((WebGPUTexture*)view->baseTexture)->fi.blockSize == 1)
						tv = nullptr;
					if (cube && view && (df & 16) && ((WebGPUTexture*)view->baseTexture)->fi.blockSize != 1)
						tv = nullptr;
					if (((df & 1) && cube) || ((df & 2) && pb.viewDim == WGPUTextureViewDimension_2DArray) || ((df & 4) && pb.viewDim == WGPUTextureViewDimension_2D && group == 1))
						tv = nullptr;
					if ((df & 0x40000000) && view && view->baseTexture->physAddress == s_debugNullTex.load())
						tv = nullptr;
				}
			}
			if (!tv) [[unlikely]]
			{
				m_skip[view ? 9 : 8]++;
				if (view)
				{
					auto* bt = (WebGPUTexture*)view->baseTexture;
					uint64 k = ((uint64)bt->fi.format << 32) | ((uint64)pb.sampleType << 16) | (uint64)pb.viewDim;
					if (m_loggedDummy.insert(k).second)
						LogErr(fmt::format("dummy texture: tex fmt {} kind {} dim {} {}x{} -> shader sampleType {} viewDim {}", (int)bt->fi.format, (int)bt->fi.kind, (int)bt->dim, bt->width, bt->height, (int)pb.sampleType, (int)pb.viewDim));
				}
				tv = GetDummyView(pb.sampleType, pb.viewDim, &tvUidOut);
			}
			return tv;
		};
		for (const auto& pb : sh->prepared)
		{
			uint64 handleKey = 0;
			uint32 boff = 0;
			if (pb.kind == BindKind::Uniform || pb.kind == BindKind::Storage)
			{
				WgrScopedTimer _tu(m_tUni);
				handleKey = (uint64)(uintptr_t)m_uniformRing;
				sint32 off = -1;
				if (pb.uboIndex == -2)
				{
					// fused VS+GS: geometry shader uniforms
					if (m_fusedGSShader && (sint32)(pb.binding - sh->gsBindingBase) == m_fusedGSShader->resourceMapping.uniformVarsBufferBindingPoint)
						off = UploadUniformVars(m_fusedGSShader);
				}
				else if (pb.uboIndex == -1)
					off = UploadUniformVars(shader);
				else if (pb.uboIndex >= 0)
					off = UploadUniformBuffer(shader, (uint32)pb.uboIndex, pb.uboMaxSize);
				if (off < 0)
					off = 0;
				if (pb.isDyn)
				{
					dyn.add(pb.binding, (uint32)off);
				}
				else
				{
					boff = (uint32)off; // over the dynamic offset limit: offset is part of the bind group
					if (nonDynCount < 16)
						nonDynOff[nonDynCount++] = boff;
				}
			}
			else if (pb.kind == BindKind::Texture)
			{
				uint64 tvUid = 0;
				WGPUTextureView tv = resolveTexView(pb, tvUid);
				handleKey = tvUid;
				if (m_trace) [[unlikely]]
				{
					LatteTextureView* view = pb.relUnit >= 0 ? m_boundTextures[pb.relUnit + texUnitBase] : nullptr;
					const bool depthAsFloat = pb.bi < 32 && (depthMask & (1u << pb.bi));
					if (view)
					{
						auto* bt = (WebGPUTexture*)view->baseTexture;
						m_traceTex += fmt::format(" t{}={}/{}x{}#{:08x}{}{}", pb.binding, (int)bt->fi.format, bt->width, bt->height, (uint32)bt->physAddress, depthAsFloat ? "(D)" : "", tv ? "" : "(DUMMY)");
						if (bt->hostDepthOrLayers > 1)
							m_traceTex += fmt::format("L{}", bt->hostDepthOrLayers);
						m_traceTex += fmt::format("g{:x}", (uint32)bt->format);
						m_traceTex += fmt::format("[{}p{}m{}s{:x}v{:x}]", (int)bt->tileMode, bt->pitch, bt->mipLevels, bt->swizzle, (uintptr_t)view & 0xFFFFFF);
						if (bt->width <= 32 && bt->height <= 32)
						{
							const uint32* mp = (const uint32*)memory_getPointerFromPhysicalOffset(bt->physAddress);
							m_traceTex += fmt::format("@{:08x}[gpu{} tile{} mem {:08x} {:08x} {:08x} {:08x}]", (uint32)bt->physAddress, (int)bt->isUpdatedOnGPU, (int)bt->tileMode, _swapEndianU32(mp[0]), _swapEndianU32(mp[1]), _swapEndianU32(mp[2]), _swapEndianU32(mp[3]));
						}
					}
					else
						m_traceTex += fmt::format(" t{}=none", pb.binding);
				}
			}
			else
			{
				const bool comparison = pb.kind == BindKind::SamplerComparison;
				const bool nonFiltering = pb.pairedTexBi >= 0 && (pb.pairedNonFilter || (depthMask & (1u << pb.pairedTexBi)) != 0);
				WGPUSampler smp = nullptr;
				LatteTextureView* viewForSmp = pb.relUnit >= 0 ? m_boundTextures[pb.relUnit + texUnitBase] : nullptr;
				WebGPUTexture* btForSmp = viewForSmp ? (WebGPUTexture*)viewForSmp->baseTexture : nullptr;
				if (!anyDebug && pb.samplerIndex >= 0 && (!btForSmp || btForSmp->overwriteInfo.anisotropicLevel < 0)) [[likely]]
				{
					const uint32 flagIdx = (comparison ? 2u : 0u) | (nonFiltering ? 1u : 0u);
					const _LatteRegisterSetSampler* sw = LatteGPUState.contextNew.SQ_TEX_SAMPLER + pb.samplerIndex;
					const auto& ce = m_samplerRegCache[(uint32)pb.samplerIndex][flagIdx];
					if (ce.sampler && ce.w0 == sw->WORD0.getRawValue() && ce.w1 == sw->WORD1.getRawValue()) [[likely]]
						smp = ce.sampler;
				}
				if (!smp) [[unlikely]]
				{
					smp = GetSampler(shader, pb.relUnit >= 0 ? (uint32)pb.relUnit : 0u, btForSmp, comparison, nonFiltering);
				}
				handleKey = (uint64)(uintptr_t)smp;
			}
			mixk(pb.binding);
			mixk(handleKey);
			if (boff)
				mixk(boff);
		}
		if (key == 0)
			key = 1;
		if (group < 2 && m_lastBgVal[group] && m_lastBgKey[group] == key)
		{
			m_bgHits++;
			return m_lastBgVal[group];
		}
		uint32 slotIdx = (uint32)((key ^ (key >> 15) ^ (key >> 30)) & (BG_CACHE_CAP - 1));
		while (true)
		{
			auto& s = m_bgCacheSlots[slotIdx];
			if (!s.bg)
				break;
			if (s.key == key)
			{
				m_bgHits++;
				if (group < 2)
				{
					m_lastBgKey[group] = key;
					m_lastBgVal[group] = s.bg;
				}
				return s.bg;
			}
			slotIdx = (slotIdx + 1) & (BG_CACHE_CAP - 1);
		}
		// Cold path (~0.3% cache miss): build WGPUBindGroupEntry list from already-cached views/samplers
		m_bgMisses++;
		m_bgEntriesScratch.clear();
		m_bgEntriesScratch.reserve(sh->prepared.size());
		uint32 nonDynIdx = 0;
		for (const auto& pb : sh->prepared)
		{
			WGPUBindGroupEntry e = WGPU_BIND_GROUP_ENTRY_INIT;
			e.binding = pb.binding;
			if (pb.kind == BindKind::Uniform || pb.kind == BindKind::Storage)
			{
				e.buffer = m_uniformRing;
				e.offset = pb.isDyn ? 0u : (nonDynIdx < nonDynCount ? nonDynOff[nonDynIdx++] : 0u);
				e.size = UBO_BINDING_SIZE;
			}
			else if (pb.kind == BindKind::Texture)
			{
				uint64 dummyUid = 0;
				e.textureView = resolveTexView(pb, dummyUid);
			}
			else
			{
				LatteTextureView* view = pb.relUnit >= 0 ? m_boundTextures[pb.relUnit + texUnitBase] : nullptr;
				bool comparison = pb.kind == BindKind::SamplerComparison;
				bool nonFiltering = pb.pairedTexBi >= 0 && (pb.pairedNonFilter || (depthMask & (1u << pb.pairedTexBi)) != 0);
				e.sampler = GetSampler(shader, pb.relUnit >= 0 ? (uint32)pb.relUnit : 0u, view ? (WebGPUTexture*)view->baseTexture : nullptr, comparison, nonFiltering);
			}
			m_bgEntriesScratch.push_back(e);
		}
		WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
		d.layout = bgl;
		d.entryCount = m_bgEntriesScratch.size();
		d.entries = m_bgEntriesScratch.data();
		WGPUBindGroup bg = wgpuDeviceCreateBindGroup(m_device, &d);
		m_bgCacheSlots[slotIdx] = {key, bg};
		m_bgCacheCount++;
		if (group < 2)
		{
			m_lastBgKey[group] = key;
			m_lastBgVal[group] = bg;
		}
		return bg;
	}

	static WGPUVertexFormat GetVertexFormat(Latte::E_HWFMT format, uint32& byteSize)
	{
		using H = Latte::E_HWFMT;
		switch (format)
		{
		case H::HWFMT_32_32_32_32_FLOAT:
		case H::HWFMT_32_32_32_32: byteSize = 16; return WGPUVertexFormat_Uint32x4;
		case H::HWFMT_32_32_32_FLOAT:
		case H::HWFMT_32_32_32: byteSize = 12; return WGPUVertexFormat_Uint32x3;
		case H::HWFMT_32_32_FLOAT:
		case H::HWFMT_32_32: byteSize = 8; return WGPUVertexFormat_Uint32x2;
		case H::HWFMT_32_FLOAT:
		case H::HWFMT_32:
		case H::HWFMT_2_10_10_10: byteSize = 4; return WGPUVertexFormat_Uint32;
		case H::HWFMT_8_8_8_8:
		case H::HWFMT_8_8_8: byteSize = 4; return WGPUVertexFormat_Uint8x4;
		case H::HWFMT_8_8: byteSize = 2; return WGPUVertexFormat_Uint8x2;
		case H::HWFMT_8: byteSize = 1; return WGPUVertexFormat_Uint8;
		case H::HWFMT_16_16_16_16:
		case H::HWFMT_16_16_16_16_FLOAT:
		case H::HWFMT_16_16_16:
		case H::HWFMT_16_16_16_FLOAT: byteSize = 8; return WGPUVertexFormat_Uint16x4;
		case H::HWFMT_16_16:
		case H::HWFMT_16_16_FLOAT: byteSize = 4; return WGPUVertexFormat_Uint16x2;
		case H::HWFMT_16:
		case H::HWFMT_16_FLOAT: byteSize = 2; return WGPUVertexFormat_Uint16;
		default: byteSize = 4; return WGPUVertexFormat_Uint32;
		}
	}

	// reduce component count so the attribute fits into maxBytes (WebGPU requires offset + size <= stride)
	static WGPUVertexFormat ShrinkVertexFormat(WGPUVertexFormat f, uint32 maxBytes, uint32& byteSize)
	{
		uint32 comp;
		WGPUVertexFormat one, two, three, four;
		switch (f)
		{
		case WGPUVertexFormat_Uint32: case WGPUVertexFormat_Uint32x2: case WGPUVertexFormat_Uint32x3: case WGPUVertexFormat_Uint32x4:
			comp = 4; one = WGPUVertexFormat_Uint32; two = WGPUVertexFormat_Uint32x2; three = WGPUVertexFormat_Uint32x3; four = WGPUVertexFormat_Uint32x4; break;
		case WGPUVertexFormat_Uint16: case WGPUVertexFormat_Uint16x2: case WGPUVertexFormat_Uint16x4:
			comp = 2; one = WGPUVertexFormat_Uint16; two = WGPUVertexFormat_Uint16x2; three = two; four = WGPUVertexFormat_Uint16x4; break;
		default:
			comp = 1; one = WGPUVertexFormat_Uint8; two = WGPUVertexFormat_Uint8x2; three = two; four = WGPUVertexFormat_Uint8x4; break;
		}
		uint32 n = maxBytes / comp;
		if (n == 0)
		{
			byteSize = 0;
			return WGPUVertexFormat_Force32;
		}
		WGPUVertexFormat r = n >= 4 ? four : n == 3 ? three : n == 2 ? two : one;
		byteSize = (n >= 4 ? 4 : (n == 3 && comp == 4) ? 3 : n >= 2 ? 2 : 1) * comp;
		return r;
	}

	static WGPUBlendFactor GetBlendFactor(Latte::LATTE_CB_BLENDN_CONTROL::E_BLENDFACTOR f)
	{
		static const WGPUBlendFactor t[] = {
			WGPUBlendFactor_Zero, WGPUBlendFactor_One, WGPUBlendFactor_Src, WGPUBlendFactor_OneMinusSrc, WGPUBlendFactor_SrcAlpha, WGPUBlendFactor_OneMinusSrcAlpha,
			WGPUBlendFactor_DstAlpha, WGPUBlendFactor_OneMinusDstAlpha, WGPUBlendFactor_Dst, WGPUBlendFactor_OneMinusDst, WGPUBlendFactor_SrcAlphaSaturated,
			WGPUBlendFactor_One, WGPUBlendFactor_One, WGPUBlendFactor_Constant, WGPUBlendFactor_OneMinusConstant, WGPUBlendFactor_Src1, WGPUBlendFactor_OneMinusSrc1,
			WGPUBlendFactor_Src1Alpha, WGPUBlendFactor_OneMinusSrc1Alpha, WGPUBlendFactor_Constant, WGPUBlendFactor_OneMinusConstant};
		uint32 i = (uint32)f;
		return i < std::size(t) ? t[i] : WGPUBlendFactor_One;
	}
	static WGPUBlendOperation GetBlendOp(Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC f)
	{
		using C = Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC;
		switch (f)
		{
		case C::SRC_MINUS_DST: return WGPUBlendOperation_Subtract;
		case C::MIN_DST_SRC: return WGPUBlendOperation_Min;
		case C::MAX_DST_SRC: return WGPUBlendOperation_Max;
		case C::DST_MINUS_SRC: return WGPUBlendOperation_ReverseSubtract;
		default: return WGPUBlendOperation_Add;
		}
	}
	static WGPUCompareFunction GetCompare(uint32 f)
	{
		static const WGPUCompareFunction t[] = {WGPUCompareFunction_Never, WGPUCompareFunction_Less, WGPUCompareFunction_Equal, WGPUCompareFunction_LessEqual,
												 WGPUCompareFunction_Greater, WGPUCompareFunction_NotEqual, WGPUCompareFunction_GreaterEqual, WGPUCompareFunction_Always};
		return t[f & 7];
	}
	static WGPUStencilOperation GetStencilOp(uint32 op)
	{
		static const WGPUStencilOperation t[] = {WGPUStencilOperation_Keep, WGPUStencilOperation_Zero, WGPUStencilOperation_Replace, WGPUStencilOperation_IncrementClamp,
												  WGPUStencilOperation_DecrementClamp, WGPUStencilOperation_Invert, WGPUStencilOperation_IncrementWrap, WGPUStencilOperation_DecrementWrap};
		return t[op & 7];
	}

	struct PipelineBuild
	{
		bool ok = false;
		WGPURenderPipeline pipeline = nullptr;
		std::vector<uint32> vbSlotToLatteBuffer;
	};
	uint64 m_lastPipeKey = ~0ull;
	WGPURenderPipeline m_lastPipe = nullptr;
	std::vector<SlotInfo>* m_lastPipeSlots = nullptr;
	std::vector<SlotInfo>* m_seqSlots = nullptr;
	struct PipeFastEntry
	{
		uint64 key = ~0ull;
		WGPURenderPipeline pipeline = nullptr;
		std::vector<SlotInfo>* slots = nullptr;
	};
	static constexpr uint32 PIPE_FAST_CAP = 512;
	PipeFastEntry m_pipeFastCache[PIPE_FAST_CAP];

	struct RectVertex
	{
		uint32 c, d1, d2; // generated: d1 + d2 - c, otherwise vertex c
		bool generated;
	};
	std::vector<uint32> m_fanIndicesScratch;
	std::vector<RectVertex> m_rectVertsScratch;

	static uint32 _BE(const uint8* p) { return ((uint32)p[0] << 24) | ((uint32)p[1] << 16) | ((uint32)p[2] << 8) | p[3]; }

	// index (0..2) of the rect vertex that is not on the diagonal, decided from the first float2+ attribute (position)
	uint32 RectCorner(LatteFetchShader* fetchShader, LatteDecompilerShader* vs, const uint32 v[3])
	{
		if (!fetchShader)
			return 0;
		const uint32* regs = LatteGPUState.contextRegister;
		for (auto& bg : fetchShader->bufferGroups)
		{
			for (sint32 j = 0; j < bg.attribCount; j++)
			{
				auto& at = bg.attrib[j];
				if (vs->resourceMapping.attributeMapping[at.semanticId] < 0 || at.fetchType == LatteConst::INSTANCE_DATA)
					continue;
				using H = Latte::E_HWFMT;
				if (at.format != H::HWFMT_32_32_32_32_FLOAT && at.format != H::HWFMT_32_32_32_FLOAT && at.format != H::HWFMT_32_32_FLOAT)
					continue;
				uint32 bi = bg.attributeBufferIndex;
				MPTR addr = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + bi * 7 + 0];
				uint32 size = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + bi * 7 + 1] + 1;
				uint32 stride = (regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + bi * 7 + 2] >> 11) & 0xFFFF;
				if (!GuestRangeValid(addr, size))
					return 0;
				const uint8* src = (const uint8*)memory_getPointerFromPhysicalOffset(addr);
				float x[3], y[3];
				for (int k = 0; k < 3; k++)
				{
					uint32 o = v[k] * stride + at.offset;
					if (o + 8 > size)
						return 0;
					uint32 ux = _BE(src + o), uy = _BE(src + o + 4);
					memcpy(&x[k], &ux, 4);
					memcpy(&y[k], &uy, 4);
				}
				auto d = [&](int i, int k) { return (x[i] - x[k]) * (x[i] - x[k]) + (y[i] - y[k]) * (y[i] - y[k]); };
				float d01 = d(0, 1), d02 = d(0, 2), d12 = d(1, 2);
				if (d01 > d02 && d01 > d12)
					return 2;
				if (d02 > d01 && d02 > d12)
					return 1;
				return 0;
			}
		}
		return 0;
	}
	WGPUBuffer m_vertexRing = nullptr;
	WGPUBuffer m_zeroVB = nullptr;
	uint32 m_vertexRingPos = 0;
	static constexpr uint32 VERTEX_RING_SIZE = 4 * 1024 * 1024;

	WGPURenderPipeline GetPipeline(LatteFetchShader* fetchShader, LatteDecompilerShader* vs, LatteDecompilerShader* ps, WebGPUShader* wvs, WebGPUShader* wps, WGPUPrimitiveTopology topology, WGPUIndexFormat stripFormat, std::vector<SlotInfo>*& slots, bool rects, uint32 depthMaskVS, uint32 depthMaskPS, bool gsQuads = false)
	{
		const uint32* regs = LatteGPUState.contextRegister;
		if (wps && wps->ovrGen != s_psovrGen.load(std::memory_order_relaxed) && wps->HasWgslBase()) [[unlikely]]
		{
			// debug: the output override changed at runtime, rebuild this pixel shader (new uid -> new pipelines)
			wps->ovrGen = s_psovrGen.load(std::memory_order_relaxed);
			std::string w = wps->GetWgslBase();
			if (s_keepFsInputs)
				KeepFragmentInputsLive(w);
			ApplyPsOverride(w, wps->BaseHash(), GetPsOverrideSpec());
			uint64 newHash = HashString64(w);
			if (newHash != wps->wgslHash)
			{
				if (wps->module)
					wgpuShaderModuleRelease(wps->module);
				for (auto& v : wps->variants)
					wgpuShaderModuleRelease(v.second);
				wps->variants.clear();
				wps->module = CreateModule(w, "latte");
				wps->wgslHash = newHash;
				wps->uid = m_shaderUidCounter++;
			}
		}
		// pipeline key
		uint64 h = 0xcbf29ce484222325ull;
		auto mix = [&](uint64 v) { h = (h ^ v) * 0x100000001b3ull; };
		mix(wvs->uid);
		mix(wps ? wps->uid : 0);
		mix(fetchShader ? fetchShader->key : 0);
		mix(fetchShader ? fetchShader->vkPipelineHashFragment : 0);
		mix(topology);
		mix(stripFormat);
		mix(rects ? 0x5EC7 : 0);
		mix(gsQuads ? 0x6501 : 0);
		mix(depthMaskVS);
		mix(depthMaskPS);
		mix(m_xfbActive ? 0x7FB : 0);
		mix(regs[Latte::REGADDR::CB_COLOR_CONTROL]);
		mix(regs[Latte::REGADDR::CB_TARGET_MASK]);
		for (int i = 0; i < 8; i++)
			mix(regs[Latte::REGADDR::CB_BLEND0_CONTROL + i]);
		mix(regs[Latte::REGADDR::DB_DEPTH_CONTROL]);
		mix(regs[mmDB_STENCILREFMASK] & 0xFFFF00);
		mix(regs[mmDB_STENCILREFMASK_BF] & 0xFFFF00);
		mix(regs[Latte::REGADDR::PA_SU_SC_MODE_CNTL]);
		if ((regs[Latte::REGADDR::PA_SU_SC_MODE_CNTL] >> 11) & 1)
		{
			mix(regs[Latte::REGADDR::PA_SU_POLY_OFFSET_FRONT_SCALE]);
			mix(regs[Latte::REGADDR::PA_SU_POLY_OFFSET_FRONT_OFFSET]);
			mix(regs[Latte::REGADDR::PA_SU_POLY_OFFSET_CLAMP]);
		}
		if (fetchShader)
			for (auto& bg : fetchShader->bufferGroups)
				mix(regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + bg.attributeBufferIndex * 7 + 2]);
		WebGPUFBO* fbo = m_boundFBO;
		mix(m_boundFboFormatHash);
		mix(LatteGPUState.contextNew.PA_CL_CLIP_CNTL.get_ZCLIP_FAR_DISABLE() ? 0x2C11 : 0);
		bool dbgDepthAlways = false;
		if (s_anyDebugActive.load(std::memory_order_relaxed)) [[unlikely]]
		{
			if ((s_debugFlags & 128) && ps)
			{
				std::lock_guard _l(s_debugSkipMtx);
				dbgDepthAlways = s_debugSkipPS.count(ps->baseHash) != 0;
			}
			mix(dbgDepthAlways ? 0xDEB6 : 0);
			if (m_trace && (s_debugFlags & 256))
				h ^= 0x7EAC5ull << 40; // debug flag 256: build a fresh pipeline while tracing so its state gets logged
		}

		if (h == m_lastPipeKey && m_lastPipe)
		{
			slots = m_lastPipeSlots;
			return m_lastPipe;
		}
		PipeFastEntry& pfe = m_pipeFastCache[(uint32)((h ^ (h >> 11) ^ (h >> 22)) & (PIPE_FAST_CAP - 1))];
		if (pfe.key == h && pfe.pipeline)
		{
			m_lastPipeKey = h;
			m_lastPipe = pfe.pipeline;
			m_lastPipeSlots = pfe.slots;
			slots = pfe.slots;
			return pfe.pipeline;
		}
		auto it = m_pipelines.find(h);
		if (it != m_pipelines.end())
		{
			slots = &it->second.slots;
			if (it->second.pipeline)
			{
				m_lastPipeKey = h;
				m_lastPipe = it->second.pipeline;
				m_lastPipeSlots = slots;
				pfe = {h, it->second.pipeline, slots};
				return it->second.pipeline;
			}
			if (m_waitPipeline)
			{
				auto fit = m_pipelineFutures.find(h);
				if (fit != m_pipelineFutures.end())
				{
					WGPUFutureWaitInfo wi = {fit->second, false};
					wgpuInstanceWaitAny(m_instance, 1, &wi, UINT64_MAX);
					m_pipelineWaits++;
					WGPURenderPipeline p = it->second.pipeline;
					if (p)
					{
						m_lastPipeKey = h;
						m_lastPipe = p;
						m_lastPipeSlots = slots;
						pfe = {h, p, slots};
					}
					return p;
				}
			}
			return nullptr;
		}
		WgrScopedTimer _t(m_tPipeline);
		m_newPipelines++;

		// vertex layout
		std::vector<WGPUVertexBufferLayout> vbl;
		std::deque<std::vector<WGPUVertexAttribute>> attrs;
		std::vector<SlotInfo> slotMap;
		std::vector<std::vector<std::pair<uint32, uint32>>> slotAttrSizes; // {vaFormatSize, guestCopySize}
		uint32 providedMask = 0;
		bool valid = true;
		if (fetchShader)
		{
			for (auto& bg : fetchShader->bufferGroups)
			{
				std::vector<WGPUVertexAttribute> a;
				std::vector<std::pair<uint32, uint32>> attrSizes;
				std::vector<std::pair<uint8, bool>> attrComp;
				bool instance = false;
				bool needRepack = false;
				uint32 stride = (regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + bg.attributeBufferIndex * 7 + 2] >> 11) & 0xFFFF;
				struct SplitAttr { WGPUVertexAttribute va; uint32 vaSize, guestSize, extraOffset; bool instance; };
				std::vector<SplitAttr> splits;
				for (sint32 j = 0; j < bg.attribCount; j++)
				{
					auto& at = bg.attrib[j];
					sint32 loc = vs->resourceMapping.attributeMapping[at.semanticId];
					if (loc < 0 || loc >= 32 || (providedMask & (1u << loc)))
						continue;
					WGPUVertexAttribute va = WGPU_VERTEX_ATTRIBUTE_INIT;
					uint32 byteSize;
					va.format = GetVertexFormat(at.format, byteSize);
					using H = Latte::E_HWFMT;
					uint32 guestSize = byteSize;
					if (at.format == H::HWFMT_16_16_16 || at.format == H::HWFMT_16_16_16_FLOAT)
						guestSize = 6;
					else if (at.format == H::HWFMT_8_8_8)
						guestSize = 3;
					va.offset = at.offset;
					va.shaderLocation = loc;
					bool atInst = (at.fetchType == LatteConst::INSTANCE_DATA);
					if (gsQuads)
					{
						if (atInst)
							valid = false;
						atInst = true;
					}
					if (stride != 0 && at.offset + byteSize > stride)
					{
						// GPU7/Vulkan allow offset + formatSize > stride (e.g. SoA sub-arrays or 6B 16x3 padded to 8B Uint16x4).
						// WebGPU strictly requires offset + formatSize <= arrayStride when arrayStride > 0.
						if (at.offset > 0 && (at.offset % 4) == 0 && (stride % 4) == 0 && byteSize <= stride && !(rects && !atInst))
						{
							// Direct GPU split slot: bind buffer cache at vb.offset + at.offset with va.offset = 0 (works for XFB too!)
							WGPUVertexAttribute sva = va;
							sva.offset = 0;
							splits.push_back({sva, byteSize, guestSize, at.offset, atInst});
							providedMask |= 1u << loc;
							continue;
						}
						// Otherwise keep the full unshrunk format and repack into a 4-byte aligned dstStride
						needRepack = true;
					}
					if ((at.offset % std::min<uint32>(4, byteSize)) != 0)
						needRepack = true;
					if (at.fetchType == LatteConst::INSTANCE_DATA)
						instance = true;
					providedMask |= 1u << loc;
					a.push_back(va);
					attrSizes.emplace_back(byteSize, guestSize);
					{
						uint8 cs = 4;
						bool fl = false;
						switch (at.format)
						{
						case H::HWFMT_32_32_32_32_FLOAT: case H::HWFMT_32_32_32_FLOAT: case H::HWFMT_32_32_FLOAT: case H::HWFMT_32_FLOAT: fl = true; break;
						case H::HWFMT_8_8_8_8: case H::HWFMT_8_8_8: case H::HWFMT_8_8: case H::HWFMT_8: cs = 1; break;
						case H::HWFMT_16_16_16_16: case H::HWFMT_16_16_16_16_FLOAT: case H::HWFMT_16_16_16: case H::HWFMT_16_16_16_FLOAT:
						case H::HWFMT_16_16: case H::HWFMT_16_16_FLOAT: case H::HWFMT_16: case H::HWFMT_16_FLOAT: cs = 2; break;
						default: break;
						}
						attrComp.emplace_back(cs, fl);
					}
				}
				if (!a.empty())
				{
					if (gsQuads)
					{
						// fused GS: one instance per input point, all vertex attributes step per instance
						if (instance)
							valid = false;
						instance = true;
					}
					if (stride % 4 != 0)
						needRepack = true;
					if (rects && !instance)
						needRepack = true; // vertices are generated on the CPU
					SlotInfo si{(uint32)bg.attributeBufferIndex, stride, stride, instance, {}};
					if (needRepack)
					{
						// tightly pack each attribute at a 4 byte aligned offset
						uint32 dst = 0;
						for (size_t k = 0; k < a.size(); k++)
						{
							si.repack.push_back({(uint32)a[k].offset, dst, attrSizes[k].second, attrComp[k].first, attrComp[k].second});
							a[k].offset = dst;
							dst += AlignUp(attrSizes[k].first, 4);
						}
						si.dstStride = std::max<uint32>(dst, 4);
						if (stride == 0)
							si.dstStride = 0;
					}
					attrs.push_back(std::move(a));
					WGPUVertexBufferLayout l = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
					l.arrayStride = si.dstStride;
					l.stepMode = instance ? WGPUVertexStepMode_Instance : WGPUVertexStepMode_Vertex;
					l.attributeCount = attrs.back().size();
					l.attributes = attrs.back().data();
					vbl.push_back(l);
					slotMap.push_back(std::move(si));
					slotAttrSizes.push_back(std::move(attrSizes));
				}
				for (auto& sp : splits)
				{
					attrs.push_back({sp.va});
					WGPUVertexBufferLayout l = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
					l.arrayStride = stride;
					l.stepMode = sp.instance ? WGPUVertexStepMode_Instance : WGPUVertexStepMode_Vertex;
					l.attributeCount = 1;
					l.attributes = attrs.back().data();
					vbl.push_back(l);
					SlotInfo ssi{(uint32)bg.attributeBufferIndex, stride, stride, sp.instance, {}, {}, sp.extraOffset, false};
					slotMap.push_back(std::move(ssi));
					slotAttrSizes.push_back({{sp.vaSize, sp.guestSize}});
				}
			}
		}
		uint32 missingInputs = wvs->inAttrMask & ~providedMask;
		size_t realCap = m_maxVbSlots - (missingInputs ? 1 : 0);
		if (valid && vbl.size() > realCap)
		{
			// Keep direct-GPU streamout (XFB) slots in the unmerged prefix so GPU-only vertex buffers are never read from stale CPU RAM
			{
				std::vector<size_t> order;
				order.reserve(slotMap.size());
				for (size_t s = 0; s < slotMap.size(); s++)
				{
					MPTR a = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + slotMap[s].bufferIndex * 7 + 0];
					uint32 sz = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + slotMap[s].bufferIndex * 7 + 1] + 1;
					if (slotMap[s].repack.empty() && LatteBufferCache_HasLiveStreamout(a, sz))
						order.push_back(s);
				}
				if (!order.empty() && order.size() < slotMap.size())
				{
					for (size_t s = 0; s < slotMap.size(); s++)
					{
						MPTR a = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + slotMap[s].bufferIndex * 7 + 0];
						uint32 sz = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + slotMap[s].bufferIndex * 7 + 1] + 1;
						if (!(slotMap[s].repack.empty() && LatteBufferCache_HasLiveStreamout(a, sz)))
							order.push_back(s);
					}
					std::vector<WGPUVertexBufferLayout> pvbl;
					std::vector<SlotInfo> pslots;
					std::vector<std::vector<std::pair<uint32, uint32>>> psizes;
					pvbl.reserve(order.size());
					pslots.reserve(order.size());
					psizes.reserve(order.size());
					for (size_t idx : order)
					{
						pvbl.push_back(vbl[idx]);
						pslots.push_back(std::move(slotMap[idx]));
						psizes.push_back(std::move(slotAttrSizes[idx]));
					}
					vbl = std::move(pvbl);
					slotMap = std::move(pslots);
					slotAttrSizes = std::move(psizes);
				}
			}
			// Interleave trailing buffers on the CPU into one merged slot per step mode (vertex / instance)
			size_t keep = realCap > 0 ? realCap - 1 : 0;
			bool hasV = false, hasI = false;
			for (size_t s = keep; s < slotMap.size(); s++)
				(slotMap[s].instance ? hasI : hasV) = true;
			if (hasV && hasI && realCap >= 2)
				keep = realCap - 2;
			std::vector<WGPUVertexBufferLayout> nvbl(vbl.begin(), vbl.begin() + keep);
			std::vector<SlotInfo> nslots(slotMap.begin(), slotMap.begin() + keep);
			for (int pass = 0; pass < 2; pass++)
			{
				bool inst = pass == 1;
				SlotInfo ms{0, 0, 0, inst, {}};
				std::vector<WGPUVertexAttribute> ma;
				uint32 dst = 0;
				bool any = false, allZeroStride = true;
				for (size_t s = keep; s < slotMap.size(); s++)
				{
					SlotInfo& si = slotMap[s];
					if (si.instance != inst)
						continue;
					if (!any)
						ms.bufferIndex = si.bufferIndex;
					any = true;
					if (si.srcStride != 0)
						allZeroStride = false;
					MergedSrc src{si.bufferIndex, si.srcStride, {}};
					for (size_t k = 0; k < vbl[s].attributeCount; k++)
					{
						WGPUVertexAttribute va = vbl[s].attributes[k];
						uint32 vaSz = slotAttrSizes[s][k].first;
						uint32 guestSz = slotAttrSizes[s][k].second;
						uint32 srcOff = si.repack.empty() ? (si.extraOffset + (uint32)va.offset) : si.repack[k].srcOffset;
						src.repack.push_back({srcOff, dst, guestSz});
						va.offset = dst;
						ma.push_back(va);
						dst += AlignUp(vaSz, 4);
					}
					ms.merged.push_back(std::move(src));
				}
				if (!any)
					continue;
				ms.dstStride = allZeroStride ? 0 : std::max<uint32>(dst, 4);
				ms.srcStride = ms.dstStride;
				attrs.push_back(std::move(ma));
				WGPUVertexBufferLayout l = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
				l.arrayStride = ms.dstStride;
				l.stepMode = inst ? WGPUVertexStepMode_Instance : WGPUVertexStepMode_Vertex;
				l.attributeCount = attrs.back().size();
				l.attributes = attrs.back().data();
				nvbl.push_back(l);
				nslots.push_back(std::move(ms));
			}
			vbl = std::move(nvbl);
			slotMap = std::move(nslots);
		}
		if (valid && missingInputs != 0)
		{
			// GPU7/Vulkan tolerate VS @location(N) inputs absent from the fetch shader (default zero);
			// WebGPU rejects pipeline creation unless every VS input location is present in VertexState.
			std::vector<WGPUVertexAttribute> za;
			for (uint32 loc = 0; loc < 32; loc++)
			{
				if (!(missingInputs & (1u << loc)))
					continue;
				WGPUVertexAttribute va = WGPU_VERTEX_ATTRIBUTE_INIT;
				va.shaderLocation = loc;
				va.offset = 0;
				char k = wvs->inAttrKind[loc];
				va.format = (k == 'f') ? WGPUVertexFormat_Float32x4 : (k == 'i' ? WGPUVertexFormat_Sint32x4 : WGPUVertexFormat_Uint32x4);
				za.push_back(va);
			}
			attrs.push_back(std::move(za));
			WGPUVertexBufferLayout l = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
			l.arrayStride = 0;
			l.stepMode = WGPUVertexStepMode_Vertex;
			l.attributeCount = attrs.back().size();
			l.attributes = attrs.back().data();
			vbl.push_back(l);
			SlotInfo zsi{0, 0, 0, false, {}, {}, 0, true};
			slotMap.push_back(std::move(zsi));
		}
		if (!valid || vbl.size() > m_maxVbSlots)
		{
			LogErr(fmt::format("unsupported vertex layout ({} buffers, max {})", vbl.size(), m_maxVbSlots));
			m_pipelines[h].pipeline = nullptr;
			return nullptr;
		}

		// color targets
		WGPUColorTargetState targets[8];
		WGPUBlendState blends[8];
		uint32 targetCount = 0;
		uint32 colorControl = regs[Latte::REGADDR::CB_COLOR_CONTROL];
		uint32 blendEnableMask = (colorControl >> 8) & 0xFF;
		uint32 targetMask = regs[Latte::REGADDR::CB_TARGET_MASK];
		uint32 psOutMask = ps ? ps->pixelColorOutputMask : 0;
		uint32 outConvMask = 0;
		uint8 aliasMask = fbo ? AliasedColorMask(fbo) : 0;
		for (int i = 0; i < 8; i++)
		{
			targets[i] = WGPU_COLOR_TARGET_STATE_INIT;
			targets[i].format = WGPUTextureFormat_Undefined;
			if (!fbo || !fbo->colorBuffer[i].texture || ((aliasMask >> i) & 1))
				continue;
			auto* bt = (WebGPUTexture*)fbo->colorBuffer[i].texture->baseTexture;
			targets[i].format = bt->fi.format;
			if (wps && wps->outputKind[i])
			{
				char want = bt->fi.kind == FormatInfo::Kind::Uint ? 'u' : bt->fi.kind == FormatInfo::Kind::Sint ? 'i' : 'f';
				if (want != wps->outputKind[i])
				{
					if (wps->outputKind[i] == 'f' && want == 'u')
						outConvMask |= 1u << i;
					else if (wps->outputKind[i] == 'f' && want == 'i')
						outConvMask |= 1u << (8 + i);
					else
					{
						LogErr(fmt::format("skipping draw: PS output {} type '{}' does not match target format {} @{:08x} {}x{}", i, wps->outputKind[i], (int)bt->fi.format, (uint32)bt->physAddress, bt->width, bt->height));
						m_pipelines[h].pipeline = nullptr;
						return nullptr;
					}
				}
			}
			uint32 m = (targetMask >> (i * 4)) & 0xF;
			if (((psOutMask >> i) & 1) == 0)
				m = 0;
			targets[i].writeMask = m;
			if (((blendEnableMask >> i) & 1) && bt->fi.kind == FormatInfo::Kind::Float && bt->fi.format != WGPUTextureFormat_R32Float && bt->fi.format != WGPUTextureFormat_RG32Float && bt->fi.format != WGPUTextureFormat_RGBA32Float)
			{
				Latte::LATTE_CB_BLENDN_CONTROL bc;
				bc = (Latte::LATTE_CB_BLENDN_CONTROL&)regs[Latte::REGADDR::CB_BLEND0_CONTROL + i];
				blends[i].color.operation = GetBlendOp(bc.get_COLOR_COMB_FCN());
				blends[i].color.srcFactor = GetBlendFactor(bc.get_COLOR_SRCBLEND());
				blends[i].color.dstFactor = GetBlendFactor(bc.get_COLOR_DSTBLEND());
				if (bc.get_SEPARATE_ALPHA_BLEND())
				{
					blends[i].alpha.operation = GetBlendOp(bc.get_ALPHA_COMB_FCN());
					blends[i].alpha.srcFactor = GetBlendFactor(bc.get_ALPHA_SRCBLEND());
					blends[i].alpha.dstFactor = GetBlendFactor(bc.get_ALPHA_DSTBLEND());
				}
				else
					blends[i].alpha = blends[i].color;
				auto fixAlpha = [](WGPUBlendFactor f) {
					// src/dst color factors are not valid for the alpha component in WebGPU? (they are) keep as is
					return f;
				};
				blends[i].alpha.srcFactor = fixAlpha(blends[i].alpha.srcFactor);
				if (blends[i].color.operation == WGPUBlendOperation_Min || blends[i].color.operation == WGPUBlendOperation_Max)
					blends[i].color.srcFactor = blends[i].color.dstFactor = WGPUBlendFactor_One;
				if (blends[i].alpha.operation == WGPUBlendOperation_Min || blends[i].alpha.operation == WGPUBlendOperation_Max)
					blends[i].alpha.srcFactor = blends[i].alpha.dstFactor = WGPUBlendFactor_One;
				targets[i].blend = &blends[i];
			}
			targetCount = i + 1;
		}

		if (m_xfbActive)
		{
			for (int i = 0; i < 8; i++)
			{
				targets[i] = WGPU_COLOR_TARGET_STATE_INIT;
				targets[i].format = WGPUTextureFormat_Undefined;
			}
			targets[0].format = WGPUTextureFormat_RGBA32Uint;
			targets[0].writeMask = WGPUColorWriteMask_All;
			targetCount = 1;
		}
		// depth stencil
		WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
		bool hasDepth = !m_xfbActive && fbo && fbo->depthBuffer.texture;
		if (hasDepth)
		{
			auto* dt = (WebGPUTexture*)fbo->depthBuffer.texture->baseTexture;
			ds.format = dt->fi.format;
			uint32 dc = regs[Latte::REGADDR::DB_DEPTH_CONTROL];
			bool depthEnable = (dc >> 1) & 1;
			bool depthWrite = (dc >> 2) & 1;
			uint32 depthFunc = (dc >> 4) & 7;
			ds.depthWriteEnabled = (depthEnable && depthWrite) ? WGPUOptionalBool_True : WGPUOptionalBool_False;
			ds.depthCompare = depthEnable ? GetCompare(depthFunc) : WGPUCompareFunction_Always;
			if (dbgDepthAlways)
				ds.depthCompare = WGPUCompareFunction_Always;
			// polygon offset (depth bias), mirrors Vulkan draw_updateDepthBias
			if (((regs[Latte::REGADDR::PA_SU_SC_MODE_CNTL] >> 11) & 1) && !(s_debugFlags & 1024))
			{
				float frontScale = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_SCALE.get_SCALE() / 16.0f;
				float frontOffset = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_OFFSET.get_OFFSET();
				float offsetClamp = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_CLAMP.get_CLAMP();
				ds.depthBias = (int32_t)frontOffset;
				ds.depthBiasSlopeScale = frontScale;
				ds.depthBiasClamp = offsetClamp;
				if (m_trace)
					printf("[trace] depthBias ps %016llx offset %f scale %f clamp %f\n", ps ? (unsigned long long)ps->baseHash : 0ull, frontOffset, frontScale, offsetClamp);
			}
			if (m_trace)
				printf("[trace] pipeline ps %016llx depth en %d write %d func %d zclipOff %d vp %.4f..%.4f\n", ps ? (unsigned long long)ps->baseHash : 0ull, (int)depthEnable, (int)depthWrite, (int)depthFunc,
					   (int)LatteGPUState.contextNew.PA_CL_CLIP_CNTL.get_ZCLIP_FAR_DISABLE(), m_viewport[4], m_viewport[5]);
			bool stencilEnable = dc & 1;
			bool backfaceEnable = (dc >> 7) & 1;
			if (stencilEnable && dt->fi.hasStencil)
			{
				ds.stencilFront.compare = GetCompare((dc >> 8) & 7);
				ds.stencilFront.failOp = GetStencilOp((dc >> 11) & 7);
				ds.stencilFront.passOp = GetStencilOp((dc >> 14) & 7);
				ds.stencilFront.depthFailOp = GetStencilOp((dc >> 17) & 7);
				if (backfaceEnable)
				{
					ds.stencilBack.compare = GetCompare((dc >> 20) & 7);
					ds.stencilBack.failOp = GetStencilOp((dc >> 23) & 7);
					ds.stencilBack.passOp = GetStencilOp((dc >> 26) & 7);
					ds.stencilBack.depthFailOp = GetStencilOp((dc >> 29) & 7);
				}
				else
					ds.stencilBack = ds.stencilFront;
				uint32 srm = regs[mmDB_STENCILREFMASK];
				ds.stencilReadMask = (srm >> 8) & 0xFF;
				ds.stencilWriteMask = (srm >> 16) & 0xFF;
			}
			else
			{
				ds.stencilReadMask = 0;
				ds.stencilWriteMask = 0;
			}
		}

		// rasterizer
		uint32 sc = regs[Latte::REGADDR::PA_SU_SC_MODE_CNTL];
		bool cullFront = sc & 1;
		bool cullBack = (sc >> 1) & 1;
		bool frontCW = (sc >> 2) & 1;

		WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
		WGPUBindGroupLayout bgls[2] = {GetBGL(wvs, 0, WGPUShaderStage_Vertex, depthMaskVS), wps ? GetBGL(wps, 1, WGPUShaderStage_Fragment, depthMaskPS) : m_emptyBGL};
		pld.bindGroupLayoutCount = 2;
		pld.bindGroupLayouts = bgls;
		WGPUPipelineLayout pl = wgpuDeviceCreatePipelineLayout(m_device, &pld);

		WGPURenderPipelineDescriptor rpd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
		rpd.layout = pl;
		rpd.vertex.module = wvs->module;
		rpd.vertex.entryPoint = SV("main");
		rpd.vertex.bufferCount = vbl.size();
		rpd.vertex.buffers = vbl.data();
		rpd.primitive.topology = topology;
		rpd.primitive.stripIndexFormat = stripFormat;
		rpd.primitive.frontFace = frontCW ? WGPUFrontFace_CW : WGPUFrontFace_CCW;
		if (rects || m_xfbActive)
			cullFront = cullBack = false; // generated triangles have mixed winding
		rpd.primitive.cullMode = (cullFront && cullBack) ? WGPUCullMode_None : cullFront ? WGPUCullMode_Front : cullBack ? WGPUCullMode_Back : WGPUCullMode_None;
		// games disable z clipping (e.g. sky domes / shadow casters behind the far or near plane): like Cemu's
		// Vulkan backend, rasterize them anyway with the depth clamped to the viewport range
		if (m_hasDepthClipControl && LatteGPUState.contextNew.PA_CL_CLIP_CNTL.get_ZCLIP_FAR_DISABLE())
			rpd.primitive.unclippedDepth = true;
		if (hasDepth)
			rpd.depthStencil = &ds;
		WGPUFragmentState fs = WGPU_FRAGMENT_STATE_INIT;
		if (m_xfbActive)
		{
			fs.module = GetXfbFS(wvs->xfbT);
			fs.entryPoint = SV("main");
			fs.targetCount = 1;
			fs.targets = targets;
			rpd.fragment = &fs;
		}
		else if (wps && wps->module)
		{
			fs.module = wps->module;
			uint32 missing = wps->ioMask & ~wvs->ioMask;
			if (missing || outConvMask)
			{
				// GPU7/Vulkan tolerate PS inputs the VS does not write and float outputs to integer targets, WebGPU does not
				uint64 key = (uint64)missing | ((uint64)outConvMask << 32);
				auto vit = wps->variants.find(key);
				if (vit == wps->variants.end())
				{
					// Start from clean wgslBase before KeepFragmentInputsLive so integer targets converted via
					// ConvertFragmentOutputs receive bit-exact bitcasts (no "+ 1e-30f * (...)" corrupting BC1/BC3 blocks).
					std::string v = wps->GetWgslBase();
					if (missing)
						v = RemoveFragmentInputs(v, missing);
					if (outConvMask)
						v = ConvertFragmentOutputs(v, outConvMask);
					if (s_keepFsInputs && wps->HasWgslBase())
						KeepFragmentInputsLive(v);
					if (wps->HasWgslBase())
						ApplyPsOverride(v, wps->BaseHash(), GetPsOverrideSpec());
					vit = wps->variants.emplace(key, CreateModule(v, "latte_psvariant")).first;
				}
				fs.module = vit->second;
			}
			fs.entryPoint = SV("main");
			fs.targetCount = targetCount;
			fs.targets = targets;
			rpd.fragment = &fs;
		}
		if (!m_xfbActive && targetCount == 0 && !hasDepth)
		{
			// WebGPU rejects render pipelines with neither color targets nor a depth/stencil attachment
			wgpuPipelineLayoutRelease(pl);
			return nullptr;
		}
		// compile asynchronously: draws using this pipeline are skipped until it is ready (like Cemu's async
		// shader compilation). Errors arrive through the callback, so invalid pipelines never reach a command buffer.
		struct PendingCtx
		{
			WebGPURenderer* r;
			uint64 key;
		};
		WGPUCreateRenderPipelineAsyncCallbackInfo acb = WGPU_CREATE_RENDER_PIPELINE_ASYNC_CALLBACK_INFO_INIT;
		acb.mode = WGPUCallbackMode_AllowSpontaneous;
		acb.userdata1 = new PendingCtx{this, h};
		acb.callback = [](WGPUCreatePipelineAsyncStatus status, WGPURenderPipeline pipeline, WGPUStringView msg, void* ud, void*) {
			auto* ctx = (PendingCtx*)ud;
			ctx->r->m_pipelineFutures.erase(ctx->key);
			if (status == WGPUCreatePipelineAsyncStatus_Success)
				ctx->r->m_pipelines[ctx->key].pipeline = pipeline;
			else
			{
				LogErr(fmt::format("pipeline creation: {}", std::string_view(msg.data, msg.length == WGPU_STRLEN ? strlen(msg.data) : msg.length)));
				if (pipeline)
					wgpuRenderPipelineRelease(pipeline);
			}
			ctx->r->m_pendingPipelines--;
			delete ctx;
		};
		m_pendingPipelines++;
		auto& cp = m_pipelines[h];
		cp.pipeline = nullptr;
		cp.slots = std::move(slotMap);
		slots = &cp.slots;
		WGPUFuture fut = wgpuDeviceCreateRenderPipelineAsync(m_device, &rpd, acb);
		wgpuPipelineLayoutRelease(pl);
		if (cp.pipeline == nullptr)
			m_pipelineFutures[h] = fut;
		if (m_waitPipeline && cp.pipeline == nullptr)
		{
			// small targets (lookup tables, exposure, ...) are often rendered once: never skip them
			WGPUFutureWaitInfo wi = {fut, false};
			wgpuInstanceWaitAny(m_instance, 1, &wi, UINT64_MAX);
			m_pipelineWaits++;
		}
		return cp.pipeline;
	}

	std::unordered_map<uint64, WebGPUShader*> m_fusedGS; // key: vs uid << 32 | gs uid (nullptr: not fusable)
	LatteDecompilerShader* m_fusedGSShader = nullptr; // GS of the fused draw being recorded (its uniforms live in group 0)
	WebGPUShader* GetFusedGS(LatteDecompilerShader* vs, LatteDecompilerShader* gs)
	{
		auto* wv = (WebGPUShader*)vs->shader;
		auto* wg = (WebGPUShader*)gs->shader;
		if (!wv || !wg)
			return nullptr;
		uint64 key = ((uint64)wv->uid << 32) | wg->uid;
		auto it = m_fusedGS.find(key);
		if (it != m_fusedGS.end())
			return it->second;
		WebGPUShader* r = nullptr;
		std::string src, why;
		if (wv->glsl.empty() || wg->glsl.empty())
			why = "no GLSL source";
		else if (BuildFusedGsGlsl(wv->glsl, wg->glsl, src, why))
		{
			auto* sh = (WebGPUShader*)shader_create(RendererShader::ShaderType::kVertex, vs->baseHash ^ 0xF05ED00000000000ull ^ gs->baseHash, vs->auxHash, src, false, false);
			if (sh && sh->module)
			{
				sh->gsBindingBase = FUSED_GS_BINDING_BASE;
				r = sh;
			}
			else
			{
				why = "translation failed";
				if (getenv("CEMU_WEB_DUMP_GS"))
					for (size_t p = 0; p < src.size();)
					{
						size_t e = src.find('\n', p);
						if (e == std::string::npos) e = src.size();
						printf("[trace]fgs %s\n", src.substr(p, e - p).c_str());
						p = e + 1;
					}
				delete sh;
			}
		}
		printf("[WebGPU] fused GS vs %016llx gs %016llx: %s\n", (unsigned long long)vs->baseHash, (unsigned long long)gs->baseHash, r ? "ok" : why.c_str());
		m_fusedGS[key] = r;
		return r;
	}

	void NoteSmallSkip(int reason)
	{
		if (!m_boundFBO)
			return;
		for (int i = 0; i < 8; i++)
			if (auto* cv = m_boundFBO->colorBuffer[i].texture)
			{
				auto* bt = (WebGPUTexture*)cv->baseTexture;
				uint32 mw = std::max<uint32>(1, bt->width >> cv->firstMip), mh = std::max<uint32>(1, bt->height >> cv->firstMip);
				if (mw <= 8 && mh <= 8 && m_loggedSmallRT.insert(((uint64)bt->physAddress << 8) | 0x40 | (uint64)reason).second)
				{
					auto* gs = LatteSHRC_GetActiveGeometryShader();
					auto* vs = LatteSHRC_GetActiveVertexShader();
					auto* ps = LatteSHRC_GetActivePixelShader();
					printf("[WebGPU] small RT SKIP reason %d %08x fmt %d %ux%u vs %016llx ps %016llx gs %016llx\n", reason, (uint32)bt->physAddress, (int)bt->fi.format, mw, mh, vs ? (unsigned long long)vs->baseHash : 0ull, ps ? (unsigned long long)ps->baseHash : 0ull, gs ? (unsigned long long)gs->baseHash : 0ull);
				}
			}
	}
	void draw_execute(uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType, const LatteDrawcallContext& drawcallContext) override
	{
		WgrScopedTimer _t(m_tDraw);
		// texture readbacks start once 5 draws passed since the last write to the texture: without this counter
		// they never started (BotW reads its scene luminance back on the CPU for auto exposure → far too dark)
		LatteGPUState.drawCallCounter++;
		const bool anyDebug = s_anyDebugActive.load(std::memory_order_relaxed);
		if (anyDebug && (s_debugFlags.load(std::memory_order_relaxed) & 0x100000)) [[unlikely]]
		{
			// debug: make every draw 1.5us slower (is the GPU thread on the frame's critical path?)
			double t = emscripten_get_now();
			while (emscripten_get_now() - t < 0.0015) {}
		}
		m_reportDraws++;
		if ((m_reportDraws & 511) == 0)
			ReportTimers();
		m_drawCount++;
		if (m_drawSequenceSkip || !m_device)
		{
			m_skip[0]++;
			NoteSmallSkip(0);
			if (m_trace)
				printf("[trace] #%u SKIP(seq) rt %s streamout %d count %u\n", m_traceDraw++, TraceRT().c_str(), (int)(LatteGPUState.contextRegister[mmVGT_STRMOUT_EN] != 0), count);
			return;
		}
		if (LatteGPUState.contextNew.GetSpecialStateValues()[8] != 0)
		{
			m_skip[7]++;
			NoteSmallSkip(7);
			LatteDraw_handleSpecialState8_clearAsDepth();
			return;
		}
		if (LatteGPUState.contextNew.GetSpecialStateValues()[5] != 0)
		{
			m_skip[1]++;
			NoteSmallSkip(1);
			LatteMRT::UpdateCurrentFBO();
			LatteRenderTarget_updateViewport();
			LatteTextureView* colorBuffer = LatteMRT::GetColorAttachment(0);
			LatteTextureView* depthBuffer = LatteMRT::GetDepthAttachment();
			if (colorBuffer && depthBuffer && colorBuffer->baseTexture && depthBuffer->baseTexture)
			{
				sint32 vpWidth = 0, vpHeight = 0;
				LatteMRT::GetVirtualViewportDimensions(vpWidth, vpHeight);
				if (vpWidth > 0 && vpHeight > 0)
				{
					surfaceCopy_copySurfaceWithFormatConversion(
						depthBuffer->baseTexture, depthBuffer->firstMip, depthBuffer->firstSlice,
						colorBuffer->baseTexture, colorBuffer->firstMip, colorBuffer->firstSlice,
						vpWidth, vpHeight);
				}
			}
			return;
		}
		LattePrimitiveMode primitiveMode = LatteGPUState.contextNew.VGT_PRIMITIVE_TYPE.get_PRIMITIVE_MODE();
		const bool isRects = primitiveMode == LattePrimitiveMode::RECTS;

		LatteDecompilerShader* vs = LatteSHRC_GetActiveVertexShader();
		LatteDecompilerShader* ps = LatteSHRC_GetActivePixelShader();
		LatteDecompilerShader* gs = LatteSHRC_GetActiveGeometryShader();
		LatteFetchShader* fetchShader = LatteSHRC_GetActiveFetchShader();
		// geometry shader: point -> quad shaders are fused into the vertex shader (see BuildFusedGsGlsl)
		WebGPUShader* fusedVS = nullptr;
		if (vs && gs && !m_xfbActive && primitiveMode == LattePrimitiveMode::POINTS && instanceCount == 1 && !s_noFusedGS)
			fusedVS = GetFusedGS(vs, gs);
		if (!vs || (gs && !fusedVS))
		{
			m_skip[3]++;
			NoteSmallSkip(3);
			if (m_trace)
				printf("[trace] #%u SKIP(gs) rt %s vs %016llx ps %016llx count %u\n", m_traceDraw++, TraceRT().c_str(), vs ? (unsigned long long)vs->baseHash : 0ull, ps ? (unsigned long long)ps->baseHash : 0ull, count);
			return;
		}
		auto* wvs = fusedVS ? fusedVS : (WebGPUShader*)vs->shader;
		auto* wps = ps ? (WebGPUShader*)ps->shader : nullptr;
		if (!wvs || !wvs->module || (ps && (!wps || !wps->module)))
		{
			m_skip[4]++;
			NoteSmallSkip(4);
			if (m_trace)
				printf("[trace] #%u SKIP(noshader) rt %s vs %016llx ps %016llx count %u\n", m_traceDraw++, TraceRT().c_str(), vs ? (unsigned long long)vs->baseHash : 0ull, ps ? (unsigned long long)ps->baseHash : 0ull, count);
			return;
		}
		const bool isXfb = m_xfbActive;
		// xfb texel slots: L = instance * 16 + vertex < 65536 (see rewrite_xfb in the naga shim)
		if (isXfb && (wvs->xfbT == 0 || wvs->xfbT > 8 || count == 0 || instanceCount == 0 ||
					  (instanceCount > 1 && baseVertex + count > 16) ||
					  (uint64)(baseInstance + instanceCount - 1) * 16 + baseVertex + count > 65536))
		{
			m_xfbSkipped++;
			if (m_xfbSkipped < 20)
				printf("[WebGPU] xfb draw skipping: T %u instances %u count %u xfbsize %u\n", wvs->xfbT, instanceCount, count, (uint32)wvs->xfb.size());
			return;
		}
		if (!isXfb && (!m_boundFBO || !IsFBORenderable(m_boundFBO)))
		{
			m_skip[5]++;
			NoteSmallSkip(5);
			if (m_trace)
				printf("[trace] #%u SKIP(fbo) rt %s vs %016llx ps %016llx count %u\n", m_traceDraw++, TraceRT().c_str(), vs ? (unsigned long long)vs->baseHash : 0ull, ps ? (unsigned long long)ps->baseHash : 0ull, count);
			return;
		}
		// PA_SU_SC_MODE_CNTL with both CULL_FRONT and CULL_BACK set culls every polygon (Vulkan: VK_CULL_MODE_FRONT_AND_BACK).
		// WebGPU has no such cull mode, so drop the draw. Games use this to hide geometry while keeping it in the draw list
		// (e.g. MK8's menu floor plane). Points and lines are not affected by face culling; stream-out draws still need the VS.
		if (!isXfb)
		{
			// debug: drop draws [first, last] of the frame (counted from 0 among non-streamout draws)
			uint32 di = m_frameDraw++;
			if (anyDebug) [[unlikely]]
			{
				if (di >= s_debugSkipDrawFirst.load() && di <= s_debugSkipDrawLast.load())
					return;
				if (s_debugTexMode.load())
				{
					uint32 t0 = LatteGPUState.contextRegister[Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS + 2] << 8;
					if (t0 >= s_debugTexLo.load() && t0 <= s_debugTexHi.load() && (s_debugTexMode.load() < 3 || count == 4))
					{
						if (s_debugTexMode.load() == 1)
							return;
						s_debugDumpDrawVS = s_debugTexMode.load() == 4;
						s_debugTexMode = 0;
						s_debugDumpDrawIdx = di;
					}
				}
				if (di == s_debugDumpDrawIdx.load() && ps)
				{
					s_debugDumpDrawIdx = 0xFFFFFFFF;
					s_debugDumpPSSkip = 0;
					s_debugDumpPS = s_debugDumpDrawVS ? vs->baseHash : ps->baseHash;
					s_debugDumpUF = s_debugDumpDrawVS ? vs->baseHash : ps->baseHash;
					s_debugDumpUFRt = 0;
					for (int tu = 0; tu < 8; tu++)
					{
						const uint32* tr = LatteGPUState.contextRegister + Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS + tu * 7;
						printf("[trace]psd texres%d %08x %08x %08x %08x %08x %08x %08x\n", tu, tr[0], tr[1], tr[2], tr[3], tr[4], tr[5], tr[6]);
					}
					printf("[trace]psd drawidx %u vs %016llx ps %016llx count %u prim %d rt %s\n", di, vs ? (unsigned long long)vs->baseHash : 0ull, (unsigned long long)ps->baseHash, count, (int)primitiveMode, TraceRT().c_str());
				}
			}
		}
		if (!isXfb && (LatteGPUState.contextRegister[Latte::REGADDR::PA_SU_SC_MODE_CNTL] & 3) == 3 && (!anyDebug || !(s_debugFlags & 2048)))
		{
			using PT = Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE;
			bool isPolygon = primitiveMode == PT::TRIANGLES || primitiveMode == PT::TRIANGLE_FAN || primitiveMode == PT::TRIANGLE_STRIP ||
							 primitiveMode == PT::TRIANGLES_ADJACENT || primitiveMode == PT::TRIANGLE_STRIP_ADJACENT || primitiveMode == PT::RECTS ||
							 primitiveMode == PT::QUADS || primitiveMode == PT::QUAD_STRIP;
			if (isPolygon)
			{
				if (m_trace)
					printf("[trace] #%u SKIP(cullboth) rt %s vs %016llx ps %016llx count %u\n", m_traceDraw++, TraceRT().c_str(), (unsigned long long)vs->baseHash, ps ? (unsigned long long)ps->baseHash : 0ull, count);
				return;
			}
		}
		if (!isXfb && m_rtStatsEnabled)
		{
			uint64 key = 0;
			if (m_boundFBO->colorBuffer[0].texture)
			{
				auto* bt = (WebGPUTexture*)m_boundFBO->colorBuffer[0].texture->baseTexture;
				key = ((uint64)bt->fi.format << 40) | ((uint64)bt->width << 20) | bt->height;
			}
			if (m_boundFBO->depthBuffer.texture)
				key |= 1ull << 63;
			m_rtStats[key]++;
			// debug: remember the last color buffer of the requested format (shown instead of the TV image)
			if (!m_debugShow.empty() && m_boundFBO->colorBuffer[0].texture)
			{
				auto* bt = (WebGPUTexture*)m_boundFBO->colorBuffer[0].texture->baseTexture;
				for (auto& d : m_debugShow)
					if ((uint32)bt->fi.format == d.format && bt->width == d.width && bt->tex != d.tex)
					{
						if (d.tex)
							wgpuTextureRelease(d.tex);
						d.tex = bt->tex;
						wgpuTextureAddRef(d.tex);
					}
			}
		}

		// indices
		Renderer::INDEX_TYPE hostIndexType;
		uint32 hostIndexCount;
		uint32 indexMax = 0;
		Renderer::IndexAllocation indexAllocation{};
		double tSync0 = WgrNow();
		LatteIndices_decode(memory_getPointerFromVirtualOffset(indexDataMPTR), indexType, count, primitiveMode, indexMax, hostIndexType, hostIndexCount, indexAllocation);
		m_tIdx += WgrNow() - tSync0;

		// garbage vertex fetch state (seen in MK8 menu transitions): strides above the WebGPU limit or ranges of
		// tens of MB would only fail pipeline creation and can exhaust the buffer cache (fatal assert), so drop the draw
		if (LatteFetchShader* fsh = LatteSHRC_GetActiveFetchShader())
		{
			const uint32* vtxRegs = LatteGPUState.contextRegister + mmSQ_VTX_ATTRIBUTE_BLOCK_START;
			for (auto& bg : fsh->bufferGroups)
			{
				const uint32* r = vtxRegs + bg.attributeBufferIndex * 7;
				uint32 stride = (r[2] >> 11) & 0xFFFF;
				uint64 span = (uint64)stride * ((bg.hasVtxIndexAccess ? indexMax + baseVertex : 0) + 1);
				if (r[0] != MPTR_NULL && (stride > 2048 || span > 32ull * 1024 * 1024))
				{
					static uint32 s_logged = 0;
					if (s_logged++ < 8)
						printf("[WebGPU] skipping draw with garbage vertex buffer %u: addr %08x stride %u span %llu\n", bg.attributeBufferIndex, r[0], stride, (unsigned long long)span);
					return;
				}
			}
		}
		uint8 stageUniformModifiedMask = 0;
		// Uniform buffers are uploaded directly via StageUniform() into m_uniformRing (buffer_bindUniformBuffer is a no-op),
		// so pass 0 for VS/PS/GS uniform dirty masks to avoid hashing & staging uniform buffers into m_bufferCache.
		// On subsequent draws within the same draw pass, use incremental sync with vertexBufferDirtyMask (like VulkanRenderer).
		const bool fullSync = drawcallContext.isFirst || !m_seqSynced;
		LatteBufferCache_Sync(indexMax + baseVertex, baseInstance, instanceCount,
			fullSync ? 0xFFFFFFFF : drawcallContext.vertexBufferDirtyMask,
			0, 0, 0, stageUniformModifiedMask, !fullSync);
		m_seqSynced = true;
		m_tSync += WgrNow() - tSync0;

		WGPUPrimitiveTopology topology;
		bool needsFanConversion = false;
		bool needsLineLoopConversion = false;
		switch (primitiveMode)
		{
		case LattePrimitiveMode::POINTS: topology = WGPUPrimitiveTopology_PointList; break;
		case LattePrimitiveMode::LINES: topology = WGPUPrimitiveTopology_LineList; break;
		case LattePrimitiveMode::LINE_STRIP: topology = WGPUPrimitiveTopology_LineStrip; break;
		case LattePrimitiveMode::LINE_LOOP: topology = WGPUPrimitiveTopology_LineList; needsLineLoopConversion = true; break;
		case LattePrimitiveMode::TRIANGLE_STRIP: topology = WGPUPrimitiveTopology_TriangleStrip; break;
		case LattePrimitiveMode::TRIANGLE_FAN: topology = WGPUPrimitiveTopology_TriangleList; needsFanConversion = true; break;
		default: topology = WGPUPrimitiveTopology_TriangleList; break;
		}

		// index buffer (converted fans / line loops become a U32 index list with primitive-restart awareness)
		uint32 drawIndexCount = hostIndexCount;
		WGPUIndexFormat indexFormat = WGPUIndexFormat_Undefined;
		uint32 indexOffset = 0;
		bool indexed = hostIndexType != INDEX_TYPE::NONE;
		std::vector<uint32>& fanIndices = m_fanIndicesScratch;
		if (needsFanConversion || needsLineLoopConversion)
		{
			fanIndices.clear();
			uint32 n = indexed ? hostIndexCount : count;
			const bool restartEnabled = indexed && (LatteGPUState.contextRegister[Latte::REGADDR::VGT_MULTI_PRIM_IB_RESET_EN] & 1u) != 0;
			const uint32 restartIdx = LatteGPUState.contextRegister[Latte::REGADDR::VGT_MULTI_PRIM_IB_RESET_INDX];
			auto idx = [&](uint32 i) -> uint32 {
				if (!indexed)
					return i;
				return hostIndexType == INDEX_TYPE::U16 ? ((uint16*)indexAllocation.mem)[i] : ((uint32*)indexAllocation.mem)[i];
			};
			if (needsFanConversion)
			{
				uint32 anchor = 0, prev = 0;
				uint32 primLen = 0;
				for (uint32 i = 0; i < n; i++)
				{
					uint32 v = idx(i);
					if (restartEnabled && v == restartIdx)
					{
						primLen = 0;
						continue;
					}
					if (primLen == 0)
						anchor = v;
					else if (primLen >= 2)
					{
						fanIndices.push_back(anchor);
						fanIndices.push_back(prev);
						fanIndices.push_back(v);
					}
					prev = v;
					primLen++;
				}
			}
			else
			{
				uint32 first = 0, prev = 0;
				uint32 primLen = 0;
				for (uint32 i = 0; i < n; i++)
				{
					uint32 v = idx(i);
					if (restartEnabled && v == restartIdx)
					{
						if (primLen >= 2)
						{
							fanIndices.push_back(prev);
							fanIndices.push_back(first);
						}
						primLen = 0;
						continue;
					}
					if (primLen == 0)
						first = v;
					else
					{
						fanIndices.push_back(prev);
						fanIndices.push_back(v);
					}
					prev = v;
					primLen++;
				}
				if (primLen >= 2)
				{
					fanIndices.push_back(prev);
					fanIndices.push_back(first);
				}
			}
			if (fanIndices.empty())
				return;
			uint32 bytes = fanIndices.size() * 4;
			indexOffset = AlignUp(m_indexRingPos, 4);
			if (indexOffset + bytes > INDEX_RING_SIZE)
			{
				Submit();
				LatteIndices_invalidateAll();
				indexOffset = 0;
				m_indexRingGeneration++;
			}
			m_indexRingPos = indexOffset + bytes;
			m_indexMirror.Write(indexOffset, fanIndices.data(), bytes, INDEX_RING_SIZE);
			indexFormat = WGPUIndexFormat_Uint32;
			drawIndexCount = fanIndices.size();
			indexed = true;
		}
		else if (indexed)
		{
			indexFormat = hostIndexType == INDEX_TYPE::U16 ? WGPUIndexFormat_Uint16 : WGPUIndexFormat_Uint32;
			indexOffset = GetIndexOffset(indexAllocation);
		}
		WGPUIndexFormat stripFormat = (topology == WGPUPrimitiveTopology_TriangleStrip || topology == WGPUPrimitiveTopology_LineStrip) && indexed ? indexFormat : WGPUIndexFormat_Undefined;
		if (fusedVS)
		{
			if (indexed)
			{
				static int s_loggedIdx = 0;
				if (s_loggedIdx++ < 4)
					printf("[WebGPU] fused GS draw with index buffer not supported (vs %016llx)\n", (unsigned long long)vs->baseHash);
				return;
			}
			topology = WGPUPrimitiveTopology_TriangleList;
			stripFormat = WGPUIndexFormat_Undefined;
		}

		// RECTS: each rect is 3 vertices, the 4th corner is generated on the CPU (attributes are assumed to be affine)
		std::vector<RectVertex>& rectVerts = m_rectVertsScratch;
		if (isRects)
		{
			rectVerts.clear();
			m_skip[2]++;
			NoteSmallSkip(2);
			uint32 n = indexed ? hostIndexCount : count;
			auto idx = [&](uint32 i) -> uint32 {
				if (!indexed)
					return i + baseVertex;
				return (hostIndexType == INDEX_TYPE::U16 ? ((uint16*)indexAllocation.mem)[i] : ((uint32*)indexAllocation.mem)[i]) + baseVertex;
			};
			rectVerts.reserve(n / 3 * 6);
			for (uint32 r = 0; r + 2 < n; r += 3)
			{
				uint32 v[3] = {idx(r), idx(r + 1), idx(r + 2)};
				uint32 corner = RectCorner(fetchShader, vs, v);
				uint32 c = v[corner], d1 = v[(corner + 1) % 3], d2 = v[(corner + 2) % 3];
				rectVerts.push_back({c, c, c, false});
				rectVerts.push_back({d1, d1, d1, false});
				rectVerts.push_back({d2, d2, d2, false});
				rectVerts.push_back({d1, d1, d1, false});
				rectVerts.push_back({d2, d2, d2, false});
				rectVerts.push_back({c, d1, d2, true});
			}
			if (rectVerts.empty())
				return;
			topology = WGPUPrimitiveTopology_TriangleList;
			stripFormat = WGPUIndexFormat_Undefined;
			indexed = false;
		}

		if (isXfb)
		{
			topology = WGPUPrimitiveTopology_PointList;
			stripFormat = WGPUIndexFormat_Undefined;
			ps = nullptr;
			wps = nullptr;
		}
		std::vector<SlotInfo>* slots = nullptr;
		const bool canReuseSeq = !fullSync && !isXfb && !fusedVS && !isRects && !anyDebug && !m_trace;
		uint32 depthMaskVS, depthMaskPS;
		if (canReuseSeq && m_seqPipeValid && m_seqShader[0] == wvs && m_seqShader[1] == wps)
		{
			depthMaskVS = m_seqDepthMask[0];
			depthMaskPS = m_seqDepthMask[1];
		}
		else
		{
			depthMaskVS = GetDepthAsFloatMask(vs, wvs, 0);
			depthMaskPS = ps ? GetDepthAsFloatMask(ps, wps, 1) : 0;
		}
		WGPURenderPipeline pipeline = nullptr;
		if (canReuseSeq && m_seqPipeValid && m_seqShader[0] == wvs && m_seqShader[1] == wps &&
			drawcallContext.vertexBufferDirtyMask == 0 && topology == m_seqTopology && stripFormat == m_seqStripFormat)
		{
			pipeline = m_seqPipeline;
			slots = m_seqSlots;
		}
		else
		{
			m_waitPipeline = !GetConfig().async_compile || isXfb || m_boundFboSmallOnly;
			if (anyDebug && (s_debugFlags & 4096))
				m_waitPipeline = true; // debug: never skip draws while their pipeline compiles
			double tP0 = WgrNow();
			pipeline = GetPipeline(fetchShader, vs, ps, wvs, wps, topology, stripFormat, slots, isRects, depthMaskVS, depthMaskPS, fusedVS != nullptr);
			m_tGetPipe += WgrNow() - tP0;
			m_waitPipeline = false;
			if (pipeline && !isXfb && !fusedVS && !isRects)
			{
				m_seqPipeline = pipeline;
				m_seqSlots = slots;
				m_seqShader[0] = wvs;
				m_seqShader[1] = wps;
				m_seqDepthMask[0] = depthMaskVS;
				m_seqDepthMask[1] = depthMaskPS;
				m_seqTopology = topology;
				m_seqStripFormat = stripFormat;
				m_seqPipeValid = true;
			}
			else
				m_seqPipeValid = false;
		}
		if (!pipeline)
		{
			m_skip[6]++;
			NoteSmallSkip(6);
			if (m_trace)
				printf("[trace] #%u SKIP(pipeline) rt %s vs %016llx ps %016llx\n", m_traceDraw++, TraceRT().c_str(), (unsigned long long)vs->baseHash, ps ? (unsigned long long)ps->baseHash : 0ull);
			return;
		}
		if (m_trace)
			m_traceTex.clear();

		double tB0 = WgrNow();
		CheckBindGroupCache();
		DynOffsets dynVS, dynPS;
		WGPUBindGroup bgVS = nullptr, bgPS = nullptr;
		auto resolveStage = [&](LatteDecompilerShader* shader, WebGPUShader* sh, uint32 group, WGPUShaderStage vis, uint32 dMask, uint32 uboDirty, bool aluDirty, bool allowInc, DynOffsets& outDyn) -> WGPUBindGroup {
			if (!shader || !sh)
			{
				outDyn.count = 0;
				return nullptr;
			}
			if (allowInc && m_seqBgValid[group] && !m_seqBgHasFeedback[group] && m_seqShader[group] == sh)
			{
				if (uboDirty == 0 && !aluDirty)
				{
					m_bgHits++;
					outDyn = m_seqDyn[group];
					return m_seqBg[group];
				}
				if (sh->allUniformsDyn)
				{
					{
						WgrScopedTimer _tu(m_tUni);
						for (const auto& ds : sh->dynUniforms)
						{
							if (ds.uboIndex == -1)
							{
								if (aluDirty || (uboDirty & sh->remappedUboMask) != 0)
								{
									sint32 off = UploadUniformVars(shader);
									m_seqDyn[group].offset[ds.dynPos] = off < 0 ? 0u : (uint32)off;
								}
							}
							else if (ds.uboIndex >= 0)
							{
								if ((uboDirty & (1u << ds.uboIndex)) != 0)
								{
									sint32 off = UploadUniformBuffer(shader, (uint32)ds.uboIndex, ds.uboMaxSize);
									m_seqDyn[group].offset[ds.dynPos] = off < 0 ? 0u : (uint32)off;
								}
							}
						}
					}
					if (m_seqBgValid[group])
					{
						m_bgHits++;
						outDyn = m_seqDyn[group];
						return m_seqBg[group];
					}
				}
			}
			// Permanent direct-BG fast path for texture-less all-dynamic-uniform shaders (95%+ of VS, bypasses hash/BG cache even across sequences)
			PrepareShaderBindings(shader, sh, group);
			if (!sh->hasTexOrSampler && sh->allUniformsDyn && !anyDebug && !m_trace && !fusedVS)
			{
				WGPUBindGroup bg = GetUniformOnlyBindGroup(sh, group, vis);
				outDyn.count = (uint32)sh->dynUniforms.size();
				{
					WgrScopedTimer _tu(m_tUni);
					for (const auto& ds : sh->dynUniforms)
					{
						sint32 off = (ds.uboIndex == -1) ? UploadUniformVars(shader)
						                                 : UploadUniformBuffer(shader, (uint32)ds.uboIndex, ds.uboMaxSize);
						outDyn.binding[ds.dynPos] = ds.binding;
						outDyn.offset[ds.dynPos] = off < 0 ? 0u : (uint32)off;
					}
				}
				if (!isXfb)
				{
					m_seqBg[group] = bg;
					m_seqDyn[group] = outDyn;
					m_seqBgHasFeedback[group] = false;
					m_seqBgValid[group] = (bg != nullptr);
					m_seqShader[group] = sh;
				}
				m_bgHits++;
				return bg;
			}
			bool hasFbk = false;
			WGPUBindGroup bg = CreateStageBindGroup(shader, sh, group, vis, dMask, outDyn, &hasFbk);
			if (!isXfb && !fusedVS)
			{
				m_seqBg[group] = bg;
				m_seqDyn[group] = outDyn;
				m_seqBgHasFeedback[group] = hasFbk;
				m_seqBgValid[group] = (bg != nullptr);
				m_seqShader[group] = sh;
			}
			return bg;
		};
		uint64 submitBefore = m_submitSerial;
		m_fusedGSShader = fusedVS ? gs : nullptr;
		bgVS = resolveStage(vs, wvs, 0, WGPUShaderStage_Vertex, depthMaskVS, drawcallContext.vsUniformBufferDirtyMask, drawcallContext.aluConstVSDirty, canReuseSeq, dynVS);
		m_fusedGSShader = nullptr;
		bgPS = ps ? resolveStage(ps, wps, 1, WGPUShaderStage_Fragment, depthMaskPS, drawcallContext.psUniformBufferDirtyMask, drawcallContext.aluConstPSDirty, canReuseSeq, dynPS) : nullptr;
		if (m_submitSerial != submitBefore) [[unlikely]]
		{
			// Uniform ring wrapped mid-draw (Submit invalidated prior ring offsets): re-stage both stages cleanly.
			m_fusedGSShader = fusedVS ? gs : nullptr;
			bgVS = resolveStage(vs, wvs, 0, WGPUShaderStage_Vertex, depthMaskVS, 0xFFFFFFFFu, true, false, dynVS);
			m_fusedGSShader = nullptr;
			bgPS = ps ? resolveStage(ps, wps, 1, WGPUShaderStage_Fragment, depthMaskPS, 0xFFFFFFFFu, true, false, dynPS) : nullptr;
		}
		m_tBind += WgrNow() - tB0;
		WgrScopedTimer _tv(m_tVtx);

		// attachments this draw really writes: their feedback copies go stale (BotW samples its G-buffer targets
		// while they are bound, mostly in draws that leave those targets masked off)
		if (!isXfb && m_boundFBO)
		{
			uint32 targetMask = LatteGPUState.contextRegister[Latte::REGADDR::CB_TARGET_MASK];
			uint32 psOutMask = ps ? ps->pixelColorOutputMask : 0;
			for (int i = 0; i < 8; i++)
				if (m_boundFBO->colorBuffer[i].texture && ((targetMask >> (i * 4)) & 0xF) && ((psOutMask >> i) & 1))
					((WebGPUTexture*)m_boundFBO->colorBuffer[i].texture->baseTexture)->contentGen++;
		}
		auto beginPass = [&]() {
			double tbp0 = WgrNow();
			if (isXfb)
				BeginXfbPass();
			else
				BeginPassForFBO(m_boundFBO);
			m_tVtxBeginPass += WgrNow() - tbp0;
		};
		if (isXfb)
			LatteStreamout_PrepareDrawcall(count, instanceCount);
		beginPass();
		PSCheck();
		PSSetPipeline(pipeline);
		if (bgVS)
			PSSetBindGroup(0, bgVS, dynVS.count, dynVS.offset);
		if (!bgPS)
		{
			if (!m_emptyBG)
			{
				WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
				d.layout = m_emptyBGL;
				m_emptyBG = wgpuDeviceCreateBindGroup(m_device, &d);
			}
			bgPS = m_emptyBG;
		}
		PSSetBindGroup(1, bgPS, dynPS.count, dynPS.offset);
		for (size_t s = 0; slots && s < slots->size(); s++)
		{
			SlotInfo& si = (*slots)[s];
			if (si.isZeroDummy)
			{
				PSSetVertexBuffer(s, m_zeroVB, 0, 64);
				continue;
			}
			auto& vb = m_vertexBindings[si.bufferIndex];
			if (!vb.valid)
			{
				if (si.dstStride == 0)
					PSSetVertexBuffer(s, m_zeroVB, 0, 64);
				continue;
			}
			const uint32* regs = LatteGPUState.contextRegister;
			uint32 bytes;
			if (!si.merged.empty())
			{
				// interleave several guest buffers into one slot
				struct Src { const uint8* p; uint32 size; const MergedSrc* m; };
				std::vector<Src> srcs;
				uint32 n = UINT32_MAX;
				for (auto& m : si.merged)
				{
					MPTR a = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + m.bufferIndex * 7 + 0];
					uint32 sz = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + m.bufferIndex * 7 + 1] + 1;
					const uint8* p = GuestRangeValid(a, sz) ? (const uint8*)memory_getPointerFromPhysicalOffset(a) : nullptr;
					srcs.push_back({p, p ? sz : 0, &m});
					if (m.srcStride)
						n = std::min<uint32>(n, (p ? sz : 0) / m.srcStride);
				}
				if (n == UINT32_MAX || si.dstStride == 0)
					n = 1;
				n = std::min<uint32>(n, VERTEX_RING_SIZE / 2 / std::max<uint32>(si.dstStride, 4));
				bytes = std::max<uint32>(n * si.dstStride, 4);
				m_uploadBuffer.assign(bytes, 0);
				for (auto& sr : srcs)
				{
					if (!sr.p)
						continue;
					for (uint32 v = 0; v < n; v++)
						for (auto& ra : sr.m->repack)
						{
							uint32 so = v * sr.m->srcStride + ra.srcOffset;
							uint32 len = std::min<uint32>(ra.size, so < sr.size ? sr.size - so : 0);
							memcpy(m_uploadBuffer.data() + v * si.dstStride + ra.dstOffset, sr.p + so, len);
						}
				}
			}
			else if (si.repack.empty() && ((vb.offset + si.extraOffset) & 3) == 0 && vb.size > si.extraOffset && (uint64)vb.offset + si.extraOffset < (uint64)m_bufferCacheSize)
			{
				uint64 bindOff = (uint64)vb.offset + si.extraOffset;
				uint64 vbSz = std::min<uint64>(vb.size - si.extraOffset, (uint64)m_bufferCacheSize - bindOff);
				if (PSSetVertexBuffer(s, m_bufferCache, bindOff, vbSz))
					MarkBufferCacheUse(bindOff, vbSz);
				continue;
			}
			else
			{
			// repack / realign from guest memory
			MPTR addr = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + si.bufferIndex * 7 + 0];
			uint32 size = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + si.bufferIndex * 7 + 1] + 1;
			if (!GuestRangeValid(addr, size))
			{
				if (si.dstStride == 0)
					PSSetVertexBuffer(s, m_zeroVB, 0, 64);
				continue;
			}
			const uint8* src = (const uint8*)memory_getPointerFromPhysicalOffset(addr);
			if (isRects && !si.instance && !si.repack.empty())
			{
				uint32 n = rectVerts.size();
				bytes = std::max<uint32>(n * si.dstStride, 4);
				if (bytes > VERTEX_RING_SIZE / 2)
					continue;
				m_uploadBuffer.assign(bytes, 0);
				for (uint32 v = 0; v < n; v++)
				{
					const RectVertex& rv = rectVerts[v];
					for (auto& ra : si.repack)
					{
						uint8* dst = m_uploadBuffer.data() + v * si.dstStride + ra.dstOffset;
						auto srcAt = [&](uint32 vi) -> const uint8* {
							uint32 so = vi * si.srcStride + ra.srcOffset;
							return so + ra.size <= size ? src + so : nullptr;
						};
						const uint8* a = srcAt(rv.c);
						if (!a)
							continue;
						if (!rv.generated)
						{
							memcpy(dst, a, ra.size);
							continue;
						}
						const uint8* b = srcAt(rv.d1);
						const uint8* c = srcAt(rv.d2);
						if (!b || !c)
						{
							memcpy(dst, a, ra.size);
							continue;
						}
						// result = b + c - a per component (guest data is big endian)
						for (uint32 o = 0; o + ra.compSize <= ra.size; o += ra.compSize)
						{
							if (ra.compSize == 4)
							{
								uint32 ua = _BE(a + o), ub = _BE(b + o), uc = _BE(c + o), ur;
								if (ra.isFloat)
								{
									float fa, fb, fc;
									memcpy(&fa, &ua, 4); memcpy(&fb, &ub, 4); memcpy(&fc, &uc, 4);
									float fr = fb + fc - fa;
									memcpy(&ur, &fr, 4);
								}
								else
									ur = ub + uc - ua;
								ur = __builtin_bswap32(ur);
								memcpy(dst + o, &ur, 4);
							}
							else if (ra.compSize == 2)
							{
								uint16 ua = (a[o] << 8) | a[o + 1], ub = (b[o] << 8) | b[o + 1], uc = (c[o] << 8) | c[o + 1];
								uint16 ur = (uint16)(ub + uc - ua);
								dst[o] = ur >> 8;
								dst[o + 1] = ur & 0xFF;
							}
							else
								dst[o] = (uint8)std::clamp<int>((int)b[o] + (int)c[o] - (int)a[o], 0, 255);
						}
					}
				}
			}
			else if (si.repack.empty())
			{
				if (si.extraOffset >= size)
				{
					if (si.dstStride == 0)
						PSSetVertexBuffer(s, m_zeroVB, 0, 64);
					continue;
				}
				uint32 rem = std::min<uint32>(size - si.extraOffset, VERTEX_RING_SIZE / 2);
				bytes = AlignUp(rem, 4);
				m_uploadBuffer.assign(src + si.extraOffset, src + si.extraOffset + rem);
				m_uploadBuffer.resize(bytes, 0);
			}
			else
			{
				uint32 n = si.srcStride ? std::max<uint32>(1, (size + si.srcStride - 1) / si.srcStride) : 1;
				n = std::min<uint32>(n, VERTEX_RING_SIZE / 2 / std::max<uint32>(si.dstStride, 4));
				bytes = std::max<uint32>(n * si.dstStride, 4);
				m_uploadBuffer.assign(bytes, 0);
				for (uint32 v = 0; v < n; v++)
					for (auto& ra : si.repack)
					{
						uint32 so = v * si.srcStride + ra.srcOffset;
						uint32 len = std::min<uint32>(ra.size, so < size ? size - so : 0);
						memcpy(m_uploadBuffer.data() + v * si.dstStride + ra.dstOffset, src + so, len);
					}
			}
			}
			if (bytes > VERTEX_RING_SIZE)
				continue;
			m_vtxRepackCount++;
			uint32 off = AlignUp(m_vertexRingPos, 4);
			if (off + bytes > VERTEX_RING_SIZE)
			{
				EndPass();
				Submit();
				beginPass();
				PSCheck();
				PSSetPipeline(pipeline);
				if (bgVS)
					PSSetBindGroup(0, bgVS, dynVS.count, dynVS.offset);
				PSSetBindGroup(1, bgPS, dynPS.count, dynPS.offset);
				m_vertexRingPos = 0;
				s = (size_t)-1; // ring wrapped: restart binding all slots in the new pass
				continue;
			}
			m_vertexRingPos = off + bytes;
			m_vertexMirror.Write(off, m_uploadBuffer.data(), bytes, VERTEX_RING_SIZE);
			PSSetVertexBuffer(s, m_vertexRing, off, bytes);
		}
		// viewport / scissor clamped to the attachment size
		Vector2i rtSize((sint32)m_passW, (sint32)m_passH);
		if (isXfb)
		{
			FlushPassCmds(); // xfb path issues direct wgpuRenderPassEncoder calls
			// one draw per 16 byte group: the viewport selects the texture row the fragment shader reads as group index
			uint32 T = wvs->xfbT;
			if (s_debugDumpPS.load() == vs->baseHash)
			{
				s_debugDumpPS = 0;
				printf("[trace]psd xfb draw count %u inst %u baseVertex %u indexed %d\n", count, instanceCount, baseVertex, (int)indexed);
				for (auto& xb : wvs->xfb)
					printf("[trace]psd xfb buf %u stride %u words %u groups %u texelOffset %u ringOff %d mask %08x %08x\n", xb.buffer, xb.stride, xb.words, xb.groups, xb.texelOffset, xb.buffer < 4 ? m_xfbRingOffset[xb.buffer] : -1, xb.writeMask[0], xb.writeMask[1]);
				const std::string src = wvs->GetWgslBase();
				size_t p = 0;
				while (p < src.size())
				{
					size_t e = src.find('\n', p);
					if (e == std::string::npos)
						e = src.size();
					printf("[trace]psd %s\n", src.substr(p, e - p).c_str());
					p = e + 1;
				}
				printf("[trace]psd end\n");
			}
			if (indexed && count > 16)
			{
				// the gather assumes vertex i of the draw is vertex index baseVertex + i
				m_xfbSkipped++;
				return;
			}
			if (indexed)
				wgpuRenderPassEncoderSetIndexBuffer(m_pass, m_indexRing, indexFormat, indexOffset, WGPU_WHOLE_SIZE);
			for (uint32 g = 0; g < T; g++)
			{
				wgpuRenderPassEncoderSetViewport(m_pass, 0, (float)(g * 16), (float)XFB_TEX_WIDTH, 16, 0, 1);
				wgpuRenderPassEncoderSetScissorRect(m_pass, 0, g * 16, XFB_TEX_WIDTH, 16);
				if (indexed)
					wgpuRenderPassEncoderDrawIndexed(m_pass, drawIndexCount, instanceCount, 0, baseVertex, baseInstance);
				else
					wgpuRenderPassEncoderDraw(m_pass, count, instanceCount, baseVertex, baseInstance);
			}
			EndPass();
			for (auto& xb : wvs->xfb)
			{
				if (xb.buffer >= 4 || m_xfbRingOffset[xb.buffer] < 0 || (m_xfbRingOffset[xb.buffer] & 3) || (xb.stride & 3) || xb.words == 0)
					continue;
				XfbGatherParams prm{};
				prm.count = count;
				prm.baseInstance = baseInstance;
				prm.baseVertex = baseVertex;
				prm.stride = xb.stride / 4;
				prm.texelOffset = xb.texelOffset;
				prm.words = std::min(xb.words, xb.groups * 4);
				prm.dstWord = (uint32)m_xfbRingOffset[xb.buffer] / 4;
				prm.total = count * instanceCount * prm.words;
				memcpy(prm.writeMask, xb.writeMask, sizeof(prm.writeMask));
				if ((uint64)m_xfbRingOffset[xb.buffer] + (uint64)count * instanceCount * xb.stride > 8 * 1024 * 1024 + 4096)
					continue;
				XfbGather(prm);
				if (anyDebug) [[unlikely]]
				{
					if (uint32 rv = s_debugXfbRead.load(); rv && count >= 10 && !m_dbgReadPending && rv - 1 + 4 <= count)
					{
						s_debugXfbRead = 0;
						m_dbgReadRowBytes = m_dbgReadRowPitch = 64;
						m_dbgReadRows = 4;
						m_dbgReadAddr = 0;
						WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
						bd.size = 256;
						bd.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
						m_dbgReadBuf = wgpuDeviceCreateBuffer(m_device, &bd);
						wgpuCommandEncoderCopyBufferToBuffer(Encoder(), m_xfbRing, (uint64)(prm.dstWord + (rv - 1) * prm.stride) * 4, m_dbgReadBuf, 0, 256);
						m_dbgReadSerial = m_submitSerial;
						m_dbgReadPending = true;
						m_dbgReadMapped = false;
						printf("[trace]rdt xfb vs %016llx count %u stride %u words %u v %u\n", (unsigned long long)vs->baseHash, count, prm.stride, prm.words, rv - 1);
					}
				}
			}
			LatteStreamout_FinishDrawcall(false);
			m_ps.serial = ~0ull; // xfb path sets pass state directly
			m_submittedDraws++;
			m_xfbDraws++;
			if (m_trace)
				printf("[trace] #%u XFB vs %016llx n %u T %u\n", m_traceDraw++, (unsigned long long)vs->baseHash, count, T);
			return;
		}
		float vx = m_viewport[0], vy = m_viewport[1], vw = m_viewport[2], vh = m_viewport[3];
		float vmin = std::clamp(m_viewport[4], 0.0f, 1.0f), vmax = std::clamp(m_viewport[5], 0.0f, 1.0f);
		if (vmin > vmax)
			std::swap(vmin, vmax);
		if (vx < 0.0f) { vw += vx; vx = 0.0f; }
		if (vy < 0.0f) { vh += vy; vy = 0.0f; }
		if (vx >= (float)rtSize.x || vy >= (float)rtSize.y)
			return;
		if (vx + vw > (float)rtSize.x) vw = (float)rtSize.x - vx;
		if (vy + vh > (float)rtSize.y) vh = (float)rtSize.y - vy;
		if (vw <= 0 || vh <= 0)
			return;
		PSSetViewport(vx, vy, vw, vh, vmin, vmax);
		sint32 sx = std::clamp(m_scissor[0], 0, rtSize.x), sy = std::clamp(m_scissor[1], 0, rtSize.y);
		sint32 sw = std::clamp(m_scissor[2], 0, rtSize.x - sx), sh = std::clamp(m_scissor[3], 0, rtSize.y - sy);
		PSSetScissor(sx, sy, sw, sh);
		uint32 srm = LatteGPUState.contextRegister[mmDB_STENCILREFMASK];
		PSSetStencilRef(srm & 0xFF);
		PSSetBlendRegs(&LatteGPUState.contextRegister[Latte::REGADDR::CB_BLEND_RED]);
		if (anyDebug && ((ps && s_debugDumpPS.load() == ps->baseHash) || (vs && s_debugDumpPS.load() == vs->baseHash)) && s_debugDumpPSSkip.fetch_sub(1) <= 0) [[unlikely]]
		{
			printf("[trace]psd draw %s\n", m_traceTex.c_str());
			const bool dumpVS = vs && s_debugDumpPS.load() == vs->baseHash;
			printf("[trace]psd blend0 %08x colorctl %08x targetmask %08x shadermask %08x depthctl %08x\n", LatteGPUState.contextRegister[Latte::REGADDR::CB_BLEND0_CONTROL], LatteGPUState.contextRegister[Latte::REGADDR::CB_COLOR_CONTROL], LatteGPUState.contextRegister[Latte::REGADDR::CB_TARGET_MASK], LatteGPUState.contextRegister[mmCB_SHADER_MASK], LatteGPUState.contextRegister[Latte::REGADDR::DB_DEPTH_CONTROL]);
			printf("[trace]psd viewport %g %g %g %g z %g..%g scissor %d %d %d %d clipcntl %08x vte %08x dbshader %08x dbrender %08x alphatest %08x\n", m_viewport[0], m_viewport[1], m_viewport[2], m_viewport[3], m_viewport[4], m_viewport[5], m_scissor[0], m_scissor[1], m_scissor[2], m_scissor[3], LatteGPUState.contextRegister[Latte::REGADDR::PA_CL_CLIP_CNTL], LatteGPUState.contextRegister[Latte::REGADDR::PA_CL_VTE_CNTL], LatteGPUState.contextRegister[mmDB_SHADER_CONTROL], LatteGPUState.contextRegister[mmDB_RENDER_CONTROL], LatteGPUState.contextRegister[Latte::REGADDR::SX_ALPHA_TEST_CONTROL]);
			printf("[trace]psd scmode %08x polyScale %08x polyOff %08x polyClamp %08x\n", LatteGPUState.contextRegister[Latte::REGADDR::PA_SU_SC_MODE_CNTL], LatteGPUState.contextRegister[Latte::REGADDR::PA_SU_POLY_OFFSET_FRONT_SCALE], LatteGPUState.contextRegister[Latte::REGADDR::PA_SU_POLY_OFFSET_FRONT_OFFSET], LatteGPUState.contextRegister[Latte::REGADDR::PA_SU_POLY_OFFSET_CLAMP]);
			for (int vbi = 0; vbi < 4; vbi++)
			{
				const uint32* vr = LatteGPUState.contextRegister + mmSQ_VTX_ATTRIBUTE_BLOCK_START + vbi * 7;
				printf("[trace]psd vb%d addr %08x size %u w2 %08x w3 %08x\n", vbi, vr[0], vr[1] + 1, vr[2], vr[3]);
			}
			if (fetchShader)
				for (auto& bg : fetchShader->bufferGroups)
					for (int ai = 0; ai < bg.attribCount; ai++)
					{
						auto& at = bg.attrib[ai];
						printf("[trace]psd attr buf %u sem %u fmt %02x off %u nfa %u signed %u endian %u ds %u%u%u%u\n", at.attributeBufferIndex, at.semanticId, (uint32)at.format, at.offset, at.nfa, at.isSigned, (uint32)at.endianSwap, at.ds[0], at.ds[1], at.ds[2], at.ds[3]);
					}
			{
				// uniform buffers of the dumped stage (big endian floats in guest memory)
				const uint32 ubBase = dumpVS ? mmSQ_VTX_UNIFORM_BLOCK_START : mmSQ_PS_UNIFORM_BLOCK_START;
				for (uint32 ub = 0; ub < 16; ub++)
				{
					MPTR pa = LatteGPUState.contextRegister[ubBase + ub * 7 + 0];
					uint32 usz = LatteGPUState.contextRegister[ubBase + ub * 7 + 1] + 1;
					if (pa == MPTR_NULL)
						continue;
					const uint8* up = memory_getPointerFromPhysicalOffset(pa);
					std::string ln = fmt::format("[trace]psd ubo{} phys {:08x} size {}:", ub, pa, usz);
					for (uint32 v = 0; v < 24 && v * 16 + 16 <= usz; v++)
					{
						ln += fmt::format(" [{}]", v);
						for (int c = 0; c < 4; c++)
						{
							uint32 w = _swapEndianU32(*(const uint32*)(up + v * 16 + c * 4));
							float f;
							memcpy(&f, &w, 4);
							ln += fmt::format(" {:.3g}", f);
						}
					}
					puts(ln.c_str());
				}
			}
			s_debugDumpPS = 0;
			const std::string src = dumpVS ? (wvs ? wvs->GetWgslBase() : std::string()) : (wps ? wps->GetWgslBase() : std::string());
			// one log line per source line, routed into window.cemuTrace by the page
			size_t p = 0;
			while (p < src.size())
			{
				size_t e = src.find('\n', p);
				if (e == std::string::npos)
					e = src.size();
				printf("[trace]psd %s\n", src.substr(p, e - p).c_str());
				p = e + 1;
			}
			printf("[trace]psd end\n");
		}
		if (anyDebug && s_debugSkipCount.load()) [[unlikely]]
		{
			std::lock_guard _l(s_debugSkipMtx);
			if (ps && s_debugSkipPS.count(ps->baseHash) && !(s_debugFlags & 128))
				instanceCount = 0; // debug: hide draws of this pixel shader
		}
		if (isRects)
			PSDraw(rectVerts.size(), instanceCount, 0, baseInstance);
		else if (fusedVS)
			PSDraw(instanceCount ? 6 : 0, count, 0, baseVertex); // instance = input point
		else if (indexed)
		{
			PSSetIndexBuffer(m_indexRing, indexFormat, 0);
			PSDrawIndexed(drawIndexCount, instanceCount, indexOffset / (indexFormat == WGPUIndexFormat_Uint16 ? 2 : 4), baseVertex, baseInstance);
		}
		else
			PSDraw(count, instanceCount, baseVertex, baseInstance);
		m_submittedDraws++;
		if (m_passW <= 8 && m_passH <= 8 && m_boundFBO) [[unlikely]]
			for (int i = 0; i < 8; i++)
				if (auto* cv = m_boundFBO->colorBuffer[i].texture)
				{
					auto* bt = (WebGPUTexture*)cv->baseTexture;
					uint32 mw = std::max<uint32>(1, bt->width >> cv->firstMip), mh = std::max<uint32>(1, bt->height >> cv->firstMip);
					if (mw <= 8 && mh <= 8 && m_loggedSmallRT.insert(((uint64)bt->physAddress << 8) | cv->firstMip).second)
						printf("[WebGPU] small RT draw %08x fmt %d %ux%u mip %d vs %016llx ps %016llx\n", (uint32)bt->physAddress, (int)bt->fi.format, mw, mh, cv->firstMip, (unsigned long long)vs->baseHash, ps ? (unsigned long long)ps->baseHash : 0ull);
				}
		if (m_trace) [[unlikely]]
			printf("[trace] #%u rt %s vs %016llx ps %016llx prim %d n %u%s\n", m_traceDraw++, TraceRT().c_str(), (unsigned long long)vs->baseHash, ps ? (unsigned long long)ps->baseHash : 0ull, (int)primitiveMode, count, m_traceTex.c_str());
	}

	// Zero-copy direct-ring index allocation: decodes straight into m_indexMirror with zero malloc/free/new/delete/second memcpy.
	// Wrapping the 16MB ring submits pending draws and invalidates LatteIndexCache so cached offsets stay valid.
	uint64 m_indexRingGeneration = 1;
	uint32 m_pendingIndexOff = 0;
	uint32 m_pendingIndexSize = 0;

	IndexAllocation indexData_reserveIndexMemory(uint32 size) override
	{
		IndexAllocation a{};
		uint32 aligned = AlignUp(size, 4);
		if (m_indexMirror.mirror.empty()) [[unlikely]]
			m_indexMirror.mirror.resize(INDEX_RING_SIZE, 0);
		uint32 off = AlignUp(m_indexRingPos, 4);
		if (off + aligned + 16 > INDEX_RING_SIZE) [[unlikely]]
		{
			Submit();
			LatteIndices_invalidateAll();
			off = 0;
			m_indexRingGeneration++;
		}
		m_indexRingPos = off + aligned;
		a.mem = m_indexMirror.mirror.data() + off;
		a.rendererInternal = (void*)(uintptr_t)off;
		m_pendingIndexOff = off;
		m_pendingIndexSize = aligned;
		return a;
	}
	void indexData_releaseIndexMemory(IndexAllocation& allocation) override
	{
	}
	void indexData_uploadIndexMemory(IndexAllocation& allocation) override
	{
		uint32 off = (uint32)(uintptr_t)allocation.rendererInternal;
		if (off == m_pendingIndexOff && m_pendingIndexSize > 0)
		{
			m_indexMirror.dirtyBegin = std::min(m_indexMirror.dirtyBegin, off);
			m_indexMirror.dirtyEnd = std::max(m_indexMirror.dirtyEnd, off + m_pendingIndexSize);
			m_pendingIndexSize = 0;
		}
	}
	uint32 GetIndexOffset(IndexAllocation& allocation)
	{
		return (uint32)(uintptr_t)allocation.rendererInternal;
	}

	// ---------------------------------------------------------------- WebGPU Occlusion Queries
	static constexpr uint32 OCC_BATCH_CAP = 512;
	std::vector<WebGPUOccBatch*> m_occAllBatches;
	std::vector<WebGPUOccBatch*> m_occFreeBatches;
	std::vector<WebGPUOccBatch*> m_occSubmittedBatches;
	WebGPUOccBatch* m_curOccBatch = nullptr;
	WebGPUOccBatch* m_passOccBatch = nullptr;
	WebGPUQuery* m_activeOccQuery = nullptr;
	bool m_occOpenInPass = false;

	WebGPUOccBatch* AcquireCurOccBatch()
	{
		if (!m_device)
			return nullptr;
		if (m_curOccBatch && m_curOccBatch->used < OCC_BATCH_CAP)
			return m_curOccBatch;
		if (m_curOccBatch && m_curOccBatch->used >= OCC_BATCH_CAP)
			Submit(); // resolves m_curOccBatch and sets m_curOccBatch = nullptr
		if (!m_occFreeBatches.empty())
		{
			m_curOccBatch = m_occFreeBatches.back();
			m_occFreeBatches.pop_back();
			m_curOccBatch->used = 0;
			m_curOccBatch->submitted = false;
			m_curOccBatch->mapping = false;
			m_curOccBatch->mapOk = false;
			m_curOccBatch->ready = false;
			m_curOccBatch->failed = false;
			m_curOccBatch->results.clear();
			return m_curOccBatch;
		}
		auto* b = new WebGPUOccBatch();
		WGPUQuerySetDescriptor qsd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
		qsd.type = WGPUQueryType_Occlusion;
		qsd.count = OCC_BATCH_CAP;
		b->querySet = wgpuDeviceCreateQuerySet(m_device, &qsd);
		b->resolveBuf = CreateBuffer(OCC_BATCH_CAP * sizeof(uint64), WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc, "occResolve");
		b->readBuf = CreateBuffer(OCC_BATCH_CAP * sizeof(uint64), WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead, "occRead");
		m_occAllBatches.push_back(b);
		m_curOccBatch = b;
		return b;
	}

	void OccBeginInCurrentPass(WebGPUQuery* q)
	{
		if (!q || !HasPass() || !m_passOccBatch || m_occOpenInPass)
			return;
		if (m_passOccBatch->used >= OCC_BATCH_CAP)
		{
			// Batch filled mid-pass: close pass & submit so next draw starts a fresh batch
			EndPass();
			Submit();
			return;
		}
		uint32 slot = m_passOccBatch->used++;
		EnsurePassCmdSpace(2);
		m_passCmdBuf[m_passCmdCount++] = 11u;
		m_passCmdBuf[m_passCmdCount++] = slot;
		m_occOpenInPass = true;
		m_passOccBatch->refCount++;
		q->spans.push_back({m_passOccBatch, slot});
	}

	void OccEndInCurrentPass()
	{
		if (!HasPass() || !m_occOpenInPass)
			return;
		EnsurePassCmdSpace(1);
		m_passCmdBuf[m_passCmdCount++] = 12u;
		m_occOpenInPass = false;
	}

	void ResolveCurOccBatch()
	{
		if (!m_curOccBatch || m_curOccBatch->used == 0 || !m_encoder)
			return;
		WebGPUOccBatch* b = m_curOccBatch;
		m_curOccBatch = nullptr;
		wgpuCommandEncoderResolveQuerySet(m_encoder, b->querySet, 0, b->used, b->resolveBuf, 0);
		wgpuCommandEncoderCopyBufferToBuffer(m_encoder, b->resolveBuf, 0, b->readBuf, 0, (uint64)b->used * sizeof(uint64));
		b->submitted = true;
		m_occSubmittedBatches.push_back(b);
	}

	void MapSubmittedOccBatches()
	{
		for (WebGPUOccBatch* b : m_occSubmittedBatches)
		{
			if (b->mapping || b->ready)
				continue;
			b->mapOk = false;
			WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
			cb.mode = WGPUCallbackMode_WaitAnyOnly;
			cb.callback = [](WGPUMapAsyncStatus st, WGPUStringView, void* ud, void*) {
				*(bool*)ud = (st == WGPUMapAsyncStatus_Success);
			};
			cb.userdata1 = &b->mapOk;
			b->future = wgpuBufferMapAsync(b->readBuf, WGPUMapMode_Read, 0, (size_t)b->used * sizeof(uint64), cb);
			b->mapping = true;
		}
	}

	void PollOccBatches(uint64 timeoutNs)
	{
		if (!m_instance)
			return;
		for (size_t i = 0; i < m_occSubmittedBatches.size();)
		{
			WebGPUOccBatch* b = m_occSubmittedBatches[i];
			if (b->mapping)
			{
				WGPUFutureWaitInfo wi = {b->future, false};
				wgpuInstanceWaitAny(m_instance, 1, &wi, timeoutNs);
				if (wi.completed)
				{
					b->mapping = false;
					if (b->mapOk)
					{
						const uint64* p = (const uint64*)wgpuBufferGetConstMappedRange(b->readBuf, 0, (size_t)b->used * sizeof(uint64));
						if (p)
							b->results.assign(p, p + b->used);
						else
							b->failed = true;
						wgpuBufferUnmap(b->readBuf);
					}
					else
						b->failed = true;
					b->ready = true;
				}
			}
			if (b->ready && b->refCount == 0)
			{
				m_occSubmittedBatches.erase(m_occSubmittedBatches.begin() + i);
				m_occFreeBatches.push_back(b);
				continue;
			}
			i++;
		}
	}

	void ReleaseOccBatches()
	{
		m_activeOccQuery = nullptr;
		m_occOpenInPass = false;
		m_curOccBatch = nullptr;
		m_passOccBatch = nullptr;
		m_occFreeBatches.clear();
		m_occSubmittedBatches.clear();
		for (WebGPUOccBatch* b : m_occAllBatches)
		{
			if (b->querySet)
				wgpuQuerySetRelease(b->querySet);
			if (b->resolveBuf)
			{
				wgpuBufferDestroy(b->resolveBuf);
				wgpuBufferRelease(b->resolveBuf);
			}
			if (b->readBuf)
			{
				wgpuBufferDestroy(b->readBuf);
				wgpuBufferRelease(b->readBuf);
			}
			delete b;
		}
		m_occAllBatches.clear();
	}

	LatteQueryObject* occlusionQuery_create() override { return new WebGPUQuery(); }
	void occlusionQuery_destroy(LatteQueryObject* queryObj) override { delete static_cast<WebGPUQuery*>(queryObj); }
	void occlusionQuery_flush() override
	{
		Submit();
		PollOccBatches(UINT64_MAX);
	}
	void occlusionQuery_updateState() override
	{
		PollOccBatches(0);
	}
};

// ------------------------------------------------------------------------------------ occlusion query impl

WebGPUQuery::~WebGPUQuery()
{
	if (s_wgr && s_wgr->m_activeOccQuery == this)
	{
		s_wgr->OccEndInCurrentPass();
		s_wgr->m_activeOccQuery = nullptr;
	}
	for (auto& sp : spans)
	{
		if (sp.batch && sp.batch->refCount > 0)
			sp.batch->refCount--;
	}
	spans.clear();
}

void WebGPUQuery::begin()
{
	if (!s_wgr)
		return;
	active = true;
	s_wgr->m_activeOccQuery = this;
	if (s_wgr->HasPass())
	{
		if (s_wgr->m_passOccBatch)
			s_wgr->OccBeginInCurrentPass(this);
		else
			s_wgr->EndPass(); // reopen pass on next draw with occlusionQuerySet attached
	}
}

void WebGPUQuery::end()
{
	active = false;
	if (!s_wgr)
		return;
	if (s_wgr->m_activeOccQuery == this)
	{
		s_wgr->OccEndInCurrentPass();
		s_wgr->m_activeOccQuery = nullptr;
	}
}

bool WebGPUQuery::getResult(uint64& numSamplesPassed)
{
	if (spans.empty())
	{
		numSamplesPassed = 0;
		return true;
	}
	uint64 sum = 0;
	for (auto& sp : spans)
	{
		if (!sp.batch)
			continue;
		if (!sp.batch->ready)
			return false;
		if (sp.batch->failed || sp.slot >= sp.batch->results.size())
			sum += 1;
		else
			sum += sp.batch->results[sp.slot];
	}
	numSamplesPassed = sum;
	return true;
}

// ------------------------------------------------------------------------------------ texture impl

WebGPUTexture::~WebGPUTexture()
{
	if (s_wgr)
		s_wgr->DropFeedbackCopy(this);
	else if (feedbackTex)
	{
		wgpuTextureDestroy(feedbackTex);
		wgpuTextureRelease(feedbackTex);
		feedbackTex = nullptr;
	}
	for (auto& it : copies1D)
	{
		if (s_wgr)
			s_wgr->DeferDestroyTexture(it.second.tex);
		else if (it.second.tex)
		{
			wgpuTextureDestroy(it.second.tex);
			wgpuTextureRelease(it.second.tex);
		}
	}
	// Defer wgpuTextureDestroy until right after wgpuQueueSubmit so Dawn frees D3D12 VRAM immediately
	// once the in-flight submit finishes instead of waiting for V8 GC on a busy worker.
	if (tex)
	{
		uint64 texBytes = EstimateTexBytes(hostWidth, hostHeight, hostDepthOrLayers, hostMipLevels, fi.blockSize, fi.bytesPerBlock);
		s_deadTexBytesSinceFlush += texBytes;
		if (s_liveTexCount > 0)
			s_liveTexCount--;
		s_liveTexBytes = s_liveTexBytes >= texBytes ? s_liveTexBytes - texBytes : 0;
		if (s_wgr)
			s_wgr->DeferDestroyTexture(tex);
		else
		{
			wgpuTextureDestroy(tex);
			wgpuTextureRelease(tex);
		}
	}
}

void WebGPUTexture::AllocateOnHost()
{
	if (!s_wgr || !s_wgr->m_device)
		return;
	if (fi.blockSize == 4 && !s_wgr->m_hasBC)
	{
		LogErr("BC textures not supported by this device");
		return;
	}
	WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
	td.format = fi.format;
	uint32 w = overwriteInfo.hasResolutionOverwrite ? (uint32)std::max(1, overwriteInfo.width) : std::max<uint32>(1, width);
	uint32 h = overwriteInfo.hasResolutionOverwrite ? (uint32)std::max(1, overwriteInfo.height) : std::max<uint32>(1, height);
	uint32 d = overwriteInfo.hasResolutionOverwrite ? (uint32)std::max(1, overwriteInfo.depth) : std::max<uint32>(1, depth);
	webMipSkip = 0;
	if (GetWebPerfConfig().halfResTextures.load(std::memory_order_relaxed) &&
		!fi.isDepth && !overwriteInfo.hasResolutionOverwrite && !webCreatedAsRT && !enableReadback &&
		dim != Latte::E_DIM::DIM_3D && dim != Latte::E_DIM::DIM_1D &&
		mipLevels >= 2 && (w & 1u) == 0 && (h & 1u) == 0 && std::max(w, h) >= 256 &&
		((fi.blockSize == 4 && (w >> 1) >= 4 && (h >> 1) >= 4) ||
		 (mipLevels >= 4 && std::max(w, h) >= 512 && fi.kind == FormatInfo::Kind::Float)))
	{
		webMipSkip = 1;
		w = std::max<uint32>(fi.blockSize, w >> 1);
		h = std::max<uint32>(fi.blockSize, h >> 1);
	}
	if (fi.blockSize == 4)
	{
		w = (w + 3) & ~3u;
		h = (h + 3) & ~3u;
	}
	td.size = {w, h, std::max<uint32>(1, d)};
	switch (dim)
	{
	case Latte::E_DIM::DIM_3D:
		hostDim = WGPUTextureDimension_3D;
		if (fi.blockSize == 4 && !s_wgr->m_hasBC3D)
		{
			// an invalid texture would invalidate every command buffer that samples it
			LogErr("3D BC texture needs texture-compression-bc-sliced-3d");
			return;
		}
		break;
	case Latte::E_DIM::DIM_1D:
		hostDim = WGPUTextureDimension_1D; // WebGPU 1D textures: single mip, single layer, not renderable
		break;
	default:
		hostDim = WGPUTextureDimension_2D;
		break;
	}
	td.dimension = hostDim;
	hostDepthOrLayers = td.size.depthOrArrayLayers;
	uint32 maxMips = 1;
	for (uint32 s = std::max(w, h); s > 1; s >>= 1)
		maxMips++;
	uint32 reqMips = (mipLevels > (sint32)webMipSkip) ? (uint32)(mipLevels - (sint32)webMipSkip) : 1u;
	td.mipLevelCount = std::clamp<uint32>(reqMips, 1, maxMips);
	if (hostDim == WGPUTextureDimension_1D)
	{
		td.size = {w, 1, 1};
		td.mipLevelCount = 1;
	}
	td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst | WGPUTextureUsage_CopySrc;
	if (fi.renderable && (hostDim == WGPUTextureDimension_2D || (hostDim == WGPUTextureDimension_3D && !fi.isDepth)))
		td.usage |= WGPUTextureUsage_RenderAttachment;
	WGPUTextureFormat altSrgb = (StripSrgb(fi.format) != fi.format) ? StripSrgb(fi.format) : AddSrgb(fi.format);
	WGPUTextureFormat viewFormats[2] = {fi.format, altSrgb};
	if (viewFormats[1] != viewFormats[0])
	{
		td.viewFormatCount = 2;
		td.viewFormats = viewFormats;
	}
	hostWidth = td.size.width;
	hostHeight = td.size.height;
	hostMipLevels = td.mipLevelCount;
	tex = wgpuDeviceCreateTexture(s_wgr->m_device, &td);
	if (tex)
	{
		s_liveTexCount++;
		s_liveTexBytes += EstimateTexBytes(hostWidth, hostHeight, hostDepthOrLayers, hostMipLevels, fi.blockSize, fi.bytesPerBlock);
	}
}

LatteTextureView* WebGPUTexture::CreateView(Latte::E_DIM dim, Latte::E_GX2SURFFMT format, sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount)
{
	return new WebGPUTextureView(this, dim, format, firstMip, mipCount, firstSlice, sliceCount);
}

WGPUTextureView WebGPUTextureView::GetSampleView(WGPUTextureViewDimension viewDim, uint32 swizzleWord, WGPUTexture altTex, uint64* outUid)
{
	auto* t = (WebGPUTexture*)baseTexture;
	if (!t->tex)
		return nullptr;
	uint32 sw = s_wgr->m_hasSwizzle ? (swizzleWord & 0x0FFF0000) : 0;
	const bool oldSwz = s_anyDebugActive.load(std::memory_order_relaxed) && (s_debugFlags & 32768) != 0; // debug: old behaviour (word4 == 0 treated as identity)
	uint64 key = ((uint64)viewDim << 32) | sw | (altTex ? (1ull << 62) : 0) | (oldSwz ? (1ull << 61) : 0);
	if (key == m_lastViewKey[0] && m_lastView[0])
	{
		m_lastViewLru = 1;
		if (outUid)
			*outUid = m_lastViewUid[0];
		return m_lastView[0];
	}
	if (key == m_lastViewKey[1] && m_lastView[1])
	{
		m_lastViewLru = 0;
		if (outUid)
			*outUid = m_lastViewUid[1];
		return m_lastView[1];
	}
	auto it = m_views.find(key);
	if (it != m_views.end())
	{
		uint8 slot = m_lastView[0] ? (m_lastView[1] ? m_lastViewLru : 1) : 0;
		m_lastViewKey[slot] = key;
		m_lastView[slot] = it->second.view;
		m_lastViewUid[slot] = it->second.uid;
		m_lastViewLru = slot ^ 1;
		if (outUid)
			*outUid = it->second.uid;
		return it->second.view;
	}
	WGPUTextureViewDescriptor vd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
	vd.format = t->fi.format;
	if (!t->fi.isDepth && format != t->format)
	{
		WGPUTextureFormat reqFmt = GetFormatInfo(format, false).format;
		if (StripSrgb(reqFmt) == StripSrgb(t->fi.format))
			vd.format = reqFmt;
	}
	uint32 adjFirstMip = (firstMip > (sint32)t->webMipSkip) ? (uint32)(firstMip - (sint32)t->webMipSkip) : 0u;
	vd.baseMipLevel = std::min<uint32>(adjFirstMip, 15);
	uint32 texMips = t->hostMipLevels;
	vd.baseMipLevel = std::min<uint32>(vd.baseMipLevel, texMips - 1);
	uint32 adjNumMip = (numMip > (sint32)t->webMipSkip && firstMip < (sint32)t->webMipSkip) ? (uint32)(numMip - ((sint32)t->webMipSkip - firstMip)) : (uint32)std::max(1, numMip);
	vd.mipLevelCount = std::clamp<uint32>(adjNumMip, 1, texMips - vd.baseMipLevel);
	uint32 layers = t->hostDim == WGPUTextureDimension_3D ? 1 : t->hostDepthOrLayers;
	vd.aspect = t->fi.isDepth ? WGPUTextureAspect_DepthOnly : WGPUTextureAspect_All;
	WGPUTextureViewDimension d = viewDim;
	// the view must have exactly the dimension the shader declares, otherwise the bind group is invalid
	bool compatible;
	const bool alt1D = altTex && wgpuTextureGetDimension(altTex) == WGPUTextureDimension_1D;
	if (alt1D)
	{
		compatible = d == WGPUTextureViewDimension_1D;
		vd.baseMipLevel = 0; // the copy holds just the viewed mip
		vd.mipLevelCount = 1;
	}
	else if (t->hostDim == WGPUTextureDimension_3D)
		compatible = d == WGPUTextureViewDimension_3D;
	else if (t->hostDim == WGPUTextureDimension_1D)
		compatible = d == WGPUTextureViewDimension_1D;
	else
		compatible = d != WGPUTextureViewDimension_3D && d != WGPUTextureViewDimension_1D;
	if (!compatible)
		return nullptr;
	vd.dimension = d;
	uint32 base = std::min<uint32>(firstSlice, layers - 1);
	switch (d)
	{
	case WGPUTextureViewDimension_2D:
		vd.baseArrayLayer = base;
		vd.arrayLayerCount = 1;
		break;
	case WGPUTextureViewDimension_2DArray:
		vd.baseArrayLayer = base;
		vd.arrayLayerCount = std::clamp<uint32>(numSlice, 1, layers - base);
		break;
	case WGPUTextureViewDimension_Cube:
		if (layers < 6)
			return nullptr;
		vd.baseArrayLayer = std::min<uint32>(base, layers - 6);
		vd.arrayLayerCount = 6;
		break;
	case WGPUTextureViewDimension_CubeArray:
		if (layers < 6)
			return nullptr;
		vd.baseArrayLayer = std::min<uint32>(base, layers - 6);
		vd.arrayLayerCount = std::max<uint32>(6u, (std::min<uint32>(numSlice, layers - vd.baseArrayLayer) / 6u) * 6u);
		break;
	default:
		vd.baseArrayLayer = 0;
		vd.arrayLayerCount = 1;
		break;
	}
	WGPUTextureComponentSwizzleDescriptor swz = WGPU_TEXTURE_COMPONENT_SWIZZLE_DESCRIPTOR_INIT;
	// note: sw == 0 is a real swizzle (all components read X), not "identity"; identity is 0x0688 << 16
	if (s_wgr->m_hasSwizzle && !(oldSwz && sw == 0))
	{
		static const WGPUComponentSwizzle tbl[8] = {WGPUComponentSwizzle_R, WGPUComponentSwizzle_G, WGPUComponentSwizzle_B, WGPUComponentSwizzle_A,
													WGPUComponentSwizzle_Zero, WGPUComponentSwizzle_One, WGPUComponentSwizzle_Zero, WGPUComponentSwizzle_Zero};
		// same per-format component remapping as Cemu's Vulkan backend (LatteTextureVk_AdjustTextureCompSel)
		const Latte::E_GX2SURFFMT viewFmt = format;
		auto adjust = [viewFmt](uint32 compSel) -> uint32 {
			using F = Latte::E_GX2SURFFMT;
			switch (viewFmt)
			{
			case F::R8_UNORM:
			case F::R8_SNORM:
			case F::BC4_UNORM:
			case F::BC4_SNORM:
				if (compSel >= 1 && compSel <= 3) compSel = 0; // single channel is replicated
				break;
			case F::A1_B5_G5_R5_UNORM: // components reversed (used by VC64, e.g. Ocarina of Time)
			case F::A2_B10_G10_R10_UNORM:
				if (compSel <= 3) compSel = 3 - compSel;
				break;
			case F::BC5_UNORM:
			case F::BC5_SNORM:
				if (compSel == 3) compSel = 1; // alpha reads green
				break;
			case F::X24_G8_UINT:
				if (compSel <= 3) compSel = 3;
				break;
			case F::R4_G4_UNORM:
				if (compSel == 0) compSel = 1;
				else if (compSel == 1) compSel = 0;
				break;
			default:
				break;
			}
			return compSel;
		};
		swz.swizzle.r = tbl[adjust((sw >> 16) & 7)];
		swz.swizzle.g = tbl[adjust((sw >> 19) & 7)];
		swz.swizzle.b = tbl[adjust((sw >> 22) & 7)];
		swz.swizzle.a = tbl[adjust((sw >> 25) & 7)];
		vd.nextInChain = &swz.chain;
	}
	WGPUTextureView v = wgpuTextureCreateView(altTex ? altTex : t->tex, &vd);
	uint64 uid = ++s_nextViewUid;
	m_views[key] = {v, uid};
	uint8 slot = m_lastView[0] ? (m_lastView[1] ? m_lastViewLru : 1) : 0;
	m_lastViewKey[slot] = key;
	m_lastView[slot] = v;
	m_lastViewUid[slot] = uid;
	m_lastViewLru = slot ^ 1;
	if (outUid)
		*outUid = uid;
	return v;
}

WGPUTextureView WebGPUTextureView::GetRenderTargetView()
{
	auto* t = (WebGPUTexture*)baseTexture;
	bool is3D = t->hostDim == WGPUTextureDimension_3D;
	if (is3D && (s_debugFlags & 512)) // debug: old behaviour (3D render targets unsupported)
		return nullptr;
	if (m_rtView)
		return m_rtView;
	if (!t->tex || !t->fi.renderable)
		return nullptr;
	if (t->hostDim != WGPUTextureDimension_2D && !(is3D && !t->fi.isDepth))
		return nullptr;
	WGPUTextureViewDescriptor vd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
	vd.format = t->fi.format;
	if (!t->fi.isDepth && format != t->format)
	{
		WGPUTextureFormat reqFmt = GetFormatInfo(format, false).format;
		if (StripSrgb(reqFmt) == StripSrgb(t->fi.format))
			vd.format = reqFmt;
	}
	uint32 texMips = wgpuTextureGetMipLevelCount(t->tex);
	vd.baseMipLevel = std::min<uint32>(firstMip, texMips - 1);
	vd.mipLevelCount = 1;
	if (is3D)
	{
		// 3D textures are rendered through a 3D view, the slice is selected with the attachment's depthSlice
		vd.dimension = WGPUTextureViewDimension_3D;
		vd.baseArrayLayer = 0;
		vd.arrayLayerCount = 1;
		m_rtDepthSlice = std::min<uint32>(firstSlice, std::max<uint32>(1, t->hostDepthOrLayers >> vd.baseMipLevel) - 1);
	}
	else
	{
		vd.dimension = WGPUTextureViewDimension_2D;
		vd.baseArrayLayer = std::min<uint32>(firstSlice, t->hostDepthOrLayers - 1);
		vd.arrayLayerCount = 1;
	}
	m_rtView = wgpuTextureCreateView(t->tex, &vd);
	return m_rtView;
}

// ------------------------------------------------------------------------------------ texture readback
std::atomic<uint32> g_rbStarted{0}, g_rbCollected{0}, g_rbOk{0}, g_rbSkipped{0};

WebGPUReadback::WebGPUReadback(LatteTextureView* view) : LatteTextureReadbackInfo(view, view->firstMip)
{
	m_rowPitch = GetReadbackRowPitch(view);
	m_image_size = GetReadbackImageSize(view, m_rowPitch);
	m_data.resize(std::max<uint32>(m_image_size, 4), 0);
}

WebGPUReadback::~WebGPUReadback()
{
	if (auto it = std::find(g_rbPendingMap.begin(), g_rbPendingMap.end(), this); it != g_rbPendingMap.end())
		g_rbPendingMap.erase(it);
	if (m_buf)
	{
		if (m_mapOk)
			wgpuBufferUnmap(m_buf);
		if (s_wgr && m_serial == s_wgr->m_submitSerial)
			s_wgr->DeferDestroyBuffer(m_buf);
		else
		{
			wgpuBufferDestroy(m_buf);
			wgpuBufferRelease(m_buf);
		}
		m_buf = nullptr;
	}
}

void WebGPUReadback::StartTransfer()
{
	auto* r = s_wgr;
	auto* t = (WebGPUTexture*)m_textureView->baseTexture;
	m_textureView = nullptr;
	if (!r || !t->tex || m_image_size == 0)
	{
		g_rbSkipped++;
		return;
	}
	if (t->fi.isDepth && t->fi.format != WGPUTextureFormat_Depth32Float && t->fi.format != WGPUTextureFormat_Depth16Unorm)
	{
		g_rbSkipped++;
		return;
	}
	uint32 texMips = t->hostMipLevels;
	uint32 mip = std::min<uint32>(m_firstMip, texMips - 1);
	uint32 w = std::max<uint32>(1, t->hostWidth >> mip);
	uint32 h = (t->hostDim == WGPUTextureDimension_1D) ? 1u : std::max<uint32>(1, t->hostHeight >> mip);
	uint32 bs = t->fi.blockSize;
	uint32 bw = (w + bs - 1) / bs, bh = (h + bs - 1) / bs;
	using F = Latte::E_GX2SURFFMT;
	const bool is16BitRepack = (t->fi.format == WGPUTextureFormat_RGBA8Unorm) &&
		(hostTextureCopy.format == F::R5_G6_B5_UNORM || hostTextureCopy.format == F::R4_G4_B4_A4_UNORM ||
		 hostTextureCopy.format == F::R5_G5_B5_A1_UNORM || hostTextureCopy.format == F::A1_B5_G5_R5_UNORM);
	uint32 hostRowBytes = bw * t->fi.bytesPerBlock;
	if (!is16BitRepack && hostRowBytes != m_rowPitch)
	{
		g_rbSkipped++;
		return; // host format layout differs from the guest format, leave zeros
	}
	g_rbStarted++;
	m_rows = std::min<uint32>(bh, m_image_size / m_rowPitch);
	m_bufRowPitch = AlignUp(hostRowBytes, 256);
	uint64 needSize = (uint64)m_bufRowPitch * bh;
	m_buf = r->AcquireReadbackBuffer(needSize, m_bufCap);
	r->EndPass();
	WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
	src.texture = t->tex;
	src.mipLevel = mip;
	uint32 maxSlice = (t->hostDim == WGPUTextureDimension_3D) ? std::max<uint32>(1, t->hostDepthOrLayers >> mip) : t->hostDepthOrLayers;
	src.origin = {0, 0, (t->hostDim == WGPUTextureDimension_1D) ? 0u : (uint32)std::min<sint32>(m_firstSlice, (sint32)maxSlice - 1)};
	if (t->fi.isDepth)
		src.aspect = WGPUTextureAspect_DepthOnly;
	WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
	dst.buffer = m_buf;
	dst.layout.bytesPerRow = m_bufRowPitch;
	dst.layout.rowsPerImage = bh;
	WGPUExtent3D ext = {bw * bs, bh * bs, 1};
	wgpuCommandEncoderCopyTextureToBuffer(r->Encoder(), &src, &dst, &ext);
	m_serial = r->m_submitSerial;
	m_active = true;
	g_rbPendingMap.push_back(this);
	static int s_logged = 0;
	if (s_logged++ < 20)
		printf("[WebGPU] readback %08x %ux%u fmt %04x\n", hostTextureCopy.physAddress, w, h, (uint32)hostTextureCopy.format);
}

void WebGPUReadback::RequestMap()
{
	if (m_mapRequested)
		return;
	WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
	cb.mode = WGPUCallbackMode_WaitAnyOnly;
	cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void* ud, void*) { *(bool*)ud = status == WGPUMapAsyncStatus_Success; };
	cb.userdata1 = &m_mapOk;
	m_future = wgpuBufferMapAsync(m_buf, WGPUMapMode_Read, 0, WGPU_WHOLE_MAP_SIZE, cb);
	m_mapRequested = true;
}

void WebGPUReadback::Collect()
{
	m_active = false;
	g_rbCollected++;
	if (!m_mapOk)
		return;
	g_rbOk++;
	const uint8* p = (const uint8*)wgpuBufferGetConstMappedRange(m_buf, 0, WGPU_WHOLE_MAP_SIZE);
	if (p)
	{
		using F = Latte::E_GX2SURFFMT;
		const auto gfmt = hostTextureCopy.format;
		if (gfmt == F::R5_G6_B5_UNORM || gfmt == F::R4_G4_B4_A4_UNORM || gfmt == F::R5_G5_B5_A1_UNORM || gfmt == F::A1_B5_G5_R5_UNORM)
		{
			uint32 cols = m_rowPitch / 2;
			for (uint32 y = 0; y < m_rows; y++)
			{
				const uint8* srcRow = p + (size_t)y * m_bufRowPitch;
				uint16* dstRow = (uint16*)(m_data.data() + (size_t)y * m_rowPitch);
				for (uint32 x = 0; x < cols; x++)
				{
					uint8 r = srcRow[x * 4 + 0], g = srcRow[x * 4 + 1], b = srcRow[x * 4 + 2], a = srcRow[x * 4 + 3];
					uint16 v = 0;
					if (gfmt == F::R5_G6_B5_UNORM)
						v = (uint16)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
					else if (gfmt == F::R4_G4_B4_A4_UNORM)
						v = (uint16)(((r >> 4) << 12) | ((g >> 4) << 8) | ((b >> 4) << 4) | (a >> 4));
					else if (gfmt == F::R5_G5_B5_A1_UNORM)
						v = (uint16)(((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | (a >> 7));
					else
						v = (uint16)(((a >> 7) << 15) | ((b >> 3) << 10) | ((g >> 3) << 5) | (r >> 3));
					dstRow[x] = v;
				}
			}
		}
		else
		{
			for (uint32 y = 0; y < m_rows; y++)
				memcpy(m_data.data() + (size_t)y * m_rowPitch, p + (size_t)y * m_bufRowPitch, m_rowPitch);
		}
	}
	wgpuBufferUnmap(m_buf);
	m_mapOk = false;
	if (s_wgr)
	{
		s_wgr->ReleaseReadbackBuffer(m_buf, m_bufCap);
		m_buf = nullptr;
		m_bufCap = 0;
	}
}

bool WebGPUReadback::IsFinished()
{
	if (!m_active)
		return true;
	if (!m_mapRequested)
	{
		if (s_wgr->m_submitSerial == m_serial)
			return false; // copy not submitted yet
		RequestMap();
	}
	WGPUFutureWaitInfo wi = {m_future, false};
	wgpuInstanceWaitAny(s_wgr->m_instance, 1, &wi, 0);
	if (!wi.completed)
		return false;
	Collect();
	return true;
}

void WebGPUReadback::ForceFinish()
{
	if (!m_active)
		return;
	if (!m_mapRequested)
	{
		if (s_wgr->m_submitSerial == m_serial)
			s_wgr->Submit();
		RequestMap();
	}
	WGPUFutureWaitInfo wi = {m_future, false};
	double t0 = emscripten_get_now();
	wgpuInstanceWaitAny(s_wgr->m_instance, 1, &wi, UINT64_MAX);
	s_wgr->m_tReadbackWait += emscripten_get_now() - t0;
	s_wgr->m_readbackForced++;
	Collect();
}

// ------------------------------------------------------------------------------------ entry points

void WebCreateWebGPURenderer()
{
	g_renderer = std::make_unique<WebGPURenderer>();
}

uint64 WebGetWebGPURendererStats(uint64& draws)
{
	if (!s_wgr)
		return 0;
	draws = s_wgr->m_submittedDraws;
	return s_wgr->m_swapCount;
}

extern "C" EMSCRIPTEN_KEEPALIVE const char* cemu_web_get_gpu_name()
{
	static std::string s_name;
	if (s_wgr)
		s_name = s_wgr->GetDeviceName();
	else
		s_name = "WebGPU";
	return s_name.c_str();
}
