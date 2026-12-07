// HttpFS: read-only WasmFS backend that serves game files from an HTTP endpoint without copying
// them into browser storage.
//
// The endpoint is either the dev server (/rom/, serving a local folder) or the page's service
// worker (/local/, serving files from a folder the user picked with showDirectoryPicker).
// Both answer  GET <base>/?list  with {"files":[{"path":..,"size":..}]} and support Range requests.
//
// Reads run synchronously on the calling pthread (a dedicated worker) via synchronous XHR, which
// is allowed in workers. Nothing is cached besides a few small blocks per open file.
#include <emscripten.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <memory>

#include "backend.h"
#include "file.h"
#include "memory_backend.h"
#include "wasmfs.h"

#include <rapidjson/document.h>

extern "C" int wasmfs_create_directory(const char* path, mode_t mode, wasmfs::backend_t backend);

EM_JS(int, httpfs_js_read, (const char* url, uint8_t* buf, uint32_t len, double offset), {
	var xhr = new XMLHttpRequest();
	xhr.open('GET', UTF8ToString(url), false);
	xhr.responseType = 'arraybuffer';
	xhr.setRequestHeader('Range', 'bytes=' + offset + '-' + (offset + len - 1));
	try { xhr.send(null); } catch (e) { return -5; }
	if (xhr.status !== 206 && xhr.status !== 200) return -5;
	var data = new Uint8Array(xhr.response);
	if (xhr.status === 200) data = data.subarray(offset, offset + len); // server ignored Range
	var n = Math.min(data.length, len);
	HEAPU8.set(data.subarray(0, n), buf);
	return n;
});

EM_JS(char*, httpfs_js_get_text, (const char* url), {
	var xhr = new XMLHttpRequest();
	xhr.open('GET', UTF8ToString(url), false);
	try { xhr.send(null); } catch (e) { return 0; }
	if (xhr.status !== 200) return 0;
	return stringToNewUTF8(xhr.responseText);
});

namespace
{
	using namespace wasmfs;

