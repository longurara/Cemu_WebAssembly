// POSIX socket + DNS implementation for Cemu Web (Emscripten WasmFS + pthreads).
//
// Multiplexes TCP, UDP, listening sockets, and IPv4 DNS lookups over a single
// browser WebSocket (/ws-net) hosted by web/serve.mjs.
//
// Threading model:
//   - Browser main thread (web/shell/net.js) never blocks or takes mutexes:
//     * TX: Wasm pthreads write framed messages into g_txRing (under g_txMutex),
//           then fire MAIN_THREAD_ASYNC_EM_ASM to notify net.js to drain & ws.send().
//     * RX: net.js ws.onmessage writes framed messages into g_rxRing and wakes the
//           single C++ demux thread (WebNetRxThread) via Atomics.notify() on rxSeq.
//   - WebNetRxThread sleeps on emscripten_futex_wait(&rxSeq), drains g_rxRing, updates
//     socket/DNS state under g_netMutex, and notifies g_netCv to wake threads blocked
//     in connect(), recv(), recvfrom(), accept(), poll(), select(), or getaddrinfo().
//   - Socket FDs occupy [SOCK_FD_BASE, SOCK_FD_LIMIT) = [512, 1024), strictly < FD_SETSIZE
//     so select() fd_set bitmasks work cleanly without colliding with WasmFS file FDs.
//   - Local AF_UNIX socketpair() (used by libcurl curl_multi_wakeup) is handled in-memory.

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <wasi/api.h>
#include <emscripten.h>
#include <emscripten/threading.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

extern "C" {
int __syscall_fcntl64(int fd, int cmd, ...);
int __syscall_ioctl(int fd, int request, ...);
int __syscall_poll_nonblocking(struct pollfd* fds, nfds_t nfds);
}

