#pragma once
#include <atomic>
#include <cstdint>

struct WebPerfConfig
{
	std::atomic<int> renderScalePct{100};      // 100, 75 (540p), 67 (480p), 50 (360p)
	std::atomic<int> shadowScalePct{100};      // 100, 50, 25
	std::atomic<bool> halfResTextures{false};  // Skip mip 0 on non-RT mipmapped textures >= 256px (-75% VRAM/BW)
	std::atomic<bool> disableAniso{false};     // Clamp sampler maxAnisotropy to 1 (live)
	std::atomic<bool> disableStrictMul{false}; // Override accurateShaderMul -> false (next launch)
	std::atomic<bool> lowEndBlit{false};       // Force fast bilinear blit & cap canvas to 720p / 1x DPR (live)
	std::atomic<int> texCacheBudgetMB{0};      // 0 = unlimited; >0 triggers idle GPU texture eviction (live)
	std::atomic<bool> jitSimdPs{true};         // Wasm SIMD f64x2 Paired-Singles peephole (next launch)
	std::atomic<uint32_t> samplerConfigGen{0}; // Bumped when disableAniso toggles to invalidate sampler cache
};

inline WebPerfConfig& GetWebPerfConfig()
{
	static WebPerfConfig s_cfg;
	return s_cfg;
}
