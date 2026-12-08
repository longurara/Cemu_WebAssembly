// WebAssembly crash/exception logging: connects std::set_terminate and on-demand JS crash dumps
// to Cemu's cross-platform ExceptionHandler_LogGeneralInfo (game info, PPC registers, stack, threads).
#include "Common/ExceptionHandler/ExceptionHandler.h"
#include "Cemu/Logging/CemuLogging.h"
#include <emscripten.h>
#include <exception>
#include <cstdio>

static void WebTerminateHandler()
{
	if (CrashLog_Create())
	{
		CrashLog_WriteLine("Crashlog for Cemu Web (std::terminate)");
		if (auto ep = std::current_exception())
		{
			try { std::rethrow_exception(ep); }
			catch (const std::exception& ex)
			{
				CrashLog_WriteLine(fmt::format("Uncaught C++ exception: {}", ex.what()));
			}
			catch (...)
			{
				CrashLog_WriteLine("Uncaught unknown C++ exception");
			}
		}
		ExceptionHandler_LogGeneralInfo();
		cemuLog_waitForFlush();
	}
	abort();
}

void ExceptionHandler_Init()
{
	std::set_terminate(WebTerminateHandler);
}

extern "C" EMSCRIPTEN_KEEPALIVE void cemu_web_dump_crashlog(const char* reason)
{
	CrashLog_SetOutputChannels(true, true);
	CrashLog_WriteLine("=========================================");
	CrashLog_WriteLine(reason && *reason ? fmt::format("Cemu Web Diagnostic Crash Dump: {}", reason)
	                                     : "Cemu Web Diagnostic Crash Dump");
	ExceptionHandler_LogGeneralInfo();
	cemuLog_waitForFlush();
}
