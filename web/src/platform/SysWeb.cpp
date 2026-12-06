// libc functions that musl/Emscripten does not provide
#include <sys/sysinfo.h>
#include <cstring>
#include <emscripten/heap.h>

extern "C" int sysinfo(struct sysinfo* info)
{
	memset(info, 0, sizeof(*info));
	info->totalram = 4096u * 1024u * 1024u - 1; // report "4GB" to the emulator
	info->freeram = info->totalram / 2;
	info->mem_unit = 1;
	info->procs = 1;
	return 0;
}

#include <pthread.h>
extern "C" int pthread_setname_np(pthread_t thread, const char* name)
{
	return 0;
}

// Fallback stub for non-browser builds (e.g. cemu_node). Browser builds (cemu_web)
// link WebNet.cpp with a strong socket() implementation over the WebSocket bridge.
#include <sys/socket.h>
#include <errno.h>
extern "C" __attribute__((weak)) int socket(int domain, int type, int protocol)
{
	errno = EAFNOSUPPORT;
	return -1;
}
