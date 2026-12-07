// WebAudio output: Cemu's audio thread writes PCM blocks into a ring buffer in shared wasm memory,
// an AudioWorklet on the page (web/shell/app.js) reads it directly from the SharedArrayBuffer.
#include "audio/IAudioAPI.h"
#include <emscripten.h>
#include <atomic>

// layout is read by the worklet (all fields 32 bit)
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
	std::atomic<uint32> targetFrames; // 32 latency target, the worklet drops older samples beyond 2x this
	std::atomic<uint32> underruns;    // 36
};
static_assert(offsetof(WebAudioRing, dataPtr) == 28);
static_assert(offsetof(WebAudioRing, underruns) == 36);

static constexpr uint32 kMaxChannels = 8;
static WebAudioRing s_ring{};

extern "C" EMSCRIPTEN_KEEPALIVE WebAudioRing* cemu_web_audio_ring()
{
	return s_ring.dataPtr ? &s_ring : nullptr;
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_volume(int volume)
{
	s_ring.volume = (uint32)std::clamp(volume, 0, 100);
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_audio_delay(int blocks)
{
	uint32 b = (uint32)std::clamp(blocks, 1, (int)IAudioAPI::kBlockCount - 1);
	uint32 spb = s_ring.capacityFrames ? (s_ring.capacityFrames / IAudioAPI::kBlockCount) : 576;
	s_ring.targetFrames.store(spb * b, std::memory_order_relaxed);
}

class WebAudioAPI : public IAudioAPI
{
public:
	WebAudioAPI(uint32 samplerate, uint32 channels, uint32 samplesPerBlock, uint32 bitsPerSample)
		: IAudioAPI(samplerate, std::min(channels, kMaxChannels), samplesPerBlock, bitsPerSample)
	{
		const uint32 capacity = samplesPerBlock * kBlockCount;
		if (!s_ring.dataPtr || s_ring.capacityFrames != capacity || s_ring.channels != m_channels)
		{
			// the ring stays allocated for the lifetime of the process (the worklet keeps a view on it)
			sint16* data = (sint16*)calloc((size_t)capacity * kMaxChannels, sizeof(sint16));
			s_ring.capacityFrames = capacity;
			s_ring.channels = m_channels;
			s_ring.dataPtr = (uint32)(uintptr_t)data;
		}
		s_ring.sampleRate = samplerate;
		s_ring.writePos = 0;
		s_ring.readPos = 0;
		s_ring.targetFrames = samplesPerBlock * std::max<uint32>(GetAudioDelay(), 4);
		s_ring.playing = 0;
	}

	~WebAudioAPI() override
	{
		s_ring.playing = 0;
	}

	AudioAPI GetType() const override { return Cubeb; }

	void SetVolume(sint32 volume) override
	{
		IAudioAPI::SetVolume(volume);
		s_ring.volume = (uint32)std::clamp(volume, 0, 100);
	}

	bool NeedAdditionalBlocks() const override
	{
		uint32 buffered = s_ring.writePos.load(std::memory_order_acquire) - s_ring.readPos.load(std::memory_order_acquire);
		return buffered < s_ring.targetFrames.load(std::memory_order_relaxed);
	}

	bool FeedBlock(sint16* data) override
	{
		const uint32 w = s_ring.writePos.load(std::memory_order_relaxed);
		const uint32 r = s_ring.readPos.load(std::memory_order_acquire);
		if (w - r + m_samplesPerBlock > s_ring.capacityFrames)
			return false; // nobody is consuming (audio not started yet) or we are far ahead
		sint16* ring = (sint16*)(uintptr_t)s_ring.dataPtr;
		uint32 pos = w % s_ring.capacityFrames;
		uint32 first = std::min(m_samplesPerBlock, s_ring.capacityFrames - pos);
		memcpy(ring + (size_t)pos * m_channels, data, (size_t)first * m_channels * sizeof(sint16));
		if (first < m_samplesPerBlock)
			memcpy(ring, data + (size_t)first * m_channels, (size_t)(m_samplesPerBlock - first) * m_channels * sizeof(sint16));
		s_ring.writePos.store(w + m_samplesPerBlock, std::memory_order_release);
		return true;
	}

	bool Play() override
	{
		m_playing = true;
		s_ring.playing = 1;
		return true;
	}

	bool Stop() override
	{
		m_playing = false;
		s_ring.playing = 0;
		return true;
	}
};

std::unique_ptr<IAudioAPI> WebAudio_CreateDevice(sint32 samplerate, sint32 channels, sint32 samplesPerBlock, sint32 bitsPerSample)
{
	if (bitsPerSample != 16)
		return {};
	return std::make_unique<WebAudioAPI>(samplerate, channels, samplesPerBlock, bitsPerSample);
}
