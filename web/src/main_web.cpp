// Cemu web entry point.
// Usage (node, NODERAWFS build):  node cemu_node.js <path-to-game-folder-or-rpx>
// In the browser, the page calls callMain([path]) after the game was imported into the virtual FS.
#include "interface/WindowSystem.h"
#include "util/crypto/aes128.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/TitleList/TitleList.h"
#include "Cafe/TitleList/SaveList.h"
#include "Cafe/TitleList/TitleInfo.h"
#include "Cafe/GraphicPack/GraphicPack2.h"
#include "Cafe/HW/Espresso/PPCState.h"
#include "config/CemuConfig.h"
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"
#include "input/InputManager.h"
#include "input/ControllerFactory.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/ProController.h"
#include "input/emulated/ClassicController.h"
#include "input/emulated/WiimoteController.h"
#include "Cafe/OS/libs/nfc/nfc.h"
#include "Cafe/Account/Account.h"
#include "audio/IAudioAPI.h"
#include "audio/IAudioInputAPI.h"
#include "Common/ExceptionHandler/ExceptionHandler.h"
#include "Cemu/Logging/CemuLogging.h"
#include <emscripten.h>
#include <emscripten/threading.h>
#include <malloc.h>
#include <unistd.h>
#if defined(CEMU_WEB_WASMFS)
#include <sys/stat.h>
#include <unistd.h>
#endif

std::atomic_bool g_isGPUInitFinished = false;
std::atomic<uint64> g_webGuestCycles{0};
extern std::atomic<uint64> g_webFiberSwitches;
extern std::atomic<uint64> g_webVsyncSignals;
extern std::atomic<uint64> g_webVsyncPolls;
std::wstring executablePath;

void PPCTimer_init();
void WebCreateNullRenderer();
void WebDumpThreads();
uint64 WasmJit_GetStats(uint64& bytes, uint64& failed, uint64& enters, uint64& calls);
uint64 WebGetNullRendererStats(uint64& draws);
#if defined(CEMU_WEB_WEBGPU)
void WebCreateWebGPURenderer();
uint64 WebGetWebGPURendererStats(uint64& draws);
#endif
static bool s_useWebGPU = false;
static std::string s_webMlcPath;
static fs::path s_webMlcSysSrc;

struct WebSystemImplementation : CafeSystem::SystemImplementation
{
	void CafeRecreateCanvas() override
	{
		printf("[Cemu] switching title -> %s\n", CafeSystem::GetForegroundTitleName().c_str());
#if defined(CEMU_WEB_WEBGPU)
		if (s_useWebGPU)
		{
			WebCreateWebGPURenderer();
			return;
		}
#endif
		WebCreateNullRenderer();
	}
	void CafePPCProcessExit() override
	{
		printf("[Cemu] guest process exited\n");
	}
};
static WebSystemImplementation s_webSysImpl;

struct WebLogCallbacks : LoggingCallbacks
{
	void Log(std::string_view filter, std::string_view message) override
	{
		if (filter.empty())
			printf("[CemuLog] %.*s\n", (int)message.size(), message.data());
		else
			printf("[CemuLog:%.*s] %.*s\n", (int)filter.size(), filter.data(), (int)message.size(), message.data());
	}
};
static WebLogCallbacks s_webLogCb;

static void WebDeterminePaths(const fs::path& root)
{
	std::set<fs::path> failedWriteAccess;
	std::error_code ec;
	fs::create_directories(root, ec);
	ActiveSettings::SetPaths(true, root / "Cemu", root, root, root / "cache", root, failedWriteAccess);
	for (auto& p : failedWriteAccess)
		fprintf(stderr, "[Cemu] no write access: %s\n", _pathToUtf8(p).c_str());
}

// keyboard input from the page (JS keyCode values)
static std::atomic_bool s_dumpThreadsRequest{false};
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_dump_threads() { s_dumpThreadsRequest = true; }

// Input from the page. The page owns the key/mouse/gamepad mapping (web/shell/input.js): it sends one virtual
// key per controller button (kWebVirtualKeyBase + playerIdx * kWebVirtualKeyStride + VPAD button id).
static constexpr uint32 kWebVirtualKeyBase = 0x1000;
static constexpr uint32 kWebVirtualKeyStride = 0x40;
static constexpr int kWebMaxPlayers = 4;
static constexpr int kWebVpadButtonCount = 28; // VPADController kButtonId_Max
static std::atomic<float> s_webAnalog[kWebMaxPlayers][kWebVpadButtonCount];

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_key(int keyCode, int down)
{
	WindowSystem::GetWindowInfo().set_keystate((uint32)keyCode, down != 0);
}

// analog value 0..1 for a stick direction (gamepad / mouse movement), combined with the digital key state
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_analog(int keyCode, float value)
{
	uint32 rel = (uint32)keyCode - kWebVirtualKeyBase;
	uint32 player = rel / kWebVirtualKeyStride;
	uint32 id = rel % kWebVirtualKeyStride;
	if (player < kWebMaxPlayers && id < kWebVpadButtonCount)
		s_webAnalog[player][id].store(std::clamp(value, 0.0f, 1.0f), std::memory_order_relaxed);
}

float WebInput_GetAnalog(uint64 keyCode)
{
	if (keyCode < kWebVirtualKeyBase)
		return 0.0f;
	uint64 rel = keyCode - kWebVirtualKeyBase;
	uint64 player = rel / kWebVirtualKeyStride;
	uint64 id = rel % kWebVirtualKeyStride;
	return (player < kWebMaxPlayers && id < kWebVpadButtonCount)
		? s_webAnalog[player][id].load(std::memory_order_relaxed) : 0.0f;
}

