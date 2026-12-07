// WindowSystem for the web build: the "window" is an HTML canvas (or nothing in headless mode)
#include "interface/WindowSystem.h"
#include "Cafe/CafeSystem.h"
#include <emscripten.h>

static WindowSystem::WindowInfo s_windowInfo;

void WindowSystem::ShowErrorDialog(std::string_view message, std::string_view title, std::optional<ErrorCategory> errorCategory)
{
	fprintf(stderr, "[Cemu Error] %.*s: %.*s\n", (int)title.size(), title.data(), (int)message.size(), message.data());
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
