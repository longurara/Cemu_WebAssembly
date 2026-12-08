// WebAudio output (TV + GamePad speaker + Portal speaker + BootSound) & real Microphone input (getUserMedia).
// Cemu's audio thread writes interleaved s16 PCM into lock-free ring buffers in shared wasm
// memory; AudioWorklets on the page (web/shell/audio.js) read/write directly from SharedArrayBuffer.
#include "audio/IAudioAPI.h"
#include "config/CemuConfig.h"
#include <emscripten.h>
#include <atomic>
#include <algorithm>
#include <cstring>
#include <cstdlib>

extern std::atomic<uint32> g_webPaused;
extern std::atomic_int32_t g_padVolume;

// Layout read by the output AudioWorklet (all fields 32-bit)
struct WebAudioRing
{
	uint32 capacityFrames;        // 0
	uint32 channels;              // 4
	uint32 sampleRate;            // 8
	std::atomic<uint32> writePos; // 12 frames written (monotonic, wraps at 2^32)
	std::atomic<uint32> readPos;  // 16 frames consumed by the worklet
	std::atomic<uint32> playing;  // 20
	std::atomic<uint32> volume;   // 24 0..100
	uint32 dataPtr;               // 28 sint16 interleaved samples
	std::atomic<uint32> targetFrames; // 32 latency target, worklet drops older samples beyond 2x this
	std::atomic<uint32> underruns;    // 36
};
static_assert(offsetof(WebAudioRing, dataPtr) == 28);
static_assert(offsetof(WebAudioRing, underruns) == 36);

// Layout written by the microphone capture AudioWorklet (32 kHz mono s16 PCM)
struct WebMicRing
{
	uint32 capacitySamples;       // 0  (8192 samples = 256 ms @ 32 kHz)
	uint32 sampleRate;            // 4  (32000)
	std::atomic<uint32> writePos; // 8  monotonic sample count written by JS
	std::atomic<uint32> readPos;  // 12 monotonic sample count consumed by Cemu
	std::atomic<uint32> active;   // 16 1 when browser mic stream is active
	std::atomic<uint32> requested;// 20 1 when guest game has MICOpen active
	std::atomic<uint32> volume;   // 24 0..200 (100 = unity gain)
	uint32 dataPtr;               // 28 sint16 mono samples
};
static_assert(offsetof(WebMicRing, dataPtr) == 28);

static constexpr uint32 kMaxChannels = 8;
static constexpr uint32 kMicCapacity = 8192;
static constexpr int kNumAudioRings = 4; // 0 = TV, 1 = GamePad, 2 = Portal, 3 = BootSound
static WebAudioRing s_rings[kNumAudioRings]{};
static WebMicRing s_micRing{};

static void EnsureMicRingAlloc()
{
	if (!s_micRing.dataPtr)
	{
		sint16* buf = (sint16*)calloc(kMicCapacity, sizeof(sint16));
		s_micRing.capacitySamples = kMicCapacity;
		s_micRing.sampleRate = 32000;
		s_micRing.volume = 100;
		s_micRing.dataPtr = (uint32)(uintptr_t)buf;
	}
}

extern "C" EMSCRIPTEN_KEEPALIVE WebAudioRing* cemu_web_audio_ring()
{
	return s_rings[0].dataPtr ? &s_rings[0] : nullptr;
}

extern "C" EMSCRIPTEN_KEEPALIVE WebAudioRing* cemu_web_pad_audio_ring()
{
	return s_rings[1].dataPtr ? &s_rings[1] : nullptr;
}

extern "C" EMSCRIPTEN_KEEPALIVE WebAudioRing* cemu_web_portal_audio_ring()
{
	return s_rings[2].dataPtr ? &s_rings[2] : nullptr;
}

