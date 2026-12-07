// ZArchive (.wua) random-access reader for the Web Shell.
// Reads only the 144-byte footer, file tree, name table, and the specific 64 KiB
// blocks needed for meta/meta.xml, code/app.xml, and meta/iconTex.tga — so even
// a 15 GB .wua archive scans in milliseconds over OPFS or HTTP Range requests.

const FOOTER_SIZE = 144;
const MAGIC = 0x169f52d6;
const VERSION1 = 0x61bf3a01;
const BLOCK_SIZE = 65536;
const ENTRIES_PER_OFFSET_RECORD = 16;
const OFFSET_RECORD_SIZE = 40; // uint64 baseOffset + uint16[16] sizes
const FILE_ENTRY_SIZE = 16;
const MAX_TREE_BYTES = 64 * 1024 * 1024;
const MAX_CACHED_BLOCKS = 16;

let zstdPromise = null;

async function getZstd(wasmUrl = "/build/zstd_web.wasm") {
  if (!zstdPromise) {
    zstdPromise = (async () => {
      let inst;
      const imports = {
        wasi_snapshot_preview1: {
          proc_exit: () => {},
          fd_close: () => 0,
          fd_write: () => 0,
          fd_seek: () => 0,
        },
      };
      if (typeof fetch === "function") {
        const res = await fetch(wasmUrl);
        if (!res.ok) throw new Error(`Failed to load ${wasmUrl}: HTTP ${res.status}`);
        try {
          inst = (await WebAssembly.instantiateStreaming(res.clone(), imports)).instance;
        } catch {
          inst = (await WebAssembly.instantiate(await res.arrayBuffer(), imports)).instance;
        }
      } else {
        throw new Error("zstd_web.wasm loader requires fetch or setZstdWasmBytes");
      }
      return makeZstdApi(inst);
    })().catch((err) => {
      zstdPromise = null;
      throw err;
    });
  }
  return zstdPromise;
}

function makeZstdApi(inst) {
  const { memory, zstd_in_buf, zstd_out_buf, zstd_decompress_block } = inst.exports;
  const inPtr = zstd_in_buf() >>> 0;
  const outPtr = zstd_out_buf() >>> 0;
  return {
    decompressBlock(srcBytes, dstCapacity = BLOCK_SIZE) {
      if (srcBytes.byteLength > BLOCK_SIZE) return null;
      const mem = new Uint8Array(memory.buffer);
      mem.set(srcBytes, inPtr);
      const outLen = zstd_decompress_block(srcBytes.byteLength, dstCapacity) >>> 0;
      if (outLen === 0xffffffff) return null;
      return new Uint8Array(memory.buffer, outPtr, outLen).slice();
    },
  };
}

// Allows unit tests (e.g. Node.js) to supply zstd_web.wasm directly from disk.
export function setZstdWasmBytes(bytes) {
  zstdPromise = WebAssembly.instantiate(bytes, {
    wasi_snapshot_preview1: {
      proc_exit: () => {},
      fd_close: () => 0,
      fd_write: () => 0,
      fd_seek: () => 0,
    },
  }).then(({ instance }) => makeZstdApi(instance));
}

function readU64BE(dv, off) {
  const hi = dv.getUint32(off, false);
  const lo = dv.getUint32(off + 4, false);
  return hi * 4294967296 + lo;
}

function decodeName(nameTable, nameOffset) {
  if (nameOffset === 0x7fffffff || nameOffset >= nameTable.length) return "";
  const b0 = nameTable[nameOffset];
  let len = b0 & 0x7f;
  let start = nameOffset + 1;
  if (b0 & 0x80) {
    if (nameOffset + 1 >= nameTable.length) return "";
    len |= nameTable[nameOffset + 1] << 7;
    start = nameOffset + 2;
  }
  if (start + len > nameTable.length) return "";
  return new TextDecoder().decode(nameTable.subarray(start, start + len));
}

// Matches Cemu TitleInfo::ParseWuaTitleFolderName: <16-hex-titleId>_v<version>
export function parseWuaTitleFolderName(name) {
  const m = /^([0-9a-f]{16})_v(0|[1-9][0-9]*)$/i.exec(name);
  if (!m) return null;
  const version = Number(m[2]);
  if (!Number.isInteger(version) || version > 0xffff) return null;
  return {
    titleId: m[1].toLowerCase(),
    version,
    kind: m[1].slice(0, 8).toLowerCase(),
  };
}

export class WuaArchive {
  constructor(size, readSlice, footer, nameTable, fileTree) {
    this.size = size;
    this._readSlice = readSlice;
    this.footer = footer;
    this._nameTable = nameTable;
    this._fileTree = fileTree; // DataView over sectionFileTree
    this._nodeCount = Math.floor(fileTree.byteLength / FILE_ENTRY_SIZE);
    this._blockCount = Math.floor(footer.offsetRecords.size / OFFSET_RECORD_SIZE) * ENTRIES_PER_OFFSET_RECORD;
    this._recordCache = new Map();
    this._blockCache = new Map();
  }

