// WindowSystem for the web build: the "window" is an HTML canvas (or nothing in headless mode)
#include "interface/WindowSystem.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/OS/libs/swkbd/swkbd.h"
#include "Cafe/OS/libs/erreula/erreula.h"
#include "input/motion/MotionHandler.h"
#include "input/api/ControllerState.h"
#include "input/InputManager.h"
#include "WebPerfConfig.h"
#include <emscripten.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>

static WindowSystem::WindowInfo s_windowInfo;
static char s_webSwkbdBuf[16384];
static std::atomic<uint32> s_platformKeyMask{0};

static constexpr int kWebMotionPlayers = 8;

struct WebPlayerMotionState
{
	std::mutex mtx;
	WiiUMotionHandler handler;
	MotionSample sample{};
	bool active = false;
	double lastMs = 0.0;

	WiiUMotionHandler secondHandler;
	MotionSample secondSample{};
	bool secondActive = false;
	double secondLastMs = 0.0;

	float irX = 0.5f;
	float irY = 0.5f;
	float prevIrX = 0.5f;
	float prevIrY = 0.5f;
	bool irVisible = false;
	double irLastMs = 0.0;
};

static WebPlayerMotionState s_webMotion[kWebMotionPlayers];

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_player_motion(int player, float dt, float gx, float gy, float gz, float ax, float ay, float az)
{
	if (player < 0 || player >= kWebMotionPlayers)
		return;
	const float clampedDt = std::clamp(dt, 0.0005f, 0.2f);
	auto& st = s_webMotion[player];
	std::lock_guard<std::mutex> lk(st.mtx);
	st.handler.processMotionSample(clampedDt, gx, gy, gz, ax, ay, az);
	st.sample = st.handler.getMotionSample();
	st.active = true;
	st.lastMs = emscripten_get_now();
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_motion(float dt, float gx, float gy, float gz, float ax, float ay, float az)
{
	cemu_web_set_player_motion(0, dt, gx, gy, gz, ax, ay, az);
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_nunchuk_motion(int player, float dt, float gx, float gy, float gz, float ax, float ay, float az)
{
	if (player < 0 || player >= kWebMotionPlayers)
		return;
	const float clampedDt = std::clamp(dt, 0.0005f, 0.2f);
	auto& st = s_webMotion[player];
	std::lock_guard<std::mutex> lk(st.mtx);
	st.secondHandler.processMotionSample(clampedDt, gx, gy, gz, ax, ay, az);
	st.secondSample = st.secondHandler.getMotionSample();
	st.secondActive = true;
	st.secondLastMs = emscripten_get_now();
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_clear_motion()
{
	for (int i = 0; i < kWebMotionPlayers; i++)
	{
		std::lock_guard<std::mutex> lk(s_webMotion[i].mtx);
		s_webMotion[i].active = false;
		s_webMotion[i].secondActive = false;
	}
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_wpad_ir(int player, float normX, float normY, int visible)
{
	if (player < 0 || player >= kWebMotionPlayers)
		return;
	auto& st = s_webMotion[player];
	std::lock_guard<std::mutex> lk(st.mtx);
	st.prevIrX = st.irX;
	st.prevIrY = st.irY;
	st.irX = std::clamp(normX, 0.0f, 1.0f);
	st.irY = std::clamp(normY, 0.0f, 1.0f);
	st.irVisible = (visible != 0);
	st.irLastMs = emscripten_get_now();
}

bool WebMotion_GetSampleForPlayer(size_t player, MotionSample& outSample)
{
	int idx = (player < (size_t)kWebMotionPlayers) ? (int)player : 0;
	auto trySlot = [&](int s) -> bool {
		auto& st = s_webMotion[s];
		std::lock_guard<std::mutex> lk(st.mtx);
		if (!st.active)
			return false;
		if (emscripten_get_now() - st.lastMs > 1500.0)
		{
			st.active = false;
			return false;
		}
		outSample = st.sample;
		return true;
	};
	if (trySlot(idx))
		return true;
	if (idx != 0 && trySlot(0))
		return true;
	return false;
}

bool WebMotion_GetSample(MotionSample& outSample)
{
	return WebMotion_GetSampleForPlayer(0, outSample);
}

bool WebMotion_GetSecondSample(size_t player, MotionSample& outSample)
{
	if (player >= (size_t)kWebMotionPlayers)
		return false;
	auto& st = s_webMotion[player];
	std::lock_guard<std::mutex> lk(st.mtx);
	if (!st.secondActive)
		return false;
	if (emscripten_get_now() - st.secondLastMs > 1500.0)
	{
		st.secondActive = false;
		return false;
	}
	outSample = st.secondSample;
	return true;
}

bool WebWpad_GetIR(size_t player, float& x, float& y, float& prevX, float& prevY)
{
	int idx = (player < (size_t)kWebMotionPlayers) ? (int)player : 0;
	auto& st = s_webMotion[idx];
	std::lock_guard<std::mutex> lk(st.mtx);
	if (!st.irVisible)
		return false;
	if (emscripten_get_now() - st.irLastMs > 10000.0)
	{
		st.irVisible = false;
		return false;
	}
	x = st.irX;
	y = st.irY;
	prevX = st.prevIrX;
	prevY = st.prevIrY;
	st.prevIrX = st.irX;
	st.prevIrY = st.irY;
	return true;
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_ui_free(void* p)
{
	free(p);
}

extern "C" EMSCRIPTEN_KEEPALIVE char* cemu_web_swkbd_buf()
{
	return s_webSwkbdBuf;
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_swkbd_set_text(const char* utf8Text, int confirm)
{
	swkbd_webSetText(utf8Text, confirm != 0);
}

extern "C" EMSCRIPTEN_KEEPALIVE int cemu_web_swkbd_is_active()
{
	return swkbd_webIsActive() ? 1 : 0;
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_erreula_select(int buttonIndex)
{
	nn::erreula::webSelectButton(buttonIndex);
}

extern "C" EMSCRIPTEN_KEEPALIVE int cemu_web_erreula_is_active()
{
	return nn::erreula::webIsActive() ? 1 : 0;
}

void WebUI_NotifySwkbdAppear(const char* initUtf8, const char* infoUtf8, int maxLen, int keyboardOnly)
{
	char* sInit = strdup(initUtf8 ? initUtf8 : "");
	char* sInfo = strdup(infoUtf8 ? infoUtf8 : "");
	MAIN_THREAD_ASYNC_EM_ASM({
		try {
			if (typeof window !== 'undefined' && window.__cemuOnSwkbdAppear) {
				window.__cemuOnSwkbdAppear(UTF8ToString($0), UTF8ToString($1), $2, $3 !== 0);
			}
		} finally {
			_cemu_web_ui_free($0);
			_cemu_web_ui_free($1);
		}
	}, sInit, sInfo, maxLen, keyboardOnly);
}

void WebUI_NotifySwkbdDisappear()
{
	MAIN_THREAD_ASYNC_EM_ASM({
		if (typeof window !== 'undefined' && window.__cemuOnSwkbdDisappear) {
			window.__cemuOnSwkbdDisappear();
		}
	});
}

void WebUI_NotifyErrEulaAppear(int errorType, uint32 errorCode, const char* titleUtf8, const char* textUtf8, const char* btn1Utf8, const char* btn2Utf8)
{
	char* sTitle = strdup(titleUtf8 ? titleUtf8 : "");
	char* sText = strdup(textUtf8 ? textUtf8 : "");
	char* sBtn1 = strdup(btn1Utf8 ? btn1Utf8 : "");
	char* sBtn2 = strdup(btn2Utf8 ? btn2Utf8 : "");
	MAIN_THREAD_ASYNC_EM_ASM({
		try {
			if (typeof window !== 'undefined' && window.__cemuOnErrEulaAppear) {
				window.__cemuOnErrEulaAppear($0, $1 >>> 0, UTF8ToString($2), UTF8ToString($3), UTF8ToString($4), UTF8ToString($5));
			}
		} finally {
			_cemu_web_ui_free($2);
			_cemu_web_ui_free($3);
			_cemu_web_ui_free($4);
			_cemu_web_ui_free($5);
		}
	}, errorType, (int)errorCode, sTitle, sText, sBtn1, sBtn2);
}

void WebUI_NotifyErrEulaDisappear()
{
	MAIN_THREAD_ASYNC_EM_ASM({
		if (typeof window !== 'undefined' && window.__cemuOnErrEulaDisappear) {
			window.__cemuOnErrEulaDisappear();
		}
	});
}

void WebUI_PushNotification(const char* textUtf8, int durationMs)
{
	char* sText = strdup(textUtf8 ? textUtf8 : "");
	MAIN_THREAD_ASYNC_EM_ASM({
		try {
			if (typeof window !== 'undefined' && window.__cemuPushNotification) {
				window.__cemuPushNotification(UTF8ToString($0), $1);
			}
		} finally {
			_cemu_web_ui_free($0);
		}
	}, sText, durationMs);
}

void WebUI_NotifyBootProgress(const char* stageUtf8, int cur, int total)
{
	char* sStage = strdup(stageUtf8 ? stageUtf8 : "");
	MAIN_THREAD_ASYNC_EM_ASM({
		try {
			if (typeof window !== 'undefined' && window.__cemuOnBootProgress) {
				window.__cemuOnBootProgress(UTF8ToString($0), $1, $2);
			}
		} finally {
			_cemu_web_ui_free($0);
		}
	}, sStage, cur, total);
}

void WindowSystem::ShowErrorDialog(std::string_view message, std::string_view title, std::optional<ErrorCategory> errorCategory)
{
	fprintf(stderr, "[Cemu Error] %.*s: %.*s\n", (int)title.size(), title.data(), (int)message.size(), message.data());
	std::string tStr(title);
	std::string mStr(message);
	char* sTitle = strdup(tStr.c_str());
	char* sMsg = strdup(mStr.c_str());
	MAIN_THREAD_ASYNC_EM_ASM({
		try {
			if (typeof window !== 'undefined' && window.__cemuShowSystemError) {
				window.__cemuShowSystemError(UTF8ToString($0), UTF8ToString($1));
			}
		} finally {
			_cemu_web_ui_free($0);
			_cemu_web_ui_free($1);
		}
	}, sTitle, sMsg);
}

void WindowSystem::Create()
{
	s_windowInfo.app_active = true;
	s_windowInfo.width = 1280;
	s_windowInfo.height = 720;
	s_windowInfo.phys_width = 1280;
	s_windowInfo.phys_height = 720;
	s_windowInfo.dpi_scale = 1.0;
	s_windowInfo.pad_open = false;
	s_windowInfo.pad_width = 854;
	s_windowInfo.pad_height = 480;
	s_windowInfo.phys_pad_width = 854;
	s_windowInfo.phys_pad_height = 480;
	s_windowInfo.pad_dpi_scale = 1.0;
	s_windowInfo.is_fullscreen = false;
	s_windowInfo.debugger_focused = false;
}

WindowSystem::WindowInfo& WindowSystem::GetWindowInfo() { return s_windowInfo; }

void WindowSystem::UpdateWindowTitles(bool isIdle, bool isLoading, double fps)
{
	static double s_lastFps = -1.0;
	if (fps != s_lastFps)
	{
		s_lastFps = fps;
		printf("[Cemu] FPS: %.2f%s\n", fps, isLoading ? " (loading)" : "");
	}
}

void WindowSystem::GetWindowSize(int& w, int& h) { w = s_windowInfo.width; h = s_windowInfo.height; }
void WindowSystem::GetPadWindowSize(int& w, int& h) { w = s_windowInfo.pad_width; h = s_windowInfo.pad_height; }
void WindowSystem::GetWindowPhysSize(int& w, int& h)
{
	if (GetWebPerfConfig().lowEndBlit.load(std::memory_order_relaxed))
	{
		// Cap physical swapchain backing resolution to 1x DPR and <= 1280x720 on low-end / HiDPI Chromebooks
		int bw = std::min(s_windowInfo.width, s_windowInfo.phys_width);
		int bh = std::min(s_windowInfo.height, s_windowInfo.phys_height);
		if (bw > 1280 || bh > 720)
		{
			double s = std::min(1280.0 / (double)bw, 720.0 / (double)bh);
			bw = std::max(64, (int)std::lround(bw * s));
			bh = std::max(64, (int)std::lround(bh * s));
		}
		w = bw;
		h = bh;
		return;
	}
	w = s_windowInfo.phys_width;
	h = s_windowInfo.phys_height;
}
void WindowSystem::GetPadWindowPhysSize(int& w, int& h)
{
	if (GetWebPerfConfig().lowEndBlit.load(std::memory_order_relaxed))
	{
		int bw = std::min(s_windowInfo.pad_width, s_windowInfo.phys_pad_width);
		int bh = std::min(s_windowInfo.pad_height, s_windowInfo.phys_pad_height);
		if (bw > 854 || bh > 480)
		{
			double s = std::min(854.0 / (double)bw, 480.0 / (double)bh);
			bw = std::max(64, (int)std::lround(bw * s));
			bh = std::max(64, (int)std::lround(bh * s));
		}
		w = bw;
		h = bh;
		return;
	}
	w = s_windowInfo.phys_pad_width;
	h = s_windowInfo.phys_pad_height;
}
double WindowSystem::GetWindowDPIScale() { return s_windowInfo.dpi_scale; }
double WindowSystem::GetPadDPIScale() { return s_windowInfo.pad_dpi_scale; }
bool WindowSystem::IsPadWindowOpen() { return s_windowInfo.pad_open; }

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_pad_open(int open)
{
	s_windowInfo.pad_open = (open != 0);
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_window_size(int w, int h, float dpiScale)
{
	int cw = std::clamp(w, 64, 7680);
	int ch = std::clamp(h, 64, 4320);
	double d = std::clamp((double)dpiScale, 0.5, 4.0);
	s_windowInfo.width = cw;
	s_windowInfo.height = ch;
	s_windowInfo.phys_width = std::clamp((int)std::lround(cw * d), 64, 7680);
	s_windowInfo.phys_height = std::clamp((int)std::lround(ch * d), 64, 4320);
	s_windowInfo.dpi_scale = d;
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_pad_size(int w, int h, float dpiScale)
{
	int cw = std::clamp(w, 64, 3840);
	int ch = std::clamp(h, 64, 2160);
	double d = std::clamp((double)dpiScale, 0.5, 4.0);
	s_windowInfo.pad_width = cw;
	s_windowInfo.pad_height = ch;
	s_windowInfo.phys_pad_width = std::clamp((int)std::lround(cw * d), 64, 3840);
	s_windowInfo.phys_pad_height = std::clamp((int)std::lround(ch * d), 64, 2160);
	s_windowInfo.pad_dpi_scale = d;
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_fullscreen(int fs)
{
	s_windowInfo.is_fullscreen = (fs != 0);
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_platform_key(int keyCode, int down)
{
	if (keyCode < 0 || keyCode >= 32)
		return;
	uint32 bit = 1u << (uint32)keyCode;
	if (down)
		s_platformKeyMask.fetch_or(bit, std::memory_order_relaxed);
	else
		s_platformKeyMask.fetch_and(~bit, std::memory_order_relaxed);
}

bool WindowSystem::IsKeyDown(uint32 key) { return s_windowInfo.get_keystate(key); }
bool WindowSystem::IsKeyDown(PlatformKeyCodes key)
{
	uint32 idx = (uint32)key;
	if (idx >= 32)
		return false;
	return (s_platformKeyMask.load(std::memory_order_relaxed) & (1u << idx)) != 0;
}
std::string WindowSystem::GetKeyCodeName(uint32 key) { return fmt::format("key_{}", key); }
bool WindowSystem::InputConfigWindowHasFocus() { return false; }
void WindowSystem::NotifyGameLoaded() { printf("[Cemu] game loaded\n"); }
void WindowSystem::NotifyGameExited() { printf("[Cemu] game exited\n"); }
void WindowSystem::RefreshGameList()
{
	MAIN_THREAD_ASYNC_EM_ASM({
		if (typeof window !== 'undefined' && window.__cemuRefreshGameList) {
			window.__cemuRefreshGameList();
		}
	});
}
bool WindowSystem::IsFullScreen() { return s_windowInfo.is_fullscreen; }
void WindowSystem::CaptureInput(const ControllerState& currentState, const ControllerState& lastState)
{
	// Forward newly pressed buttons to browser shell for controller hotkeys if needed
	uint64 curMask = 0, lastMask = 0;
	for (uint32 id : currentState.buttons.GetButtonList())
		if (id < 64) curMask |= (1ull << id);
	for (uint32 id : lastState.buttons.GetButtonList())
		if (id < 64) lastMask |= (1ull << id);
	uint64 pressed = curMask & ~lastMask;
	if (pressed)
	{
		MAIN_THREAD_ASYNC_EM_ASM({
			if (typeof window !== 'undefined' && window.__cemuOnNativeButtonPress) {
				window.__cemuOnNativeButtonPress($0 >>> 0, $1 >>> 0);
			}
		}, (uint32)(pressed & 0xFFFFFFFFu), (uint32)(pressed >> 32));
	}
}
