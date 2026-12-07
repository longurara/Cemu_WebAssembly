// Dedicated zero-copy local filesystem worker for Cemu Web.
// Reads user-selected FileSystemDirectoryHandle / FileSystemFileHandle entries directly
// via IndexedDB + FileReaderSync into a SharedArrayBuffer, completely bypassing
// synchronous XMLHttpRequest and Service Worker HTTP serialization overhead.

const DB_NAME = "cemu-local-mounts";
const DB_VERSION = 1;
const STORE_MOUNTS = "mounts";
const STORE_CACHE = "cache";

const NUM_SLOTS = 4;
const CTRL_STRIDE = 16; // int32s per slot (64 bytes, 1 cache line)
const PATH_REGION_OFF = 4096;
const PATH_SLOT_CAP = 2048;
const DATA_REGION_OFF = 16384;
const DATA_SLOT_CAP = 1048576; // 1 MiB per slot

const MAX_OPEN_FILES = 1024;
const MAX_OPEN_DIRS = 512;

let sab = null;
let ctrl = null;
let sabU8 = null;
let mountsCache = null;
let listingBytes = null;
const fileCache = new Map(); // relPath -> File (LRU)
const dirCache = new Map();  // mountKey/dirPath -> FileSystemDirectoryHandle (LRU)
const textDecoder = new TextDecoder();
const frs = typeof FileReaderSync !== "undefined" ? new FileReaderSync() : null;

function resetCaches() {
  mountsCache = null;
  fileCache.clear();
  dirCache.clear();
}

function openDb() {
  return new Promise((resolve, reject) => {
    const req = indexedDB.open(DB_NAME, DB_VERSION);
    req.onupgradeneeded = () => {
      const db = req.result;
      if (!db.objectStoreNames.contains(STORE_MOUNTS)) {
        db.createObjectStore(STORE_MOUNTS, { keyPath: "id" });
      }
      if (!db.objectStoreNames.contains(STORE_CACHE)) {
        db.createObjectStore(STORE_CACHE, { keyPath: "key" });
      }
    };
    req.onsuccess = () => resolve(req.result);
    req.onerror = () => reject(req.error);
  });
}

async function idbGetAll(storeName) {
  const db = await openDb();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(storeName, "readonly");
    const req = tx.objectStore(storeName).getAll();
    req.onsuccess = () => resolve(req.result || []);
    req.onerror = () => reject(req.error);
  });
}

async function idbGet(storeName, key) {
  const db = await openDb();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(storeName, "readonly");
    const req = tx.objectStore(storeName).get(key);
    req.onsuccess = () => resolve(req.result || null);
    req.onerror = () => reject(req.error);
  });
}

async function getMounts() {
  if (mountsCache) return mountsCache;
  try {
    mountsCache = await idbGetAll(STORE_MOUNTS);
  } catch {
    mountsCache = [];
  }
  return mountsCache;
}

function lruGet(map, key) {
  const val = map.get(key);
  if (!val) return null;
  map.delete(key);
  map.set(key, val);
  return val;
}

function lruSet(map, key, val, limit) {
  if (map.has(key)) map.delete(key);
  map.set(key, val);
  if (map.size > limit) {
    const oldest = map.keys().next().value;
    map.delete(oldest);
  }
}

async function resolveDir(mount, dirParts) {
  let dir = mount.handle;
  const curKey = String(mount.id || mount.prefix || "");
  let startIdx = 0;
  for (let i = dirParts.length; i > 0; i--) {
    const key = curKey + "/" + dirParts.slice(0, i).join("/");
    const hit = lruGet(dirCache, key);
    if (hit) {
      dir = hit;
      startIdx = i;
      break;
    }
  }
  for (let i = startIdx; i < dirParts.length; i++) {
    dir = await dir.getDirectoryHandle(dirParts[i]);
    lruSet(dirCache, curKey + "/" + dirParts.slice(0, i + 1).join("/"), dir, MAX_OPEN_DIRS);
  }
  return dir;
}

async function resolveFile(relPath) {
  const cached = lruGet(fileCache, relPath);
  if (cached) return cached;

  const mounts = await getMounts();
  for (const m of mounts) {
    if (m.kind === "file" && m.name === relPath && m.handle) {
      try {
        const f = await m.handle.getFile();
        lruSet(fileCache, relPath, f, MAX_OPEN_FILES);
        return f;
      } catch {}
    }
  }

  const dirMounts = mounts
    .filter((m) => m.kind === "directory" && m.handle)
    .sort((a, b) => (b.prefix || "").length - (a.prefix || "").length);

  for (const m of dirMounts) {
    const prefix = m.prefix || "";
    if (prefix && !relPath.startsWith(prefix)) continue;
    const sub = relPath.slice(prefix.length);
    if (!sub) continue;
    const parts = sub.split("/").filter(Boolean);
    if (!parts.length) continue;
    try {
      const dir = parts.length > 1 ? await resolveDir(m, parts.slice(0, -1)) : m.handle;
      const fh = await dir.getFileHandle(parts[parts.length - 1]);
      const f = await fh.getFile();
      lruSet(fileCache, relPath, f, MAX_OPEN_FILES);
      return f;
    } catch {}
  }
  return null;
}

