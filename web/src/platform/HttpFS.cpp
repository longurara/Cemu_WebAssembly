// HttpFS: read-only WasmFS backend that serves game files from an HTTP endpoint or directly
// from local FileSystem handles without copying them into browser OPFS storage.
//
// Read tiers for /local/:
//   1. Direct FileReaderSync on calling pthread for preloaded single-file mounts (.wua/.wud/.wux) — 0 IPC hops.
//   2. Dedicated LocalFsWorker over a 4 x 1 MiB SharedArrayBuffer + MessagePort + Atomics.wait — 0 XHR / 0 Service Worker.
//   3. Synchronous XMLHttpRequest Range fallback (also used for the /rom/ dev server).
//
// Directory tree is populated directly in-memory with O(1) hash lookup (zero POSIX mkdir/open/close syscalls).
#include <emscripten.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <memory>

#include "backend.h"
#include "file.h"
#include "wasmfs.h"

#include <rapidjson/document.h>

extern "C" int wasmfs_create_directory(const char* path, mode_t mode, wasmfs::backend_t backend);

EM_JS(int, httpfs_js_read, (const char* url, const char* relPtr, uint8_t* buf, uint32_t len, double offset), {
	var lfs = globalThis.__cemuLfs;
	if (lfs && relPtr) {
		var rel = UTF8ToString(relPtr);
		// Tier 1: 0-hop direct FileReaderSync for preloaded single-file mounts (.wua/.wud/.wux)
		var directFile = lfs.files && lfs.files[rel];
		if (directFile && typeof FileReaderSync !== 'undefined') {
			try {
				if (offset >= directFile.size || len === 0) return 0;
				var end = Math.min(directFile.size, offset + len);
				var frs = globalThis.__cemuFRS || (globalThis.__cemuFRS = new FileReaderSync());
				var ab = frs.readAsArrayBuffer(directFile.slice(offset, end));
				var src = new Uint8Array(ab);
				var n = Math.min(src.length, len);
				HEAPU8.set(src.subarray(0, n), buf);
				return n;
			} catch (e) {}
		}
		// Tier 2: Direct LocalFsWorker via SharedArrayBuffer + MessagePort (no XHR / no Service Worker)
		if (lfs.ctrl && lfs.port && len <= 1048576) {
			var ctrl = lfs.ctrl;
			var slot = -1;
			for (var s = 0; s < 4; s++) {
				if (Atomics.compareExchange(ctrl, s * 16, 0, 1) === 0) {
					slot = s;
					break;
				}
			}
			if (slot >= 0) {
				var base = slot * 16;
				var enc = globalThis.__cemuLfsEnc || (globalThis.__cemuLfsEnc = new TextEncoder());
				var pBytes = enc.encode(rel);
				if (pBytes.length <= 2048) {
					var pathOff = 4096 + slot * 2048;
					lfs.u8.set(pBytes, pathOff);
					Atomics.store(ctrl, base + 1, 1); // op = read
					Atomics.store(ctrl, base + 2, offset >>> 0);
					Atomics.store(ctrl, base + 3, Math.floor(offset / 4294967296) >>> 0);
					Atomics.store(ctrl, base + 4, len >>> 0);
					Atomics.store(ctrl, base + 5, pBytes.length);
					Atomics.store(ctrl, base + 6, 0);
					lfs.port.postMessage(slot);
					Atomics.wait(ctrl, base, 1, 15000);
					var st = Atomics.load(ctrl, base);
					var resLen = Atomics.load(ctrl, base + 6);
					if (st === 2 && resLen >= 0) {
						var n2 = Math.min(resLen, len);
						if (n2 > 0) {
							var dataOff = 16384 + slot * 1048576;
							HEAPU8.set(lfs.u8.subarray(dataOff, dataOff + n2), buf);
						}
						Atomics.store(ctrl, base, 0);
						return n2;
					}
					if (st === 3 && resLen === -2) {
						Atomics.store(ctrl, base, 0);
						return -2;
					}
				}
				Atomics.store(ctrl, base, 0);
			}
		}
	}
	// Tier 3: Synchronous XMLHttpRequest fallback (dev server /rom/ or SW fallback)
	var xhr = new XMLHttpRequest();
	xhr.open('GET', UTF8ToString(url), false);
	xhr.responseType = 'arraybuffer';
	xhr.setRequestHeader('Range', 'bytes=' + offset + '-' + (offset + len - 1));
	try { xhr.send(null); } catch (e) { return -5; }
	if (xhr.status !== 206 && xhr.status !== 200) return -5;
	var data = new Uint8Array(xhr.response);
	if (xhr.status === 200) data = data.subarray(offset, offset + len); // server ignored Range
	var n3 = Math.min(data.length, len);
	HEAPU8.set(data.subarray(0, n3), buf);
	return n3;
});

