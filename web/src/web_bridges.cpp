// Web bridges exposing native Cemu tools & debuggers to the browser shell via EMSCRIPTEN_KEEPALIVE JSON APIs:
//   - Memory Searcher (search / filter / read / write / freeze)
//   - Emulated USB Devices (Skylanders Portal / Infinity Base / LEGO Dimensions Toypad)
//   - PPC Threads Viewer & Sampler Profiler
//   - Audio Debugger (AX Voice Viewer)
//   - Texture Cache Info
//   - PPC Debugger / Disassembler / Live Assembler / Hex Memory / Breakpoints / Modules / Symbols
//   - Online Files Validator, WUA (.wua ZArchive) Creator, and Download Manager

#include "Common/precompiled.h"
#include "Common/FileStream.h"
#include "config/CemuConfig.h"
#include "config/ActiveSettings.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/HW/Espresso/PPCState.h"
#include "Cafe/HW/Espresso/Debugger/Debugger.h"
#include "Cafe/HW/Espresso/Recompiler/PPCRecompiler.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/OS/libs/coreinit/coreinit_Scheduler.h"
#include "Cafe/OS/libs/snd_core/ax.h"
#include "Cafe/OS/libs/snd_core/ax_internal.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/OS/RPL/rpl_structs.h"
#include "Cafe/OS/RPL/rpl_symbol_storage.h"
#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "Cafe/OS/libs/nsyshid/Skylander.h"
#include "Cafe/OS/libs/nsyshid/Infinity.h"
#include "Cafe/OS/libs/nsyshid/Dimensions.h"
#include "Cafe/Account/Account.h"
#include "Cemu/PPCAssembler/ppcAssembler.h"
#include "Cemu/ncrypto/ncrypto.h"
#include "Cemu/Tools/DownloadManager/DownloadManager.h"
#include "Cemu/Logging/CemuLogging.h"
#include <zarchive/zarchivewriter.h>

#include <emscripten.h>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <filesystem>

extern void DebugLogStackTrace(OSThread_t* thread, MPTR sp);

namespace {

std::string JsonEscape(std::string_view sv)
{
	std::string out;
	out.reserve(sv.size() + 8);
	for (unsigned char c : sv)
	{
		switch (c)
		{
		case '"': out += "\\\""; break;
		case '\\': out += "\\\\"; break;
		case '\b': out += "\\b"; break;
		case '\f': out += "\\f"; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default:
			if (c < 0x20)
				out += fmt::format("\\u{:04x}", (unsigned)c);
			else
				out.push_back((char)c);
			break;
		}
	}
	return out;
}

const char* ReturnStaticString(std::string&& s)
{
	static std::mutex s_retMtx;
	static std::string s_retBuf;
	std::lock_guard lk(s_retMtx);
	s_retBuf = std::move(s);
	return s_retBuf.c_str();
}

// ------------------------------------------------------------------------------------ 1. Memory Searcher

enum MemSearchType : int
{
	MST_FLOAT = 0,
	MST_DOUBLE = 1,
	MST_INT8 = 2,
	MST_INT16 = 3,
	MST_INT32 = 4,
	MST_INT64 = 5,
	MST_STRING = 6,
};

enum MemCmpOp : int
{
	MCMP_EQ = 0,
	MCMP_NE = 1,
	MCMP_GT = 2,
	MCMP_LT = 3,
	MCMP_GTE = 4,
	MCMP_LTE = 5,
	MCMP_CHANGED = 6,
	MCMP_UNCHANGED = 7,
	MCMP_INCREASED = 8,
	MCMP_DECREASED = 9,
};

struct MemSearchResult
{
	uint32 addr = 0;
	uint64 prevRaw = 0;
};

struct MemFreezeEntry
{
	uint32 addr = 0;
	int type = MST_INT32;
	std::string valStr;
};

std::mutex s_memMtx;
int s_memType = MST_INT32;
std::vector<MemSearchResult> s_memResults;
std::vector<MemFreezeEntry> s_memFreezes;
constexpr size_t kMemMaxStored = 200000;

uint32 MemTypeSize(int type, size_t strLen = 1)
{
	switch (type)
	{
	case MST_FLOAT: return 4;
	case MST_DOUBLE: return 8;
	case MST_INT8: return 1;
	case MST_INT16: return 2;
	case MST_INT32: return 4;
	case MST_INT64: return 8;
	case MST_STRING: return (uint32)std::max<size_t>(1, strLen);
	default: return 4;
	}
}

uint32 MemTypeAlign(int type)
{
	switch (type)
	{
	case MST_INT8:
	case MST_STRING: return 1;
	case MST_INT16: return 2;
	case MST_FLOAT:
	case MST_INT32: return 4;
	case MST_DOUBLE:
	case MST_INT64: return 4; // Wii U stacks/structs can align 64-bit values to 4
	default: return 4;
	}
}

bool ParseNumDouble(const char* s, double& out)
{
	if (!s || !*s) return false;
	char* end = nullptr;
	out = strtod(s, &end);
	return end != s && !std::isnan(out);
}

bool ParseNumInt64(const char* s, int64_t& out)
{
	if (!s || !*s) return false;
	char* end = nullptr;
	int base = (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) ? 16 : 10;
	out = strtoll(s, &end, base);
	return end != s;
}

template <typename T>
bool CompareVal(T cur, T target, int op)
{
	switch (op)
	{
	case MCMP_EQ:
		if constexpr (std::is_floating_point_v<T>)
			return std::fabs((double)cur - (double)target) <= (std::is_same_v<T, float> ? 1e-4 : 1e-6) * std::max(1.0, std::fabs((double)target));
		else
			return cur == target;
	case MCMP_NE: return !CompareVal(cur, target, MCMP_EQ);
	case MCMP_GT: return cur > target;
	case MCMP_LT: return cur < target;
	case MCMP_GTE: return cur >= target;
	case MCMP_LTE: return cur <= target;
	default: return cur == target;
	}
}

uint64 ReadRawAt(uint32 addr, int type)
{
	uint64 raw = 0;
	switch (type)
	{
	case MST_FLOAT: { float v = memory_read<float>(addr); memcpy(&raw, &v, 4); break; }
	case MST_DOUBLE: { double v = memory_read<double>(addr); memcpy(&raw, &v, 8); break; }
	case MST_INT8: { sint8 v = memory_read<sint8>(addr); memcpy(&raw, &v, 1); break; }
	case MST_INT16: { sint16 v = memory_read<sint16>(addr); memcpy(&raw, &v, 2); break; }
	case MST_INT32: { sint32 v = memory_read<sint32>(addr); memcpy(&raw, &v, 4); break; }
	case MST_INT64: { sint64 v = memory_read<sint64>(addr); memcpy(&raw, &v, 8); break; }
	default: break;
	}
	return raw;
}

std::string FormatValAt(uint32 addr, int type)
{
	if (!memory_base || !memory_isAddressRangeAccessible(addr, MemTypeSize(type)))
		return "<unmapped>";
	switch (type)
	{
	case MST_FLOAT: return fmt::format("{:.6g}", memory_read<float>(addr));
	case MST_DOUBLE: return fmt::format("{:.10g}", memory_read<double>(addr));
	case MST_INT8: return fmt::format("{}", (int)memory_read<sint8>(addr));
	case MST_INT16: return fmt::format("{}", (int)memory_read<sint16>(addr));
	case MST_INT32: return fmt::format("{}", (int32_t)memory_read<sint32>(addr));
	case MST_INT64: return fmt::format("{}", (int64_t)memory_read<sint64>(addr));
	case MST_STRING:
	{
		const uint8* p = memory_getPointerFromVirtualOffsetAllowNull(addr);
		if (!p) return "";
		std::string s;
		for (int i = 0; i < 64 && memory_isAddressRangeAccessible(addr + i, 1); i++)
		{
			unsigned char c = p[i];
			if (c == 0) break;
			s.push_back((c >= 32 && c < 127) ? (char)c : '.');
		}
		return s;
	}
	default: return "";
	}
}

bool WriteValAt(uint32 addr, int type, const char* valStr)
{
	if (!memory_base || !valStr)
		return false;
	if (type == MST_STRING)
	{
		size_t n = strlen(valStr);
		if (n == 0 || !memory_isAddressRangeAccessible(addr, (uint32)n))
			return false;
		uint8* p = memory_getPointerFromVirtualOffsetAllowNull(addr);
		if (!p) return false;
		memcpy(p, valStr, n);
		return true;
	}
	if (!memory_isAddressRangeAccessible(addr, MemTypeSize(type)))
		return false;
	double dv = 0;
	int64_t iv = 0;
	switch (type)
	{
	case MST_FLOAT: if (!ParseNumDouble(valStr, dv)) return false; memory_write<float>(addr, (float)dv); return true;
	case MST_DOUBLE: if (!ParseNumDouble(valStr, dv)) return false; memory_write<double>(addr, dv); return true;
	case MST_INT8: if (!ParseNumInt64(valStr, iv)) return false; memory_write<sint8>(addr, (sint8)iv); return true;
	case MST_INT16: if (!ParseNumInt64(valStr, iv)) return false; memory_write<sint16>(addr, (sint16)iv); return true;
	case MST_INT32: if (!ParseNumInt64(valStr, iv)) return false; memory_write<sint32>(addr, (sint32)iv); return true;
	case MST_INT64: if (!ParseNumInt64(valStr, iv)) return false; memory_write<sint64>(addr, (sint64)iv); return true;
	default: return false;
	}
}

// ------------------------------------------------------------------------------------ 2. Emulated USB state

struct WebSkySlot { uint8 portalSlot = 0; uint16 id = 0; uint16 var = 0; std::string name; std::string path; bool loaded = false; };
struct WebInfSlot { uint32 figNum = 0; uint8 series = 0; std::string name; std::string path; bool loaded = false; };
struct WebDimSlot { uint8 pad = 0; uint8 index = 0; uint32 id = 0; std::string name; std::string path; bool loaded = false; };
std::mutex s_usbMtx;
std::array<WebSkySlot, nsyshid::MAX_SKYLANDERS> s_skySlots{};
std::array<WebInfSlot, nsyshid::MAX_FIGURES> s_infSlots{};
std::array<WebDimSlot, 7> s_dimSlots{};

// ------------------------------------------------------------------------------------ 3. PPC Thread Profiler

struct WebThreadProfiler
{
	std::mutex mtx;
	bool active = false;
	MPTR threadMptr = 0;
	uint32 totalSamples = 0;
	std::unordered_map<VAddr, uint32> samples;
} s_profiler;

// ------------------------------------------------------------------------------------ 4. WUA Creator

struct WebWuaJob
{
	struct Entry { std::string srcDir; std::string archivePrefix; };
	struct FileItem { std::string srcPath; std::string arcPath; uint64 size; };
	std::mutex mtx;
	bool running = false;
	bool done = false;
	bool ok = false;
	bool cancelled = false;
	std::string error;
	std::string outPath;
	std::string tmpPath;
	std::vector<FileItem> files;
	size_t fileIdx = 0;
	uint64 totalBytes = 0;
	uint64 doneBytes = 0;
	FILE* curSrc = nullptr;
	FileStream* outFs = nullptr;
	ZArchiveWriter* writer = nullptr;
	std::vector<uint8> buf;

