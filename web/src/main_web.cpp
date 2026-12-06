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
#include "Cemu/Logging/CemuLogging.h"
#include <emscripten.h>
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
	ActiveSettings::Init();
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

	TitleInfo launchTitle{launchPath};
	if (launchTitle.IsValid())
	{
		// For non-MLC titles, make sibling folders (update / DLC) visible to the title list.
		// For MLC titles, SetMLCPath() already scans usr/title and sys/title cleanly via ScanMLCPath.
		if (!isMlcTitle)
			CafeTitleList::AddScanPath(launchPath.parent_path());
		CafeTitleList::Refresh();
		if (isMlcTitle)
		{
			// CafeTitleList::Refresh() clears sTLIsScanMandatory, so WaitForMandatoryScan()
			// returns immediately. Wait for the async MLC scan to complete before launching
			// Wii U Menu so MCP_TitleList / MCP_TitleListByAppType sees Mii Maker & system titles.
			while (CafeTitleList::IsScanning())
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		else
		{
			CafeTitleList::WaitForMandatoryScan();
		}
		CafeTitleList::AddTitleFromPath(launchPath);
		// When launching a system title (e.g. Wii U Menu), register unpacked titles under /game
		// after the scan finishes so they appear in the Wii U Menu without walking mlc01 dumps.
		std::error_code ec;
		if (isMlcTitle && fs::is_directory("/game", ec))
		{
			for (auto& entry : fs::directory_iterator("/game", ec))
			{
				if (!entry.is_directory(ec))
					continue;
				if (fs::is_directory(entry.path() / "meta", ec) &&
					fs::is_directory(entry.path() / "code", ec) &&
					fs::is_directory(entry.path() / "content", ec))
					CafeTitleList::AddTitleFromPath(entry.path());
			}
			printf("[Cemu] TitleList ready (%zu titles)\n", CafeTitleList::GetAllTitleIds().size());
		}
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