extern "C" EMSCRIPTEN_KEEPALIVE WebAudioRing* cemu_web_bootsnd_audio_ring()
{
	return s_rings[3].dataPtr ? &s_rings[3] : nullptr;
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_volume(int volume)
{
	const uint32 v = (uint32)std::clamp(volume, 0, 100);
	s_rings[0].volume.store(v, std::memory_order_relaxed);
	s_rings[3].volume.store(v, std::memory_order_relaxed);
	GetConfig().tv_volume = (sint32)v;
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_pad_volume(int volume)
{
	const uint32 v = (uint32)std::clamp(volume, 0, 100);
	s_rings[1].volume.store(v, std::memory_order_relaxed);
	g_padVolume.store((sint32)v, std::memory_order_relaxed);
	GetConfig().pad_volume = (sint32)v;
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_portal_volume(int volume)
{
	const uint32 v = (uint32)std::clamp(volume, 0, 100);
	s_rings[2].volume.store(v, std::memory_order_relaxed);
	GetConfig().portal_volume = (sint32)v;
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_audio_delay(int blocks)
{
	uint32 b = (uint32)std::clamp(blocks, 1, (int)IAudioAPI::kBlockCount - 1);
	GetConfig().audio_delay = (sint32)b;
	{
		std::shared_lock _l(g_audioMutex);
		if (g_tvAudio) g_tvAudio->SetAudioDelayOverride(b);
		if (g_padAudio) g_padAudio->SetAudioDelayOverride(b);
		if (g_portalAudio) g_portalAudio->SetAudioDelayOverride(b);
	}
	for (int i = 0; i < kNumAudioRings; i++)
	{
		uint32 spb = s_rings[i].capacityFrames ? (s_rings[i].capacityFrames / IAudioAPI::kBlockCount) : 576;
		s_rings[i].targetFrames.store(spb * b, std::memory_order_relaxed);
	}
}

extern "C" EMSCRIPTEN_KEEPALIVE WebMicRing* cemu_web_mic_ring()
{
	EnsureMicRingAlloc();
	return &s_micRing;
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_mic_active(int active)
{
	EnsureMicRingAlloc();
	s_micRing.active.store(active ? 1u : 0u, std::memory_order_release);
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_mic_volume(int volume)
{
	EnsureMicRingAlloc();
	s_micRing.volume.store((uint32)std::clamp(volume, 0, 200), std::memory_order_relaxed);
}

extern "C" EMSCRIPTEN_KEEPALIVE int cemu_web_is_mic_requested()
{
	return s_micRing.requested.load(std::memory_order_relaxed) ? 1 : 0;
}

void WebMic_SetRequested(bool requested)
{
	s_micRing.requested.store(requested ? 1u : 0u, std::memory_order_relaxed);
}

bool WebMic_ConsumeSamples(sint16* dst, sint32 numSamples)
{
	if (!s_micRing.dataPtr || !s_micRing.active.load(std::memory_order_acquire))
		return false;
	const uint32 cap = s_micRing.capacitySamples;
	const uint32 w = s_micRing.writePos.load(std::memory_order_acquire);
	uint32 r = s_micRing.readPos.load(std::memory_order_relaxed);
	uint32 avail = w - r;
	if (avail > cap)
	{
		r = w - std::min<uint32>(cap / 2, (uint32)numSamples * 4);
		avail = w - r;
	}
	const sint16* src = (const sint16*)(uintptr_t)s_micRing.dataPtr;
	const float gain = (float)s_micRing.volume.load(std::memory_order_relaxed) / 100.0f;
	sint32 take = (sint32)std::min<uint32>(avail, (uint32)numSamples);
	for (sint32 i = 0; i < take; i++)
	{
		int v = (int)((float)src[(r + i) % cap] * gain);
		dst[i] = (sint16)std::clamp(v, -32768, 32767);
	}
	if (take < numSamples)
		memset(dst + take, 0, (size_t)(numSamples - take) * sizeof(sint16));
	s_micRing.readPos.store(r + (uint32)take, std::memory_order_release);
	return true;
}

class WebAudioAPI : public IAudioAPI
{
public:
	WebAudioAPI(int slot, uint32 samplerate, uint32 channels, uint32 samplesPerBlock, uint32 bitsPerSample)
		: IAudioAPI(samplerate, std::min(channels, kMaxChannels), samplesPerBlock, bitsPerSample),
		  m_slot(std::clamp(slot, 0, kNumAudioRings - 1)),
		  m_ring(s_rings[std::clamp(slot, 0, kNumAudioRings - 1)])
	{
		const uint32 capacity = samplesPerBlock * kBlockCount;
		if (!m_ring.dataPtr || m_ring.capacityFrames != capacity || m_ring.channels != m_channels)
		{
			// The ring stays allocated for the lifetime of the process (the worklet keeps a view on it)
			sint16* data = (sint16*)calloc((size_t)capacity * kMaxChannels, sizeof(sint16));
			m_ring.capacityFrames = capacity;
			m_ring.channels = m_channels;
			m_ring.dataPtr = (uint32)(uintptr_t)data;
		}
		m_ring.sampleRate = samplerate;
		m_ring.writePos.store(0, std::memory_order_relaxed);
		m_ring.readPos.store(0, std::memory_order_relaxed);
		uint32 delayBlocks = std::max<uint32>(GetAudioDelay(), 1);
		m_ring.targetFrames.store(samplesPerBlock * delayBlocks, std::memory_order_relaxed);
		if (m_ring.volume.load(std::memory_order_relaxed) == 0 && m_slot != 1)
			m_ring.volume.store(100, std::memory_order_relaxed);
		m_ring.playing.store(0, std::memory_order_relaxed);
	}

	~WebAudioAPI() override
	{
		m_ring.playing.store(0, std::memory_order_release);
	}

	AudioAPI GetType() const override { return Cubeb; }

	void SetVolume(sint32 volume) override
	{
		IAudioAPI::SetVolume(volume);
		const uint32 v = (uint32)std::clamp(volume, 0, 100);
		m_ring.volume.store(v, std::memory_order_relaxed);
		if (m_slot == 1)
			g_padVolume.store((sint32)v, std::memory_order_relaxed);
	}

	bool NeedAdditionalBlocks() const override
	{
		if (g_webPaused.load(std::memory_order_relaxed))
			return false;
		uint32 buffered = m_ring.writePos.load(std::memory_order_acquire) - m_ring.readPos.load(std::memory_order_acquire);
		return buffered < m_ring.targetFrames.load(std::memory_order_relaxed);
	}

	bool FeedBlock(sint16* data) override
	{
		if (g_webPaused.load(std::memory_order_relaxed))
			return false;
		const uint32 w = m_ring.writePos.load(std::memory_order_relaxed);
		const uint32 r = m_ring.readPos.load(std::memory_order_acquire);
		if (w - r + m_samplesPerBlock > m_ring.capacityFrames)
			return false;
		sint16* ring = (sint16*)(uintptr_t)m_ring.dataPtr;
		uint32 pos = w % m_ring.capacityFrames;
		uint32 first = std::min(m_samplesPerBlock, m_ring.capacityFrames - pos);
		memcpy(ring + (size_t)pos * m_channels, data, (size_t)first * m_channels * sizeof(sint16));
		if (first < m_samplesPerBlock)
			memcpy(ring, data + (size_t)first * m_channels, (size_t)(m_samplesPerBlock - first) * m_channels * sizeof(sint16));
		m_ring.writePos.store(w + m_samplesPerBlock, std::memory_order_release);
		return true;
	}

	bool Play() override
	{
		m_playing = true;
		m_ring.playing.store(1, std::memory_order_release);
		return true;
	}

	bool Stop() override
	{
		m_playing = false;
		m_ring.playing.store(0, std::memory_order_release);
		return true;
	}

private:
	int m_slot;
	WebAudioRing& m_ring;
};

std::unique_ptr<IAudioAPI> WebAudio_CreateDevice(int slot, sint32 samplerate, sint32 channels, sint32 samplesPerBlock, sint32 bitsPerSample)
{
	if (bitsPerSample != 16)
		return {};
	return std::make_unique<WebAudioAPI>(slot, samplerate, channels, samplesPerBlock, bitsPerSample);
}