EM_JS(char*, httpfs_js_get_text, (const char* url, int isLocal), {
	var lfs = globalThis.__cemuLfs;
	if (isLocal && lfs && lfs.ctrl && lfs.port) {
		var ctrl = lfs.ctrl;
		var slot = -1;
		for (var s = 0; s < 4; s++) {
			if (Atomics.compareExchange(ctrl, s * 16, 0, 1) === 0) {
				slot = s;
				break;
			}
		}
		if (slot >= 0) {
			var base = slot * 16;
			var dataOff = 16384 + slot * 1048576;
			var chunks = [];
			var totalBytes = 0;
			var off = 0;
			var ok = true;
			while (true) {
				Atomics.store(ctrl, base + 1, 2); // op = getList chunk
				Atomics.store(ctrl, base + 2, off >>> 0);
				Atomics.store(ctrl, base + 3, Math.floor(off / 4294967296) >>> 0);
				Atomics.store(ctrl, base + 4, 1048576);
				Atomics.store(ctrl, base + 5, 0);
				Atomics.store(ctrl, base + 6, 0);
				Atomics.store(ctrl, base, 1);
				lfs.port.postMessage(slot);
				Atomics.wait(ctrl, base, 1, 15000);
				var st = Atomics.load(ctrl, base);
				var got = Atomics.load(ctrl, base + 6);
				if (st !== 2 || got < 0) {
					ok = false;
					break;
				}
				if (got === 0) break;
				var copy = new Uint8Array(got);
				copy.set(lfs.u8.subarray(dataOff, dataOff + got));
				chunks.push(copy);
				totalBytes += got;
				off += got;
				if (got < 1048576) break;
			}
			Atomics.store(ctrl, base, 0);
			if (ok && totalBytes > 0) {
				var merged = new Uint8Array(totalBytes);
				var pos = 0;
				for (var i = 0; i < chunks.length; i++) {
					merged.set(chunks[i], pos);
					pos += chunks[i].length;
				}
				return stringToNewUTF8(new TextDecoder().decode(merged));
			}
		}
	}
	var xhr = new XMLHttpRequest();
	xhr.open('GET', UTF8ToString(url), false);
	try { xhr.send(null); } catch (e) { return 0; }
	if (xhr.status !== 200) return 0;
	return stringToNewUTF8(xhr.responseText);
});

namespace
{
	using namespace wasmfs;