	std::string EncodeURIPath(const std::string& path)
	{
		static const char* hex = "0123456789ABCDEF";
		std::string out;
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

	struct HttpFSState
	{
		std::string baseUrl; // without trailing slash
		std::unordered_map<std::string, uint64_t> sizes; // relative path -> size
	};

	// Shared 24 MB LRU block cache across all HttpFiles: prevents thrashing on large .wua archives
	// and survives close()/reopen() of open-world assets (e.g. BotW's 53k+ files over /local/).
	struct SharedBlockCache
	{
		static constexpr uint32_t BLOCK_SIZE = 256 * 1024;
		static constexpr size_t MAX_SLOTS = 96; // 24 MiB cap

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
		uint64_t useCounter = 0;

		static uint64_t HashUrl(const std::string& s)
		{
			uint64_t h = 0xcbf29ce484222325ull;
			for (unsigned char c : s)
				h = (h ^ c) * 0x100000001b3ull;
			return h;
		}

		// Returns bytes copied into dst (0..wantCopy), or -1 on read error.
		int ReadFromBlock(const std::string& url, uint64_t urlHash, off_t fileSize, int64_t blockIdx, uint32_t inBlock, uint8_t* dst, uint32_t maxCopy)
		{
			Key key{urlHash, blockIdx, url};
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
			}

			// Cache miss: perform synchronous XHR outside the mutex so parallel pthreads do not block each other
			uint64_t off = (uint64_t)blockIdx * BLOCK_SIZE;
			uint32_t want = (uint32_t)std::min<uint64_t>(BLOCK_SIZE, (uint64_t)fileSize - off);
			std::vector<uint8_t> tmp(want);
			int r = httpfs_js_read(url.c_str(), tmp.data(), want, (double)off);
			if (r < 0)
				return -1;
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
		uint64_t m_urlHash;
		off_t m_size;

	  public:
		HttpFile(mode_t mode, backend_t backend, std::string url, off_t size)
			: DataFile(mode, backend), m_url(std::move(url)), m_urlHash(SharedBlockCache::HashUrl(m_url)), m_size(size)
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
			if (len >= BLOCK_SIZE * 2)
			{
				// very large sequential read (>= 512 KB): fetch directly without evicting hot random-access blocks
				size_t done = 0;
				while (done < len)
				{
					uint32_t chunk = (uint32_t)std::min<size_t>(len - done, 64 * 1024 * 1024);
					int r = httpfs_js_read(m_url.c_str(), buf + done, chunk, (double)(offset + done));
					if (r <= 0)
						return done ? (ssize_t)done : -EIO;
					done += r;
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
				int n = cache.ReadFromBlock(m_url, m_urlHash, m_size, blockIdx, inBlock, buf + done, maxCopy);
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

	class HttpBackend;

	class HttpDirectory : public MemoryDirectory
	{
		std::string m_path; // relative to the mount root, no leading slash
		HttpFSState* m_state;

	  public:
		HttpDirectory(std::string path, mode_t mode, backend_t backend, HttpFSState* state)
			: MemoryDirectory(mode, backend), m_path(std::move(path)), m_state(state)
		{
		}

		std::string ChildPath(const std::string& name) const { return m_path.empty() ? name : m_path + "/" + name; }

		std::shared_ptr<DataFile> insertDataFile(const std::string& name, mode_t mode) override
		{
			std::string rel = ChildPath(name);
			auto it = m_state->sizes.find(rel);
			if (it == m_state->sizes.end())
				return nullptr; // read-only: no new files
			auto child = std::make_shared<HttpFile>(mode, getBackend(), m_state->baseUrl + "/" + EncodeURIPath(rel), (off_t)it->second);
			insertChild(name, child);
			return child;
		}

		std::shared_ptr<Directory> insertDirectory(const std::string& name, mode_t mode) override
		{
			auto child = std::make_shared<HttpDirectory>(ChildPath(name), mode, getBackend(), m_state);
			insertChild(name, child);
			return child;
		}
	};

	class HttpBackend : public Backend
	{
	  public:
		HttpFSState state;
		std::shared_ptr<DataFile> createFile(mode_t) override { return nullptr; }
		std::shared_ptr<Directory> createDirectory(mode_t mode) override
		{
			return std::make_shared<HttpDirectory>("", mode, this, &state);
		}
		std::shared_ptr<Symlink> createSymlink(std::string) override { return nullptr; }
	};

	void MkdirP(const std::string& path)
	{
		for (size_t i = 1; i <= path.size(); i++)
		{
			if (i == path.size() || path[i] == '/')
				mkdir(path.substr(0, i).c_str(), 0777);
		}
	}
} // namespace

// Mounts baseUrl at mountPoint. Returns the number of files, or -1 if the listing is unavailable.
int WebHttpFS_Mount(const char* baseUrl, const char* mountPoint)
{
	std::string base = baseUrl;
	while (!base.empty() && base.back() == '/')
		base.pop_back();
	char* listing = httpfs_js_get_text((base + "/?list").c_str());
	if (!listing)
		return -1;
	rapidjson::Document doc;
	doc.Parse(listing);
	free(listing);
	if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("files") || !doc["files"].IsArray())
		return -1;

	auto backendOwned = std::make_unique<HttpBackend>();
	HttpBackend* backend = backendOwned.get();
	backend->state.baseUrl = base;
	std::vector<std::string> paths;
	for (auto& f : doc["files"].GetArray())
	{
		std::string p = f["path"].GetString();
		backend->state.sizes[p] = f["size"].GetUint64();
		paths.push_back(std::move(p));
	}
	std::vector<std::string> dirs;
	if (doc.HasMember("dirs") && doc["dirs"].IsArray())
	{
		for (auto& d : doc["dirs"].GetArray())
		{
			if (d.IsString())
				dirs.emplace_back(d.GetString());
		}
	}
	wasmfs::backend_t b = wasmfs::wasmFS.addBackend(std::move(backendOwned));
	if (wasmfs_create_directory(mountPoint, 0777, b) != 0)
		return -1;
	std::string mp = mountPoint;
	for (auto& d : dirs)
		MkdirP(mp + "/" + d);
	for (auto& p : paths)
	{
		std::string full = mp + "/" + p;
		size_t slash = full.rfind('/');
		MkdirP(full.substr(0, slash));
		int fd = open(full.c_str(), O_CREAT | O_RDONLY, 0444);
		if (fd >= 0)
			close(fd);
	}
	return (int)paths.size();
}