// mouse on the TV image -> GamePad touch screen; x/y in window pixels (1280x720 space)
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_mouse(int x, int y, int leftDown)
{
	auto& im = InputManager::instance();
	std::scoped_lock lock(im.m_main_mouse.m_mutex);
	im.m_main_mouse.position = {x, y};
	if (leftDown && !im.m_main_mouse.left_down)
		im.m_main_mouse.left_down_toggle = true;
	im.m_main_mouse.left_down = leftDown != 0;
}

// mouse on the Separate GamePad View canvas -> GamePad touch screen (854x480 space)
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_pad_mouse(int x, int y, int leftDown)
{
	auto& im = InputManager::instance();
	std::scoped_lock lock(im.m_pad_mouse.m_mutex);
	im.m_pad_mouse.position = {x, y};
	if (leftDown && !im.m_pad_mouse.left_down)
		im.m_pad_mouse.left_down_toggle = true;
	im.m_pad_mouse.left_down = leftDown != 0;
}

// right-click drag on the canvas -> GamePad gyroscope/motion (matches Cemu desktop)
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_mouse_right(int x, int y, int rightDown)
{
	auto& im = InputManager::instance();
	std::scoped_lock lock(im.m_main_mouse.m_mutex);
	im.m_main_mouse.position = {x, y};
	if (rightDown && !im.m_main_mouse.right_down)
		im.m_main_mouse.right_down_toggle = true;
	im.m_main_mouse.right_down = rightDown != 0;
}