	std::string EncodeURIPath(std::string_view path)
	{
		static const char* hex = "0123456789ABCDEF";
		std::string out;
		out.reserve(path.size() + 16);
		for (unsigned char c : path)
		{
			if (isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~')
				out += (char)c;
			else
			{
				out += '%';
				out += hex[c >> 4];
				out += hex[c & 15];
			}
		}
		return out;
	}

	// Shared 32 MiB LRU block cache across all HttpFiles with reusable block buffers (zero malloc churn).
	struct SharedBlockCache
	{
		static constexpr uint32_t BLOCK_SIZE = 256 * 1024;
		static constexpr size_t MAX_SLOTS = 128; // 32 MiB cap

		struct Key
		{
			uint64_t urlHash = 0;
			int64_t index = -1;
			std::string url;
			bool operator==(const Key& o) const { return urlHash == o.urlHash && index == o.index && url == o.url; }
		};
		struct KeyHash
		{
			size_t operator()(const Key& k) const noexcept
			{
				return (size_t)(k.urlHash ^ ((uint64_t)k.index * 0x9e3779b97f4a7c15ull));
			}
		};
		struct Slot
		{
			Key key;
			bool valid = false;
			uint32_t len = 0;
			uint64_t lastUse = 0;
			std::vector<uint8_t> data;
		};

		std::mutex mtx;
		Slot slots[MAX_SLOTS];
		std::unordered_map<Key, size_t, KeyHash> indexMap;
		std::vector<std::vector<uint8_t>> freeBufs;
		uint64_t useCounter = 0;

		static uint64_t HashUrl(const std::string& s)
		{
			uint64_t h = 0xcbf29ce484222325ull;
			for (unsigned char c : s)
				h = (h ^ c) * 0x100000001b3ull;
			return h;
		}

		// Returns bytes copied into dst (0..wantCopy), or -1 on read error.
		int ReadFromBlock(const std::string& url, const char* relPath, uint64_t urlHash, off_t fileSize, int64_t blockIdx, uint32_t inBlock, uint8_t* dst, uint32_t maxCopy)
		{
			Key key{urlHash, blockIdx, url};
			std::vector<uint8_t> tmp;
			{
				std::lock_guard<std::mutex> lk(mtx);
				auto it = indexMap.find(key);
				if (it != indexMap.end())
				{
					Slot& s = slots[it->second];
					s.lastUse = ++useCounter;
					if (inBlock >= s.len)
						return 0;
					uint32_t n = std::min<uint32_t>(maxCopy, s.len - inBlock);
					memcpy(dst, s.data.data() + inBlock, n);
					return (int)n;
				}
				if (!freeBufs.empty())
				{
					tmp = std::move(freeBufs.back());
					freeBufs.pop_back();
				}
			}

			// Cache miss: perform synchronous read outside the mutex so parallel pthreads do not block each other
			uint64_t off = (uint64_t)blockIdx * BLOCK_SIZE;
			uint32_t want = (uint32_t)std::min<uint64_t>(BLOCK_SIZE, (uint64_t)fileSize - off);
			if (tmp.size() < want)
				tmp.resize(want);
			int r = httpfs_js_read(url.c_str(), relPath, tmp.data(), want, (double)off);
			if (r < 0)
			{
				std::lock_guard<std::mutex> lk(mtx);
				if (freeBufs.size() < 8 && tmp.capacity() >= BLOCK_SIZE)
					freeBufs.push_back(std::move(tmp));
				return -1;
			}
			uint32_t got = (uint32_t)r;

			int copied = 0;
			if (inBlock < got)
			{
				uint32_t n = std::min<uint32_t>(maxCopy, got - inBlock);
				memcpy(dst, tmp.data() + inBlock, n);
				copied = (int)n;
			}

			{
				std::lock_guard<std::mutex> lk(mtx);
				auto it = indexMap.find(key);
				size_t slotIdx = 0;
				if (it != indexMap.end())
				{
					slotIdx = it->second;
				}
				else
				{
					uint64_t bestUse = UINT64_MAX;
					for (size_t i = 0; i < MAX_SLOTS; i++)
					{
						if (!slots[i].valid)
						{
							slotIdx = i;
							break;
						}
						if (slots[i].lastUse < bestUse)
						{
							bestUse = slots[i].lastUse;
							slotIdx = i;
						}
					}
					if (slots[slotIdx].valid)
						indexMap.erase(slots[slotIdx].key);
					slots[slotIdx].key = key;
					slots[slotIdx].valid = true;
					indexMap.emplace(std::move(key), slotIdx);
				}
				Slot& s = slots[slotIdx];
				s.data.swap(tmp);
				s.len = got;
				s.lastUse = ++useCounter;
				if (freeBufs.size() < 8 && tmp.capacity() >= BLOCK_SIZE)
					freeBufs.push_back(std::move(tmp));
			}
			return copied;
		}
	};

	SharedBlockCache& GetBlockCache()
	{
		static SharedBlockCache s_cache;
		return s_cache;
	}

	class HttpFile : public DataFile
	{
		static constexpr uint32_t BLOCK_SIZE = SharedBlockCache::BLOCK_SIZE;

		std::string m_url;
		std::string m_relPath; // non-empty only for /local/ mounts
		uint64_t m_urlHash;
		off_t m_size;

	  public:
		HttpFile(mode_t mode, backend_t backend, std::string url, std::string relPath, off_t size)
			: DataFile(mode, backend), m_url(std::move(url)), m_relPath(std::move(relPath)),
			  m_urlHash(SharedBlockCache::HashUrl(m_url)), m_size(size)
		{
		}

		off_t getSize() override { return m_size; }

		int open(oflags_t) override { return 0; }
		int close() override { return 0; }

		ssize_t read(uint8_t* buf, size_t len, off_t offset) override
		{
			if (offset >= m_size || len == 0)
				return 0;
			len = (size_t)std::min<uint64_t>(len, (uint64_t)(m_size - offset));
			const char* relPtr = m_relPath.empty() ? nullptr : m_relPath.c_str();
			if (len >= BLOCK_SIZE * 2)
			{
				// Large sequential read (>= 512 KiB): read directly without evicting hot random-access blocks.
				// Use 1 MiB chunks for /local/ so reads flow through LocalFsWorker's 1 MiB SAB slots.
				const size_t maxChunk = relPtr ? (1024 * 1024) : (64 * 1024 * 1024);
				size_t done = 0;
				while (done < len)
				{
					uint32_t chunk = (uint32_t)std::min<size_t>(len - done, maxChunk);
					int r = httpfs_js_read(m_url.c_str(), relPtr, buf + done, chunk, (double)(offset + done));
					if (r <= 0)
						return done ? (ssize_t)done : -EIO;
					done += (size_t)r;
				}
				return (ssize_t)done;
			}
			auto& cache = GetBlockCache();
			size_t done = 0;
			while (done < len)
			{
				uint64_t pos = (uint64_t)offset + done;
				int64_t blockIdx = (int64_t)(pos / BLOCK_SIZE);
				uint32_t inBlock = (uint32_t)(pos % BLOCK_SIZE);
				uint32_t maxCopy = (uint32_t)std::min<size_t>(len - done, BLOCK_SIZE - inBlock);
				int n = cache.ReadFromBlock(m_url, relPtr, m_urlHash, m_size, blockIdx, inBlock, buf + done, maxCopy);
				if (n < 0)
					return done ? (ssize_t)done : -EIO;
				if (n == 0)
					break;
				done += (size_t)n;
			}
			return (ssize_t)done;
		}

		ssize_t write(const uint8_t*, size_t, off_t) override { return -EROFS; }
		int setSize(off_t) override { return -EROFS; }
		int flush() override { return 0; }
	};

	// O(1) hash-indexed read-only directory (eliminates MemoryDirectory's O(N) linear scan in 10k-file folders).
	class HttpDirectory : public Directory
	{
		std::unordered_map<std::string, std::shared_ptr<File>> m_children;
		std::vector<Entry> m_entries;

	  protected:
		std::shared_ptr<File> getChild(const std::string& name) override
		{
			auto it = m_children.find(name);
			return (it != m_children.end()) ? it->second : nullptr;
		}

		std::shared_ptr<DataFile> insertDataFile(const std::string&, mode_t) override { return nullptr; }
		std::shared_ptr<Directory> insertDirectory(const std::string&, mode_t) override { return nullptr; }
		std::shared_ptr<Symlink> insertSymlink(const std::string&, const std::string&) override { return nullptr; }
		int insertMove(const std::string&, std::shared_ptr<File>) override { return -EROFS; }
		int removeChild(const std::string&) override { return -EROFS; }

		ssize_t getNumEntries() override { return (ssize_t)m_entries.size(); }

		MaybeEntries getEntries() override { return MaybeEntries{m_entries}; }

		std::string getName(std::shared_ptr<File> file) override
		{
			for (const auto& kv : m_children)
			{
				if (kv.second == file)
					return kv.first;
			}
			return "";
		}

		bool maintainsFileIdentity() override { return true; }

	  public:
		HttpDirectory(mode_t mode, backend_t backend) : Directory(mode, backend) {}

		std::shared_ptr<HttpDirectory> getOrCreateSubdir(const std::string& name)
		{
			auto it = m_children.find(name);
			if (it != m_children.end())
			{
				if (it->second->is<Directory>())
					return std::static_pointer_cast<HttpDirectory>(it->second);
				return nullptr;
			}
			auto child = std::make_shared<HttpDirectory>(0777, getBackend());
			child->locked().setParent(std::static_pointer_cast<Directory>(shared_from_this()));
			m_entries.push_back({name, child->kind, child->getIno()});
			m_children.emplace(name, child);
			return child;
		}

		void addDirectFile(const std::string& name, std::string url, std::string relPath, off_t size)
		{
			if (m_children.find(name) != m_children.end())
				return;
			auto child = std::make_shared<HttpFile>(0444, getBackend(), std::move(url), std::move(relPath), size);
			child->locked().setParent(std::static_pointer_cast<Directory>(shared_from_this()));
			m_entries.push_back({name, child->kind, child->getIno()});
			m_children.emplace(name, std::move(child));
		}
	};

	class HttpBackend : public Backend
	{
	  public:
		std::shared_ptr<HttpDirectory> rootDir;
		std::shared_ptr<DataFile> createFile(mode_t) override { return nullptr; }
		std::shared_ptr<Directory> createDirectory(mode_t mode) override
		{
			auto dir = std::make_shared<HttpDirectory>(mode, this);
			if (!rootDir)
				rootDir = dir;
			return dir;
		}
		std::shared_ptr<Symlink> createSymlink(std::string) override { return nullptr; }
	};

	std::shared_ptr<HttpDirectory> EnsureDirPath(std::shared_ptr<HttpDirectory> root, std::string_view dirPath)
	{
		auto cur = std::move(root);
		size_t pos = 0;
		while (pos < dirPath.size() && cur)
		{
			size_t slash = dirPath.find('/', pos);
			std::string_view seg = (slash == std::string_view::npos) ? dirPath.substr(pos) : dirPath.substr(pos, slash - pos);
			if (!seg.empty())
				cur = cur->getOrCreateSubdir(std::string(seg));
			if (slash == std::string_view::npos)
				break;
			pos = slash + 1;
		}
		return cur;
	}
} // namespace

// Mounts baseUrl at mountPoint. Returns the number of files, or -1 if the listing is unavailable.
int WebHttpFS_Mount(const char* baseUrl, const char* mountPoint)
{
	double t0 = emscripten_get_now();
	std::string base = baseUrl;
	while (!base.empty() && base.back() == '/')
		base.pop_back();
	bool isLocal = (base == "/local");
	char* listing = httpfs_js_get_text((base + "/?list").c_str(), isLocal ? 1 : 0);
	if (!listing)
		return -1;
	rapidjson::Document doc;
	doc.Parse(listing);
	free(listing);
	if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("files") || !doc["files"].IsArray())
		return -1;

