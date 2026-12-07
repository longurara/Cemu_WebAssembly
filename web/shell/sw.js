// Service Worker for Cemu Web zero-copy local file access (/local/).
// Serves user-selected FileSystemDirectoryHandle / FileSystemFileHandle entries
// stored in IndexedDB directly to WasmFS HttpFS via Range requests, without copying
// gigabytes of game data into browser OPFS storage.

const DB_NAME = "cemu-local-mounts";
const DB_VERSION = 1;
const STORE_MOUNTS = "mounts";
const STORE_CACHE = "cache";
const LOCAL_PREFIX = "/local/";
const MAX_OPEN_FILES = 512;
const MAX_OPEN_DIRS = 256;

let mountsCache = null;
let listingCache = null;
const fileCache = new Map(); // relPath -> File (LRU via Map insertion order)
const dirCache = new Map();  // mountId + "/" + dirPath -> FileSystemDirectoryHandle (LRU)

function resetCaches() {
  mountsCache = null;
  listingCache = null;
  fileCache.clear();
  dirCache.clear();
}

self.addEventListener("install", () => {
  self.skipWaiting();
});

self.addEventListener("activate", (event) => {
  event.waitUntil(self.clients.claim());
});

self.addEventListener("message", (event) => {
  const msg = event.data;
  if (!msg || typeof msg !== "object") return;
  if (msg.type === "cemu-local-refresh") {
    resetCaches();
    if (event.ports && event.ports[0]) {
      event.ports[0].postMessage({ ok: true });
    }
  }
});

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

function lruGet(key) {
  const val = fileCache.get(key);
  if (!val) return null;
  fileCache.delete(key);
  fileCache.set(key, val);
  return val;
}

function lruSet(key, val) {
  if (fileCache.has(key)) fileCache.delete(key);
  fileCache.set(key, val);
  if (fileCache.size > MAX_OPEN_FILES) {
    const oldest = fileCache.keys().next().value;
    fileCache.delete(oldest);
  }
}

async function getListing() {
  if (listingCache) return listingCache;
  try {
    const cached = await idbGet(STORE_CACHE, "listing");
    if (cached && Array.isArray(cached.files)) {
      listingCache = { files: cached.files, dirs: cached.dirs || [] };
      return listingCache;
    }
  } catch {}
  return { files: [], dirs: [] };
}

function dirLruGet(key) {
  const val = dirCache.get(key);
  if (!val) return null;
  dirCache.delete(key);
  dirCache.set(key, val);
  return val;
}

function dirLruSet(key, val) {
  if (dirCache.has(key)) dirCache.delete(key);
  dirCache.set(key, val);
  if (dirCache.size > MAX_OPEN_DIRS) {
    const oldest = dirCache.keys().next().value;
    dirCache.delete(oldest);
  }
}

async function resolveDir(mount, dirParts) {
  let dir = mount.handle;
  let curKey = String(mount.id || mount.prefix || "");
  let startIdx = 0;
  // Walk backwards from deepest parent directory to hit dirCache in 1 step
  for (let i = dirParts.length; i > 0; i--) {
    const key = curKey + "/" + dirParts.slice(0, i).join("/");
    const hit = dirLruGet(key);
    if (hit) {
      dir = hit;
      startIdx = i;
      break;
    }
  }
  for (let i = startIdx; i < dirParts.length; i++) {
    dir = await dir.getDirectoryHandle(dirParts[i]);
    dirLruSet(curKey + "/" + dirParts.slice(0, i + 1).join("/"), dir);
  }
  return dir;
}

async function resolveFile(relPath) {
  const cached = lruGet(relPath);
  if (cached) return cached;

  const mounts = await getMounts();
  // Try exact file mounts first, then directory mounts (longest prefix first)
  for (const m of mounts) {
    if (m.kind === "file" && m.name === relPath && m.handle) {
      try {
        const f = await m.handle.getFile();
        lruSet(relPath, f);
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
      lruSet(relPath, f);
      return f;
    } catch {
      // Not in this mount; try next mount
    }
  }
  return null;
}

function baseHeaders(extra = {}) {
  return {
    "Cross-Origin-Resource-Policy": "same-origin",
    "Cache-Control": "no-store",
    ...extra,
  };
}

async function handleLocalFetch(request, url) {
  if (
    (url.pathname === "/local" || url.pathname === "/local/") &&
    url.searchParams.has("list")
  ) {
    const listing = await getListing();
    return new Response(JSON.stringify(listing), {
      status: 200,
      headers: baseHeaders({
        "Content-Type": "application/json; charset=utf-8",
      }),
    });
  }

  let relPath = "";
  if (url.pathname.startsWith(LOCAL_PREFIX)) {
    try {
      relPath = url.pathname
        .slice(LOCAL_PREFIX.length)
        .split("/")
        .map(decodeURIComponent)
        .join("/");
    } catch {
      return new Response("Bad Request", { status: 400, headers: baseHeaders() });
    }
  }
  if (!relPath) {
    return new Response("Not Found", { status: 404, headers: baseHeaders() });
  }

  const file = await resolveFile(relPath);
  if (!file) {
    return new Response("Not Found", { status: 404, headers: baseHeaders() });
  }

  const total = file.size;
  const rangeHdr = request.headers.get("Range");
  if (rangeHdr) {
    const m = /^bytes=(\d*)-(\d*)$/i.exec(rangeHdr.trim());
    if (!m) {
      return new Response("Range Not Satisfiable", {
        status: 416,
        headers: baseHeaders({ "Content-Range": `bytes */${total}` }),
      });
    }
    let start, end;
    if (m[1] === "" && m[2] !== "") {
      const suffix = parseInt(m[2], 10);
      start = Math.max(0, total - suffix);
      end = total - 1;
    } else {
      start = m[1] === "" ? 0 : parseInt(m[1], 10);
      end = m[2] === "" ? total - 1 : Math.min(total - 1, parseInt(m[2], 10));
    }
    if (isNaN(start) || isNaN(end) || start > end || start >= total) {
      if (total === 0 && start === 0) {
        return new Response(new Uint8Array(0), {
          status: 200,
          headers: baseHeaders({
            "Content-Type": "application/octet-stream",
            "Content-Length": "0",
            "Accept-Ranges": "bytes",
          }),
        });
      }
      return new Response("Range Not Satisfiable", {
        status: 416,
        headers: baseHeaders({ "Content-Range": `bytes */${total}` }),
      });
    }
    const slice = file.slice(start, end + 1);
    return new Response(slice, {
      status: 206,
      headers: baseHeaders({
        "Content-Type": "application/octet-stream",
        "Content-Range": `bytes ${start}-${end}/${total}`,
        "Content-Length": String(end - start + 1),
        "Accept-Ranges": "bytes",
      }),
    });
  }

  return new Response(file, {
    status: 200,
    headers: baseHeaders({
      "Content-Type": "application/octet-stream",
      "Content-Length": String(total),
      "Accept-Ranges": "bytes",
    }),
  });
}

self.addEventListener("fetch", (event) => {
  const url = new URL(event.request.url);
  if (url.origin !== self.location.origin) return;
  if (url.pathname !== "/local" && !url.pathname.startsWith(LOCAL_PREFIX)) return;
  event.respondWith(handleLocalFetch(event.request, url));
});