// scroll wheel while right-click dragging -> GamePad gyro Z-axis roll
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_add_mouse_wheel(float delta)
{
	auto& im = InputManager::instance();
	float cur = im.m_mouse_wheel.load(std::memory_order_relaxed);
	while (!im.m_mouse_wheel.compare_exchange_weak(cur, cur + delta, std::memory_order_relaxed)) {}
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_release_all()
{
	WindowSystem::GetWindowInfo().set_keystatesup();
	for (auto& row : s_webAnalog)
		for (auto& a : row)
			a.store(0.0f, std::memory_order_relaxed);
	auto& im = InputManager::instance();
	{
		std::scoped_lock lock(im.m_main_mouse.m_mutex);
		im.m_main_mouse.left_down = false;
		im.m_main_mouse.right_down = false;
	}
	{
		std::scoped_lock lock(im.m_pad_mouse.m_mutex);
		im.m_pad_mouse.left_down = false;
		im.m_pad_mouse.right_down = false;
	}
	im.m_mouse_wheel.store(0.0f, std::memory_order_relaxed);
}

// Map emulated controller button ids -> matching VPAD virtual-key offsets (web/shell/input.js sends VPAD ids)
struct WebControllerMapping { uint32 emulatedId; uint32 vpadKeyOffset; };
static constexpr WebControllerMapping kProToVpadMap[] = {
	{ ProController::kButtonId_A,             VPADController::kButtonId_A },
	{ ProController::kButtonId_B,             VPADController::kButtonId_B },
	{ ProController::kButtonId_X,             VPADController::kButtonId_X },
	{ ProController::kButtonId_Y,             VPADController::kButtonId_Y },
	{ ProController::kButtonId_L,             VPADController::kButtonId_L },
	{ ProController::kButtonId_R,             VPADController::kButtonId_R },
	{ ProController::kButtonId_ZL,            VPADController::kButtonId_ZL },
	{ ProController::kButtonId_ZR,            VPADController::kButtonId_ZR },
	{ ProController::kButtonId_Plus,          VPADController::kButtonId_Plus },
	{ ProController::kButtonId_Minus,         VPADController::kButtonId_Minus },
	{ ProController::kButtonId_Home,          VPADController::kButtonId_Home },
	{ ProController::kButtonId_Up,            VPADController::kButtonId_Up },
	{ ProController::kButtonId_Down,          VPADController::kButtonId_Down },
	{ ProController::kButtonId_Left,          VPADController::kButtonId_Left },
	{ ProController::kButtonId_Right,         VPADController::kButtonId_Right },
	{ ProController::kButtonId_StickL,        VPADController::kButtonId_StickL },
	{ ProController::kButtonId_StickR,        VPADController::kButtonId_StickR },
	{ ProController::kButtonId_StickL_Up,     VPADController::kButtonId_StickL_Up },
	{ ProController::kButtonId_StickL_Down,   VPADController::kButtonId_StickL_Down },
	{ ProController::kButtonId_StickL_Left,   VPADController::kButtonId_StickL_Left },
	{ ProController::kButtonId_StickL_Right,  VPADController::kButtonId_StickL_Right },
	{ ProController::kButtonId_StickR_Up,     VPADController::kButtonId_StickR_Up },
	{ ProController::kButtonId_StickR_Down,   VPADController::kButtonId_StickR_Down },
	{ ProController::kButtonId_StickR_Left,   VPADController::kButtonId_StickR_Left },
	{ ProController::kButtonId_StickR_Right,  VPADController::kButtonId_StickR_Right },
};

static constexpr WebControllerMapping kClassicToVpadMap[] = {
	{ ClassicController::kButtonId_A,             VPADController::kButtonId_A },
	{ ClassicController::kButtonId_B,             VPADController::kButtonId_B },
	{ ClassicController::kButtonId_X,             VPADController::kButtonId_X },
	{ ClassicController::kButtonId_Y,             VPADController::kButtonId_Y },
	{ ClassicController::kButtonId_L,             VPADController::kButtonId_L },
	{ ClassicController::kButtonId_R,             VPADController::kButtonId_R },
	{ ClassicController::kButtonId_ZL,            VPADController::kButtonId_ZL },
	{ ClassicController::kButtonId_ZR,            VPADController::kButtonId_ZR },
	{ ClassicController::kButtonId_Plus,          VPADController::kButtonId_Plus },
	{ ClassicController::kButtonId_Minus,         VPADController::kButtonId_Minus },
	{ ClassicController::kButtonId_Home,          VPADController::kButtonId_Home },
	{ ClassicController::kButtonId_Up,            VPADController::kButtonId_Up },
	{ ClassicController::kButtonId_Down,          VPADController::kButtonId_Down },
	{ ClassicController::kButtonId_Left,          VPADController::kButtonId_Left },
	{ ClassicController::kButtonId_Right,         VPADController::kButtonId_Right },
	{ ClassicController::kButtonId_StickL_Up,     VPADController::kButtonId_StickL_Up },
	{ ClassicController::kButtonId_StickL_Down,   VPADController::kButtonId_StickL_Down },
	{ ClassicController::kButtonId_StickL_Left,   VPADController::kButtonId_StickL_Left },
	{ ClassicController::kButtonId_StickL_Right,  VPADController::kButtonId_StickL_Right },
	{ ClassicController::kButtonId_StickR_Up,     VPADController::kButtonId_StickR_Up },
	{ ClassicController::kButtonId_StickR_Down,   VPADController::kButtonId_StickR_Down },
	{ ClassicController::kButtonId_StickR_Left,   VPADController::kButtonId_StickR_Left },
	{ ClassicController::kButtonId_StickR_Right,  VPADController::kButtonId_StickR_Right },
};

static constexpr WebControllerMapping kWiimoteToVpadMap[] = {
	{ WiimoteController::kButtonId_A,              VPADController::kButtonId_A },
	{ WiimoteController::kButtonId_B,              VPADController::kButtonId_B },
	{ WiimoteController::kButtonId_1,              VPADController::kButtonId_Y },
	{ WiimoteController::kButtonId_2,              VPADController::kButtonId_X },
	{ WiimoteController::kButtonId_Nunchuck_Z,     VPADController::kButtonId_ZL },
	{ WiimoteController::kButtonId_Nunchuck_C,     VPADController::kButtonId_L },
	{ WiimoteController::kButtonId_Plus,           VPADController::kButtonId_Plus },
	{ WiimoteController::kButtonId_Minus,          VPADController::kButtonId_Minus },
	{ WiimoteController::kButtonId_Up,             VPADController::kButtonId_Up },
	{ WiimoteController::kButtonId_Down,           VPADController::kButtonId_Down },
	{ WiimoteController::kButtonId_Left,           VPADController::kButtonId_Left },
	{ WiimoteController::kButtonId_Right,          VPADController::kButtonId_Right },
	{ WiimoteController::kButtonId_Nunchuck_Up,    VPADController::kButtonId_StickL_Up },
	{ WiimoteController::kButtonId_Nunchuck_Down,  VPADController::kButtonId_StickL_Down },
	{ WiimoteController::kButtonId_Nunchuck_Left,  VPADController::kButtonId_StickL_Left },
	{ WiimoteController::kButtonId_Nunchuck_Right, VPADController::kButtonId_StickL_Right },
	{ WiimoteController::kButtonId_Home,           VPADController::kButtonId_Home },
};

// typeCode: 0=Disabled, 1=VPAD (GamePad), 2=Pro, 3=Classic, 4=Wiimote
static int ParseControllerTypeCode(std::string_view s)
{
	if (s == "gamepad" || s == "vpad" || s == "1") return 1;
	if (s == "pro" || s == "2") return 2;
	if (s == "classic" || s == "3") return 3;
	if (s == "wiimote" || s == "4") return 4;
	return 0;
}

static const char* ControllerTypeXmlName(int typeCode)
{
	switch (typeCode)
	{
	case 1: return "Wii U GamePad";
	case 2: return "Wii U Pro Controller";
	case 3: return "Wii U Classic Controller";
	case 4: return "Wiimote";
	default: return "Disabled";
	}
}

// Runtime controller switch (in-memory, safe from browser main thread; no OPFS I/O)
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_controller(int playerIdx, int typeCode)
{
	if (playerIdx < 0 || playerIdx >= kWebMaxPlayers)
		return;
	if (typeCode <= 0)
	{
		InputManager::instance().delete_controller((size_t)playerIdx, false);
		printf("[Cemu] controller %d -> Disabled\n", playerIdx);
		return;
	}
	EmulatedController::Type emulate = EmulatedController::Type::VPAD;
	if (typeCode == 2) emulate = EmulatedController::Type::Pro;
	else if (typeCode == 3) emulate = EmulatedController::Type::Classic;
	else if (typeCode == 4) emulate = EmulatedController::Type::Wiimote;

	auto emulated = ControllerFactory::CreateEmulatedController((size_t)playerIdx, emulate);
	auto kb = ControllerFactory::CreateController(InputAPI::Keyboard, "keyboard", "Keyboard");
	emulated->add_controller(kb);
	const uint32 vkBase = kWebVirtualKeyBase + (uint32)playerIdx * kWebVirtualKeyStride;
	if (typeCode == 2)
	{
		for (const auto& m : kProToVpadMap)
			emulated->set_mapping(m.emulatedId, kb, vkBase + m.vpadKeyOffset);
	}
	else if (typeCode == 3)
	{
		for (const auto& m : kClassicToVpadMap)
			emulated->set_mapping(m.emulatedId, kb, vkBase + m.vpadKeyOffset);
	}
	else if (typeCode == 4)
	{
		for (const auto& m : kWiimoteToVpadMap)
			emulated->set_mapping(m.emulatedId, kb, vkBase + m.vpadKeyOffset);
	}
	else
	{
		for (int id = 1; id < kWebVpadButtonCount; id++)
			emulated->set_mapping(id, kb, vkBase + id);
	}
	InputManager::instance().set_controller(emulated);
	printf("[Cemu] controller %d -> %s\n", playerIdx, ControllerTypeXmlName(typeCode));
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_controller_type(int isPro)
{
	cemu_web_set_controller(0, isPro ? 2 : 1);
}

extern "C" EMSCRIPTEN_KEEPALIVE int cemu_web_get_rumble(int playerIdx)
{
	if (playerIdx < 0 || playerIdx >= kWebMaxPlayers)
		return 0;
	auto ctrl = InputManager::instance().get_controller((size_t)playerIdx);
	return (ctrl && ctrl->is_rumble_active()) ? 1 : 0;
}

std::atomic<uint32> g_webPaused{0};

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_paused(int paused)
{
	uint32 val = paused ? 1u : 0u;
	uint32 prev = g_webPaused.exchange(val, std::memory_order_acq_rel);
	if (prev && !val)
		emscripten_futex_wake(&g_webPaused, 0x7FFFFFFF);
}

extern "C" EMSCRIPTEN_KEEPALIVE int cemu_web_is_paused()
{
	return g_webPaused.load(std::memory_order_acquire) ? 1 : 0;
}

// Native Cemu runtime control exports (CPU timer speed, NFC/amiibo, debug flags, video params, memory)
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_timer_shift(int shift)
{
	ActiveSettings::SetTimerShiftFactor((uint8)std::clamp(shift, 0, 6));
}

static char s_webNfcPathBuf[512];
extern "C" EMSCRIPTEN_KEEPALIVE char* cemu_web_nfc_path_buf() { return s_webNfcPathBuf; }

extern "C" EMSCRIPTEN_KEEPALIVE int cemu_web_touch_nfc(const char* path)
{
	if (!path || !*path)
		return NFC_TOUCH_TAG_ERROR_NO_ACCESS;
	uint32 err = NFC_TOUCH_TAG_ERROR_NONE;
	bool ok = nfc::TouchTagFromFile(_utf8ToPath(path), &err);
	printf("[Cemu] NFC touch %s -> ok=%d err=%u\n", path, (int)ok, err);
	return ok ? 0 : (int)(err ? err : NFC_TOUCH_TAG_ERROR_INVALID_FILE_FORMAT);
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_log_flags(uint32 lo, uint32 hi)
{
	uint64 flags = ((uint64)hi << 32) | (uint64)lo;
	GetConfig().log_flag = flags;
	cemuLog_setActiveLoggingFlags(flags);
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_upside_down(int on)
{
	GetConfig().render_upside_down = (on != 0);
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_vsync(int mode)
{
	GetConfig().vsync = std::clamp(mode, 0, 2);
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_gamma(int overrideOn, float targetGamma, float displayGamma)
{
	GetConfig().overrideAppGammaPreference = (overrideOn != 0);
	GetConfig().overrideGammaValue = std::clamp(targetGamma, 0.1f, 4.0f);
	GetConfig().userDisplayGamma = std::clamp(displayGamma, 0.0f, 4.0f);
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_scale_filter(int upscale, int downscale)
{
	GetConfig().upscale_filter = std::clamp(upscale, 0, 3);
	GetConfig().downscale_filter = std::clamp(downscale, 0, 3);
}

extern "C" EMSCRIPTEN_KEEPALIVE uint32 cemu_web_get_mem_mb()
{
	struct mallinfo mi = mallinfo();
	return (uint32)((uint64)mi.uordblks / (1024ull * 1024ull));
}

// Default controller profiles (controller0..3.xml) driven by CEMU_WEB_CONTROLLERS / CEMU_WEB_CONTROLLER
static void WebWriteDefaultControllerProfile()
{
	int types[kWebMaxPlayers] = {1, 0, 0, 0};
	if (const char* multiEnv = getenv("CEMU_WEB_CONTROLLERS"))
	{
		std::string_view sv(multiEnv);
		int idx = 0;
		size_t pos = 0;
		while (idx < kWebMaxPlayers && pos <= sv.size())
		{
			size_t comma = sv.find(',', pos);
			std::string_view tok = (comma == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, comma - pos);
			types[idx++] = ParseControllerTypeCode(tok);
			if (comma == std::string_view::npos)
				break;
			pos = comma + 1;
		}
	}
	else if (const char* ctrlEnv = getenv("CEMU_WEB_CONTROLLER"))
	{
		types[0] = ParseControllerTypeCode(ctrlEnv);
	}

	std::error_code ec;
	fs::path dir = ActiveSettings::GetConfigPath("controllerProfiles");
	fs::create_directories(dir, ec);

	for (int pIdx = 0; pIdx < kWebMaxPlayers; pIdx++)
	{
		fs::path p = dir / fmt::format("controller{}.xml", pIdx);
		int tc = types[pIdx];
		if (tc <= 0)
		{
			fs::remove(p, ec);
			continue;
		}
		std::string marker = fmt::format("<!-- cemu-web input v4 t{} p{} -->", tc, pIdx);
		if (FILE* f = fopen(_pathToUtf8(p).c_str(), "rb"))
		{
			char buf[256] = {};
			fread(buf, 1, sizeof(buf) - 1, f);
			fclose(f);
			if (strstr(buf, marker.c_str()))
				continue;
		}
		const uint32 vkBase = kWebVirtualKeyBase + (uint32)pIdx * kWebVirtualKeyStride;
		std::string xml = fmt::format(
			"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n{}\n<emulated_controller>\n<type>{}</type>\n"
			"<controller>\n<api>Keyboard</api>\n<uuid>keyboard</uuid>\n<display_name>Keyboard</display_name>\n<mappings>\n",
			marker, ControllerTypeXmlName(tc));
		if (tc == 2)
		{
			for (const auto& m : kProToVpadMap)
				xml += fmt::format("<entry><mapping>{}</mapping><button>{}</button></entry>", m.emulatedId, vkBase + m.vpadKeyOffset);
		}
		else if (tc == 3)
		{
			for (const auto& m : kClassicToVpadMap)
				xml += fmt::format("<entry><mapping>{}</mapping><button>{}</button></entry>", m.emulatedId, vkBase + m.vpadKeyOffset);
		}
		else if (tc == 4)
		{
			for (const auto& m : kWiimoteToVpadMap)
				xml += fmt::format("<entry><mapping>{}</mapping><button>{}</button></entry>", m.emulatedId, vkBase + m.vpadKeyOffset);
		}
		else
		{
			for (int id = 1; id < kWebVpadButtonCount; id++)
				xml += fmt::format("<entry><mapping>{}</mapping><button>{}</button></entry>", id, vkBase + id);
		}
		xml += "</mappings>\n</controller>\n</emulated_controller>\n";
		if (FILE* f = fopen(_pathToUtf8(p).c_str(), "wb"))
		{
			fwrite(xml.data(), 1, xml.size(), f);
			fclose(f);
		}
		printf("[Cemu] controller %d profile -> %s\n", pIdx, ControllerTypeXmlName(tc));
	}
}

static void WebApplyEnvConfig()
{
	auto& cfg = GetConfig();
	if (const char* v = getenv("CEMU_WEB_CONSOLE_LANG"))
	{
		int l = std::clamp(atoi(v), 0, 11);
		cfg.console_language = (CafeConsoleLanguage)l;
	}
	if (const char* v = getenv("CEMU_WEB_CPU_MODE"))
	{
		int m = std::clamp(atoi(v), 0, 4);
		cfg.cpu_mode = (CPUMode)m;
	}
	if (const char* v = getenv("CEMU_WEB_ACCOUNT_ID"))
	{
		uint32 pid = (uint32)strtoul(v, nullptr, 16);
		if (pid >= 0x80000001u)
			cfg.account.m_persistent_id = pid;
	}
	if (const char* v = getenv("CEMU_WEB_NET_SERVICE"))
	{
		int ns = std::clamp(atoi(v), 0, 3);
		cfg.SetAccountSelectedService(cfg.account.m_persistent_id.GetValue(), (NetworkService)ns);
	}
	if (const char* v = getenv("CEMU_WEB_AUDIO_DELAY"))
		cfg.audio_delay = std::clamp(atoi(v), 1, (int)IAudioAPI::kBlockCount - 1);
	if (const char* v = getenv("CEMU_WEB_VSYNC"))
		cfg.vsync = std::clamp(atoi(v), 0, 2);
	if (const char* v = getenv("CEMU_WEB_UPSIDE_DOWN"))
		cfg.render_upside_down = (atoi(v) != 0);
	if (const char* v = getenv("CEMU_WEB_DRAWDONE_SYNC"))
		cfg.gx2drawdone_sync = (atoi(v) != 0);
	if (const char* v = getenv("CEMU_WEB_ASYNC_COMPILE"))
		cfg.async_compile = (atoi(v) != 0);
	if (const char* v = getenv("CEMU_WEB_GAMMA"))
	{
		int ov = 0; float tg = 2.2f, dg = 2.2f;
		if (sscanf(v, "%d,%f,%f", &ov, &tg, &dg) == 3)
		{
			cfg.overrideAppGammaPreference = (ov != 0);
			cfg.overrideGammaValue = std::clamp(tg, 0.1f, 4.0f);
			cfg.userDisplayGamma = std::clamp(dg, 0.0f, 4.0f);
		}
	}
	if (const char* v = getenv("CEMU_WEB_SCALE_FILTER"))
	{
		int up = 1, dn = 0;
		if (sscanf(v, "%d,%d", &up, &dn) == 2)
		{
			cfg.upscale_filter = std::clamp(up, 0, 3);
			cfg.downscale_filter = std::clamp(dn, 0, 3);
		}
	}
	if (const char* v = getenv("CEMU_WEB_TIMER_SHIFT"))
		ActiveSettings::SetTimerShiftFactor((uint8)std::clamp(atoi(v), 0, 6));
	if (const char* v = getenv("CEMU_WEB_PAD_OPEN"))
		WindowSystem::GetWindowInfo().pad_open = (atoi(v) != 0);
	if (const char* v = getenv("CEMU_WEB_GFX_PACKS"))
	{
		// Format: newline-separated "<relRulesPath>\t<cat>=<preset>\t..."
		cfg.graphic_pack_entries.clear();
		std::string_view sv(v);
		size_t pos = 0;
		while (pos < sv.size())
		{
			size_t nl = sv.find('\n', pos);
			std::string_view line = (nl == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, nl - pos);
			pos = (nl == std::string_view::npos) ? sv.size() : nl + 1;
			if (line.empty()) continue;
			size_t tab = line.find('\t');
			std::string_view pathPart = (tab == std::string_view::npos) ? line : line.substr(0, tab);
			auto& presets = cfg.graphic_pack_entries[_utf8ToPath(pathPart)];
			if (tab != std::string_view::npos)
			{
				size_t p2 = tab + 1;
				while (p2 < line.size())
				{
					size_t nextTab = line.find('\t', p2);
					std::string_view kv = (nextTab == std::string_view::npos) ? line.substr(p2) : line.substr(p2, nextTab - p2);
					p2 = (nextTab == std::string_view::npos) ? line.size() : nextTab + 1;
					size_t eq = kv.find('=');
					if (eq != std::string_view::npos)
						presets[std::string(kv.substr(0, eq))] = std::string(kv.substr(eq + 1));
				}
			}
		}
		printf("[Cemu] web graphic packs configured (%zu entries)\n", cfg.graphic_pack_entries.size());
	}
}

static void CemuWebInit(const fs::path& userRoot)
{
	cemuLog_setCallbacks(&s_webLogCb);
	AES128_init();
	PPCTimer_init();
	ExceptionHandler_Init();
	WebDeterminePaths(userRoot);
	GetConfigHandle().SetFilename(ActiveSettings::GetConfigPath("settings.xml").generic_wstring());
	GetConfigHandle().Load();
	if (const char* lf = getenv("CEMU_LOG_FLAGS"))
		cemuLog_setActiveLoggingFlags(strtoull(lf, nullptr, 0));
	if (!s_webMlcPath.empty() && GetConfig().mlc_path.GetValue().empty())
		GetConfig().mlc_path = s_webMlcPath;
	WebApplyEnvConfig();
	ActiveSettings::Init();
	Account::RefreshAccounts();
	// headless defaults
	GetConfig().graphic_api = GraphicAPI::kVulkan; // replaced by the web renderer at runtime
	IAudioAPI::InitializeStatic();
	IAudioInputAPI::InitializeStatic();
	GraphicPack2::LoadAll();
	WebWriteDefaultControllerProfile();
	InputManager::instance().load();
	CafeSystem::Initialize();
	CafeSystem::SetImplementation(&s_webSysImpl);
	CafeTitleList::Initialize(ActiveSettings::GetUserDataPath("title_list_cache.xml"));
	fs::path mlcPath = ActiveSettings::GetMlcPath();
	if (!mlcPath.empty())
		CafeTitleList::SetMLCPath(mlcPath);
	CafeSaveList::Initialize();
	if (!mlcPath.empty())
	{
		CafeSaveList::SetMLCPath(mlcPath);
		CafeSaveList::Refresh();
	}
}

static bool CemuWebLaunch(const fs::path& launchPathArg)
{
	fs::path launchPath = launchPathArg;
	// If the requested title lives inside the MLC sys folder we symlinked to /mlc01/sys,
	// normalize its path to /mlc01/sys/... so it matches CafeTitleList's MLC scan.
	if (!s_webMlcSysSrc.empty())
	{
		std::string reqStr = _pathToUtf8(launchPath);
		std::string srcStr = _pathToUtf8(s_webMlcSysSrc);
		if (reqStr.rfind(srcStr + "/", 0) == 0)
			launchPath = fs::path("/mlc01/sys") / launchPath.lexically_relative(s_webMlcSysSrc);
	}
	fs::path mlcPath = ActiveSettings::GetMlcPath();
	std::string launchStr = _pathToUtf8(launchPath);
	std::string mlcStr = _pathToUtf8(mlcPath);
	bool isMlcTitle = !mlcStr.empty() && launchStr.rfind(mlcStr + "/", 0) == 0;
	bool isWua = launchPath.has_extension() && boost::iequals(_pathToUtf8(launchPath.extension()), ".wua");
	const char* subPathEnv = getenv("CEMU_WEB_LAUNCH_SUBPATH");
	const char* extraTitlesEnv = getenv("CEMU_WEB_EXTRA_TITLES");

	std::unique_ptr<TitleInfo> launchTitle = (isWua && subPathEnv && *subPathEnv)
		? std::make_unique<TitleInfo>(launchPath, std::string_view(subPathEnv))
		: std::make_unique<TitleInfo>(launchPath);
	if (launchTitle->IsValid())
	{
		// For WUA archives or when paired update/DLC paths are explicitly supplied by the Web Shell,
		// avoid recursively crawling /game (which may hold dozens of titles + mlc01 over HttpFS).
		bool hasExtra = extraTitlesEnv && *extraTitlesEnv;
		bool skipParentScan = isMlcTitle || isWua || hasExtra;
		if (!skipParentScan)
			CafeTitleList::AddScanPath(launchPath.parent_path());
		CafeTitleList::Refresh();
		if (skipParentScan)
		{
			// Wait for the lightweight MLC-only scan to finish before calling AddTitleFromPath
			// so RefreshWorkerThread's pending-list cleanup cannot race with our titles.
			while (CafeTitleList::IsScanning())
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		else
		{
			CafeTitleList::WaitForMandatoryScan();
		}
		CafeTitleList::AddTitleFromPath(launchPath);
		if (hasExtra)
		{
			std::string_view sv(extraTitlesEnv);
			size_t pos = 0;
			while (pos < sv.size())
			{
				size_t nl = sv.find('\n', pos);
				std::string_view line = (nl == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, nl - pos);
				if (!line.empty())
					CafeTitleList::AddTitleFromPath(_utf8ToPath(line));
				if (nl == std::string_view::npos)
					break;
				pos = nl + 1;
			}
		}
		else if (isWua)
		{
			// Manual ?autostart=...wua without CEMU_WEB_EXTRA_TITLES: also register sibling .wua files.
			std::error_code ec;
			for (auto& entry : fs::directory_iterator(launchPath.parent_path(), ec))
			{
				if (!entry.is_regular_file(ec))
					continue;
				if (entry.path() != launchPath && boost::iequals(_pathToUtf8(entry.path().extension()), ".wua"))
					CafeTitleList::AddTitleFromPath(entry.path());
			}
		}
		// When launching a system title (e.g. Wii U Menu), register unpacked titles & .wua archives
		// under /game and /opfs/games after the scan finishes so they appear in the Wii U Menu.
		std::error_code ec;
		if (isMlcTitle)
		{
			auto registerDir = [&](const fs::path& root) {
				if (!fs::is_directory(root, ec))
					return;
				for (auto& entry : fs::directory_iterator(root, ec))
				{
					if (entry.is_regular_file(ec) && boost::iequals(_pathToUtf8(entry.path().extension()), ".wua"))
					{
						CafeTitleList::AddTitleFromPath(entry.path());
					}
					else if (entry.is_directory(ec))
					{
						if (fs::is_directory(entry.path() / "meta", ec) &&
							fs::is_directory(entry.path() / "code", ec) &&
							fs::is_directory(entry.path() / "content", ec))
							CafeTitleList::AddTitleFromPath(entry.path());
					}
				}
			};
			registerDir("/game");
			registerDir("/opfs/games");
			registerDir("/opfs/games/wua");
			printf("[Cemu] TitleList ready (%zu titles)\n", CafeTitleList::GetAllTitleIds().size());
		}
		TitleId baseTitleId;
		if (!CafeTitleList::FindBaseTitleId(launchTitle->GetAppTitleId(), baseTitleId))
		{
			fprintf(stderr, "[Cemu] base title not found\n");
			return false;
		}
		auto r = CafeSystem::PrepareForegroundTitle(baseTitleId);
		if (r != CafeSystem::PREPARE_STATUS_CODE::SUCCESS)
		{
			fprintf(stderr, "[Cemu] PrepareForegroundTitle failed (%d)\n", (int)r);
			return false;
		}
	}
	else
	{
		auto r = CafeSystem::PrepareForegroundTitleFromStandaloneRPX(launchPath);
		if (r != CafeSystem::PREPARE_STATUS_CODE::SUCCESS)
		{
			fprintf(stderr, "[Cemu] unable to load %s\n", _pathToUtf8(launchPath).c_str());
			return false;
		}
	}
	printf("[Cemu] launching %s\n", CafeSystem::GetForegroundTitleName().c_str());
#if defined(CEMU_WEB_WEBGPU)
	if (getenv("CEMU_WEB_CANVAS"))
	{
		s_useWebGPU = true;
		WebCreateWebGPURenderer();
	}
	else
#endif
		WebCreateNullRenderer();
	CafeSystem::LaunchForegroundTitle();
	return true;
}

#if defined(CEMU_WEB_WASMFS)
#include <emscripten/wasmfs.h>
// mount the origin private file system at /opfs (game files are imported there by the page)
static void WebMountOPFS()
{
	backend_t opfs = wasmfs_create_opfs_backend();
	int r = wasmfs_create_directory("/opfs", 0777, opfs);
	printf("[Cemu] OPFS mounted at /opfs (%d)\n", r);
}

int WebHttpFS_Mount(const char* baseUrl, const char* mountPoint);

// Auto-detect an MLC dump (mlc01/sys + cafeLibs) inside /game so system titles like Wii U Menu
// can run without copying hundreds of megabytes into OPFS: /mlc01/sys is symlinked read-only to
// HttpFS while /mlc01/usr points to writable OPFS storage.
static void WebSetupMlcAndCafeLibs(const fs::path& userRoot)
{
	std::error_code ec;
	if (!fs::is_directory("/game", ec))
		return;
	fs::path srcSys, srcCafeLibs;
	auto checkRoot = [&](const fs::path& dir) {
		if (srcSys.empty() && fs::is_directory(dir / "mlc01/sys/title", ec))
			srcSys = dir / "mlc01/sys";
		if (srcCafeLibs.empty() && fs::is_directory(dir / "cafeLibs", ec))
			srcCafeLibs = dir / "cafeLibs";
	};
	checkRoot("/game");
	for (auto& entry : fs::directory_iterator("/game", ec))
	{
		if (entry.is_directory(ec))
			checkRoot(entry.path());
	}
	if (!srcSys.empty())
	{
		fs::path usrRoot = userRoot / "mlc01/usr";
		const char* subdirs[] = {
			"title/00050000", "title/0005000c", "title/0005000e",
			"save/00050010/1004a000/user/common/db",
			"save/00050010/1004a100/user/common/db",
			"save/00050010/1004a200/user/common/db",
		};
		for (const char* sub : subdirs)
			fs::create_directories(usrRoot / sub, ec);
		mkdir("/mlc01", 0777);
		unlink("/mlc01/sys");
		unlink("/mlc01/usr");
		int r1 = symlink(_pathToUtf8(srcSys).c_str(), "/mlc01/sys");
		int r2 = symlink(_pathToUtf8(usrRoot).c_str(), "/mlc01/usr");
		if (r1 == 0 && r2 == 0)
		{
			s_webMlcPath = "/mlc01";
			s_webMlcSysSrc = srcSys;
			printf("[Cemu] MLC sys linked from %s (usr in %s)\n", _pathToUtf8(srcSys).c_str(), _pathToUtf8(usrRoot).c_str());
		}
		else
			fprintf(stderr, "[Cemu] failed to symlink /mlc01 (%d, %d)\n", r1, r2);
	}
	if (!srcCafeLibs.empty())
	{
		fs::path dstDir = userRoot / "cafeLibs";
		fs::create_directories(dstDir, ec);
		int total = 0, copied = 0;
		for (auto& entry : fs::directory_iterator(srcCafeLibs, ec))
		{
			if (!entry.is_regular_file(ec))
				continue;
			total++;
			fs::path dst = dstDir / entry.path().filename();
			auto sz = entry.file_size(ec);
			if (!fs::exists(dst, ec) || fs::file_size(dst, ec) != sz)
			{
				FILE* in = fopen(_pathToUtf8(entry.path()).c_str(), "rb");
				FILE* out = in ? fopen(_pathToUtf8(dst).c_str(), "wb") : nullptr;
				if (in && out)
				{
					char buf[65536];
					size_t n;
					while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
						fwrite(buf, 1, n, out);
					copied++;
				}
				if (in) fclose(in);
				if (out) fclose(out);
			}
		}
		printf("[Cemu] cafeLibs ready from %s (%d files, %d copied)\n", _pathToUtf8(srcCafeLibs).c_str(), total, copied);
	}
}
#endif

int main(int argc, char* argv[])
{
	printf("[Cemu] Cemu Web starting\n");
	fs::path userRoot = "/cemu";
	if (const char* env = getenv("CEMU_USER_DIR"))
		userRoot = env;
#if defined(CEMU_WEB_WASMFS)
	WebMountOPFS();
	// game files served over HTTP (dev server /rom/ or the service worker /local/)
	if (const char* gameUrl = getenv("CEMU_GAME_URL"))
	{
		int n = WebHttpFS_Mount(gameUrl, "/game");
		printf("[Cemu] %s mounted at /game (%d files)\n", gameUrl, n);
		WebSetupMlcAndCafeLibs(userRoot);
	}
#endif
	WindowSystem::Create();
	CemuWebInit(userRoot);
	if (argc < 2)
	{
		printf("[Cemu] no game given\n");
		return 0;
	}
	if (!CemuWebLaunch(_utf8ToPath(argv[1])))
		return 1;
	// keep the runtime alive, emulation runs on its own threads
	const bool webProf = getenv("CEMU_WEB_PROF") != nullptr;
	uint64 lastSwaps = 0;
	uint64 lastCycles = 0;
	uint64 lastSwitches = 0;
	while (true)
	{
		std::this_thread::sleep_for(std::chrono::seconds(1));
		uint64 draws = 0;
		uint64 swaps = 0;
#if defined(CEMU_WEB_WEBGPU)
		if (s_useWebGPU)
			swaps = WebGetWebGPURendererStats(draws);
		else
#endif
			swaps = WebGetNullRendererStats(draws);
		uint64 cycles = g_webGuestCycles.load();
		uint64 dSwaps = swaps >= lastSwaps ? (swaps - lastSwaps) : swaps;
		printf("[Cemu] frames/s: %llu  total frames: %llu  draws: %llu  guest MHz: %.1f\n", (unsigned long long)dSwaps, (unsigned long long)swaps, (unsigned long long)draws, (double)(cycles - lastCycles) / 1e6);
		lastSwaps = swaps;
		lastCycles = cycles;
		if (webProf)
		{
			uint64 sw = g_webFiberSwitches.load();
			extern std::atomic<uint64> g_webFiberWakeNs, g_webFiberSlowWakes, g_webSchedHeldUs, g_webSchedLongHolds;
			static uint64 s_lastHeld = 0, s_lastLong = 0;
			uint64 held = g_webSchedHeldUs.load(), lng = g_webSchedLongHolds.load();
			extern std::atomic<uint64> g_webSchedGpuWaitUs;
			static uint64 s_lastGpuWait = 0;
			uint64 gw = g_webSchedGpuWaitUs.load();
			printf("[Cemu] fiber sched lock held %.0f ms/s, holds over 1ms: %llu, gpu thread waited %.0f ms/s\n", (double)(held - s_lastHeld) / 1000.0, (unsigned long long)(lng - s_lastLong), (double)(gw - s_lastGpuWait) / 1000.0);
			s_lastGpuWait = gw;
			{
				extern std::atomic<uint64> g_webSchedWaitUsAll, g_webSchedContended;
				static uint64 s_lw = 0, s_lc = 0;
				uint64 w = g_webSchedWaitUsAll.load(), c = g_webSchedContended.load();
				printf("[Cemu] fiber sched lock waits (all threads): %.0f ms/s, contended acquires %llu/s\n", (double)(w - s_lw) / 1000.0, (unsigned long long)(c - s_lc));
				s_lw = w;
				s_lc = c;
			}
			s_lastHeld = held;
			s_lastLong = lng;
			static uint64 s_lastWakeNs = 0, s_lastSlow = 0;
			uint64 wns = g_webFiberWakeNs.load(), slow = g_webFiberSlowWakes.load();
			uint64 n = sw - lastSwitches;
			printf("[Cemu] fiber switches/s: %llu  wake latency avg %.1f us, total %.0f ms/s, slow(>20us) %llu  vsync signals: %llu polls: %llu\n", (unsigned long long)n, n ? (double)(wns - s_lastWakeNs) / 1e3 / n : 0.0, (double)(wns - s_lastWakeNs) / 1e6, (unsigned long long)(slow - s_lastSlow), (unsigned long long)g_webVsyncSignals.load(), (unsigned long long)g_webVsyncPolls.load());
			s_lastWakeNs = wns;
			s_lastSlow = slow;
			lastSwitches = sw;
			extern std::string WebGetGuestThreadBusy();
			printf("[Cemu] guest thread busy ms/s:%s\n", WebGetGuestThreadBusy().c_str());
			extern bool g_webHleStatsEnabled;
			extern std::string WebGetHleStats();
			if (g_webHleStatsEnabled)
				printf("[Cemu] guest HLE ms/s:%s\n", WebGetHleStats().c_str());
		}
		{
			static uint64 s_lastEnters = 0, s_lastCalls = 0;
			uint64 jbytes, jfailed, jenters, jcalls;
			uint64 jmods = WasmJit_GetStats(jbytes, jfailed, jenters, jcalls);
			printf("[Cemu] jit funcs: %llu in %llu modules (%llu KB, %llu failed)  enters/s: %llu  calls/s: %llu\n", (unsigned long long)(jmods & 0xFFFFFFFF), (unsigned long long)(jmods >> 32), (unsigned long long)(jbytes / 1024), (unsigned long long)jfailed, (unsigned long long)(jenters - s_lastEnters), (unsigned long long)(jcalls - s_lastCalls));
			s_lastEnters = jenters;
			s_lastCalls = jcalls;
		}
		static int s_tick = 0;
		if ((getenv("CEMU_DUMP_THREADS") && (++s_tick % 10) == 0) || s_dumpThreadsRequest.exchange(false))
			WebDumpThreads();
	}
	return 0;
}