	static void NewOutFile(const int32_t, void* ctx)
	{
		auto* j = (WebWuaJob*)ctx;
		j->outFs = FileStream::createFile2(_utf8ToPath(j->tmpPath));
		if (!j->outFs)
			j->error = "Unable to create output file: " + j->tmpPath;
	}
	static void WriteOutData(const void* data, size_t len, void* ctx)
	{
		auto* j = (WebWuaJob*)ctx;
		if (j->outFs && j->error.empty())
			j->outFs->writeData(data, len);
	}
	void Cleanup(bool removeTmp)
	{
		if (curSrc) { fclose(curSrc); curSrc = nullptr; }
		if (writer) { delete writer; writer = nullptr; }
		if (outFs) { delete outFs; outFs = nullptr; }
		if (removeTmp && !tmpPath.empty())
		{
			std::error_code ec;
			fs::remove(_utf8ToPath(tmpPath), ec);
		}
	}
} s_wuaJob;

// ------------------------------------------------------------------------------------ 5. Download Manager bridge

struct WebDlMgrState
{
	std::mutex mtx;
	std::string statusText = "Disconnected";
	int statusCode = 0;
	std::unordered_map<uint64, DlMgrTitleReport> titles;

	static void CbStatus(std::string text, DLMGR_STATUS_CODE code);
	static void CbAddTitle(const DlMgrTitleReport& info);
	static void CbRemoveTitle(uint64 titleId, uint16 version);
} s_dlMgr;

void WebDlMgrState::CbStatus(std::string text, DLMGR_STATUS_CODE code)
{
	std::lock_guard lk(s_dlMgr.mtx);
	s_dlMgr.statusText = std::move(text);
	s_dlMgr.statusCode = (int)code;
}
void WebDlMgrState::CbAddTitle(const DlMgrTitleReport& info)
{
	std::lock_guard lk(s_dlMgr.mtx);
	uint64 key = info.titleId ^ ((uint64)info.version << 48);
	s_dlMgr.titles.insert_or_assign(key, info);
}
void WebDlMgrState::CbRemoveTitle(uint64 titleId, uint16 version)
{
	std::lock_guard lk(s_dlMgr.mtx);
	uint64 key = titleId ^ ((uint64)version << 48);
	s_dlMgr.titles.erase(key);
}

std::string FormatDisasmInstruction(uint32 virtualAddress, uint32 opcode)
{
	PPCDisassembledInstruction dis{};
	ppcAssembler_disassemble(virtualAddress, opcode, &dis);
	if (dis.ppcAsmCode == PPCASM_OP_UKN)
		return fmt::format(".long 0x{:08x}", opcode);
	std::string out = ppcAssembler_getInstructionName(dis.ppcAsmCode);
	if (dis.branchHintBitSet)
		out += "+";
	bool first = true;
	for (sint32 o = 0; o < PPCASM_OPERAND_COUNT; o++)
	{
		if (((dis.operandMask >> o) & 1) == 0)
			continue;
		out += first ? " " : ", ";
		first = false;
		const auto& op = dis.operand[o];
		switch (op.type)
		{
		case PPCASM_OPERAND_TYPE_GPR: out += fmt::format("r{}", op.registerIndex); break;
		case PPCASM_OPERAND_TYPE_FPR: out += fmt::format("f{}", op.registerIndex); break;
		case PPCASM_OPERAND_TYPE_SPR: out += fmt::format("spr{}", op.registerIndex); break;
		case PPCASM_OPERAND_TYPE_CR: out += fmt::format("cr{}", op.registerIndex); break;
		case PPCASM_OPERAND_TYPE_CR_BIT: out += fmt::format("crb{}", op.registerIndex); break;
		case PPCASM_OPERAND_TYPE_PSQMODE: out += op.immS32 ? "single" : "paired"; break;
		case PPCASM_OPERAND_TYPE_IMM:
			if (op.isSignedImm)
			{
				sint32 v = op.immS32;
				if (op.immWidth == 16 && (v & 0x8000)) v |= (sint32)0xFFFF0000;
				if (v > -10 && v < 10) out += fmt::format("{}", v);
				else if (v < 0) out += fmt::format("-0x{:x}", (uint32)(-v));
				else out += fmt::format("0x{:x}", (uint32)v);
			}
			else
			{
				uint32 v = (uint32)op.immS32;
				out += (v < 10) ? fmt::format("{}", v) : fmt::format("0x{:x}", v);
			}
			break;
		case PPCASM_OPERAND_TYPE_CIMM:
		{
			uint32 dst = op.immU32;
			RPLStoredSymbol* sym = (dis.ppcAsmCode == PPCASM_OP_BL || dis.ppcAsmCode == PPCASM_OP_BLA) ? rplSymbolStorage_getByAddress(dst) : nullptr;
			if (sym)
				out += fmt::format("{}.{}", (const char*)sym->libName, (const char*)sym->symbolName);
			else
				out += fmt::format("0x{:08x}", dst);
			break;
		}
		case PPCASM_OPERAND_TYPE_MEM:
		{
			sint32 off = op.immS32;
			if (op.isSignedImm && off >= 0) out += fmt::format("+0x{:x}(r{})", (uint32)off, op.registerIndex);
			else out += fmt::format("-0x{:x}(r{})", (uint32)(-off), op.registerIndex);
			break;
		}
		default: out += "?"; break;
		}
	}
	return out;
}

} // namespace

// ==================================================================================== Exported C APIs

