// Headless renderer: accepts every command, draws nothing.
// Used to bring up the CPU / OS emulation on the web before the WebGPU backend exists.
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "Cafe/HW/Latte/Core/LatteTextureView.h"
#include "Cafe/HW/Latte/Core/LatteTextureLoader.h"
#include "Cafe/HW/Latte/Core/LatteCachedFBO.h"
#include "Cafe/HW/Latte/Core/LatteQueryObject.h"
#include "Cafe/HW/Latte/Core/LatteTextureReadbackInfo.h"
#include "Cafe/HW/Latte/Renderer/RendererShader.h"

void LatteSHRC_UpdateActiveShaders();

namespace
{
	class NullTextureView : public LatteTextureView
	{
	public:
		NullTextureView(LatteTexture* texture, Latte::E_DIM dim, Latte::E_GX2SURFFMT format, sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount)
			: LatteTextureView(texture, firstMip, mipCount, firstSlice, sliceCount, dim, format) {}
	};

	class NullTexture : public LatteTexture
	{
	public:
		using LatteTexture::LatteTexture;
		void AllocateOnHost() override {}
		LatteTextureView* CreateView(Latte::E_DIM dim, Latte::E_GX2SURFFMT format, sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount) override
		{
			return new NullTextureView(this, dim, format, firstMip, mipCount, firstSlice, sliceCount);
		}
	};

	class NullFBO : public LatteCachedFBO
	{
	public:
		NullFBO(uint64 key) : LatteCachedFBO(key) {}
	};

	class NullShader : public RendererShader
	{
	public:
		NullShader(ShaderType type, uint64 baseHash, uint64 auxHash, bool isGfxPack)
			: RendererShader(type, baseHash, auxHash, true, isGfxPack) {}
		void PreponeCompilation(bool isRenderThread) override {}
		bool IsCompiled() override { return true; }
		bool WaitForCompiled() override { return true; }
	};

	class NullQuery : public LatteQueryObject
	{
	public:
		bool getResult(uint64& numSamplesPassed) override { numSamplesPassed = 1; return true; }
		void begin() override {}
		void end() override {}
	};

	class NullReadback : public LatteTextureReadbackInfo
	{
	public:
		NullReadback(LatteTextureView* view) : LatteTextureReadbackInfo(view)
		{
			m_data.resize(std::max<uint32>(m_image_size, 4), 0);
		}
		void StartTransfer() override {}
		bool IsFinished() override { return true; }
		uint8* GetData() override { return m_data.data(); }
	private:
		std::vector<uint8> m_data;
	};
} // namespace

class NullRenderer : public Renderer
{
public:
	NullRenderer() : Renderer(RendererAPI::Vulkan) { m_selectedDeviceName = "Null (headless)"; }

	bool IsPadWindowActive() override { return false; }
	void ClearColorbuffer(bool padView) override {}
	void DrawEmptyFrame(bool mainWindow) override {}
	void SwapBuffers(bool swapTV, bool swapDRC) override { m_swapCount++; }
	void DrawBackbufferQuad(LatteTextureView* texView, RendererOutputShader* shader, bool useLinearTexFilter, sint32 imageX, sint32 imageY, sint32 imageWidth, sint32 imageHeight, bool padView, bool clearBackground) override {}
	bool BeginFrame(bool mainWindow) override { return true; }
	void Flush(bool waitIdle) override {}
	void NotifyLatteCommandProcessorIdle() override {}
	bool ImguiBegin(bool mainWindow) override { return false; }
	void ImguiEnd() override {}
	ImTextureID GenerateTexture(const std::vector<uint8>& data, const Vector2i& size) override { return nullptr; }
	void DeleteTexture(ImTextureID id) override {}
	void DeleteFontTextures() override {}
	void AppendOverlayDebugInfo() override {}

	void renderTarget_setViewport(float x, float y, float width, float height, float nearZ, float farZ, bool halfZ) override {}
	void renderTarget_setScissor(sint32 scissorX, sint32 scissorY, sint32 scissorWidth, sint32 scissorHeight) override {}
	LatteCachedFBO* rendertarget_createCachedFBO(uint64 key) override { return new NullFBO(key); }
	void rendertarget_deleteCachedFBO(LatteCachedFBO* fbo) override {} // deleted by LatteMRT::DeleteCachedFBO
	void rendertarget_bindFramebufferObject(LatteCachedFBO* cfbo) override {}

