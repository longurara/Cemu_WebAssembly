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
#include "audio/IAudioAPI.h"
#include "audio/IAudioInputAPI.h"
#include "Common/ExceptionHandler/ExceptionHandler.h"
#include <emscripten.h>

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

// Input from the page. The page owns the key/mouse mapping (web/shell/input.js): it sends one virtual
// key per GamePad button (kWebVirtualKeyBase + VPAD button id), so remapping never touches the profile.
static constexpr uint32 kWebVirtualKeyBase = 0x1000;
static constexpr int kWebVpadButtonCount = 28; // VPADController kButtonId_Max
static std::atomic<float> s_webAnalog[kWebVpadButtonCount];

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_key(int keyCode, int down)
{
	WindowSystem::GetWindowInfo().set_keystate((uint32)keyCode, down != 0);
}

// analog value 0..1 for a stick direction (mouse movement), combined with the digital key state
extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_set_analog(int keyCode, float value)
{
	uint32 id = (uint32)keyCode - kWebVirtualKeyBase;
	if (id < kWebVpadButtonCount)
		s_webAnalog[id] = std::clamp(value, 0.0f, 1.0f);
}

float WebInput_GetAnalog(uint64 keyCode)
{
	uint64 id = keyCode - kWebVirtualKeyBase;
	return id < kWebVpadButtonCount ? s_webAnalog[id].load(std::memory_order_relaxed) : 0.0f;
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

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_release_all()
{
	WindowSystem::GetWindowInfo().set_keystatesup();
	for (auto& a : s_webAnalog)
		a = 0.0f;
	auto& im = InputManager::instance();
	std::scoped_lock lock(im.m_main_mouse.m_mutex);
	im.m_main_mouse.left_down = false;
}

// GamePad profile: every VPAD button id N is bound to virtual key kWebVirtualKeyBase + N
static void WebWriteDefaultControllerProfile()
{
	fs::path p = ActiveSettings::GetConfigPath("controllerProfiles/controller0.xml");
	std::error_code ec;
	static const char* kMarker = "<!-- cemu-web input v2 -->";
	if (FILE* f = fopen(_pathToUtf8(p).c_str(), "rb"))
	{
		char buf[256] = {};
		fread(buf, 1, sizeof(buf) - 1, f);
		fclose(f);
		if (strstr(buf, kMarker))
			return;
	}
	fs::create_directories(p.parent_path(), ec);
	std::string xml = std::string(R"(<?xml version="1.0" encoding="UTF-8"?>
)") + kMarker + R"(
<emulated_controller>
<type>Wii U GamePad</type>
<controller>
<api>Keyboard</api>
<uuid>keyboard</uuid>
<display_name>Keyboard</display_name>
<mappings>
)";
	for (int id = 1; id < kWebVpadButtonCount; id++)
		xml += fmt::format("<entry><mapping>{}</mapping><button>{}</button></entry>", id, kWebVirtualKeyBase + id);
	xml += R"(</mappings>
</controller>
</emulated_controller>
)";
	if (FILE* f = fopen(_pathToUtf8(p).c_str(), "wb"))
	{
		fwrite(xml.data(), 1, xml.size(), f);
		fclose(f);
	}
}

static void CemuWebInit(const fs::path& userRoot)
{
	AES128_init();
	PPCTimer_init();
	ExceptionHandler_Init();
	WebDeterminePaths(userRoot);
	GetConfigHandle().Load();
	ActiveSettings::Init();
	// headless defaults
	GetConfig().graphic_api = GraphicAPI::kVulkan; // replaced by the web renderer at runtime
	IAudioAPI::InitializeStatic();
	IAudioInputAPI::InitializeStatic();
	GraphicPack2::LoadAll();
	WebWriteDefaultControllerProfile();
	InputManager::instance().load();
	CafeSystem::Initialize();
	CafeTitleList::Initialize(ActiveSettings::GetUserDataPath("title_list_cache.xml"));
	fs::path mlcPath = ActiveSettings::GetMlcPath();
	if (!mlcPath.empty())
		CafeTitleList::SetMLCPath(mlcPath);
	CafeSaveList::Initialize();
}

static bool CemuWebLaunch(const fs::path& launchPath)
{
	TitleInfo launchTitle{launchPath};
	if (launchTitle.IsValid())
	{
		// make sibling folders (update / DLC) visible to the title list
		CafeTitleList::AddScanPath(launchPath.parent_path());
		CafeTitleList::Refresh();
		CafeTitleList::WaitForMandatoryScan();
		CafeTitleList::AddTitleFromPath(launchPath);
		TitleId baseTitleId;
		if (!CafeTitleList::FindBaseTitleId(launchTitle.GetAppTitleId(), baseTitleId))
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
#endif

int main(int argc, char* argv[])
{
	printf("[Cemu] Cemu Web starting\n");
#if defined(CEMU_WEB_WASMFS)
	WebMountOPFS();
	// game files served over HTTP (dev server /rom/ or the service worker /local/)
	if (const char* gameUrl = getenv("CEMU_GAME_URL"))
	{
		int n = WebHttpFS_Mount(gameUrl, "/game");
		printf("[Cemu] %s mounted at /game (%d files)\n", gameUrl, n);
	}
#endif
	WindowSystem::Create();
	fs::path userRoot = "/cemu";
	if (const char* env = getenv("CEMU_USER_DIR"))
		userRoot = env;
	CemuWebInit(userRoot);
	if (argc < 2)
	{
		printf("[Cemu] no game given\n");
		return 0;
	}
	if (!CemuWebLaunch(_utf8ToPath(argv[1])))
		return 1;
	// keep the runtime alive, emulation runs on its own threads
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
		printf("[Cemu] frames/s: %llu  total frames: %llu  draws: %llu  guest MHz: %.1f\n", (unsigned long long)(swaps - lastSwaps), (unsigned long long)swaps, (unsigned long long)draws, (double)(cycles - lastCycles) / 1e6);
		lastSwaps = swaps;
		lastCycles = cycles;
		uint64 sw = g_webFiberSwitches.load();
		{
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
		}
		lastSwitches = sw;
		{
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
