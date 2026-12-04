// prototype: WebGPU on a pthread (JSPI for async), rendering to an OffscreenCanvas, yielding per frame
#include <emscripten.h>
#include <emscripten/html5.h>
#include <webgpu/webgpu.h>
#include <pthread.h>
#include <emscripten/threading.h>
#include <cstdio>
#include <cmath>
#include <atomic>

EM_ASYNC_JS(void, proto_yield_frame, (), {
  await new Promise(r => setTimeout(r, 0));
});

static WGPUInstance instance;
static WGPUAdapter adapter;
static WGPUDevice device;

static void* GpuThread(void*)
{
	printf("gpu thread start\n");
	WGPUInstanceDescriptor idesc{};
	WGPUInstanceFeatureName feats[] = {WGPUInstanceFeatureName_TimedWaitAny};
	idesc.requiredFeatureCount = 1;
	idesc.requiredFeatures = feats;
	instance = wgpuCreateInstance(&idesc);
	WGPURequestAdapterOptions aopt{};
	WGPURequestAdapterCallbackInfo acb{};
	acb.mode = WGPUCallbackMode_WaitAnyOnly;
	acb.callback = [](WGPURequestAdapterStatus s, WGPUAdapter a, WGPUStringView msg, void*, void*) { adapter = a; printf("adapter status %d\n", (int)s); };
	WGPUFuture f = wgpuInstanceRequestAdapter(instance, &aopt, acb);
	WGPUFutureWaitInfo wi{f, false};
	wgpuInstanceWaitAny(instance, 1, &wi, UINT64_MAX);
	WGPUDeviceDescriptor ddesc{};
	WGPURequestDeviceCallbackInfo dcb{};
	dcb.mode = WGPUCallbackMode_WaitAnyOnly;
	dcb.callback = [](WGPURequestDeviceStatus s, WGPUDevice d, WGPUStringView msg, void*, void*) { device = d; printf("device status %d\n", (int)s); };
	f = wgpuAdapterRequestDevice(adapter, &ddesc, dcb);
	wi = {f, false};
	wgpuInstanceWaitAny(instance, 1, &wi, UINT64_MAX);

	WGPUEmscriptenSurfaceSourceCanvasHTMLSelector canvasSrc{};
	canvasSrc.chain.sType = WGPUSType_EmscriptenSurfaceSourceCanvasHTMLSelector;
	canvasSrc.selector = {"#canvas", WGPU_STRLEN};
	WGPUSurfaceDescriptor sdesc{};
	sdesc.nextInChain = &canvasSrc.chain;
	WGPUSurface surface = wgpuInstanceCreateSurface(instance, &sdesc);
	WGPUSurfaceConfiguration cfg{};
	cfg.device = device;
	cfg.format = WGPUTextureFormat_BGRA8Unorm;
	cfg.usage = WGPUTextureUsage_RenderAttachment;
	cfg.width = 1280; cfg.height = 720;
	cfg.alphaMode = WGPUCompositeAlphaMode_Opaque;
	cfg.presentMode = WGPUPresentMode_Fifo;
	wgpuSurfaceConfigure(surface, &cfg);
	WGPUQueue queue = wgpuDeviceGetQueue(device);
	for (int frame = 0;; frame++)
	{
		WGPUSurfaceTexture st{};
		wgpuSurfaceGetCurrentTexture(surface, &st);
		WGPUTextureView view = wgpuTextureCreateView(st.texture, nullptr);
		WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);
		WGPURenderPassColorAttachment ca{};
		ca.view = view;
		ca.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
		ca.loadOp = WGPULoadOp_Clear;
		ca.storeOp = WGPUStoreOp_Store;
		ca.clearValue = {0.5 + 0.5 * sin(frame * 0.05), 0.2, 0.4, 1.0};
		WGPURenderPassDescriptor rp{};
		rp.colorAttachmentCount = 1;
		rp.colorAttachments = &ca;
		WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(enc, &rp);
		wgpuRenderPassEncoderEnd(pass);
		WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, nullptr);
		wgpuQueueSubmit(queue, 1, &cb);
		wgpuCommandBufferRelease(cb);
		wgpuRenderPassEncoderRelease(pass);
		wgpuCommandEncoderRelease(enc);
		wgpuTextureViewRelease(view);
		wgpuTextureRelease(st.texture);
		if (frame % 60 == 0) printf("frame %d\n", frame);
		proto_yield_frame();
	}
	return nullptr;
}

int main()
{
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	emscripten_pthread_attr_settransferredcanvases(&attr, "#canvas");
	pthread_t t;
	int rc = pthread_create(&t, &attr, GpuThread, nullptr);
	printf("pthread_create %d
", rc);
	printf("main done\n");
	return 0;
}