  _entry(idx) {
    const o = idx * FILE_ENTRY_SIZE;
    const f0 = this._fileTree.getUint32(o, false);
    const f1 = this._fileTree.getUint32(o + 4, false);
    const f2 = this._fileTree.getUint32(o + 8, false);
    const f3 = this._fileTree.getUint32(o + 12, false);
    const isFile = (f0 & 0x80000000) !== 0;
    const nameOffset = f0 & 0x7fffffff;
    if (isFile) {
      const fileOffset = f1 + (f3 & 0xffff) * 4294967296;
      const fileSize = f2 + ((f3 >>> 16) & 0xffff) * 4294967296;
      return { isFile: true, nameOffset, fileOffset, fileSize };
    }
    return { isFile: false, nameOffset, nodeStartIndex: f1, count: f2 };
  }

  _nameOf(entry) {
    return decodeName(this._nameTable, entry.nameOffset);
  }

  listRootDirs() {
    if (this._nodeCount === 0) return [];
    const root = this._entry(0);
    if (root.isFile) return [];
    const out = [];
    const end = Math.min(this._nodeCount, root.nodeStartIndex + root.count);
    for (let i = root.nodeStartIndex; i < end; i++) {
      const e = this._entry(i);
      if (!e.isFile) out.push(this._nameOf(e));
    }
    return out;
  }

  listTitles() {
    const titles = [];
    for (const dirName of this.listRootDirs()) {
      const parsed = parseWuaTitleFolderName(dirName);
      if (parsed) {
        titles.push({ subPath: dirName, ...parsed });
      }
    }
    return titles;
  }

  lookup(relPath) {
    const parts = relPath.split(/[\\/]+/).filter(Boolean);
    let cur = 0;
    for (const seg of parts) {
      if (cur >= this._nodeCount) return null;
      const dir = this._entry(cur);
      if (dir.isFile) return null;
      const segLow = seg.toLowerCase();
      const end = Math.min(this._nodeCount, dir.nodeStartIndex + dir.count);
      let found = -1;
      for (let i = dir.nodeStartIndex; i < end; i++) {
        const e = this._entry(i);
        if (this._nameOf(e).toLowerCase() === segLow) {
          found = i;
          break;
        }
      }
      if (found < 0) return null;
      cur = found;
    }
    return cur < this._nodeCount ? this._entry(cur) : null;
  }

  async _getOffsetRecord(recordIndex) {
    let rec = this._recordCache.get(recordIndex);
    if (rec) return rec;
    const byteOff = this.footer.offsetRecords.offset + recordIndex * OFFSET_RECORD_SIZE;
    const buf = await this._readSlice(byteOff, OFFSET_RECORD_SIZE);
    if (!buf || buf.byteLength < OFFSET_RECORD_SIZE) return null;
    const dv = new DataView(buf);
    const baseOffset = readU64BE(dv, 0);
    const sizes = new Uint16Array(ENTRIES_PER_OFFSET_RECORD);
    for (let i = 0; i < ENTRIES_PER_OFFSET_RECORD; i++) {
      sizes[i] = dv.getUint16(8 + i * 2, false);
    }
    rec = { baseOffset, sizes };
    this._recordCache.set(recordIndex, rec);
    return rec;
  }

  async _getBlock(blockIndex) {
    if (this._blockCache.has(blockIndex)) {
      const hit = this._blockCache.get(blockIndex);
      this._blockCache.delete(blockIndex);
      this._blockCache.set(blockIndex, hit);
      return hit;
    }
    if (blockIndex < 0 || blockIndex >= this._blockCount) return null;
    const recordIndex = Math.floor(blockIndex / ENTRIES_PER_OFFSET_RECORD);
    const subIndex = blockIndex % ENTRIES_PER_OFFSET_RECORD;
    const rec = await this._getOffsetRecord(recordIndex);
    if (!rec) return null;

    let offset = rec.baseOffset;
    for (let i = 0; i < subIndex; i++) offset += rec.sizes[i] + 1;
    const compressedSize = rec.sizes[subIndex] + 1;
    if (offset + compressedSize > this.footer.compressedData.size) return null;

    const rawBuf = await this._readSlice(this.footer.compressedData.offset + offset, compressedSize);
    if (!rawBuf || rawBuf.byteLength !== compressedSize) return null;

    let block;
    if (compressedSize === BLOCK_SIZE) {
      block = new Uint8Array(rawBuf);
    } else {
      const zstd = await getZstd();
      block = zstd.decompressBlock(new Uint8Array(rawBuf), BLOCK_SIZE);
      if (!block || block.byteLength !== BLOCK_SIZE) return null;
    }

    this._blockCache.set(blockIndex, block);
    if (this._blockCache.size > MAX_CACHED_BLOCKS) {
      const oldest = this._blockCache.keys().next().value;
      this._blockCache.delete(oldest);
    }
    return block;
  }