extern "C" {

// ---- Memory Searcher ----

EMSCRIPTEN_KEEPALIVE uint32 cemu_web_mem_search_first(int type, int cmpOp, const char* valStr)
{
	std::lock_guard lk(s_memMtx);
	s_memResults.clear();
	s_memType = type;
	if (!memory_base || !valStr)
		return 0;

	double targetD = 0;
	int64_t targetI = 0;
	size_t strLen = strlen(valStr);
	if (type == MST_STRING)
	{
		if (strLen == 0) return 0;
	}
	else if (type == MST_FLOAT || type == MST_DOUBLE)
	{
		if (!ParseNumDouble(valStr, targetD)) return 0;
	}
	else
	{
		if (!ParseNumInt64(valStr, targetI)) return 0;
	}

	const uint32 elemSize = MemTypeSize(type, strLen);
	const uint32 step = MemTypeAlign(type);

	for (const auto* rng : memory_getMMURanges())
	{
		if (!rng || !rng->isMapped()) continue;
		// Skip internal private areas and uninitialized tiling apertures
		if (rng->areaId == MMU_MEM_AREA_ID::TILING_APERTURE || rng->areaId == MMU_MEM_AREA_ID::CEMU_PRIVATE || rng->areaId == MMU_MEM_AREA_ID::IOSU_PRIVATE)
			continue;
		const uint32 base = rng->getBase();
		const uint32 size = rng->getSize();
		if (size < elemSize) continue;
		const uint8* ptr = rng->getPtr();
		const uint32 limit = size - elemSize;

		if (type == MST_STRING)
		{
			for (uint32 off = 0; off <= limit && s_memResults.size() < kMemMaxStored; off++)
			{
				if (ptr[off] == (uint8)valStr[0] && memcmp(ptr + off, valStr, strLen) == 0)
					s_memResults.push_back({base + off, 0});
			}
			continue;
		}

		for (uint32 off = 0; off <= limit && s_memResults.size() < kMemMaxStored; off += step)
		{
			const uint32 addr = base + off;
			bool match = false;
			uint64 raw = 0;
			switch (type)
			{
			case MST_FLOAT:
			{
				float v = *(const betype<float>*)(ptr + off);
				if (!std::isnan(v) && CompareVal<float>(v, (float)targetD, cmpOp)) { match = true; memcpy(&raw, &v, 4); }
				break;
			}
			case MST_DOUBLE:
			{
				double v = *(const betype<double>*)(ptr + off);
				if (!std::isnan(v) && CompareVal<double>(v, targetD, cmpOp)) { match = true; memcpy(&raw, &v, 8); }
				break;
			}
			case MST_INT8:
			{
				sint8 v = *(const sint8*)(ptr + off);
				if (CompareVal<sint8>(v, (sint8)targetI, cmpOp)) { match = true; memcpy(&raw, &v, 1); }
				break;
			}
			case MST_INT16:
			{
				sint16 v = *(const betype<sint16>*)(ptr + off);
				if (CompareVal<sint16>(v, (sint16)targetI, cmpOp)) { match = true; memcpy(&raw, &v, 2); }
				break;
			}
			case MST_INT32:
			{
				sint32 v = *(const betype<sint32>*)(ptr + off);
				if (CompareVal<sint32>(v, (sint32)targetI, cmpOp)) { match = true; memcpy(&raw, &v, 4); }
				break;
			}
			case MST_INT64:
			{
				sint64 v = *(const betype<sint64>*)(ptr + off);
				if (CompareVal<sint64>(v, (sint64)targetI, cmpOp)) { match = true; memcpy(&raw, &v, 8); }
				break;
			}
			default: break;
			}
			if (match)
				s_memResults.push_back({addr, raw});
		}
		if (s_memResults.size() >= kMemMaxStored)
			break;
	}
	return (uint32)s_memResults.size();
}

EMSCRIPTEN_KEEPALIVE uint32 cemu_web_mem_search_next(int cmpOp, const char* valStr)
{
	std::lock_guard lk(s_memMtx);
	if (!memory_base || s_memResults.empty())
		return 0;
	const bool relOp = (cmpOp >= MCMP_CHANGED && cmpOp <= MCMP_DECREASED);
	double targetD = 0;
	int64_t targetI = 0;
	size_t strLen = valStr ? strlen(valStr) : 0;
	if (!relOp)
	{
		if (s_memType == MST_STRING) { if (!valStr || strLen == 0) return (uint32)s_memResults.size(); }
		else if (s_memType == MST_FLOAT || s_memType == MST_DOUBLE) { if (!ParseNumDouble(valStr, targetD)) return (uint32)s_memResults.size(); }
		else { if (!ParseNumInt64(valStr, targetI)) return (uint32)s_memResults.size(); }
	}

	const uint32 elemSize = MemTypeSize(s_memType, strLen);
	std::vector<MemSearchResult> next;
	next.reserve(std::min<size_t>(s_memResults.size(), 4096));

	for (const auto& item : s_memResults)
	{
		if (!memory_isAddressRangeAccessible(item.addr, elemSize))
			continue;
		if (s_memType == MST_STRING)
		{
			const uint8* p = memory_getPointerFromVirtualOffsetAllowNull(item.addr);
			if (p && memcmp(p, valStr, strLen) == 0)
				next.push_back(item);
			continue;
		}
		bool match = false;
		uint64 raw = ReadRawAt(item.addr, s_memType);
		auto checkRel = [&](auto cur, auto prev) -> bool {
			if (cmpOp == MCMP_CHANGED) return !CompareVal(cur, prev, MCMP_EQ);
			if (cmpOp == MCMP_UNCHANGED) return CompareVal(cur, prev, MCMP_EQ);
			if (cmpOp == MCMP_INCREASED) return cur > prev;
			if (cmpOp == MCMP_DECREASED) return cur < prev;
			return false;
		};
		switch (s_memType)
		{
		case MST_FLOAT: { float c, p; memcpy(&c, &raw, 4); memcpy(&p, &item.prevRaw, 4); match = !std::isnan(c) && (relOp ? checkRel(c, p) : CompareVal<float>(c, (float)targetD, cmpOp)); break; }
		case MST_DOUBLE: { double c, p; memcpy(&c, &raw, 8); memcpy(&p, &item.prevRaw, 8); match = !std::isnan(c) && (relOp ? checkRel(c, p) : CompareVal<double>(c, targetD, cmpOp)); break; }
		case MST_INT8: { sint8 c, p; memcpy(&c, &raw, 1); memcpy(&p, &item.prevRaw, 1); match = relOp ? checkRel(c, p) : CompareVal<sint8>(c, (sint8)targetI, cmpOp); break; }
		case MST_INT16: { sint16 c, p; memcpy(&c, &raw, 2); memcpy(&p, &item.prevRaw, 2); match = relOp ? checkRel(c, p) : CompareVal<sint16>(c, (sint16)targetI, cmpOp); break; }
		case MST_INT32: { sint32 c, p; memcpy(&c, &raw, 4); memcpy(&p, &item.prevRaw, 4); match = relOp ? checkRel(c, p) : CompareVal<sint32>(c, (sint32)targetI, cmpOp); break; }
		case MST_INT64: { sint64 c, p; memcpy(&c, &raw, 8); memcpy(&p, &item.prevRaw, 8); match = relOp ? checkRel(c, p) : CompareVal<sint64>(c, (sint64)targetI, cmpOp); break; }
		default: break;
		}
		if (match)
			next.push_back({item.addr, raw});
	}
	s_memResults.swap(next);
	return (uint32)s_memResults.size();
}

EMSCRIPTEN_KEEPALIVE void cemu_web_mem_search_reset()
{
	std::lock_guard lk(s_memMtx);
	s_memResults.clear();
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_mem_search_results_json(int offset, int limit)
{
	std::lock_guard lk(s_memMtx);
	if (offset < 0) offset = 0;
	if (limit <= 0 || limit > 500) limit = 200;
	std::string out = fmt::format("{{\"total\":{},\"type\":{},\"items\":[", s_memResults.size(), s_memType);
	size_t end = std::min<size_t>(s_memResults.size(), (size_t)offset + (size_t)limit);
	for (size_t i = (size_t)offset; i < end; i++)
	{
		if (i > (size_t)offset) out += ",";
		uint32 addr = s_memResults[i].addr;
		out += fmt::format("{{\"addr\":\"0x{:08x}\",\"val\":\"{}\"}}", addr, JsonEscape(FormatValAt(addr, s_memType)));
	}
	out += "]}";
	return ReturnStaticString(std::move(out));
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_mem_read_str(uint32 addr, int type)
{
	return ReturnStaticString(FormatValAt(addr, type));
}

EMSCRIPTEN_KEEPALIVE int cemu_web_mem_write_str(uint32 addr, int type, const char* valStr)
{
	return WriteValAt(addr, type, valStr) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE void cemu_web_mem_freeze_set(uint32 addr, int type, const char* valStr, int enabled)
{
	std::lock_guard lk(s_memMtx);
	auto it = std::find_if(s_memFreezes.begin(), s_memFreezes.end(), [addr](const MemFreezeEntry& e) { return e.addr == addr; });
	if (!enabled)
	{
		if (it != s_memFreezes.end()) s_memFreezes.erase(it);
		return;
	}
	std::string vs = valStr ? valStr : "0";
	if (it != s_memFreezes.end()) { it->type = type; it->valStr = std::move(vs); }
	else s_memFreezes.push_back({addr, type, std::move(vs)});
}

EMSCRIPTEN_KEEPALIVE void cemu_web_mem_freeze_clear()
{
	std::lock_guard lk(s_memMtx);
	s_memFreezes.clear();
}

EMSCRIPTEN_KEEPALIVE void cemu_web_mem_freeze_tick()
{
	std::lock_guard lk(s_memMtx);
	if (s_memFreezes.empty() || !memory_base) return;
	for (const auto& e : s_memFreezes)
		WriteValAt(e.addr, e.type, e.valStr.c_str());
}

// ---- Emulated USB Portals ----

EMSCRIPTEN_KEEPALIVE void cemu_web_usb_set_enabled(int skylander, int infinity, int dimensions)
{
	auto& cfg = GetConfig();
	cfg.emulated_usb_devices.emulate_skylander_portal = (skylander != 0);
	cfg.emulated_usb_devices.emulate_infinity_base = (infinity != 0);
	cfg.emulated_usb_devices.emulate_dimensions_toypad = (dimensions != 0);
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_usb_get_catalog_json(int portalType)
{
	std::string out = "[";
	bool first = true;
	if (portalType == 0)
	{
		for (const auto& kv : nsyshid::SkylanderUSB::GetListSkylanders())
		{
			if (!first) out += ",";
			first = false;
			out += fmt::format("{{\"id\":{},\"var\":{},\"name\":\"{}\"}}", kv.first.first, kv.first.second, JsonEscape(kv.second ? kv.second : ""));
		}
	}
	else if (portalType == 1)
	{
		for (const auto& kv : nsyshid::InfinityUSB::GetFigureList())
		{
			if (!first) out += ",";
			first = false;
			out += fmt::format("{{\"id\":{},\"series\":{},\"name\":\"{}\"}}", kv.first, (int)kv.second.first, JsonEscape(kv.second.second ? kv.second.second : ""));
		}
	}
	else if (portalType == 2)
	{
		for (const auto& kv : nsyshid::DimensionsUSB::GetListMinifigs())
		{
			if (!first) out += ",";
			first = false;
			out += fmt::format("{{\"id\":{},\"kind\":\"minifig\",\"name\":\"{}\"}}", kv.first, JsonEscape(kv.second ? kv.second : ""));
		}
		for (const auto& kv : nsyshid::DimensionsUSB::GetListTokens())
		{
			if (!first) out += ",";
			first = false;
			out += fmt::format("{{\"id\":{},\"kind\":\"token\",\"name\":\"{}\"}}", kv.first, JsonEscape(kv.second ? kv.second : ""));
		}
	}
	out += "]";
	return ReturnStaticString(std::move(out));
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_usb_status_json()
{
	std::lock_guard lk(s_usbMtx);
	auto& cfg = GetConfig();
	std::string out = fmt::format(
		"{{\"enabled\":{{\"skylander\":{},\"infinity\":{},\"dimensions\":{}}},\"skylanders\":[",
		cfg.emulated_usb_devices.emulate_skylander_portal.GetValue() ? "true" : "false",
		cfg.emulated_usb_devices.emulate_infinity_base.GetValue() ? "true" : "false",
		cfg.emulated_usb_devices.emulate_dimensions_toypad.GetValue() ? "true" : "false");
	for (size_t i = 0; i < s_skySlots.size(); i++)
	{
		if (i) out += ",";
		const auto& s = s_skySlots[i];
		out += fmt::format("{{\"slot\":{},\"loaded\":{},\"id\":{},\"var\":{},\"name\":\"{}\",\"path\":\"{}\"}}",
			i, s.loaded ? "true" : "false", s.id, s.var, JsonEscape(s.name), JsonEscape(s.path));
	}
	out += "],\"infinity\":[";
	for (size_t i = 0; i < s_infSlots.size(); i++)
	{
		if (i) out += ",";
		const auto& s = s_infSlots[i];
		out += fmt::format("{{\"slot\":{},\"loaded\":{},\"id\":{},\"series\":{},\"name\":\"{}\",\"path\":\"{}\"}}",
			i, s.loaded ? "true" : "false", s.figNum, (int)s.series, JsonEscape(s.name), JsonEscape(s.path));
	}
	out += "],\"dimensions\":[";
	for (size_t i = 0; i < s_dimSlots.size(); i++)
	{
		if (i) out += ",";
		const auto& s = s_dimSlots[i];
		out += fmt::format("{{\"slot\":{},\"pad\":{},\"index\":{},\"loaded\":{},\"id\":{},\"name\":\"{}\",\"path\":\"{}\"}}",
			i, (int)s.pad, (int)s.index, s.loaded ? "true" : "false", s.id, JsonEscape(s.name), JsonEscape(s.path));
	}
	out += "]}";
	return ReturnStaticString(std::move(out));
}

EMSCRIPTEN_KEEPALIVE int cemu_web_usb_skylander_clear(int slot)
{
	std::lock_guard lk(s_usbMtx);
	if (slot < 0 || slot >= (int)nsyshid::MAX_SKYLANDERS) return 0;
	if (s_skySlots[slot].loaded)
	{
		nsyshid::g_skyportal.RemoveSkylander(s_skySlots[slot].portalSlot);
		s_skySlots[slot] = {};
	}
	return 1;
}

EMSCRIPTEN_KEEPALIVE int cemu_web_usb_skylander_load(int slot, const char* path)
{
	std::lock_guard lk(s_usbMtx);
	if (slot < 0 || slot >= (int)nsyshid::MAX_SKYLANDERS || !path || !*path) return 0;
	std::unique_ptr<FileStream> fs(FileStream::openFile2(_utf8ToPath(path), true));
	if (!fs) return 0;
	std::array<uint8, nsyshid::SKY_FIGURE_SIZE> data{};
	if (fs->readData(data.data(), data.size()) != data.size()) return 0;
	if (s_skySlots[slot].loaded)
		nsyshid::g_skyportal.RemoveSkylander(s_skySlots[slot].portalSlot);
	uint16 skyId = (uint16)data[0x10] | ((uint16)data[0x11] << 8);
	uint16 skyVar = (uint16)data[0x1C] | ((uint16)data[0x1D] << 8);
	uint8 pSlot = nsyshid::g_skyportal.LoadSkylander(data.data(), std::move(fs));
	s_skySlots[slot] = {pSlot, skyId, skyVar, nsyshid::g_skyportal.FindSkylander(skyId, skyVar), path, true};
	return 1;
}

EMSCRIPTEN_KEEPALIVE int cemu_web_usb_skylander_create(int slot, const char* path, int skyId, int skyVar)
{
	if (!path || !*path) return 0;
	std::error_code ec;
	fs::create_directories(_utf8ToPath(path).parent_path(), ec);
	if (!nsyshid::g_skyportal.CreateSkylander(_utf8ToPath(path), (uint16)skyId, (uint16)skyVar))
		return 0;
	return cemu_web_usb_skylander_load(slot, path);
}

EMSCRIPTEN_KEEPALIVE int cemu_web_usb_infinity_clear(int slot)
{
	std::lock_guard lk(s_usbMtx);
	if (slot < 0 || slot >= (int)nsyshid::MAX_FIGURES) return 0;
	if (s_infSlots[slot].loaded)
	{
		nsyshid::g_infinitybase.RemoveFigure((uint8)slot);
		s_infSlots[slot] = {};
	}
	return 1;
}

EMSCRIPTEN_KEEPALIVE int cemu_web_usb_infinity_load(int slot, const char* path)
{
	std::lock_guard lk(s_usbMtx);
	if (slot < 0 || slot >= (int)nsyshid::MAX_FIGURES || !path || !*path) return 0;
	std::unique_ptr<FileStream> fs(FileStream::openFile2(_utf8ToPath(path), true));
	if (!fs) return 0;
	std::array<uint8, nsyshid::INF_FIGURE_SIZE> data{};
	if (fs->readData(data.data(), data.size()) != data.size()) return 0;
	if (s_infSlots[slot].loaded)
		nsyshid::g_infinitybase.RemoveFigure((uint8)slot);
	uint32 figNum = nsyshid::g_infinitybase.LoadFigure(data, std::move(fs), (uint8)slot);
	auto [series, name] = nsyshid::g_infinitybase.FindFigure(figNum);
	s_infSlots[slot] = {figNum, series, name, path, true};
	return 1;
}

EMSCRIPTEN_KEEPALIVE int cemu_web_usb_infinity_create(int slot, const char* path, uint32 figNum, int series)
{
	if (!path || !*path) return 0;
	std::error_code ec;
	fs::create_directories(_utf8ToPath(path).parent_path(), ec);
	if (!nsyshid::g_infinitybase.CreateFigure(_utf8ToPath(path), figNum, (uint8)series))
		return 0;
	return cemu_web_usb_infinity_load(slot, path);
}

EMSCRIPTEN_KEEPALIVE int cemu_web_usb_dimensions_clear(int pad, int index)
{
	std::lock_guard lk(s_usbMtx);
	if (index < 0 || index >= 7) return 0;
	if (s_dimSlots[index].loaded)
	{
		nsyshid::g_dimensionstoypad.RemoveFigure((uint8)pad, (uint8)index, true);
		s_dimSlots[index] = {};
	}
	return 1;
}

EMSCRIPTEN_KEEPALIVE int cemu_web_usb_dimensions_load(int pad, int index, const char* path)
{
	std::lock_guard lk(s_usbMtx);
	if (index < 0 || index >= 7 || !path || !*path) return 0;
	std::unique_ptr<FileStream> fs(FileStream::openFile2(_utf8ToPath(path), true));
	if (!fs) return 0;
	std::array<uint8, 0x2D * 0x04> data{};
	if (fs->readData(data.data(), data.size()) != data.size()) return 0;
	if (s_dimSlots[index].loaded)
		nsyshid::g_dimensionstoypad.RemoveFigure((uint8)pad, (uint8)index, true);
	uint32 figId = nsyshid::g_dimensionstoypad.LoadFigure(data, std::move(fs), (uint8)pad, (uint8)index);
	s_dimSlots[index] = {(uint8)pad, (uint8)index, figId, nsyshid::g_dimensionstoypad.FindFigure(figId), path, true};
	return 1;
}

EMSCRIPTEN_KEEPALIVE int cemu_web_usb_dimensions_create(int pad, int index, const char* path, uint32 figId)
{
	if (!path || !*path) return 0;
	std::error_code ec;
	fs::create_directories(_utf8ToPath(path).parent_path(), ec);
	if (!nsyshid::g_dimensionstoypad.CreateFigure(_utf8ToPath(path), figId))
		return 0;
	return cemu_web_usb_dimensions_load(pad, index, path);
}

EMSCRIPTEN_KEEPALIVE int cemu_web_usb_dimensions_move(int newPad, int newIdx, int oldPad, int oldIdx)
{
	std::lock_guard lk(s_usbMtx);
	if (newIdx < 0 || newIdx >= 7 || oldIdx < 0 || oldIdx >= 7) return 0;
	if (!s_dimSlots[oldIdx].loaded) return 0;
	if (!nsyshid::g_dimensionstoypad.MoveFigure((uint8)newPad, (uint8)newIdx, (uint8)oldPad, (uint8)oldIdx))
		return 0;
	s_dimSlots[newIdx] = s_dimSlots[oldIdx];
	s_dimSlots[newIdx].pad = (uint8)newPad;
	s_dimSlots[newIdx].index = (uint8)newIdx;
	if (newIdx != oldIdx) s_dimSlots[oldIdx] = {};
	return 1;
}

// ---- PPC Threads Viewer & Profiler ----

EMSCRIPTEN_KEEPALIVE const char* cemu_web_debug_ppc_threads_json()
{
	std::string out = "[";
	if (coreinit::OSIsSchedulerActive())
	{
		__OSLockScheduler();
		std::span<OSThread_t*> threadList = coreinit::OSLockActiveThreadList();
		for (size_t i = 0; i < threadList.size(); i++)
		{
			OSThread_t* t = threadList[i];
			if (!t) continue;
			if (i) out += ",";
			MPTR mptr = MEMPTR<OSThread_t>(t).GetMPTR();
			RPLStoredSymbol* sym = rplSymbolStorage_getByAddress(t->context.srr0);
			std::string pcLabel = sym ? fmt::format("{} (0x{:08x})", (const char*)sym->symbolName, (uint32)t->context.srr0) : fmt::format("{:08X}", (uint32)t->context.srr0);
			const char* stStr = "UNDEFINED";
			if (t->suspendCounter != 0) stStr = "SUSPENDED";
			else if (t->state == OSThread_t::THREAD_STATE::STATE_NONE) stStr = "NONE";
			else if (t->state == OSThread_t::THREAD_STATE::STATE_READY) stStr = "READY";
			else if (t->state == OSThread_t::THREAD_STATE::STATE_RUNNING) stStr = "RUNNING";
			else if (t->state == OSThread_t::THREAD_STATE::STATE_WAITING) stStr = "WAITING";
			else if (t->state == OSThread_t::THREAD_STATE::STATE_MORIBUND) stStr = "MORIBUND";
			uint8 aff = t->attr & 7;
			uint8 affReal = t->context.affinity;
			std::string affStr = (aff != affReal)
				? fmt::format("(!) {}{}{} real:{}{}{}", (aff >> 0) & 1, (aff >> 1) & 1, (aff >> 2) & 1, (affReal >> 0) & 1, (affReal >> 1) & 1, (affReal >> 2) & 1)
				: fmt::format("{}{}{}", (aff >> 0) & 1, (aff >> 1) & 1, (aff >> 2) & 1);
			const char* tName = t->threadName.IsNull() ? "NULL" : t->threadName.GetPtr();
			auto r = [&](int idx) -> uint32 { return _swapEndianU32(t->context.gpr[idx]); };
			std::string gprStr = fmt::format("r3 {:08x} r4 {:08x} r5 {:08x} r6 {:08x} r7 {:08x}", r(3), r(4), r(5), r(6), r(7));
			std::string extra;
			if (coreinit::OSMutex* mtx = t->waitingForMutex)
				extra = fmt::format("Mutex 0x{:08x} (Owner 0x{:08X} Lock:{})", memory_getVirtualOffsetFromPointer(mtx), mtx->owner.GetMPTR(), (uint32)mtx->lockCount);
			if (t->requestFlags & OSThread_t::REQUEST_FLAG_CANCEL)
				extra += "[Cancel]";
			out += fmt::format(
				"{{\"addr\":\"{:08X}\",\"mptr\":{},\"entry\":\"{:08X}\",\"stack\":\"{:08X} - {:08X}\",\"pc\":\"{}\",\"lr\":\"{:08X}\",\"state\":\"{}\",\"affinity\":\"{}\",\"priority\":{},\"sliceStart\":\"{}\",\"wakeTime\":\"{}\",\"name\":\"{}\",\"gpr\":\"{}\",\"extra\":\"{}\"}}",
				mptr, mptr, t->entrypoint.GetMPTR(), t->stackEnd.GetMPTR(), t->stackBase.GetMPTR(),
				JsonEscape(pcLabel), _swapEndianU32(t->context.lr), stStr, JsonEscape(affStr),
				(sint32)t->effectivePriority, (uint64)t->wakeUpTime, (uint64)t->totalCycles,
				JsonEscape(tName ? tName : "NULL"), JsonEscape(gprStr), JsonEscape(extra));
		}
		coreinit::OSUnlockActiveThreadList();
		__OSUnlockScheduler();
	}
	out += "]";
	return ReturnStaticString(std::move(out));
}

EMSCRIPTEN_KEEPALIVE int cemu_web_debug_ppc_thread_action(uint32 threadMptr, int action)
{
	if (!coreinit::OSIsSchedulerActive() || !threadMptr || !memory_base) return 0;
	OSThread_t* t = (OSThread_t*)memory_getPointerFromVirtualOffsetAllowNull(threadMptr);
	if (!t) return 0;
	__OSLockScheduler();
	bool ok = coreinit::__OSIsThreadActive(t);
	__OSUnlockScheduler();
	if (!ok) return 0;
	switch (action)
	{
	case 0: t->basePriority = t->basePriority - 5; break;
	case 1: t->basePriority = t->basePriority - 1; break;
	case 2: t->basePriority = t->basePriority + 5; break;
	case 3: t->basePriority = t->basePriority + 1; break;
	case 4: coreinit::OSSuspendThread(t); break;
	case 5: coreinit::OSResumeThread(t); break;
	case 6:
		cemuLog_log(LogType::Force, "Dumping stack trace for thread {:08x} LR: {:08x}", threadMptr, _swapEndianU32(t->context.lr));
		DebugLogStackTrace(t, _swapEndianU32(t->context.gpr[1]));
		return 1;
	default: return 0;
	}
	coreinit::__OSUpdateThreadEffectivePriority(t);
	return 1;
}

EMSCRIPTEN_KEEPALIVE int cemu_web_debug_ppc_profile_start(uint32 threadMptr)
{
	std::lock_guard lk(s_profiler.mtx);
	s_profiler.active = true;
	s_profiler.threadMptr = threadMptr;
	s_profiler.totalSamples = 0;
	s_profiler.samples.clear();
	return 1;
}

EMSCRIPTEN_KEEPALIVE int cemu_web_debug_ppc_profile_sample()
{
	std::lock_guard lk(s_profiler.mtx);
	if (!s_profiler.active || !coreinit::OSIsSchedulerActive() || !memory_base) return 0;
	OSThread_t* t = (OSThread_t*)memory_getPointerFromVirtualOffsetAllowNull(s_profiler.threadMptr);
	if (!t) return 0;
	__OSLockScheduler();
	if (coreinit::__OSIsThreadActive(t))
	{
		VAddr ip = t->context.srr0;
		s_profiler.samples[ip]++;
		s_profiler.totalSamples++;
	}
	__OSUnlockScheduler();
	return (int)s_profiler.totalSamples;
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_debug_ppc_profile_finish_json()
{
	std::lock_guard lk(s_profiler.mtx);
	s_profiler.active = false;
	std::unordered_map<VAddr, uint32> grouped;
	for (const auto& kv : s_profiler.samples)
	{
		RPLStoredSymbol* sym = rplSymbolStorage_getByClosestAddress(kv.first);
		VAddr key = sym ? sym->address : kv.first;
		grouped[key] += kv.second;
	}
	std::vector<std::pair<VAddr, uint32>> sorted(grouped.begin(), grouped.end());
	std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
	std::string out = fmt::format("{{\"thread\":\"{:08x}\",\"totalSamples\":{},\"items\":[", s_profiler.threadMptr, s_profiler.totalSamples);
	size_t count = 0;
	for (const auto& item : sorted)
	{
		if (count >= 64) break;
		if (count++) out += ",";
		RPLStoredSymbol* sym = rplSymbolStorage_getByClosestAddress(item.first);
		std::string name = sym ? fmt::format("{}.{}", (const char*)sym->libName, (const char*)sym->symbolName) : "Unknown";
		double pct = s_profiler.totalSamples ? (item.second * 100.0) / (double)s_profiler.totalSamples : 0.0;
		out += fmt::format("{{\"addr\":\"0x{:08x}\",\"samples\":{},\"pct\":{:.2f},\"symbol\":\"{}\"}}", item.first, item.second, pct, JsonEscape(name));
	}
	out += "]}";
	return ReturnStaticString(std::move(out));
}

// ---- Audio Debugger (AX Voices) ----

EMSCRIPTEN_KEEPALIVE const char* cemu_web_debug_audio_voices_json()
{
	std::string out = "[";
	if (snd_core::__AXVPBInternalVoiceArray != nullptr && snd_core::__AXVPBArrayPtr != nullptr)
	{
		snd_core::AXVPB tempVoices[snd_core::AX_MAX_VOICES];
		memcpy(tempVoices, snd_core::__AXVPBArrayPtr, sizeof(tempVoices));
		bool first = true;
		for (sint32 i = 0; i < snd_core::AX_MAX_VOICES; i++)
		{
			sint32 vi = snd_core::AX_MAX_VOICES - 1 - i;
			snd_core::AXVPBInternal_t* in = snd_core::__AXVPBInternalVoiceArray + vi;
			uint16 st = _swapEndianU16(in->playbackState);
			if (st == 0) continue;
			if (!first) out += ",";
			first = false;
			const char* fmtStr = "ukn";
			uint16 f = tempVoices[vi].offsets.format;
			if (f == _swapEndianU16(snd_core::AX_FORMAT_ADPCM)) fmtStr = "adpcm";
			else if (f == _swapEndianU16(snd_core::AX_FORMAT_PCM16)) fmtStr = "pcm16";
			else if (f == _swapEndianU16(snd_core::AX_FORMAT_PCM8)) fmtStr = "pcm8";
			snd_core::AXPBOFFSET_t off{};
			snd_core::AXGetVoiceOffsets(tempVoices + vi, &off);
			std::string mix;
			for (uint32 k = 0; k < snd_core::AX_TV_CHANNEL_COUNT * snd_core::AX_MAX_NUM_BUS; k++)
			{
				sint32 bus = k % snd_core::AX_MAX_NUM_BUS;
				sint32 ch = k / snd_core::AX_MAX_NUM_BUS;
				uint32 mv = (in->deviceMixTV[ch * 4 + bus].vol + 0x0FFF) >> 12;
				mix += fmt::format("{:x}", mv & 0xF);
			}
			out += fmt::format(
				"{{\"idx\":{},\"state\":\"on\",\"fmt\":\"{}\",\"base\":\"{:08x}\",\"cur\":\"{:08x}\",\"loop\":\"{}\",\"end\":\"{:08x}\",\"vol\":\"{:04x}\",\"volD\":\"{:04x}\",\"src\":\"{:04x}{:04x}\",\"lpa0\":\"{}\",\"lpb0\":\"{}\",\"bqb0\":\"{}\",\"bqb1\":\"{}\",\"bqb2\":\"{}\",\"bqa1\":\"{}\",\"bqa2\":\"{}\",\"mix\":\"{}\"}}",
				(sint32)tempVoices[vi].index, fmtStr,
				_swapEndianU32(off.samples), _swapEndianU32(off.currentOffset),
				off.loopFlag ? fmt::format("{:08x}", _swapEndianU32(off.loopOffset)) : "",
				_swapEndianU32(off.endOffset), (uint16)in->veVolume, (uint16)in->veDelta,
				_swapEndianU16(in->src.ratioHigh), _swapEndianU16(in->src.ratioLow),
				in->lpf.on ? fmt::format("{:04x}", _swapEndianU16(in->lpf.a0)) : "",
				in->lpf.on ? fmt::format("{:04x}", _swapEndianU16(in->lpf.b0)) : "",
				in->biquad.on ? fmt::format("{:04x}", _swapEndianU16(in->biquad.b0)) : "",
				in->biquad.on ? fmt::format("{:04x}", _swapEndianU16(in->biquad.b1)) : "",
				in->biquad.on ? fmt::format("{:04x}", _swapEndianU16(in->biquad.b2)) : "",
				in->biquad.on ? fmt::format("{:04x}", _swapEndianU16(in->biquad.a1)) : "",
				in->biquad.on ? fmt::format("{:04x}", _swapEndianU16(in->biquad.a2)) : "",
				mix);
		}
	}
	out += "]";
	return ReturnStaticString(std::move(out));
}

// ---- Texture Cache Info ----

EMSCRIPTEN_KEEPALIVE const char* cemu_web_debug_textures_json(int showOnlyActive, int showViews)
{
	auto dimName = [](Latte::E_DIM d) -> const char* {
		switch (d)
		{
		case Latte::E_DIM::DIM_2D: return "2D";
		case Latte::E_DIM::DIM_2D_ARRAY: return "2D_ARRAY";
		case Latte::E_DIM::DIM_3D: return "3D";
		case Latte::E_DIM::DIM_CUBEMAP: return "CUBEMAP";
		case Latte::E_DIM::DIM_1D: return "1D";
		case Latte::E_DIM::DIM_2D_MSAA: return "2D_MSAA";
		case Latte::E_DIM::DIM_2D_ARRAY_MSAA: return "2D_MS_ARRAY";
		default: return "UKN";
		}
	};
	std::vector<LatteTextureInformation> cache = LatteTexture_QueryCacheInfo();
	std::sort(cache.begin(), cache.end(), [](const auto& a, const auto& b) { return a.physAddress < b.physAddress; });
	uint32 nowTick = GetTickCount();
	std::string out = "[";
	bool first = true;
	size_t rows = 0;
	for (const auto& t : cache)
	{
		uint32 ageMs = nowTick - t.lastAccessTick;
		if (showOnlyActive && ageMs > 3000) continue;
		if (rows++ > 2000) break;
		if (!first) out += ",";
		first = false;
		std::string typeLabel = t.isUpdatedOnGPU ? "TEXTURE*" : "TEXTURE";
		if (t.alternativeViewCount > 0) typeLabel += fmt::format("({})", t.alternativeViewCount + 1);
		std::string res = (t.depth == 1) ? fmt::format("{}x{}", t.width, t.height) : fmt::format("{}x{}x{}", t.width, t.height, t.depth);
		std::string fmtStr = t.isDepth ? fmt::format("{:04x}(d)", (uint32)t.format) : fmt::format("{:04x}", (uint32)t.format);
		std::string ow;
		if (t.overwriteInfo.hasResolutionOverwrite)
		{
			ow = (t.overwriteInfo.depth != 1 || t.depth != 1)
				? fmt::format("{}x{}x{}", t.overwriteInfo.width, t.overwriteInfo.height, t.overwriteInfo.depth)
				: fmt::format("{}x{}", t.overwriteInfo.width, t.overwriteInfo.height);
		}
		out += fmt::format(
			"{{\"isView\":false,\"type\":\"{}\",\"phys\":\"{:08X}\",\"mipPhys\":\"{:08X}\",\"dim\":\"{}\",\"res\":\"{}\",\"fmt\":\"{}\",\"pitch\":{},\"tile\":{},\"slice\":\"\",\"mip\":\"{} mips\",\"depth\":{},\"views\":{},\"active\":{},\"age\":\"{}ms\",\"ow\":\"{}\"}}",
			typeLabel, t.physAddress, t.physMipAddress, dimName(t.dim), res, fmtStr, t.pitch, (int)t.tileMode, t.mipLevels, t.isDepth ? "true" : "false", t.views.size(), (ageMs <= 3000) ? "true" : "false", ageMs, ow);
		if (showViews)
		{
			for (const auto& v : t.views)
			{
				if (rows++ > 2500) break;
				out += fmt::format(
					",{{\"isView\":true,\"type\":\"> VIEW\",\"phys\":\"\",\"mipPhys\":\"\",\"dim\":\"{}\",\"res\":\"\",\"fmt\":\"{:04x}\",\"pitch\":0,\"tile\":0,\"slice\":\"{}-{}\",\"mip\":\"{}-{}\",\"depth\":false,\"views\":0,\"active\":false,\"age\":\"\",\"ow\":\"\"}}",
					dimName(v.dim), (uint32)v.format, v.firstSlice, v.firstSlice + v.numSlice - 1, v.firstMip, v.firstMip + v.numMip - 1);
			}
		}
	}
	out += "]";
	return ReturnStaticString(std::move(out));
}

// ---- PPC Debugger / Disassembler / Live Assembler ----

EMSCRIPTEN_KEEPALIVE const char* cemu_web_debug_ppc_state_json()
{
	bool trapped = debugger_isTrapped();
	uint32 pc = 0, lr = 0, ctr = 0, xer = 0;
	uint32 gpr[32]{};
	double fpr[32]{};
	uint8 cr[32]{};
	if (trapped)
	{
		PPCInterpreter_t* hCPU = debugger_lockDebugSession();
		if (hCPU)
		{
			pc = hCPU->instructionPointer;
			lr = hCPU->spr.LR;
			ctr = hCPU->spr.CTR;
			xer = hCPU->spr.XER;
			memcpy(gpr, hCPU->gpr, sizeof(gpr));
			for (int i = 0; i < 32; i++) fpr[i] = hCPU->fpr[i].fp0;
			memcpy(cr, hCPU->cr, sizeof(cr));
			debugger_unlockDebugSession(hCPU);
		}
	}
	else if (coreinit::OSIsSchedulerActive())
	{
		// Snapshot active thread registers even while running for live inspection
		__OSLockScheduler();
		auto list = coreinit::OSLockActiveThreadList();
		for (OSThread_t* t : list)
		{
			if (t && t->state == OSThread_t::THREAD_STATE::STATE_RUNNING)
			{
				pc = t->context.srr0;
				lr = _swapEndianU32(t->context.lr);
				ctr = _swapEndianU32(t->context.ctr);
				xer = _swapEndianU32(t->context.xer);
				for (int i = 0; i < 32; i++) gpr[i] = _swapEndianU32(t->context.gpr[i]);
				break;
			}
		}
		coreinit::OSUnlockActiveThreadList();
		__OSUnlockScheduler();
	}
	uint32 crWord = 0;
	for (int i = 0; i < 32; i++) if (cr[i]) crWord |= (1u << (31 - i));
	std::string out = fmt::format("{{\"trapped\":{},\"pc\":\"{:08x}\",\"lr\":\"{:08x}\",\"ctr\":\"{:08x}\",\"xer\":\"{:08x}\",\"cr\":\"{:08x}\",\"gpr\":[",
		trapped ? "true" : "false", pc, lr, ctr, xer, crWord);
	for (int i = 0; i < 32; i++)
		out += fmt::format("{}\"{:08x}\"", i ? "," : "", gpr[i]);
	out += "],\"fpr\":[";
	for (int i = 0; i < 32; i++)
		out += fmt::format("{}{:.6g}", i ? "," : "", std::isfinite(fpr[i]) ? fpr[i] : 0.0);
	out += "]}";
	return ReturnStaticString(std::move(out));
}

EMSCRIPTEN_KEEPALIVE void cemu_web_debug_ppc_control(int cmd)
{
	switch (cmd)
	{
	case 0: debugger_requestBreak(); break;
	case 1: debugger_stepCommand(DebuggerStepCommand::Run); break;
	case 2: debugger_stepCommand(DebuggerStepCommand::StepInto); break;
	case 3: debugger_stepCommand(DebuggerStepCommand::StepOver); break;
	default: break;
	}
}

EMSCRIPTEN_KEEPALIVE int cemu_web_debug_ppc_set_gpr(int idx, uint32 val)
{
	if (idx < 0 || idx >= 32 || !debugger_isTrapped()) return 0;
	PPCInterpreter_t* hCPU = debugger_lockDebugSession();
	if (!hCPU) return 0;
	hCPU->gpr[idx] = val;
	debugger_unlockDebugSession(hCPU);
	return 1;
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_debug_ppc_disasm_json(uint32 startAddr, int count)
{
	startAddr &= ~3u;
	if (count <= 0 || count > 256) count = 64;
	uint32 curPc = 0;
	if (debugger_isTrapped())
	{
		if (PPCInterpreter_t* hCPU = debugger_lockDebugSession())
		{
			curPc = hCPU->instructionPointer;
			debugger_unlockDebugSession(hCPU);
		}
	}
	std::string out = "[";
	for (int i = 0; i < count; i++)
	{
		uint32 addr = startAddr + (uint32)i * 4;
		if (i) out += ",";
		if (!memory_base || !memory_isAddressRangeAccessible(addr, 4))
		{
			out += fmt::format("{{\"addr\":\"{:08x}\",\"op\":\"????????\",\"text\":\"<unmapped>\",\"sym\":\"\",\"bp\":0,\"patched\":false,\"isPc\":false}}", addr);
			continue;
		}
		uint32 opcode = memory_read<uint32>(addr);
		RPLStoredSymbol* sym = rplSymbolStorage_getByAddress(addr);
		std::string symName = sym ? fmt::format("{}.{}", (const char*)sym->libName, (const char*)sym->symbolName) : "";
		int bp = 0;
		debugger_lockBreakpoints();
		if (DebuggerBreakpoint* b = debugger_getFirstBP(addr))
			bp = b->enabled ? (b->bpType == DEBUGGER_BP_T_LOGGING ? 2 : 1) : 3;
		debugger_unlockBreakpoints();
		bool patched = debugger_hasPatch(addr);
		out += fmt::format("{{\"addr\":\"{:08x}\",\"op\":\"{:08x}\",\"text\":\"{}\",\"sym\":\"{}\",\"bp\":{},\"patched\":{},\"isPc\":{}}}",
			addr, opcode, JsonEscape(FormatDisasmInstruction(addr, opcode)), JsonEscape(symName), bp,
			patched ? "true" : "false", (addr == curPc && curPc != 0) ? "true" : "false");
	}
	out += "]";
	return ReturnStaticString(std::move(out));
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_debug_ppc_assemble(uint32 addr, const char* asmText)
{
	if (!memory_base || !asmText || !memory_isAddressRangeAccessible(addr & ~3u, 4))
		return ReturnStaticString("{\"ok\":false,\"error\":\"Invalid or unmapped address\"}");
	addr &= ~3u;
	PPCAssemblerInOut ctx{};
	ctx.virtualAddress = addr;
	if (!ppcAssembler_assembleSingleInstruction(asmText, &ctx) || ctx.outputData.empty())
		return ReturnStaticString(fmt::format("{{\"ok\":false,\"error\":\"{}\"}}", JsonEscape(ctx.errorMsg.empty() ? "Assembly failed" : ctx.errorMsg)));
	std::vector<uint8> bytes(ctx.outputData.begin(), ctx.outputData.end());
	debugger_createPatch(addr, bytes);
	PPCRecompiler_invalidateRange(addr, addr + (uint32)bytes.size());
	return ReturnStaticString(fmt::format("{{\"ok\":true,\"size\":{}}}", bytes.size()));
}

EMSCRIPTEN_KEEPALIVE int cemu_web_debug_ppc_remove_patch(uint32 addr)
{
	addr &= ~3u;
	if (!debugger_hasPatch(addr)) return 0;
	debugger_removePatch(addr);
	PPCRecompiler_invalidateRange(addr, addr + 4);
	return 1;
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_debug_ppc_mem_hex(uint32 addr, uint32 len)
{
	if (len == 0 || len > 1024) len = 256;
	std::string hex, ascii;
	hex.reserve(len * 2);
	ascii.reserve(len);
	for (uint32 i = 0; i < len; i++)
	{
		if (memory_base && memory_isAddressRangeAccessible(addr + i, 1))
		{
			uint8 b = memory_read<uint8>(addr + i);
			hex += fmt::format("{:02x}", b);
			ascii.push_back((b >= 32 && b < 127) ? (char)b : '.');
		}
		else
		{
			hex += "??";
			ascii.push_back(' ');
		}
	}
	return ReturnStaticString(fmt::format("{{\"addr\":\"{:08x}\",\"len\":{},\"hex\":\"{}\",\"ascii\":\"{}\"}}", addr, len, hex, JsonEscape(ascii)));
}

EMSCRIPTEN_KEEPALIVE int cemu_web_debug_ppc_mem_write_hex(uint32 addr, const char* hexStr)
{
	if (!memory_base || !hexStr) return 0;
	std::vector<uint8> bytes;
	const char* p = hexStr;
	while (*p)
	{
		while (*p == ' ' || *p == '\t' || *p == ',') p++;
		if (!p[0] || !p[1]) break;
		char pair[3] = {p[0], p[1], 0};
		bytes.push_back((uint8)strtoul(pair, nullptr, 16));
		p += 2;
	}
	if (bytes.empty() || !memory_isAddressRangeAccessible(addr, (uint32)bytes.size())) return 0;
	for (size_t i = 0; i < bytes.size(); i++)
		memory_write<uint8>(addr + (uint32)i, bytes[i]);
	return (int)bytes.size();
}

EMSCRIPTEN_KEEPALIVE void cemu_web_debug_ppc_bp_toggle(uint32 addr, int kind)
{
	addr &= ~3u;
	switch (kind)
	{
	case 0: debugger_toggleExecuteBreakpoint(addr); break;
	case 1: debugger_toggleLoggingBreakpoint(addr); break;
	case 2: debugger_createMemoryBreakpoint(addr, true, false); break;
	case 3: debugger_createMemoryBreakpoint(addr, false, true); break;
	default: break;
	}
}

EMSCRIPTEN_KEEPALIVE void cemu_web_debug_ppc_bp_delete(uint32 idLo, uint32 idHi)
{
	BreakpointId id = ((uint64)idHi << 32) | (uint64)idLo;
	debugger_deleteBreakpoint(id);
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_debug_ppc_bp_list_json()
{
	std::string out = "[";
	auto& bps = debugger_lockBreakpoints();
	for (size_t i = 0; i < bps.size(); i++)
	{
		const auto* b = bps[i];
		if (!b) continue;
		if (i) out += ",";
		const char* kind = b->bpType == DEBUGGER_BP_T_LOGGING ? "log" : (b->bpType == DEBUGGER_BP_T_MEMORY_READ ? "mem_r" : (b->bpType == DEBUGGER_BP_T_MEMORY_WRITE ? "mem_w" : "exec"));
		out += fmt::format("{{\"idLo\":{},\"idHi\":{},\"addr\":\"{:08x}\",\"kind\":\"{}\",\"enabled\":{}}}",
			(uint32)(b->id & 0xFFFFFFFFu), (uint32)(b->id >> 32), b->address, kind, b->enabled ? "true" : "false");
	}
	debugger_unlockBreakpoints();
	out += "]";
	return ReturnStaticString(std::move(out));
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_debug_ppc_modules_json()
{
	std::string out = "[";
	auto mods = RPLLoader_GetModuleList();
	bool first = true;
	for (RPLModule* m : mods)
	{
		if (!m) continue;
		if (!first) out += ",";
		first = false;
		out += fmt::format("{{\"name\":\"{}\",\"crc\":\"{:08x}\",\"textBase\":\"{:08x}\",\"textSize\":\"{:x}\",\"dataBase\":\"{:08x}\",\"dataSize\":\"{:x}\"}}",
			JsonEscape(m->moduleName), m->patchCRC, m->regionMappingBase_text.GetMPTR(), m->regionSize_text, m->regionMappingBase_data, m->regionSize_data);
	}
	out += "]";
	return ReturnStaticString(std::move(out));
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_debug_ppc_symbols_json(const char* filter, int limit)
{
	if (limit <= 0 || limit > 500) limit = 200;
	std::string flt = filter ? filter : "";
	std::transform(flt.begin(), flt.end(), flt.begin(), [](unsigned char c) { return (char)tolower(c); });
	std::string out = "[";
	auto& symMap = rplSymbolStorage_lockSymbolMap();
	int count = 0;
	for (const auto& kv : symMap)
	{
		if (count >= limit) break;
		const RPLStoredSymbol* s = kv.second;
		if (!s || !s->symbolName) continue;
		std::string full = fmt::format("{}.{}", s->libName ? (const char*)s->libName : "", (const char*)s->symbolName);
		if (!flt.empty())
		{
			std::string low = full;
			std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return (char)tolower(c); });
			if (low.find(flt) == std::string::npos) continue;
		}
		if (count++) out += ",";
		out += fmt::format("{{\"addr\":\"{:08x}\",\"name\":\"{}\"}}", s->address, JsonEscape(full));
	}
	rplSymbolStorage_unlockSymbolMap();
	out += "]";
	return ReturnStaticString(std::move(out));
}

// ---- Online Files Validator ----

EMSCRIPTEN_KEEPALIVE const char* cemu_web_validate_online_files_json(uint32 persistentId)
{
	Account::RefreshAccounts();
	const Account& acc = persistentId ? Account::GetAccount(persistentId) : Account::GetCurrentAccount();
	OnlineValidator v = acc.ValidateOnlineFiles();
	auto fState = [](OnlineValidator::FileState st) -> const char* {
		if (st == OnlineValidator::FileState::Ok) return "ok";
		if (st == OnlineValidator::FileState::Corrupted) return "corrupted";
		return "missing";
	};
	const char* accErr = "none";
	switch (v.account_error)
	{
	case OnlineAccountError::kNoAccountId: accErr = "no_account_id"; break;
	case OnlineAccountError::kNoPasswordCached: accErr = "no_password_cached"; break;
	case OnlineAccountError::kPasswordCacheEmpty: accErr = "password_cache_empty"; break;
	case OnlineAccountError::kNoPrincipalId: accErr = "no_principal_id"; break;
	default: break;
	}
	std::string out = fmt::format(
		"{{\"valid\":{},\"persistentId\":\"{:08x}\",\"accountId\":\"{}\",\"validAccount\":{},\"accountError\":\"{}\",\"otp\":\"{}\",\"seeprom\":\"{}\",\"missingFiles\":[",
		v.IsValid() ? "true" : "false", acc.GetPersistentId(), JsonEscape(acc.GetAccountId()),
		v.valid_account ? "true" : "false", accErr, fState(v.otp), fState(v.seeprom));
	for (size_t i = 0; i < v.missing_files.size(); i++)
	{
		if (i) out += ",";
		out += fmt::format("\"{}\"", JsonEscape(boost::nowide::narrow(v.missing_files[i])));
	}
	out += "]}";
	return ReturnStaticString(std::move(out));
}

// ---- WUA (.wua ZArchive) Creator ----

// entriesSpec: lines of "archivePrefix|srcDir" (e.g. "0005000010145c00_v0|/game/SM3DW")
EMSCRIPTEN_KEEPALIVE int cemu_web_wua_begin(const char* entriesSpec, const char* outWuaPath)
{
	std::lock_guard lk(s_wuaJob.mtx);
	s_wuaJob.Cleanup(true);
	s_wuaJob.running = false;
	s_wuaJob.done = false;
	s_wuaJob.ok = false;
	s_wuaJob.cancelled = false;
	s_wuaJob.error.clear();
	s_wuaJob.files.clear();
	s_wuaJob.fileIdx = 0;
	s_wuaJob.totalBytes = 0;
	s_wuaJob.doneBytes = 0;
	if (!entriesSpec || !outWuaPath || !*outWuaPath)
	{
		s_wuaJob.error = "Invalid WUA parameters";
		s_wuaJob.done = true;
		return 0;
	}
	s_wuaJob.outPath = outWuaPath;
	s_wuaJob.tmpPath = std::string(outWuaPath) + ".__tmp";

	std::error_code ec;
	fs::create_directories(_utf8ToPath(outWuaPath).parent_path(), ec);

	// Parse entriesSpec and enumerate files
	std::string_view sv(entriesSpec);
	size_t pos = 0;
	while (pos < sv.size())
	{
		size_t nl = sv.find('\n', pos);
		std::string_view line = (nl == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, nl - pos);
		pos = (nl == std::string_view::npos) ? sv.size() : nl + 1;
		size_t sep = line.find('|');
		if (sep == std::string_view::npos) continue;
		std::string prefix(line.substr(0, sep));
		std::string srcDir(line.substr(sep + 1));
		if (prefix.empty() || srcDir.empty()) continue;
		if (prefix.back() != '/') prefix.push_back('/');
		fs::path rootPath = _utf8ToPath(srcDir);
		if (!fs::exists(rootPath, ec)) continue;
		for (auto it = fs::recursive_directory_iterator(rootPath, fs::directory_options::skip_permission_denied, ec);
			 it != fs::recursive_directory_iterator(); it.increment(ec))
		{
			if (ec) { ec.clear(); continue; }
			if (!it->is_regular_file(ec)) continue;
			fs::path rel = fs::relative(it->path(), rootPath, ec);
			if (ec) { ec.clear(); continue; }
			uint64 sz = it->file_size(ec);
			if (ec) { sz = 0; ec.clear(); }
			std::string arcRel = rel.generic_string();
			s_wuaJob.files.push_back({_pathToUtf8(it->path()), prefix + arcRel, sz});
			s_wuaJob.totalBytes += sz;
		}
	}
	if (s_wuaJob.files.empty())
	{
		s_wuaJob.error = "No files found to archive";
		s_wuaJob.done = true;
		return 0;
	}
	s_wuaJob.writer = new ZArchiveWriter(&WebWuaJob::NewOutFile, &WebWuaJob::WriteOutData, &s_wuaJob);
	if (!s_wuaJob.error.empty() || !s_wuaJob.outFs)
	{
		s_wuaJob.Cleanup(true);
		s_wuaJob.done = true;
		return 0;
	}
	s_wuaJob.buf.resize(64 * 1024);
	s_wuaJob.running = true;
	return 1;
}

// Processes up to ~2 MiB per call; returns 1 while still running, 0 when finished/errored
EMSCRIPTEN_KEEPALIVE int cemu_web_wua_step()
{
	std::lock_guard lk(s_wuaJob.mtx);
	if (!s_wuaJob.running) return 0;
	if (s_wuaJob.cancelled)
	{
		s_wuaJob.Cleanup(true);
		s_wuaJob.running = false;
		s_wuaJob.done = true;
		s_wuaJob.error = "Cancelled";
		return 0;
	}
	uint64 budget = 2ull * 1024ull * 1024ull;
	while (budget > 0 && s_wuaJob.fileIdx < s_wuaJob.files.size())
	{
		const auto& f = s_wuaJob.files[s_wuaJob.fileIdx];
		if (!s_wuaJob.curSrc)
		{
			s_wuaJob.curSrc = fopen(f.srcPath.c_str(), "rb");
			if (!s_wuaJob.curSrc)
			{
				s_wuaJob.error = "Cannot read: " + f.srcPath;
				s_wuaJob.Cleanup(true);
				s_wuaJob.running = false;
				s_wuaJob.done = true;
				return 0;
			}
			s_wuaJob.writer->StartNewFile(f.arcPath.c_str());
		}
		size_t n = fread(s_wuaJob.buf.data(), 1, s_wuaJob.buf.size(), s_wuaJob.curSrc);
		if (n > 0)
		{
			s_wuaJob.writer->AppendData(s_wuaJob.buf.data(), n);
			s_wuaJob.doneBytes += n;
			budget = (n >= budget) ? 0 : (budget - n);
		}
		if (n < s_wuaJob.buf.size())
		{
			fclose(s_wuaJob.curSrc);
			s_wuaJob.curSrc = nullptr;
			s_wuaJob.fileIdx++;
		}
	}
	if (s_wuaJob.fileIdx >= s_wuaJob.files.size())
	{
		s_wuaJob.writer->Finalize();
		s_wuaJob.Cleanup(false);
		std::error_code ec;
		fs::remove(_utf8ToPath(s_wuaJob.outPath), ec);
		ec.clear();
		fs::rename(_utf8ToPath(s_wuaJob.tmpPath), _utf8ToPath(s_wuaJob.outPath), ec);
		if (ec)
			s_wuaJob.error = "Rename failed: " + ec.message();
		else
			s_wuaJob.ok = true;
		s_wuaJob.running = false;
		s_wuaJob.done = true;
		return 0;
	}
	return 1;
}

EMSCRIPTEN_KEEPALIVE void cemu_web_wua_cancel()
{
	std::lock_guard lk(s_wuaJob.mtx);
	s_wuaJob.cancelled = true;
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_wua_status_json()
{
	std::lock_guard lk(s_wuaJob.mtx);
	return ReturnStaticString(fmt::format(
		"{{\"running\":{},\"done\":{},\"ok\":{},\"fileIdx\":{},\"fileCount\":{},\"doneBytes\":{},\"totalBytes\":{},\"outPath\":\"{}\",\"error\":\"{}\"}}",
		s_wuaJob.running ? "true" : "false", s_wuaJob.done ? "true" : "false", s_wuaJob.ok ? "true" : "false",
		s_wuaJob.fileIdx, s_wuaJob.files.size(), s_wuaJob.doneBytes, s_wuaJob.totalBytes,
		JsonEscape(s_wuaJob.outPath), JsonEscape(s_wuaJob.error)));
}

// ---- Download Manager ----

EMSCRIPTEN_KEEPALIVE int cemu_web_dlmgr_connect(uint32 persistentId)
{
	Account::RefreshAccounts();
	const Account& acc = persistentId ? Account::GetAccount(persistentId) : Account::GetCurrentAccount();
	if (!NCrypto::SEEPROM_IsPresent())
	{
		std::lock_guard lk(s_dlMgr.mtx);
		s_dlMgr.statusText = "Dumped online files (otp.bin / seeprom.bin) not found";
		s_dlMgr.statusCode = (int)DLMGR_STATUS_CODE::FAILED;
		return 0;
	}
	DownloadManager* dm = DownloadManager::GetInstance(true);
	dm->reset();
	{
		std::lock_guard lk(s_dlMgr.mtx);
		s_dlMgr.titles.clear();
		s_dlMgr.statusText = "Connecting...";
		s_dlMgr.statusCode = (int)DLMGR_STATUS_CODE::CONNECTING;
	}
	dm->registerCallbacks(&WebDlMgrState::CbStatus, &WebDlMgrState::CbAddTitle, &WebDlMgrState::CbRemoveTitle);
	std::string certB64 = NCrypto::CertECC::GetDeviceCertificate().encodeToBase64();
	std::string country(NCrypto::GetCountryAsString(acc.GetCountry()));
	dm->connect(acc.GetAccountId(), acc.GetAccountPasswordCache(), NCrypto::SEEPROM_GetRegion(), country, NCrypto::GetDeviceId(), NCrypto::GetSerial(), certB64);
	return 1;
}

EMSCRIPTEN_KEEPALIVE const char* cemu_web_dlmgr_status_json()
{
	std::lock_guard lk(s_dlMgr.mtx);
	auto stName = [](DlMgrTitleReport::STATUS s) -> const char* {
		using S = DlMgrTitleReport::STATUS;
		switch (s)
		{
		case S::INSTALLABLE: return "Available";
		case S::INSTALLABLE_UNFINISHED: return "Unfinished";
		case S::INSTALLABLE_UPDATE: return "Update available";
		case S::QUEUED: return "Queued";
		case S::PAUSED: return "Paused";
		case S::INITIALIZING: return "Initializing";
		case S::CHECKING: return "Checking";
		case S::DOWNLOADING: return "Downloading";
		case S::VERIFYING: return "Verifying";
		case S::INSTALLING: return "Installing";
		case S::INSTALLED: return "Installed";
		case S::HAS_ERROR: return "Error";
		default: return "Unknown";
		}
	};
	std::string out = fmt::format("{{\"statusCode\":{},\"statusText\":\"{}\",\"items\":[", s_dlMgr.statusCode, JsonEscape(s_dlMgr.statusText));
	bool first = true;
	for (const auto& kv : s_dlMgr.titles)
	{
		const auto& r = kv.second;
		if (!first) out += ",";
		first = false;
		const char* kind = (((r.titleId >> 32) & 0xF) == 0xE) ? "Update" : ((((r.titleId >> 32) & 0xF) == 0xC) ? "DLC" : "Base");
		out += fmt::format("{{\"titleId\":\"{:016x}\",\"tidHi\":{},\"tidLo\":{},\"ver\":{},\"type\":\"{}\",\"name\":\"{}\",\"status\":\"{}\",\"progress\":{},\"progressMax\":{},\"paused\":{},\"error\":\"{}\"}}",
			r.titleId, (uint32)(r.titleId >> 32), (uint32)(r.titleId & 0xFFFFFFFFu), r.version, kind,
			JsonEscape(r.name), stName(r.status), r.progress, r.progressMax, r.isPaused ? "true" : "false", JsonEscape(r.errorMsg));
	}
	out += "]}";
	return ReturnStaticString(std::move(out));
}

EMSCRIPTEN_KEEPALIVE void cemu_web_dlmgr_download(uint32 tidHi, uint32 tidLo, int ver)
{
	if (DownloadManager* dm = DownloadManager::GetInstance(false))
		dm->initiateDownload(((uint64)tidHi << 32) | (uint64)tidLo, (uint16)ver);
}

EMSCRIPTEN_KEEPALIVE void cemu_web_dlmgr_pause(uint32 tidHi, uint32 tidLo, int ver)
{
	if (DownloadManager* dm = DownloadManager::GetInstance(false))
		dm->pauseDownload(((uint64)tidHi << 32) | (uint64)tidLo, (uint16)ver);
}

} // extern "C"