	void* texture_acquireTextureUploadBuffer(uint32 size) override
	{
		if (m_uploadBuffer.size() < size)
			m_uploadBuffer.resize(size);
		return m_uploadBuffer.data();
	}
	void texture_releaseTextureUploadBuffer(uint8* mem) override {}
	TextureDecoder* texture_chooseDecodedFormat(Latte::E_GX2SURFFMT format, bool isDepth, Latte::E_DIM dim, uint32 width, uint32 height) override
	{
		return TextureDecoder_NullData64::getInstance();
	}
	void texture_clearSlice(LatteTexture* hostTexture, sint32 sliceIndex, sint32 mipIndex) override {}
	void texture_loadSlice(LatteTexture* hostTexture, sint32 width, sint32 height, sint32 depth, void* pixelData, sint32 sliceIndex, sint32 mipIndex, uint32 compressedImageSize) override {}
	void texture_clearColorSlice(LatteTexture* hostTexture, sint32 sliceIndex, sint32 mipIndex, float r, float g, float b, float a) override {}
	void texture_clearDepthSlice(LatteTexture* hostTexture, uint32 sliceIndex, sint32 mipIndex, bool clearDepth, bool clearStencil, float depthValue, uint32 stencilValue) override {}
	LatteTexture* texture_createTextureEx(Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels, uint32 swizzle, Latte::E_HWTILEMODE tileMode, bool isDepth) override
	{
		return new NullTexture(dim, physAddress, physMipAddress, format, width, height, depth, pitch, mipLevels, swizzle, tileMode, isDepth);
	}
	void texture_setLatteTexture(LatteTextureView* textureView, uint32 textureUnit) override {}
	void texture_copyImageSubData(LatteTexture* src, sint32 srcMip, sint32 effectiveSrcX, sint32 effectiveSrcY, sint32 srcSlice, LatteTexture* dst, sint32 dstMip, sint32 effectiveDstX, sint32 effectiveDstY, sint32 dstSlice, sint32 effectiveCopyWidth, sint32 effectiveCopyHeight, sint32 srcDepth) override {}
	LatteTextureReadbackInfo* texture_createReadback(LatteTextureView* textureView) override { return new NullReadback(textureView); }
	void surfaceCopy_copySurfaceWithFormatConversion(LatteTexture* sourceTexture, sint32 srcMip, sint32 srcSlice, LatteTexture* destinationTexture, sint32 dstMip, sint32 dstSlice, sint32 width, sint32 height) override {}

	void bufferCache_init(const sint32 bufferSize) override {}
	void bufferCache_upload(uint8* buffer, sint32 size, uint32 bufferOffset) override {}
	void bufferCache_copy(uint32 srcOffset, uint32 dstOffset, uint32 size) override {}
	void bufferCache_copyStreamoutToMainBuffer(uint32 srcOffset, uint32 dstOffset, uint32 size) override {}
	void buffer_bindVertexBuffers(std::span<BindBufferParam> bindings) override {}
	void buffer_bindUniformBuffer(LatteConst::ShaderType shaderType, uint32 bufferIndex, uint32 offset, uint32 size) override {}

	RendererShader* shader_create(RendererShader::ShaderType type, uint64 baseHash, uint64 auxHash, const std::string& source, bool compileAsync, bool isGfxPackSource) override
	{
		if (const char* dumpDir = getenv("CEMU_DUMP_SHADERS"))
		{
			const char* ext = type == RendererShader::ShaderType::kVertex ? "vs" : (type == RendererShader::ShaderType::kFragment ? "ps" : "gs");
			std::string p = fmt::format("{}/{:016x}_{:016x}.{}.glsl", dumpDir, baseHash, auxHash, ext);
			if (FILE* f = fopen(p.c_str(), "wb"))
			{
				fwrite(source.data(), 1, source.size(), f);
				fclose(f);
			}
		}
		return new NullShader(type, baseHash, auxHash, isGfxPackSource);
	}

	void streamout_setupXfbBuffer(uint32 bufferIndex, sint32 ringBufferOffset, uint32 rangeAddr, uint32 rangeSize) override {}
	void streamout_begin() override {}
	void streamout_rendererFinishDrawcall() override {}

	void draw_beginSequence() override
	{
		// only needed to exercise the shader decompiler (shader dumping / translation tests)
		if (getenv("CEMU_DUMP_SHADERS"))
			LatteSHRC_UpdateActiveShaders();
	}
	void draw_execute(uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType, const LatteDrawcallContext& drawcallContext) override { m_drawCount++; }
	void draw_endSequence() override {}

	IndexAllocation indexData_reserveIndexMemory(uint32 size) override
	{
		IndexAllocation a;
		a.mem = malloc(size);
		a.rendererInternal = a.mem;
		return a;
	}
	void indexData_releaseIndexMemory(IndexAllocation& allocation) override { free(allocation.mem); }
	void indexData_uploadIndexMemory(IndexAllocation& allocation) override {}

	LatteQueryObject* occlusionQuery_create() override { return new NullQuery(); }
	void occlusionQuery_destroy(LatteQueryObject* queryObj) override { delete queryObj; }
	void occlusionQuery_flush() override {}
	void occlusionQuery_updateState() override {}

	uint64 m_swapCount = 0;
	uint64 m_drawCount = 0;
private:
	std::vector<uint8> m_uploadBuffer;
};

void WebCreateNullRenderer()
{
	g_renderer = std::make_unique<NullRenderer>();
}

uint64 WebGetNullRendererStats(uint64& draws)
{
	auto* r = dynamic_cast<NullRenderer*>(g_renderer.get());
	if (!r)
		return 0;
	draws = r->m_drawCount;
	return r->m_swapCount;
}