  async readFile(relPath, maxBytes = 16 * 1024 * 1024) {
    const entry = this.lookup(relPath);
    if (!entry || !entry.isFile) return null;
    if (entry.fileSize === 0) return new ArrayBuffer(0);
    if (entry.fileSize > maxBytes) return null;

    const out = new Uint8Array(entry.fileSize);
    let rawOff = entry.fileOffset;
    let remaining = entry.fileSize;
    let dstOff = 0;

    while (remaining > 0) {
      const blockIdx = Math.floor(rawOff / BLOCK_SIZE);
      const inBlock = rawOff - blockIdx * BLOCK_SIZE;
      const step = Math.min(remaining, BLOCK_SIZE - inBlock);
      const block = await this._getBlock(blockIdx);
      if (!block) return null;
      out.set(block.subarray(inBlock, inBlock + step), dstOff);
      rawOff += step;
      dstOff += step;
      remaining -= step;
    }
    return out.buffer;
  }
}

export async function openWua(size, readSlice) {
  if (!Number.isFinite(size) || size <= FOOTER_SIZE) return null;
  const fBuf = await readSlice(size - FOOTER_SIZE, FOOTER_SIZE);
  if (!fBuf || fBuf.byteLength !== FOOTER_SIZE) return null;
  const dv = new DataView(fBuf);

  const magic = dv.getUint32(140, false);
  const version = dv.getUint32(136, false);
  const totalSize = readU64BE(dv, 128);
  if (magic !== MAGIC || version !== VERSION1 || totalSize !== size) return null;

  const section = (off) => ({ offset: readU64BE(dv, off), size: readU64BE(dv, off + 8) });
  const footer = {
    compressedData: section(0),
    offsetRecords: section(16),
    names: section(32),
    fileTree: section(48),
    metaDirectory: section(64),
    metaData: section(80),
  };

  for (const s of Object.values(footer)) {
    if (s.offset + s.size > size) return null;
  }
  if (
    footer.offsetRecords.size === 0 ||
    footer.offsetRecords.size % OFFSET_RECORD_SIZE !== 0 ||
    footer.fileTree.size === 0 ||
    footer.fileTree.size % FILE_ENTRY_SIZE !== 0 ||
    footer.names.size > MAX_TREE_BYTES ||
    footer.fileTree.size > MAX_TREE_BYTES
  ) {
    return null;
  }

  // Names and fileTree are stored back-to-back in ZArchive; fetch in one read when adjacent.
  let nameTable, fileTree;
  if (footer.names.offset + footer.names.size === footer.fileTree.offset) {
    const combined = await readSlice(footer.names.offset, footer.names.size + footer.fileTree.size);
    if (!combined || combined.byteLength !== footer.names.size + footer.fileTree.size) return null;
    nameTable = new Uint8Array(combined, 0, footer.names.size);
    fileTree = new DataView(combined, footer.names.size, footer.fileTree.size);
  } else {
    const [nBuf, tBuf] = await Promise.all([
      readSlice(footer.names.offset, footer.names.size),
      readSlice(footer.fileTree.offset, footer.fileTree.size),
    ]);
    if (!nBuf || !tBuf || nBuf.byteLength !== footer.names.size || tBuf.byteLength !== footer.fileTree.size) return null;
    nameTable = new Uint8Array(nBuf);
    fileTree = new DataView(tBuf);
  }

  // Root entry must be a directory with empty name
  const rootF0 = fileTree.getUint32(0, false);
  if ((rootF0 & 0x80000000) !== 0) return null;
  if (decodeName(nameTable, rootF0 & 0x7fffffff) !== "") return null;

  return new WuaArchive(size, readSlice, footer, nameTable, fileTree);
}

export async function openWuaFromFile(file) {
  return openWua(file.size, async (offset, length) => {
    try {
      return await file.slice(offset, offset + length).arrayBuffer();
    } catch {
      return null;
    }
  });
}

export async function openWuaFromUrl(url, size) {
  return openWua(size, async (offset, length) => {
    try {
      const r = await fetch(url, {
        headers: { Range: `bytes=${offset}-${offset + length - 1}` },
      });
      if (r.status === 206) return await r.arrayBuffer();
      if (r.status === 200) {
        const ab = await r.arrayBuffer();
        return ab.slice(offset, offset + length);
      }
      return null;
    } catch {
      return null;
    }
  });
}