namespace {

// ---------- Shared memory ring buffers (must match web/shell/net.js) ----------

static constexpr uint32_t WEBNET_TX_CAP = 2 * 1024 * 1024; // 2 MB, power of 2
static constexpr uint32_t WEBNET_RX_CAP = 4 * 1024 * 1024; // 4 MB, power of 2

static constexpr int SOCK_FD_BASE = 512;
static constexpr int SOCK_FD_COUNT = 512; // FDs 512..1023 (< FD_SETSIZE 1024)
static constexpr int SOCK_FD_LIMIT = SOCK_FD_BASE + SOCK_FD_COUNT;

// Wire protocol opcodes (must match web/serve.mjs)
static constexpr uint8_t MSG_DNS_REQ = 0x01;
static constexpr uint8_t MSG_TCP_OPEN = 0x02;
static constexpr uint8_t MSG_UDP_OPEN = 0x03;
static constexpr uint8_t MSG_TCP_SEND = 0x04;
static constexpr uint8_t MSG_UDP_SEND = 0x05;
static constexpr uint8_t MSG_SOCK_CLOSE = 0x06;
static constexpr uint8_t MSG_SOCK_SHUTDOWN = 0x07;
static constexpr uint8_t MSG_TCP_LISTEN = 0x08;
static constexpr uint8_t MSG_SOCK_OPT = 0x09;

static constexpr uint8_t MSG_DNS_RESP = 0x81;
static constexpr uint8_t MSG_OPEN_RESP = 0x82;
static constexpr uint8_t MSG_TCP_DATA = 0x84;
static constexpr uint8_t MSG_UDP_DATA = 0x85;
static constexpr uint8_t MSG_SOCK_EOF = 0x86;
static constexpr uint8_t MSG_TCP_ACCEPT = 0x88;
static constexpr uint8_t MSG_BRIDGE_RESET = 0xFF;

struct alignas(64) WebNetShm {
	std::atomic<int32_t> txHead{0};      // [0]
	std::atomic<int32_t> txTail{0};      // [1]
	std::atomic<int32_t> rxHead{0};      // [2]
	std::atomic<int32_t> rxTail{0};      // [3]
	std::atomic<int32_t> rxSeq{0};       // [4]
	std::atomic<int32_t> bridgeState{0}; // [5] 0=connecting, 1=open, 2=unavailable
	uint32_t txBufPtr = 0;               // [6]
	uint32_t txCap = WEBNET_TX_CAP;      // [7]
	uint32_t rxBufPtr = 0;               // [8]
	uint32_t rxCap = WEBNET_RX_CAP;      // [9]
};

alignas(64) static uint8_t g_txBuf[WEBNET_TX_CAP];
alignas(64) static uint8_t g_rxBuf[WEBNET_RX_CAP];
static WebNetShm g_shm;
static std::mutex g_txMutex;
static std::once_flag g_rxThreadOnce;

// ---------- Little-endian helpers ----------

static inline void PutU16LE(uint8_t* p, uint16_t v) {
	p[0] = (uint8_t)(v & 0xFF);
	p[1] = (uint8_t)((v >> 8) & 0xFF);
}
static inline void PutU32LE(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t)(v & 0xFF);
	p[1] = (uint8_t)((v >> 8) & 0xFF);
	p[2] = (uint8_t)((v >> 16) & 0xFF);
	p[3] = (uint8_t)((v >> 24) & 0xFF);
}
static inline uint16_t GetU16LE(const uint8_t* p) {
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t GetU32LE(const uint8_t* p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline int32_t GetI32LE(const uint8_t* p) {
	return (int32_t)GetU32LE(p);
}

static inline void RingWrite(uint8_t* buf, uint32_t cap, uint32_t pos, const uint8_t* src, uint32_t len) {
	const uint32_t mask = cap - 1;
	const uint32_t idx = pos & mask;
	const uint32_t first = std::min(len, cap - idx);
	memcpy(buf + idx, src, first);
	if (first < len)
		memcpy(buf, src + first, len - first);
}

static inline void RingRead(const uint8_t* buf, uint32_t cap, uint32_t pos, uint8_t* dst, uint32_t len) {
	const uint32_t mask = cap - 1;
	const uint32_t idx = pos & mask;
	const uint32_t first = std::min(len, cap - idx);
	memcpy(dst, buf + idx, first);
	if (first < len)
		memcpy(dst + first, buf, len - first);
}

static inline void TriggerJsFlush() {
	MAIN_THREAD_ASYNC_EM_ASM({
		if (window.__cemuNetFlush) window.__cemuNetFlush();
	});
}

static bool SendBridgeFrame(const uint8_t* data, uint32_t len) {
	if (len + 4 > WEBNET_TX_CAP)
		return false;
	std::lock_guard<std::mutex> lock(g_txMutex);
	const uint32_t need = 4 + len;
	int spins = 0;
	while (true) {
		if (g_shm.bridgeState.load(std::memory_order_acquire) == 2)
			return false;
		const uint32_t head = (uint32_t)g_shm.txHead.load(std::memory_order_relaxed);
		const uint32_t tail = (uint32_t)g_shm.txTail.load(std::memory_order_acquire);
		const uint32_t used = head - tail;
		if (WEBNET_TX_CAP - used >= need) {
			uint8_t hdr[4];
			PutU32LE(hdr, len);
			RingWrite(g_txBuf, WEBNET_TX_CAP, head, hdr, 4);
			if (len > 0)
				RingWrite(g_txBuf, WEBNET_TX_CAP, head + 4, data, len);
			g_shm.txHead.store((int32_t)(head + need), std::memory_order_release);
			TriggerJsFlush();
			return true;
		}
		TriggerJsFlush();
		if (++spins > 500)
			return false;
		emscripten_futex_wait((volatile void*)&g_shm.txTail, (uint32_t)tail, 10.0);
	}
}

// ---------- Socket & DNS state ----------

enum class SockState {
	Created,
	Opening,   // TCP connecting or UDP binding or TCP listening
	Connected, // TCP connected or UDP bound/ready
	Listening,
	Error,
	Closed,
};

struct UdpPacket {
	uint32_t ip;   // network byte order (sin_addr.s_addr)
	uint16_t port; // host byte order
	std::vector<uint8_t> data;
};

struct AcceptedConn {
	uint32_t remoteId;
	uint32_t peerIp;
	uint16_t peerPort;
};

struct NetSocket {
	int fd = -1;
	uint32_t remoteId = 0; // ID on Node.js bridge (0 if not yet opened remotely)
	int domain = AF_INET;
	int type = SOCK_STREAM; // SOCK_STREAM or SOCK_DGRAM
	int protocol = 0;
	bool nonBlocking = false;
	bool isLocalPair = false;
	int pairFd = -1;

	SockState state = SockState::Created;
	int lastErr = 0; // cleared by getsockopt(SO_ERROR)
	bool eof = false;
	int eofErr = 0;
	bool shutRd = false;
	bool shutWr = false;

	uint32_t localIp = 0;    // network byte order
	uint16_t localPort = 0;  // host byte order
	uint32_t peerIp = 0;     // network byte order
	uint16_t peerPort = 0;   // host byte order
	bool hasPeer = false;

	int rcvTimeoutMs = 0;
	int sndTimeoutMs = 0;
	int rcvBuf = 131072;
	int sndBuf = 131072;
	bool reuseAddr = false;
	bool tcpNoDelay = true;
	bool keepAlive = false;

	std::deque<uint8_t> rxBuf;
	std::deque<UdpPacket> udpQueue;
	std::deque<AcceptedConn> acceptQueue;
};

struct DnsPending {
	bool done = false;
	int err = 0;
	std::vector<uint32_t> ips; // network byte order
};

struct DnsCacheEntry {
	std::chrono::steady_clock::time_point expiry;
	std::vector<uint32_t> ips;
};

static std::mutex g_netMutex;
static std::condition_variable g_netCv;
static std::shared_ptr<NetSocket> g_sockets[SOCK_FD_COUNT];
static std::unordered_map<uint32_t, std::shared_ptr<NetSocket>> g_remoteMap;
static std::unordered_map<uint32_t, std::shared_ptr<DnsPending>> g_dnsPending;
static std::unordered_map<std::string, DnsCacheEntry> g_dnsCache;
static uint32_t g_nextRemoteId = 1;
static uint32_t g_nextDnsId = 1;

static inline bool IsNetFd(int fd) {
	return fd >= SOCK_FD_BASE && fd < SOCK_FD_LIMIT;
}

static std::shared_ptr<NetSocket> GetSocketLocked(int fd) {
	if (!IsNetFd(fd))
		return nullptr;
	return g_sockets[fd - SOCK_FD_BASE];
}

static int AllocSocketLocked(const std::shared_ptr<NetSocket>& sock) {
	for (int i = 0; i < SOCK_FD_COUNT; i++) {
		if (!g_sockets[i]) {
			sock->fd = SOCK_FD_BASE + i;
			g_sockets[i] = sock;
			return sock->fd;
		}
	}
	return -1;
}

static uint32_t AllocRemoteIdLocked() {
	uint32_t id = g_nextRemoteId++;
	if (g_nextRemoteId >= 0x7FFFFFFEu)
		g_nextRemoteId = 1;
	return id;
}

static void HandleRxFrame(const uint8_t* msg, uint32_t len) {
	if (len < 1)
		return;
	const uint8_t type = msg[0];
	std::lock_guard<std::mutex> lock(g_netMutex);

	switch (type) {
	case MSG_BRIDGE_RESET: {
		for (auto& kv : g_remoteMap) {
			auto& s = kv.second;
			if (s->state == SockState::Opening) {
				s->state = SockState::Error;
				s->lastErr = ECONNRESET;
			}
			s->eof = true;
			if (!s->eofErr)
				s->eofErr = ECONNRESET;
		}
		g_remoteMap.clear();
		for (auto& kv : g_dnsPending) {
			kv.second->done = true;
			kv.second->err = ECONNRESET;
		}
		g_netCv.notify_all();
		break;
	}
	case MSG_DNS_RESP: {
		if (len < 11)
			return;
		const uint32_t reqId = GetU32LE(msg + 1);
		const int32_t err = GetI32LE(msg + 5);
		const uint16_t count = GetU16LE(msg + 9);
		auto it = g_dnsPending.find(reqId);
		if (it == g_dnsPending.end())
			return;
		auto req = it->second;
		req->err = err;
		req->ips.clear();
		for (uint16_t i = 0; i < count && (uint32_t)(11 + (i + 1) * 4) <= len; i++) {
			uint32_t ip = 0;
			memcpy(&ip, msg + 11 + i * 4, 4);
			req->ips.push_back(ip);
		}
		req->done = true;
		g_netCv.notify_all();
		break;
	}
	case MSG_OPEN_RESP: {
		if (len < 15)
			return;
		const uint32_t remoteId = GetU32LE(msg + 1);
		const int32_t err = GetI32LE(msg + 5);
		uint32_t localIp = 0;
		memcpy(&localIp, msg + 9, 4);
		const uint16_t localPort = GetU16LE(msg + 13);
		auto it = g_remoteMap.find(remoteId);
		if (it == g_remoteMap.end())
			return;
		auto s = it->second;
		if (err == 0) {
			s->localIp = localIp;
			s->localPort = localPort;
			s->lastErr = 0;
			if (s->state == SockState::Opening)
				s->state = (s->type == SOCK_STREAM && s->peerPort == 0 && !s->hasPeer) ? SockState::Listening : SockState::Connected;
		} else {
			s->lastErr = err;
			s->state = SockState::Error;
			s->eof = true;
			s->eofErr = err;
			g_remoteMap.erase(it);
			s->remoteId = 0;
		}
		g_netCv.notify_all();
		break;
	}
	case MSG_TCP_DATA: {
		if (len < 5)
			return;
		const uint32_t remoteId = GetU32LE(msg + 1);
		auto it = g_remoteMap.find(remoteId);
		if (it == g_remoteMap.end())
			return;
		auto s = it->second;
		if (!s->shutRd && len > 5) {
			s->rxBuf.insert(s->rxBuf.end(), msg + 5, msg + len);
			g_netCv.notify_all();
		}
		break;
	}
	case MSG_UDP_DATA: {
		if (len < 11)
			return;
		const uint32_t remoteId = GetU32LE(msg + 1);
		auto it = g_remoteMap.find(remoteId);
		if (it == g_remoteMap.end())
			return;
		auto s = it->second;
		if (!s->shutRd) {
			UdpPacket pkt;
			memcpy(&pkt.ip, msg + 5, 4);
			pkt.port = GetU16LE(msg + 9);
			pkt.data.assign(msg + 11, msg + len);
			if (s->udpQueue.size() < 512)
				s->udpQueue.push_back(std::move(pkt));
			g_netCv.notify_all();
		}
		break;
	}
	case MSG_SOCK_EOF: {
		if (len < 9)
			return;
		const uint32_t remoteId = GetU32LE(msg + 1);
		const int32_t err = GetI32LE(msg + 5);
		auto it = g_remoteMap.find(remoteId);
		if (it == g_remoteMap.end())
			return;
		auto s = it->second;
		s->eof = true;
		if (err != 0) {
			s->eofErr = err;
			s->lastErr = err;
		}
		g_netCv.notify_all();
		break;
	}
	case MSG_TCP_ACCEPT: {
		if (len < 15)
			return;
		const uint32_t listenId = GetU32LE(msg + 1);
		const uint32_t newRemoteId = GetU32LE(msg + 5);
		uint32_t peerIp = 0;
		memcpy(&peerIp, msg + 9, 4);
		const uint16_t peerPort = GetU16LE(msg + 13);
		auto it = g_remoteMap.find(listenId);
		if (it == g_remoteMap.end()) {
			uint8_t closeMsg[5] = {MSG_SOCK_CLOSE};
			PutU32LE(closeMsg + 1, newRemoteId);
			SendBridgeFrame(closeMsg, sizeof(closeMsg));
			return;
		}
		// Pre-create a placeholder NetSocket in g_remoteMap so early TCP_DATA arriving
		// before accept() is buffered instead of dropped.
		auto child = std::make_shared<NetSocket>();
		child->remoteId = newRemoteId;
		child->domain = AF_INET;
		child->type = SOCK_STREAM;
		child->state = SockState::Connected;
		child->peerIp = peerIp;
		child->peerPort = peerPort;
		child->hasPeer = true;
		g_remoteMap[newRemoteId] = child;
		it->second->acceptQueue.push_back({newRemoteId, peerIp, peerPort});
		g_netCv.notify_all();
		break;
	}
	default:
		break;
	}
}

static void WebNetRxLoop() {
	std::vector<uint8_t> frame;
	while (true) {
		int32_t seq = g_shm.rxSeq.load(std::memory_order_acquire);
		bool processed = false;
		while (true) {
			const uint32_t head = (uint32_t)g_shm.rxHead.load(std::memory_order_acquire);
			const uint32_t tail = (uint32_t)g_shm.rxTail.load(std::memory_order_relaxed);
			const uint32_t avail = head - tail;
			if (avail < 4)
				break;
			uint8_t hdr[4];
			RingRead(g_rxBuf, WEBNET_RX_CAP, tail, hdr, 4);
			const uint32_t msgLen = GetU32LE(hdr);
			if (avail < 4 + msgLen)
				break;
			frame.resize(msgLen);
			if (msgLen > 0)
				RingRead(g_rxBuf, WEBNET_RX_CAP, tail + 4, frame.data(), msgLen);
			g_shm.rxTail.store((int32_t)(tail + 4 + msgLen), std::memory_order_release);
			HandleRxFrame(frame.data(), msgLen);
			processed = true;
		}
		if (!processed) {
			// Also wake waiters if bridgeState changed
			{
				std::lock_guard<std::mutex> lock(g_netMutex);
				g_netCv.notify_all();
			}
			emscripten_futex_wait((volatile void*)&g_shm.rxSeq, (uint32_t)seq, 100.0);
		}
	}
}

static void EnsureInitialized() {
	std::call_once(g_rxThreadOnce, []() {
		g_shm.txBufPtr = (uint32_t)(uintptr_t)g_txBuf;
		g_shm.txCap = WEBNET_TX_CAP;
		g_shm.rxBufPtr = (uint32_t)(uintptr_t)g_rxBuf;
		g_shm.rxCap = WEBNET_RX_CAP;
		std::thread(WebNetRxLoop).detach();
	});
}

static bool WaitBridgeReady(int timeoutMs = 3000) {
	EnsureInitialized();
	int st = g_shm.bridgeState.load(std::memory_order_acquire);
	if (st == 1)
		return true;
	if (st == 2)
		return false;
	auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
	std::unique_lock<std::mutex> lock(g_netMutex);
	while ((st = g_shm.bridgeState.load(std::memory_order_acquire)) == 0) {
		if (g_netCv.wait_until(lock, deadline) == std::cv_status::timeout)
			break;
	}
	return g_shm.bridgeState.load(std::memory_order_acquire) == 1;
}

static bool EnsureUdpOpenLocked(std::unique_lock<std::mutex>& lock, const std::shared_ptr<NetSocket>& s, uint32_t bindIp, uint16_t bindPort) {
	if (s->remoteId != 0 && s->state == SockState::Connected)
		return true;
	if (s->remoteId == 0) {
		if (g_shm.bridgeState.load(std::memory_order_acquire) != 1) {
			lock.unlock();
			bool ok = WaitBridgeReady();
			lock.lock();
			if (!ok) {
				s->lastErr = ENETUNREACH;
				return false;
			}
		}
		if (s->state == SockState::Closed) {
			s->lastErr = EBADF;
			return false;
		}
		s->remoteId = AllocRemoteIdLocked();
		s->state = SockState::Opening;
		g_remoteMap[s->remoteId] = s;
		uint8_t msg[11];
		msg[0] = MSG_UDP_OPEN;
		PutU32LE(msg + 1, s->remoteId);
		memcpy(msg + 5, &bindIp, 4);
		PutU16LE(msg + 9, bindPort);
		if (!SendBridgeFrame(msg, sizeof(msg))) {
			g_remoteMap.erase(s->remoteId);
			s->remoteId = 0;
			s->state = SockState::Error;
			s->lastErr = ENETUNREACH;
			return false;
		}
	}
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (s->state == SockState::Opening) {
		if (g_netCv.wait_until(lock, deadline) == std::cv_status::timeout) {
			s->lastErr = ETIMEDOUT;
			return false;
		}
	}
	return s->state == SockState::Connected;
}

static short ComputePollEventsLocked(const std::shared_ptr<NetSocket>& s, short requested) {
	short rev = 0;
	if (!s || s->state == SockState::Closed)
		return POLLNVAL;

	if (s->state == SockState::Error) {
		rev |= POLLERR | POLLHUP;
		if (requested & POLLOUT)
			rev |= POLLOUT;
		if (requested & POLLIN)
			rev |= POLLIN;
		return rev;
	}

	if (s->state == SockState::Listening) {
		if ((requested & POLLIN) && !s->acceptQueue.empty())
			rev |= POLLIN;
		if (s->eof)
			rev |= POLLHUP;
		return rev;
	}

	if (s->state == SockState::Opening) {
		// Still connecting: neither readable nor writable yet
		return 0;
	}

	// Connected (or Created UDP)
	if (s->type == SOCK_DGRAM) {
		if ((requested & POLLIN) && !s->udpQueue.empty())
			rev |= POLLIN;
		if (requested & POLLOUT)
			rev |= POLLOUT;
	} else {
		if ((requested & POLLIN) && (!s->rxBuf.empty() || s->eof))
			rev |= POLLIN;
		if ((requested & POLLOUT) && !s->shutWr && s->state == SockState::Connected)
			rev |= POLLOUT;
		if (s->eof && s->rxBuf.empty()) {
			if (s->eofErr)
				rev |= POLLERR | POLLHUP;
			else if (s->shutWr)
				rev |= POLLHUP;
		}
	}
	return rev;
}

static uint16_t ParseServicePort(const char* serv) {
	if (!serv || !*serv)
		return 0;
	char* end = nullptr;
	unsigned long v = strtoul(serv, &end, 10);
	if (end != serv && *end == '\0' && v <= 65535)
		return (uint16_t)v;
	if (strcasecmp(serv, "http") == 0)
		return 80;
	if (strcasecmp(serv, "https") == 0)
		return 443;
	if (strcasecmp(serv, "domain") == 0 || strcasecmp(serv, "dns") == 0)
		return 53;
	if (strcasecmp(serv, "ftp") == 0)
		return 21;
	if (strcasecmp(serv, "ws") == 0)
		return 80;
	if (strcasecmp(serv, "wss") == 0)
		return 443;
	return 0;
}

static int ResolveHostIPv4(const char* host, std::vector<uint32_t>& outIps) {
	outIps.clear();
	if (!host || !*host) {
		outIps.push_back(htonl(INADDR_LOOPBACK));
		return 0;
	}

	struct in_addr numAddr;
	if (inet_pton(AF_INET, host, &numAddr) == 1) {
		outIps.push_back(numAddr.s_addr);
		return 0;
	}

	if (strcasecmp(host, "localhost") == 0) {
		outIps.push_back(htonl(INADDR_LOOPBACK));
		return 0;
	}

	const std::string key(host);
	const auto now = std::chrono::steady_clock::now();
	{
		std::lock_guard<std::mutex> lock(g_netMutex);
		auto it = g_dnsCache.find(key);
		if (it != g_dnsCache.end() && it->second.expiry > now) {
			outIps = it->second.ips;
			return 0;
		}
	}

	if (!WaitBridgeReady())
		return EAI_AGAIN;

	auto pending = std::make_shared<DnsPending>();
	uint32_t reqId = 0;
	{
		std::lock_guard<std::mutex> lock(g_netMutex);
		reqId = g_nextDnsId++;
		if (g_nextDnsId == 0)
			g_nextDnsId = 1;
		g_dnsPending[reqId] = pending;
	}

	const size_t hostLen = std::min<size_t>(strlen(host), 1024);
	std::vector<uint8_t> req(7 + hostLen);
	req[0] = MSG_DNS_REQ;
	PutU32LE(req.data() + 1, reqId);
	PutU16LE(req.data() + 5, (uint16_t)hostLen);
	memcpy(req.data() + 7, host, hostLen);

	if (!SendBridgeFrame(req.data(), (uint32_t)req.size())) {
		std::lock_guard<std::mutex> lock(g_netMutex);
		g_dnsPending.erase(reqId);
		return EAI_AGAIN;
	}

	std::unique_lock<std::mutex> lock(g_netMutex);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (!pending->done) {
		if (g_netCv.wait_until(lock, deadline) == std::cv_status::timeout) {
			g_dnsPending.erase(reqId);
			return EAI_AGAIN;
		}
	}
	g_dnsPending.erase(reqId);

	if (pending->err != 0 || pending->ips.empty())
		return EAI_NONAME;

	outIps = pending->ips;
	g_dnsCache[key] = {std::chrono::steady_clock::now() + std::chrono::seconds(60), outIps};
	return 0;
}

static int CloseNetSocket(int fd) {
	uint32_t remoteToClose = 0;
	{
		std::lock_guard<std::mutex> lock(g_netMutex);
		auto s = GetSocketLocked(fd);
		if (!s) {
			errno = EBADF;
			return -1;
		}
		g_sockets[fd - SOCK_FD_BASE].reset();
		s->state = SockState::Closed;
		s->eof = true;
		if (s->isLocalPair && s->pairFd >= 0) {
			if (auto peer = GetSocketLocked(s->pairFd)) {
				peer->eof = true;
				peer->pairFd = -1;
			}
			s->pairFd = -1;
		}
		if (s->remoteId != 0) {
			remoteToClose = s->remoteId;
			g_remoteMap.erase(s->remoteId);
			s->remoteId = 0;
		}
		// Clean up any unaccepted child sockets queued on a listening socket
		for (auto& acc : s->acceptQueue) {
			g_remoteMap.erase(acc.remoteId);
			uint8_t cm[5] = {MSG_SOCK_CLOSE};
			PutU32LE(cm + 1, acc.remoteId);
			SendBridgeFrame(cm, sizeof(cm));
		}
		s->acceptQueue.clear();
		g_netCv.notify_all();
	}
	if (remoteToClose != 0) {
		uint8_t msg[5] = {MSG_SOCK_CLOSE};
		PutU32LE(msg + 1, remoteToClose);
		SendBridgeFrame(msg, sizeof(msg));
	}
	return 0;
}

} // namespace

// ---------- Exported JS shm hook ----------

extern "C" EMSCRIPTEN_KEEPALIVE void* cemu_web_net_shm() {
	EnsureInitialized();
	return &g_shm;
}

// ---------- POSIX socket API ----------

extern "C" {

int socket(int domain, int type, int protocol) {
	EnsureInitialized();
	const int baseType = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
	if (domain != AF_INET) {
		errno = EAFNOSUPPORT;
		return -1;
	}
	if (baseType != SOCK_STREAM && baseType != SOCK_DGRAM) {
		errno = EPROTONOSUPPORT;
		return -1;
	}

	auto s = std::make_shared<NetSocket>();
	s->domain = domain;
	s->type = baseType;
	s->protocol = protocol;
	s->nonBlocking = (type & SOCK_NONBLOCK) != 0;

	std::lock_guard<std::mutex> lock(g_netMutex);
	int fd = AllocSocketLocked(s);
	if (fd < 0) {
		errno = EMFILE;
		return -1;
	}
	return fd;
}

int socketpair(int domain, int type, int protocol, int sv[2]) {
	EnsureInitialized();
	if (!sv) {
		errno = EFAULT;
		return -1;
	}
	const int baseType = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
	auto a = std::make_shared<NetSocket>();
	auto b = std::make_shared<NetSocket>();
	a->domain = b->domain = domain;
	a->type = b->type = baseType;
	a->protocol = b->protocol = protocol;
	a->nonBlocking = b->nonBlocking = (type & SOCK_NONBLOCK) != 0;
	a->isLocalPair = b->isLocalPair = true;
	a->state = b->state = SockState::Connected;

	std::lock_guard<std::mutex> lock(g_netMutex);
	int fda = AllocSocketLocked(a);
	if (fda < 0) {
		errno = EMFILE;
		return -1;
	}
	int fdb = AllocSocketLocked(b);
	if (fdb < 0) {
		g_sockets[fda - SOCK_FD_BASE].reset();
		errno = EMFILE;
		return -1;
	}
	a->pairFd = fdb;
	b->pairFd = fda;
	sv[0] = fda;
	sv[1] = fdb;
	return 0;
}

int bind(int sockfd, const struct sockaddr* addr, socklen_t addrlen) {
	if (!addr || addrlen < (socklen_t)sizeof(struct sockaddr_in)) {
		errno = EINVAL;
		return -1;
	}
	if (addr->sa_family != AF_INET) {
		errno = EAFNOSUPPORT;
		return -1;
	}
	const auto* sin = (const struct sockaddr_in*)addr;
	const uint32_t ip = sin->sin_addr.s_addr;
	const uint16_t port = ntohs(sin->sin_port);

	std::unique_lock<std::mutex> lock(g_netMutex);
	auto s = GetSocketLocked(sockfd);
	if (!s) {
		errno = EBADF;
		return -1;
	}
	s->localIp = ip;
	s->localPort = port;
	if (s->type == SOCK_DGRAM) {
		if (!EnsureUdpOpenLocked(lock, s, ip, port)) {
			errno = s->lastErr ? s->lastErr : ENETUNREACH;
			return -1;
		}
	}
	return 0;
}

int listen(int sockfd, int backlog) {
	std::unique_lock<std::mutex> lock(g_netMutex);
	auto s = GetSocketLocked(sockfd);
	if (!s) {
		errno = EBADF;
		return -1;
	}
	if (s->type != SOCK_STREAM) {
		errno = EOPNOTSUPP;
		return -1;
	}
	if (g_shm.bridgeState.load(std::memory_order_acquire) != 1) {
		lock.unlock();
		bool ok = WaitBridgeReady();
		lock.lock();
		if (!ok) {
			errno = ENETUNREACH;
			return -1;
		}
	}
	s->remoteId = AllocRemoteIdLocked();
	s->state = SockState::Opening;
	s->hasPeer = false;
	s->peerPort = 0;
	g_remoteMap[s->remoteId] = s;

	uint8_t msg[13];
	msg[0] = MSG_TCP_LISTEN;
	PutU32LE(msg + 1, s->remoteId);
	memcpy(msg + 5, &s->localIp, 4);
	PutU16LE(msg + 9, s->localPort);
	PutU16LE(msg + 11, (uint16_t)std::clamp(backlog, 1, 128));
	if (!SendBridgeFrame(msg, sizeof(msg))) {
		g_remoteMap.erase(s->remoteId);
		s->remoteId = 0;
		s->state = SockState::Error;
		errno = ENETUNREACH;
		return -1;
	}

	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (s->state == SockState::Opening) {
		if (g_netCv.wait_until(lock, deadline) == std::cv_status::timeout) {
			errno = ETIMEDOUT;
			return -1;
		}
	}
	if (s->state != SockState::Listening) {
		errno = s->lastErr ? s->lastErr : EADDRINUSE;
		return -1;
	}
	return 0;
}

int accept4(int sockfd, struct sockaddr* addr, socklen_t* addrlen, int flags) {
	std::unique_lock<std::mutex> lock(g_netMutex);
	auto s = GetSocketLocked(sockfd);
	if (!s) {
		errno = EBADF;
		return -1;
	}
	if (s->state != SockState::Listening) {
		errno = EINVAL;
		return -1;
	}
	while (s->acceptQueue.empty()) {
		if (s->eof || s->state == SockState::Closed) {
			errno = ECONNABORTED;
			return -1;
		}
		if (s->nonBlocking) {
			errno = EAGAIN;
			return -1;
		}
		g_netCv.wait(lock);
	}
	AcceptedConn acc = s->acceptQueue.front();
	s->acceptQueue.pop_front();

	auto it = g_remoteMap.find(acc.remoteId);
	std::shared_ptr<NetSocket> child;
	if (it != g_remoteMap.end()) {
		child = it->second;
	} else {
		child = std::make_shared<NetSocket>();
		child->remoteId = acc.remoteId;
		child->domain = AF_INET;
		child->type = SOCK_STREAM;
		child->state = SockState::Connected;
		child->eof = true;
		child->peerIp = acc.peerIp;
		child->peerPort = acc.peerPort;
		child->hasPeer = true;
	}
	child->nonBlocking = (flags & SOCK_NONBLOCK) != 0;
	int newFd = AllocSocketLocked(child);
	if (newFd < 0) {
		g_remoteMap.erase(acc.remoteId);
		uint8_t cm[5] = {MSG_SOCK_CLOSE};
		PutU32LE(cm + 1, acc.remoteId);
		SendBridgeFrame(cm, sizeof(cm));
		errno = EMFILE;
		return -1;
	}
	if (addr && addrlen && *addrlen >= (socklen_t)sizeof(struct sockaddr_in)) {
		auto* sin = (struct sockaddr_in*)addr;
		memset(sin, 0, sizeof(*sin));
		sin->sin_family = AF_INET;
		sin->sin_port = htons(acc.peerPort);
		sin->sin_addr.s_addr = acc.peerIp;
		*addrlen = sizeof(struct sockaddr_in);
	}
	return newFd;
}

int accept(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
	return accept4(sockfd, addr, addrlen, 0);
}

int connect(int sockfd, const struct sockaddr* addr, socklen_t addrlen) {
	if (!addr || addrlen < (socklen_t)sizeof(struct sockaddr_in)) {
		errno = EINVAL;
		return -1;
	}
	if (addr->sa_family != AF_INET) {
		errno = EAFNOSUPPORT;
		return -1;
	}
	const auto* sin = (const struct sockaddr_in*)addr;
	const uint32_t ip = sin->sin_addr.s_addr;
	const uint16_t port = ntohs(sin->sin_port);

	std::unique_lock<std::mutex> lock(g_netMutex);
	auto s = GetSocketLocked(sockfd);
	if (!s) {
		errno = EBADF;
		return -1;
	}

	if (s->type == SOCK_DGRAM) {
		s->peerIp = ip;
		s->peerPort = port;
		s->hasPeer = true;
		if (!EnsureUdpOpenLocked(lock, s, s->localIp, s->localPort)) {
			errno = s->lastErr ? s->lastErr : ENETUNREACH;
			return -1;
		}
		return 0;
	}

	if (s->state == SockState::Connected) {
		errno = EISCONN;
		return -1;
	}
	if (s->state == SockState::Opening) {
		errno = EALREADY;
		return -1;
	}

	if (g_shm.bridgeState.load(std::memory_order_acquire) != 1) {
		lock.unlock();
		bool ok = WaitBridgeReady();
		lock.lock();
		if (!ok) {
			errno = ENETUNREACH;
			return -1;
		}
	}
	if (s->state == SockState::Closed) {
		errno = EBADF;
		return -1;
	}

	s->peerIp = ip;
	s->peerPort = port;
	s->hasPeer = true;
	s->remoteId = AllocRemoteIdLocked();
	s->state = SockState::Opening;
	s->lastErr = 0;
	g_remoteMap[s->remoteId] = s;

	uint8_t msg[11];
	msg[0] = MSG_TCP_OPEN;
	PutU32LE(msg + 1, s->remoteId);
	memcpy(msg + 5, &ip, 4);
	PutU16LE(msg + 9, port);
	if (!SendBridgeFrame(msg, sizeof(msg))) {
		g_remoteMap.erase(s->remoteId);
		s->remoteId = 0;
		s->state = SockState::Error;
		s->lastErr = ENETUNREACH;
		errno = ENETUNREACH;
		return -1;
	}

	if (s->nonBlocking) {
		errno = EINPROGRESS;
		return -1;
	}

	const int timeoutMs = s->sndTimeoutMs > 0 ? s->sndTimeoutMs : 30000;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
	while (s->state == SockState::Opening) {
		if (g_netCv.wait_until(lock, deadline) == std::cv_status::timeout) {
			errno = ETIMEDOUT;
			return -1;
		}
	}
	if (s->state == SockState::Connected)
		return 0;
	errno = s->lastErr ? s->lastErr : ECONNREFUSED;
	return -1;
}

ssize_t sendto(int sockfd, const void* buf, size_t len, int flags, const struct sockaddr* dest_addr, socklen_t addrlen) {
	if (!buf && len > 0) {
		errno = EFAULT;
		return -1;
	}

	std::unique_lock<std::mutex> lock(g_netMutex);
	auto s = GetSocketLocked(sockfd);
	if (!s) {
		errno = EBADF;
		return -1;
	}
	if (s->shutWr || s->state == SockState::Closed) {
		errno = EPIPE;
		return -1;
	}

	if (s->isLocalPair) {
		auto peer = GetSocketLocked(s->pairFd);
		if (!peer || peer->shutRd) {
			errno = EPIPE;
			return -1;
		}
		const auto* p = (const uint8_t*)buf;
		peer->rxBuf.insert(peer->rxBuf.end(), p, p + len);
		g_netCv.notify_all();
		return (ssize_t)len;
	}

	if (s->type == SOCK_DGRAM) {
		uint32_t dstIp = s->peerIp;
		uint16_t dstPort = s->peerPort;
		if (dest_addr) {
			if (addrlen < (socklen_t)sizeof(struct sockaddr_in) || dest_addr->sa_family != AF_INET) {
				errno = EINVAL;
				return -1;
			}
			const auto* sin = (const struct sockaddr_in*)dest_addr;
			dstIp = sin->sin_addr.s_addr;
			dstPort = ntohs(sin->sin_port);
		} else if (!s->hasPeer) {
			errno = EDESTADDRREQ;
			return -1;
		}
		if (!EnsureUdpOpenLocked(lock, s, s->localIp, s->localPort)) {
			errno = s->lastErr ? s->lastErr : ENETUNREACH;
			return -1;
		}
		const uint32_t remoteId = s->remoteId;
		lock.unlock();

		std::vector<uint8_t> msg(11 + len);
		msg[0] = MSG_UDP_SEND;
		PutU32LE(msg.data() + 1, remoteId);
		memcpy(msg.data() + 5, &dstIp, 4);
		PutU16LE(msg.data() + 9, dstPort);
		if (len > 0)
			memcpy(msg.data() + 11, buf, len);
		if (!SendBridgeFrame(msg.data(), (uint32_t)msg.size())) {
			errno = ENETUNREACH;
			return -1;
		}
		return (ssize_t)len;
	}

	// TCP send
	if (s->state == SockState::Opening) {
		if (s->nonBlocking || (flags & MSG_DONTWAIT)) {
			errno = EAGAIN;
			return -1;
		}
		while (s->state == SockState::Opening)
			g_netCv.wait(lock);
	}
	if (s->state != SockState::Connected || s->remoteId == 0) {
		errno = s->lastErr ? s->lastErr : ENOTCONN;
		return -1;
	}
	if (s->eof && s->eofErr != 0) {
		errno = s->eofErr;
		return -1;
	}
	const uint32_t remoteId = s->remoteId;
	lock.unlock();

	const uint8_t* ptr = (const uint8_t*)buf;
	size_t remaining = len;
	static constexpr size_t MAX_SEND_CHUNK = 60 * 1024;
	std::vector<uint8_t> frame;
	while (remaining > 0) {
		const size_t chunk = std::min(remaining, MAX_SEND_CHUNK);
		frame.resize(5 + chunk);
		frame[0] = MSG_TCP_SEND;
		PutU32LE(frame.data() + 1, remoteId);
		memcpy(frame.data() + 5, ptr, chunk);
		if (!SendBridgeFrame(frame.data(), (uint32_t)frame.size())) {
			if (remaining < len)
				return (ssize_t)(len - remaining);
			errno = EPIPE;
			return -1;
		}
		ptr += chunk;
		remaining -= chunk;
	}
	return (ssize_t)len;
}

ssize_t send(int sockfd, const void* buf, size_t len, int flags) {
	return sendto(sockfd, buf, len, flags, nullptr, 0);
}

ssize_t sendmsg(int sockfd, const struct msghdr* msg, int flags) {
	if (!msg) {
		errno = EFAULT;
		return -1;
	}
	size_t total = 0;
	for (int i = 0; i < (int)msg->msg_iovlen; i++)
		total += msg->msg_iov[i].iov_len;
	std::vector<uint8_t> flat;
	flat.reserve(total);
	for (int i = 0; i < (int)msg->msg_iovlen; i++) {
		const auto* p = (const uint8_t*)msg->msg_iov[i].iov_base;
		flat.insert(flat.end(), p, p + msg->msg_iov[i].iov_len);
	}
	return sendto(sockfd, flat.data(), flat.size(), flags, (const struct sockaddr*)msg->msg_name, msg->msg_namelen);
}

ssize_t recvfrom(int sockfd, void* buf, size_t len, int flags, struct sockaddr* src_addr, socklen_t* addrlen) {
	if (!buf && len > 0) {
		errno = EFAULT;
		return -1;
	}

	std::unique_lock<std::mutex> lock(g_netMutex);
	auto s = GetSocketLocked(sockfd);
	if (!s) {
		errno = EBADF;
		return -1;
	}
	const bool nb = s->nonBlocking || (flags & MSG_DONTWAIT) != 0;
	const bool peek = (flags & MSG_PEEK) != 0;

	if (s->type == SOCK_DGRAM) {
		auto deadline = s->rcvTimeoutMs > 0
			? std::chrono::steady_clock::now() + std::chrono::milliseconds(s->rcvTimeoutMs)
			: std::chrono::steady_clock::time_point::max();
		while (s->udpQueue.empty()) {
			if (s->eof || s->shutRd || s->state == SockState::Closed)
				return 0;
			if (nb) {
				errno = EAGAIN;
				return -1;
			}
			if (s->rcvTimeoutMs > 0) {
				if (g_netCv.wait_until(lock, deadline) == std::cv_status::timeout) {
					errno = EAGAIN;
					return -1;
				}
			} else {
				g_netCv.wait(lock);
			}
		}
		const UdpPacket& pkt = s->udpQueue.front();
		const size_t n = std::min(len, pkt.data.size());
		if (n > 0)
			memcpy(buf, pkt.data.data(), n);
		if (src_addr && addrlen && *addrlen >= (socklen_t)sizeof(struct sockaddr_in)) {
			auto* sin = (struct sockaddr_in*)src_addr;
			memset(sin, 0, sizeof(*sin));
			sin->sin_family = AF_INET;
			sin->sin_port = htons(pkt.port);
			sin->sin_addr.s_addr = pkt.ip;
			*addrlen = sizeof(struct sockaddr_in);
		}
		if (!peek)
			s->udpQueue.pop_front();
		return (ssize_t)n;
	}

	// TCP / local pair recv
	auto deadline = s->rcvTimeoutMs > 0
		? std::chrono::steady_clock::now() + std::chrono::milliseconds(s->rcvTimeoutMs)
		: std::chrono::steady_clock::time_point::max();
	while (s->rxBuf.empty()) {
		if (s->eof || s->shutRd || s->state == SockState::Closed) {
			if (s->eofErr != 0) {
				errno = s->eofErr;
				s->eofErr = 0;
				return -1;
			}
			return 0;
		}
		if (s->state == SockState::Error) {
			errno = s->lastErr ? s->lastErr : ECONNRESET;
			return -1;
		}
		if (nb) {
			errno = EAGAIN;
			return -1;
		}
		if (s->rcvTimeoutMs > 0) {
			if (g_netCv.wait_until(lock, deadline) == std::cv_status::timeout) {
				errno = EAGAIN;
				return -1;
			}
		} else {
			g_netCv.wait(lock);
		}
	}

	const size_t n = std::min(len, s->rxBuf.size());
	uint8_t* out = (uint8_t*)buf;
	for (size_t i = 0; i < n; i++)
		out[i] = s->rxBuf[i];
	if (!peek)
		s->rxBuf.erase(s->rxBuf.begin(), s->rxBuf.begin() + (ptrdiff_t)n);

	if (src_addr && addrlen && *addrlen >= (socklen_t)sizeof(struct sockaddr_in) && s->hasPeer) {
		auto* sin = (struct sockaddr_in*)src_addr;
		memset(sin, 0, sizeof(*sin));
		sin->sin_family = AF_INET;
		sin->sin_port = htons(s->peerPort);
		sin->sin_addr.s_addr = s->peerIp;
		*addrlen = sizeof(struct sockaddr_in);
	}
	return (ssize_t)n;
}

ssize_t recv(int sockfd, void* buf, size_t len, int flags) {
	return recvfrom(sockfd, buf, len, flags, nullptr, nullptr);
}

ssize_t recvmsg(int sockfd, struct msghdr* msg, int flags) {
	if (!msg || msg->msg_iovlen == 0) {
		errno = EINVAL;
		return -1;
	}
	size_t total = 0;
	for (int i = 0; i < (int)msg->msg_iovlen; i++)
		total += msg->msg_iov[i].iov_len;
	std::vector<uint8_t> tmp(total);
	socklen_t namelen = msg->msg_namelen;
	ssize_t r = recvfrom(sockfd, tmp.data(), total, flags, (struct sockaddr*)msg->msg_name, msg->msg_name ? &namelen : nullptr);
	if (r < 0)
		return r;
	if (msg->msg_name)
		msg->msg_namelen = namelen;
	size_t off = 0;
	for (int i = 0; i < (int)msg->msg_iovlen && off < (size_t)r; i++) {
		size_t chunk = std::min(msg->msg_iov[i].iov_len, (size_t)r - off);
		memcpy(msg->msg_iov[i].iov_base, tmp.data() + off, chunk);
		off += chunk;
	}
	msg->msg_flags = 0;
	return r;
}

int shutdown(int sockfd, int how) {
	uint32_t remoteId = 0;
	{
		std::lock_guard<std::mutex> lock(g_netMutex);
		auto s = GetSocketLocked(sockfd);
		if (!s) {
			errno = EBADF;
			return -1;
		}
		if (how == SHUT_RD || how == SHUT_RDWR)
			s->shutRd = true;
		if (how == SHUT_WR || how == SHUT_RDWR)
			s->shutWr = true;
		if (s->isLocalPair && s->pairFd >= 0 && (how == SHUT_WR || how == SHUT_RDWR)) {
			if (auto peer = GetSocketLocked(s->pairFd))
				peer->eof = true;
		}
		remoteId = s->remoteId;
		g_netCv.notify_all();
	}
	if (remoteId != 0) {
		uint8_t msg[6] = {MSG_SOCK_SHUTDOWN};
		PutU32LE(msg + 1, remoteId);
		msg[5] = (uint8_t)how;
		SendBridgeFrame(msg, sizeof(msg));
	}
	return 0;
}

int setsockopt(int sockfd, int level, int optname, const void* optval, socklen_t optlen) {
	uint32_t remoteId = 0;
	uint8_t wireOpt = 0;
	uint32_t wireVal = 0;
	{
		std::lock_guard<std::mutex> lock(g_netMutex);
		auto s = GetSocketLocked(sockfd);
		if (!s) {
			errno = EBADF;
			return -1;
		}
		int ival = 0;
		if (optval && optlen >= (socklen_t)sizeof(int))
			memcpy(&ival, optval, sizeof(int));

		if (level == SOL_SOCKET) {
			switch (optname) {
			case SO_REUSEADDR:
				s->reuseAddr = ival != 0;
				break;
			case SO_KEEPALIVE:
				s->keepAlive = ival != 0;
				remoteId = s->remoteId;
				wireOpt = 2;
				wireVal = s->keepAlive ? 1u : 0u;
				break;
			case SO_RCVBUF:
				s->rcvBuf = ival;
				break;
			case SO_SNDBUF:
				s->sndBuf = ival;
				break;
			case SO_RCVTIMEO:
				if (optval && optlen >= (socklen_t)sizeof(struct timeval)) {
					const auto* tv = (const struct timeval*)optval;
					s->rcvTimeoutMs = (int)(tv->tv_sec * 1000 + tv->tv_usec / 1000);
				}
				break;
			case SO_SNDTIMEO:
				if (optval && optlen >= (socklen_t)sizeof(struct timeval)) {
					const auto* tv = (const struct timeval*)optval;
					s->sndTimeoutMs = (int)(tv->tv_sec * 1000 + tv->tv_usec / 1000);
				}
				break;
			default:
				break;
			}
		} else if (level == IPPROTO_TCP && optname == TCP_NODELAY) {
			s->tcpNoDelay = ival != 0;
			remoteId = s->remoteId;
			wireOpt = 1;
			wireVal = s->tcpNoDelay ? 1u : 0u;
		}
	}
	if (remoteId != 0 && wireOpt != 0) {
		uint8_t msg[10] = {MSG_SOCK_OPT};
		PutU32LE(msg + 1, remoteId);
		msg[5] = wireOpt;
		PutU32LE(msg + 6, wireVal);
		SendBridgeFrame(msg, sizeof(msg));
	}
	return 0;
}

int getsockopt(int sockfd, int level, int optname, void* optval, socklen_t* optlen) {
	if (!optval || !optlen) {
		errno = EFAULT;
		return -1;
	}
	std::lock_guard<std::mutex> lock(g_netMutex);
	auto s = GetSocketLocked(sockfd);
	if (!s) {
		errno = EBADF;
		return -1;
	}
	int ival = 0;
	if (level == SOL_SOCKET) {
		switch (optname) {
		case SO_ERROR:
			ival = s->lastErr;
			s->lastErr = 0;
			break;
		case SO_TYPE:
			ival = s->type;
			break;
		case SO_REUSEADDR:
			ival = s->reuseAddr ? 1 : 0;
			break;
		case SO_KEEPALIVE:
			ival = s->keepAlive ? 1 : 0;
			break;
		case SO_RCVBUF:
			ival = s->rcvBuf;
			break;
		case SO_SNDBUF:
			ival = s->sndBuf;
			break;
		case SO_ACCEPTCONN:
			ival = s->state == SockState::Listening ? 1 : 0;
			break;
		default:
			ival = 0;
			break;
		}
	} else if (level == IPPROTO_TCP && optname == TCP_NODELAY) {
		ival = s->tcpNoDelay ? 1 : 0;
	}
	if (*optlen >= (socklen_t)sizeof(int)) {
		memcpy(optval, &ival, sizeof(int));
		*optlen = sizeof(int);
	}
	return 0;
}

int getsockname(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
	if (!addr || !addrlen || *addrlen < (socklen_t)sizeof(struct sockaddr_in)) {
		errno = EINVAL;
		return -1;
	}
	std::lock_guard<std::mutex> lock(g_netMutex);
	auto s = GetSocketLocked(sockfd);
	if (!s) {
		errno = EBADF;
		return -1;
	}
	auto* sin = (struct sockaddr_in*)addr;
	memset(sin, 0, sizeof(*sin));
	sin->sin_family = AF_INET;
	sin->sin_port = htons(s->localPort);
	sin->sin_addr.s_addr = s->localIp;
	*addrlen = sizeof(struct sockaddr_in);
	return 0;
}

int getpeername(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
	if (!addr || !addrlen || *addrlen < (socklen_t)sizeof(struct sockaddr_in)) {
		errno = EINVAL;
		return -1;
	}
	std::lock_guard<std::mutex> lock(g_netMutex);
	auto s = GetSocketLocked(sockfd);
	if (!s) {
		errno = EBADF;
		return -1;
	}
	if (!s->hasPeer) {
		errno = ENOTCONN;
		return -1;
	}
	auto* sin = (struct sockaddr_in*)addr;
	memset(sin, 0, sizeof(*sin));
	sin->sin_family = AF_INET;
	sin->sin_port = htons(s->peerPort);
	sin->sin_addr.s_addr = s->peerIp;
	*addrlen = sizeof(struct sockaddr_in);
	return 0;
}

// ---------- Multiplexing (poll & select) ----------

int poll(struct pollfd* fds, nfds_t nfds, int timeout) {
	if (nfds == 0) {
		if (timeout > 0)
			std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
		return 0;
	}
	if (!fds) {
		errno = EFAULT;
		return -1;
	}

	bool hasNet = false;
	bool hasFile = false;
	for (nfds_t i = 0; i < nfds; i++) {
		fds[i].revents = 0;
		if (fds[i].fd < 0)
			continue;
		if (IsNetFd(fds[i].fd))
			hasNet = true;
		else
			hasFile = true;
	}

	if (!hasNet) {
		int r = __syscall_poll_nonblocking(fds, nfds);
		if (r < 0) {
			errno = -r;
			return -1;
		}
		return r;
	}

	auto evalOnce = [&](std::unique_lock<std::mutex>&) -> int {
		int ready = 0;
		for (nfds_t i = 0; i < nfds; i++) {
			if (fds[i].fd < 0) {
				fds[i].revents = 0;
				continue;
			}
			if (IsNetFd(fds[i].fd)) {
				auto s = GetSocketLocked(fds[i].fd);
				fds[i].revents = ComputePollEventsLocked(s, fds[i].events);
				if (fds[i].revents != 0)
					ready++;
			}
		}
		if (hasFile) {
			std::vector<struct pollfd> fileFds;
			std::vector<nfds_t> fileIdx;
			for (nfds_t i = 0; i < nfds; i++) {
				if (fds[i].fd >= 0 && !IsNetFd(fds[i].fd)) {
					fileFds.push_back(fds[i]);
					fileIdx.push_back(i);
				}
			}
			if (!fileFds.empty()) {
				int fr = __syscall_poll_nonblocking(fileFds.data(), (nfds_t)fileFds.size());
				if (fr > 0) {
					for (size_t j = 0; j < fileFds.size(); j++) {
						fds[fileIdx[j]].revents = fileFds[j].revents;
						if (fileFds[j].revents != 0)
							ready++;
					}
				}
			}
		}
		return ready;
	};

	std::unique_lock<std::mutex> lock(g_netMutex);
	int ready = evalOnce(lock);
	if (ready > 0 || timeout == 0)
		return ready;

	if (timeout < 0) {
		while ((ready = evalOnce(lock)) == 0)
			g_netCv.wait(lock);
		return ready;
	}

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
	while ((ready = evalOnce(lock)) == 0) {
		if (g_netCv.wait_until(lock, deadline) == std::cv_status::timeout) {
			ready = evalOnce(lock);
			break;
		}
	}
	return ready;
}

int select(int nfds, fd_set* readfds, fd_set* writefds, fd_set* exceptfds, struct timeval* timeout) {
	if (nfds < 0 || nfds > FD_SETSIZE) {
		errno = EINVAL;
		return -1;
	}
	int timeoutMs = -1;
	if (timeout) {
		if (timeout->tv_sec < 0 || timeout->tv_usec < 0) {
			errno = EINVAL;
			return -1;
		}
		long long ms = (long long)timeout->tv_sec * 1000LL + (long long)(timeout->tv_usec + 999) / 1000LL;
		if (timeout->tv_sec == 0 && timeout->tv_usec == 0)
			ms = 0;
		timeoutMs = (ms > 0x7FFFFFFFLL) ? 0x7FFFFFFF : (int)ms;
	}

	std::vector<struct pollfd> pfds;
	pfds.reserve(16);
	for (int fd = 0; fd < nfds; fd++) {
		short ev = 0;
		if (readfds && FD_ISSET(fd, readfds))
			ev |= POLLIN;
		if (writefds && FD_ISSET(fd, writefds))
			ev |= POLLOUT;
		if (exceptfds && FD_ISSET(fd, exceptfds))
			ev |= POLLPRI;
		if (ev)
			pfds.push_back({fd, ev, 0});
	}

	int r = poll(pfds.data(), (nfds_t)pfds.size(), timeoutMs);
	if (r < 0)
		return -1;

	if (readfds)
		FD_ZERO(readfds);
	if (writefds)
		FD_ZERO(writefds);
	if (exceptfds)
		FD_ZERO(exceptfds);

	int count = 0;
	for (const auto& p : pfds) {
		if (readfds && (p.revents & (POLLIN | POLLHUP | POLLERR))) {
			FD_SET(p.fd, readfds);
			count++;
		}
		if (writefds && (p.revents & (POLLOUT | POLLERR))) {
			FD_SET(p.fd, writefds);
			count++;
		}
		if (exceptfds && (p.revents & (POLLPRI | POLLERR))) {
			FD_SET(p.fd, exceptfds);
			count++;
		}
	}
	return count;
}

// ---------- FD-level dispatch for socket FDs vs WasmFS file FDs ----------

int close(int fd) {
	if (IsNetFd(fd))
		return CloseNetSocket(fd);
	__wasi_errno_t r = __wasi_fd_close((__wasi_fd_t)fd);
	if (r == __WASI_ERRNO_INTR || r == __WASI_ERRNO_SUCCESS)
		return 0;
	errno = (int)r;
	return -1;
}

ssize_t read(int fd, void* buf, size_t count) {
	if (IsNetFd(fd))
		return recv(fd, buf, count, 0);
	__wasi_iovec_t iov = {(uint8_t*)buf, count};
	size_t nread = 0;
	__wasi_errno_t r = __wasi_fd_read((__wasi_fd_t)fd, &iov, 1, &nread);
	if (r != __WASI_ERRNO_SUCCESS) {
		errno = (int)r;
		return -1;
	}
	return (ssize_t)nread;
}

ssize_t write(int fd, const void* buf, size_t count) {
	if (IsNetFd(fd))
		return send(fd, buf, count, 0);
	__wasi_ciovec_t iov = {(const uint8_t*)buf, count};
	size_t nwritten = 0;
	__wasi_errno_t r = __wasi_fd_write((__wasi_fd_t)fd, &iov, 1, &nwritten);
	if (r != __WASI_ERRNO_SUCCESS) {
		errno = (int)r;
		return -1;
	}
	return (ssize_t)nwritten;
}

int fcntl(int fd, int cmd, ...) {
	unsigned long arg = 0;
	if (cmd != F_GETFL && cmd != F_GETFD && cmd != F_GETOWN) {
		va_list ap;
		va_start(ap, cmd);
		arg = va_arg(ap, unsigned long);
		va_end(ap);
	}
	if (IsNetFd(fd)) {
		std::lock_guard<std::mutex> lock(g_netMutex);
		auto s = GetSocketLocked(fd);
		if (!s) {
			errno = EBADF;
			return -1;
		}
		switch (cmd) {
		case F_GETFD:
		case F_SETFD:
			return 0;
		case F_GETFL:
			return O_RDWR | (s->nonBlocking ? O_NONBLOCK : 0);
		case F_SETFL:
			s->nonBlocking = (arg & O_NONBLOCK) != 0;
			return 0;
		default:
			return 0;
		}
	}
	if (cmd == F_SETFL)
		arg |= O_LARGEFILE;
	int r = __syscall_fcntl64(fd, cmd, (void*)arg);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return r;
}

int ioctl(int fd, int req, ...) {
	va_list ap;
	va_start(ap, req);
	void* arg = va_arg(ap, void*);
	va_end(ap);

	if (IsNetFd(fd)) {
		std::lock_guard<std::mutex> lock(g_netMutex);
		auto s = GetSocketLocked(fd);
		if (!s) {
			errno = EBADF;
			return -1;
		}
		if (req == FIONBIO && arg) {
			int v = *(const int*)arg;
			s->nonBlocking = v != 0;
			return 0;
		}
		if (req == FIONREAD && arg) {
			int avail = (s->type == SOCK_DGRAM)
				? (s->udpQueue.empty() ? 0 : (int)s->udpQueue.front().data.size())
				: (int)s->rxBuf.size();
			*(int*)arg = avail;
			return 0;
		}
		return 0;
	}

	int r = __syscall_ioctl(fd, req, arg);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return r;
}

// ---------- DNS API (getaddrinfo / gethostbyname) ----------

int getaddrinfo(const char* host, const char* serv, const struct addrinfo* hints, struct addrinfo** res) {
	if (!res)
		return EAI_FAIL;
	*res = nullptr;
	if (!host && !serv)
		return EAI_NONAME;

	int family = hints ? hints->ai_family : AF_UNSPEC;
	int socktype = hints ? hints->ai_socktype : 0;
	int protocol = hints ? hints->ai_protocol : 0;
	int flags = hints ? hints->ai_flags : 0;

	if (family == AF_INET6)
		return EAI_NONAME; // IPv4 bridge only
	if (family != AF_UNSPEC && family != AF_INET)
		return EAI_FAMILY;

	const uint16_t port = ParseServicePort(serv);
	std::vector<uint32_t> ips;
	if (!host) {
		ips.push_back((flags & AI_PASSIVE) ? htonl(INADDR_ANY) : htonl(INADDR_LOOPBACK));
	} else if (flags & AI_NUMERICHOST) {
		struct in_addr numAddr;
		if (inet_pton(AF_INET, host, &numAddr) != 1)
			return EAI_NONAME;
		ips.push_back(numAddr.s_addr);
	} else {
		int err = ResolveHostIPv4(host, ips);
		if (err != 0)
			return err;
	}

	if (socktype == 0)
		socktype = SOCK_STREAM;
	if (protocol == 0)
		protocol = (socktype == SOCK_DGRAM) ? IPPROTO_UDP : IPPROTO_TCP;

	struct addrinfo* head = nullptr;
	struct addrinfo* tail = nullptr;
	for (uint32_t ip : ips) {
		auto* ai = (struct addrinfo*)calloc(1, sizeof(struct addrinfo));
		auto* sin = (struct sockaddr_in*)calloc(1, sizeof(struct sockaddr_in));
		if (!ai || !sin) {
			free(ai);
			free(sin);
			freeaddrinfo(head);
			return EAI_MEMORY;
		}
		sin->sin_family = AF_INET;
		sin->sin_port = htons(port);
		sin->sin_addr.s_addr = ip;

		ai->ai_flags = flags;
		ai->ai_family = AF_INET;
		ai->ai_socktype = socktype;
		ai->ai_protocol = protocol;
		ai->ai_addrlen = sizeof(struct sockaddr_in);
		ai->ai_addr = (struct sockaddr*)sin;
		if ((flags & AI_CANONNAME) && host && !head)
			ai->ai_canonname = strdup(host);

		if (!head)
			head = ai;
		else
			tail->ai_next = ai;
		tail = ai;
	}

	*res = head;
	return 0;
}

void freeaddrinfo(struct addrinfo* ai) {
	while (ai) {
		struct addrinfo* next = ai->ai_next;
		free(ai->ai_addr);
		free(ai->ai_canonname);
		free(ai);
		ai = next;
	}
}

int gethostbyname2_r(const char* name, int af, struct hostent* h, char* buf, size_t buflen, struct hostent** res, int* err) {
	if (res)
		*res = nullptr;
	if (af != AF_INET || !name || !h || !buf) {
		if (err)
			*err = HOST_NOT_FOUND;
		return EINVAL;
	}
	std::vector<uint32_t> ips;
	if (ResolveHostIPv4(name, ips) != 0 || ips.empty()) {
		if (err)
			*err = HOST_NOT_FOUND;
		return 0;
	}

	const size_t nameLen = strlen(name) + 1;
	const size_t count = std::min<size_t>(ips.size(), 16);
	const size_t need = sizeof(char*) * (count + 2) + count * 4 + nameLen + 32;
	if (buflen < need) {
		if (err)
			*err = NO_RECOVERY;
		return ERANGE;
	}

	uintptr_t p = (uintptr_t)buf;
	p = (p + 7u) & ~7u;
	char** aliases = (char**)p;
	aliases[0] = nullptr;
	p += sizeof(char*);

	char** addrList = (char**)p;
	p += sizeof(char*) * (count + 1);

	for (size_t i = 0; i < count; i++) {
		addrList[i] = (char*)p;
		memcpy((void*)p, &ips[i], 4);
		p += 4;
	}
	addrList[count] = nullptr;

	char* nameDst = (char*)p;
	memcpy(nameDst, name, nameLen);

	h->h_name = nameDst;
	h->h_aliases = aliases;
	h->h_addrtype = AF_INET;
	h->h_length = 4;
	h->h_addr_list = addrList;
	if (res)
		*res = h;
	if (err)
		*err = 0;
	return 0;
}

int gethostbyname_r(const char* name, struct hostent* h, char* buf, size_t buflen, struct hostent** res, int* err) {
	return gethostbyname2_r(name, AF_INET, h, buf, buflen, res, err);
}

struct hostent* gethostbyname2(const char* name, int af) {
	thread_local struct hostent tlsHe;
	thread_local char tlsBuf[1024];
	struct hostent* res = nullptr;
	int herr = 0;
	gethostbyname2_r(name, af, &tlsHe, tlsBuf, sizeof(tlsBuf), &res, &herr);
	h_errno = herr;
	return res;
}

struct hostent* gethostbyname(const char* name) {
	return gethostbyname2(name, AF_INET);
}

int gethostbyaddr_r(const void* addr, socklen_t len, int af, struct hostent* h, char* buf, size_t buflen, struct hostent** res, int* err) {
	if (res) *res = nullptr;
	if (!addr || !h || !buf || af != AF_INET || len < 4) {
		if (err) *err = HOST_NOT_FOUND;
		return EINVAL;
	}
	char ipStr[INET_ADDRSTRLEN] = {};
	if (!inet_ntop(AF_INET, addr, ipStr, sizeof(ipStr))) {
		if (err) *err = HOST_NOT_FOUND;
		return EINVAL;
	}
	const size_t nameLen = strlen(ipStr) + 1;
	const size_t need = sizeof(char*) * 3 + 4 + nameLen + 32;
	if (buflen < need) {
		if (err) *err = NO_RECOVERY;
		return ERANGE;
	}
	uintptr_t p = ((uintptr_t)buf + 7u) & ~7u;
	char** aliases = (char**)p; aliases[0] = nullptr; p += sizeof(char*);
	char** addrList = (char**)p; p += sizeof(char*) * 2;
	addrList[0] = (char*)p; memcpy((void*)p, addr, 4); p += 4;
	addrList[1] = nullptr;
	char* nameDst = (char*)p; memcpy(nameDst, ipStr, nameLen);
	h->h_name = nameDst;
	h->h_aliases = aliases;
	h->h_addrtype = AF_INET;
	h->h_length = 4;
	h->h_addr_list = addrList;
	if (res) *res = h;
	if (err) *err = 0;
	return 0;
}

struct hostent* gethostbyaddr(const void* addr, socklen_t len, int af) {
	thread_local struct hostent tlsHe;
	thread_local char tlsBuf[512];
	struct hostent* res = nullptr;
	int herr = 0;
	gethostbyaddr_r(addr, len, af, &tlsHe, tlsBuf, sizeof(tlsBuf), &res, &herr);
	h_errno = herr;
	return res;
}

int getnameinfo(const struct sockaddr* sa, socklen_t salen, char* node, socklen_t nodelen, char* service, socklen_t servicelen, int flags) {
	if (!sa || sa->sa_family != AF_INET || salen < (socklen_t)sizeof(struct sockaddr_in))
		return EAI_FAMILY;
	const auto* sin = (const struct sockaddr_in*)sa;
	if (node && nodelen > 0) {
		if (!inet_ntop(AF_INET, &sin->sin_addr, node, nodelen))
			return EAI_OVERFLOW;
	}
	if (service && servicelen > 0) {
		snprintf(service, servicelen, "%u", (unsigned)ntohs(sin->sin_port));
	}
	return 0;
}

} // extern "C"