	auto backendOwned = std::make_unique<HttpBackend>();
	HttpBackend* backend = backendOwned.get();
	wasmfs::backend_t b = wasmfs::wasmFS.addBackend(std::move(backendOwned));
	if (wasmfs_create_directory(mountPoint, 0777, b) != 0 || !backend->rootDir)
		return -1;

	// Direct in-memory tree construction (zero POSIX mkdir/open/close syscalls).
	std::unordered_map<std::string, std::shared_ptr<HttpDirectory>> dirCache;
	dirCache.reserve(1024);
	dirCache.emplace("", backend->rootDir);

	auto getDir = [&](std::string_view dirPath) -> std::shared_ptr<HttpDirectory> {
		if (dirPath.empty())
			return backend->rootDir;
		std::string key(dirPath);
		auto it = dirCache.find(key);
		if (it != dirCache.end())
			return it->second;
		auto d = EnsureDirPath(backend->rootDir, dirPath);
		if (d)
			dirCache.emplace(std::move(key), d);
		return d;
	};

	if (doc.HasMember("dirs") && doc["dirs"].IsArray())
	{
		for (auto& d : doc["dirs"].GetArray())
		{
			if (d.IsString())
				getDir(std::string_view(d.GetString(), d.GetStringLength()));
		}
	}

	int fileCount = 0;
	for (auto& f : doc["files"].GetArray())
	{
		std::string_view rel(f["path"].GetString(), f["path"].GetStringLength());
		uint64_t sz = f["size"].GetUint64();
		while (!rel.empty() && rel.front() == '/')
			rel.remove_prefix(1);
		if (rel.empty())
			continue;
		size_t slash = rel.rfind('/');
		std::shared_ptr<HttpDirectory> parent = (slash == std::string_view::npos) ? backend->rootDir : getDir(rel.substr(0, slash));
		if (!parent)
			continue;
		std::string name((slash == std::string_view::npos) ? rel : rel.substr(slash + 1));
		std::string url = base + "/" + EncodeURIPath(rel);
		std::string relOwned = isLocal ? std::string(rel) : std::string();
		parent->addDirectFile(name, std::move(url), std::move(relOwned), (off_t)sz);
		fileCount++;
	}
	printf("[HttpFS] mounted %d files from %s in %.1f ms%s\n", fileCount, base.c_str(), emscripten_get_now() - t0, isLocal ? " (direct LocalFsWorker/FileReaderSync)" : "");
	return fileCount;
}
