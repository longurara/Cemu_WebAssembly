// WindowSystem for the web build: the "window" is an HTML canvas (or nothing in headless mode)
#include "interface/WindowSystem.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/OS/libs/swkbd/swkbd.h"
#include "Cafe/OS/libs/erreula/erreula.h"
#include "input/motion/MotionHandler.h"
#include <emscripten.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>

static WindowSystem::WindowInfo s_windowInfo;
static char s_webSwkbdBuf[16384];

static std::mutex s_webMotionMtx;
static WiiUMotionHandler s_webMotionHandler;
static MotionSample s_webMotionSample{};
static bool s_webMotionActive = false;
static double s_webMotionLastMs = 0.0;

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_motion(float dt, float gx, float gy, float gz, float ax, float ay, float az)
{
	const float clampedDt = std::clamp(dt, 0.0005f, 0.2f);
	std::lock_guard<std::mutex> lk(s_webMotionMtx);
	s_webMotionHandler.processMotionSample(clampedDt, gx, gy, gz, ax, ay, az);
	s_webMotionSample = s_webMotionHandler.getMotionSample();
	s_webMotionActive = true;
	s_webMotionLastMs = emscripten_get_now();
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_clear_motion()
{
	std::lock_guard<std::mutex> lk(s_webMotionMtx);
	s_webMotionActive = false;
}

bool WebMotion_GetSample(MotionSample& outSample)
{
	std::lock_guard<std::mutex> lk(s_webMotionMtx);
	if (!s_webMotionActive)
		return false;
	if (emscripten_get_now() - s_webMotionLastMs > 1500.0)
	{
		s_webMotionActive = false;
		return false;
	}
	outSample = s_webMotionSample;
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
void WindowSystem::GetWindowPhysSize(int& w, int& h) { w = s_windowInfo.phys_width; h = s_windowInfo.phys_height; }
void WindowSystem::GetPadWindowPhysSize(int& w, int& h) { w = s_windowInfo.phys_pad_width; h = s_windowInfo.phys_pad_height; }
double WindowSystem::GetWindowDPIScale() { return s_windowInfo.dpi_scale; }
double WindowSystem::GetPadDPIScale() { return s_windowInfo.pad_dpi_scale; }
bool WindowSystem::IsPadWindowOpen() { return s_windowInfo.pad_open; }
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_pad_open(int open)
{
	s_windowInfo.pad_open = (open != 0);
}
bool WindowSystem::IsKeyDown(uint32 key) { return s_windowInfo.get_keystate(key); }
bool WindowSystem::IsKeyDown(PlatformKeyCodes key) { return false; }
std::string WindowSystem::GetKeyCodeName(uint32 key) { return fmt::format("key_{}", key); }
bool WindowSystem::InputConfigWindowHasFocus() { return false; }
void WindowSystem::NotifyGameLoaded() { printf("[Cemu] game loaded\n"); }
void WindowSystem::NotifyGameExited() { printf("[Cemu] game exited\n"); }
void WindowSystem::RefreshGameList() {}
bool WindowSystem::IsFullScreen() { return false; }
void WindowSystem::CaptureInput(const ControllerState& currentState, const ControllerState& lastState) {}