function finishSlot(base, status, resLen) {
  Atomics.store(ctrl, base + 6, resLen);
  Atomics.store(ctrl, base + 0, status);
  Atomics.notify(ctrl, base + 0);
}

function readFileSliceIntoSlot(file, offset, reqLen, base, dataOff) {
  const total = file.size;
  if (offset >= total || reqLen === 0) {
    finishSlot(base, 2, 0);
    return;
  }
  const end = Math.min(total, offset + reqLen);
  const slice = file.slice(offset, end);
  if (frs) {
    const ab = frs.readAsArrayBuffer(slice);
    const src = new Uint8Array(ab);
    const n = Math.min(src.length, DATA_SLOT_CAP);
    sabU8.set(src.subarray(0, n), dataOff);
    finishSlot(base, 2, n);
    return;
  }
  slice.arrayBuffer().then(
    (ab) => {
      const src = new Uint8Array(ab);
      const n = Math.min(src.length, DATA_SLOT_CAP);
      sabU8.set(src.subarray(0, n), dataOff);
      finishSlot(base, 2, n);
    },
    () => finishSlot(base, 3, -5)
  );
}

async function handleReadAsync(relPath, offset, reqLen, base, dataOff) {
  try {
    const file = await resolveFile(relPath);
    if (!file) {
      finishSlot(base, 3, -2);
      return;
    }
    readFileSliceIntoSlot(file, offset, reqLen, base, dataOff);
  } catch {
    finishSlot(base, 3, -5);
  }
}

async function handleListChunk(offset, reqLen, base, dataOff) {
  try {
    if (!listingBytes) {
      const rec = await idbGet(STORE_CACHE, "listing");
      const json = JSON.stringify(rec && Array.isArray(rec.files) ? { files: rec.files, dirs: rec.dirs || [] } : { files: [], dirs: [] });
      listingBytes = new TextEncoder().encode(json);
    }
    const total = listingBytes.length;
    if (offset >= total) {
      finishSlot(base, 2, 0);
      return;
    }
    const n = Math.min(reqLen, DATA_SLOT_CAP, total - offset);
    sabU8.set(listingBytes.subarray(offset, offset + n), dataOff);
    finishSlot(base, 2, n);
  } catch {
    finishSlot(base, 3, -5);
  }
}

function handleSlot(slotIdx) {
  if (!ctrl || slotIdx < 0 || slotIdx >= NUM_SLOTS) return;
  const base = slotIdx * CTRL_STRIDE;
  const op = Atomics.load(ctrl, base + 1);
  const offLo = Atomics.load(ctrl, base + 2) >>> 0;
  const offHi = Atomics.load(ctrl, base + 3) >>> 0;
  const offset = offHi * 4294967296 + offLo;
  const reqLen = Math.min(DATA_SLOT_CAP, Atomics.load(ctrl, base + 4) >>> 0);
  const pathLen = Math.min(PATH_SLOT_CAP, Atomics.load(ctrl, base + 5) >>> 0);
  const dataOff = DATA_REGION_OFF + slotIdx * DATA_SLOT_CAP;

  try {
    if (op === 2) {
      handleListChunk(offset, reqLen, base, dataOff);
      return;
    }
    const pathOff = PATH_REGION_OFF + slotIdx * PATH_SLOT_CAP;
    // Copy path bytes out of SharedArrayBuffer (TextDecoder rejects shared views)
    const pathBytes = new Uint8Array(pathLen);
    pathBytes.set(sabU8.subarray(pathOff, pathOff + pathLen));
    const relPath = textDecoder.decode(pathBytes);

    // Fast synchronous path on File cache hit: 0 Promises, 0 microtasks!
    const cached = lruGet(fileCache, relPath);
    if (cached) {
      readFileSliceIntoSlot(cached, offset, reqLen, base, dataOff);
      return;
    }
    handleReadAsync(relPath, offset, reqLen, base, dataOff);
  } catch {
    finishSlot(base, 3, -5);
  }
}

self.addEventListener("message", (e) => {
  const msg = e.data;
  if (!msg || typeof msg !== "object") return;
  if (msg.type === "init") {
    sab = msg.sab;
    ctrl = new Int32Array(sab, 0, NUM_SLOTS * CTRL_STRIDE);
    sabU8 = new Uint8Array(sab);
    resetCaches();
    if (msg.listingJson) {
      listingBytes = new TextEncoder().encode(msg.listingJson);
    } else {
      listingBytes = null;
    }
    if (msg.preloadedFiles) {
      for (const [k, f] of Object.entries(msg.preloadedFiles)) {
        if (f) lruSet(fileCache, k, f, MAX_OPEN_FILES);
      }
    }
  } else if (msg.type === "attach" && msg.port) {
    const port = msg.port;
    port.onmessage = (ev) => handleSlot(ev.data);
  } else if (msg.type === "refresh") {
    resetCaches();
    if (msg.listingJson !== undefined) {
      listingBytes = msg.listingJson ? new TextEncoder().encode(msg.listingJson) : null;
    }
  }
});
