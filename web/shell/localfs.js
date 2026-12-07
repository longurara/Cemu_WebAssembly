// Zero-copy local mount registry (IndexedDB + Service Worker /local/ bridge).
// Stores FileSystemDirectoryHandle / FileSystemFileHandle references without copying
// game files into browser OPFS storage, and keeps the Service Worker listing in sync.

const DB_NAME = "cemu-local-mounts";
const DB_VERSION = 1;
const STORE_MOUNTS = "mounts";
const STORE_CACHE = "cache";

let swPromise = null;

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

export async function hasLocalListingCache() {
  try {
    const rec = await idbGet(STORE_CACHE, "listing");
    return !!(rec && Array.isArray(rec.files) && rec.files.length > 0);
  } catch {
    return false;
  }
}

async function idbPut(storeName, value) {
  const db = await openDb();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(storeName, "readwrite");
    tx.objectStore(storeName).put(value);
    tx.oncomplete = () => resolve();
    tx.onerror = () => reject(tx.error);
  });
}

async function idbDelete(storeName, key) {
  const db = await openDb();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(storeName, "readwrite");
    tx.objectStore(storeName).delete(key);
    tx.oncomplete = () => resolve();
    tx.onerror = () => reject(tx.error);
  });
}

export function supportsDirectMount() {
  return (
    typeof window !== "undefined" &&
    "serviceWorker" in navigator &&
    "indexedDB" in window &&
    (typeof window.showDirectoryPicker === "function" || typeof window.showOpenFilePicker === "function")
  );
}

export async function ensureLocalSwReady() {
  if (!("serviceWorker" in navigator)) return false;
  try {
    if (!swPromise) {
      swPromise = navigator.serviceWorker.register("/sw.js", { scope: "/" });
    }
    const reg = await swPromise;
    await navigator.serviceWorker.ready;
    if (!navigator.serviceWorker.controller) {
      // Wait briefly for clients.claim() from activate
      await new Promise((resolve) => {
        const timer = setTimeout(resolve, 2500);
        const onCtrl = () => {
          clearTimeout(timer);
          navigator.serviceWorker.removeEventListener("controllerchange", onCtrl);
          resolve();
        };
        navigator.serviceWorker.addEventListener("controllerchange", onCtrl);
        if (reg.active && navigator.serviceWorker.controller) {
          clearTimeout(timer);
          navigator.serviceWorker.removeEventListener("controllerchange", onCtrl);
          resolve();
        }
      });
    }
    return !!navigator.serviceWorker.controller;
  } catch {
    return false;
  }
}

export async function notifySwRefresh() {
  const ctrl = navigator.serviceWorker?.controller;
  if (!ctrl) return;
  await new Promise((resolve) => {
    const ch = new MessageChannel();
    const timer = setTimeout(resolve, 1000);
    ch.port1.onmessage = () => {
      clearTimeout(timer);
      resolve();
    };
    try {
      ctrl.postMessage({ type: "cemu-local-refresh" }, [ch.port2]);
    } catch {
      clearTimeout(timer);
      resolve();
    }
  });
}

export async function listLocalMounts() {
  try {
    return await idbGetAll(STORE_MOUNTS);
  } catch {
    return [];
  }
}

async function isSingleTitleDir(dirHandle) {
  try {
    const meta = await dirHandle.getDirectoryHandle("meta");
    await meta.getFileHandle("meta.xml");
    return true;
  } catch {}
  try {
    await dirHandle.getDirectoryHandle("code");
    return true;
  } catch {}
  return false;
}

export async function addLocalDirectoryMount(dirHandle) {
  const single = await isSingleTitleDir(dirHandle);
  const name = dirHandle.name;
  const prefix = single ? `${name}/` : "";
  const rec = {
    id: `dir:${name}`,
    kind: "directory",
    name,
    prefix,
    handle: dirHandle,
    addedAt: Date.now(),
  };
  await idbPut(STORE_MOUNTS, rec);
  await clearScopedListingCaches();
  await ensureLocalSwReady();
  await notifySwRefresh();
  return rec;
}

export async function addLocalFileMount(fileHandle) {
  const name = fileHandle.name;
  const rec = {
    id: `file:${name}`,
    kind: "file",
    name,
    prefix: "",
    handle: fileHandle,
    addedAt: Date.now(),
  };
  await idbPut(STORE_MOUNTS, rec);
  await ensureLocalSwReady();
  await notifySwRefresh();
  return rec;
}

export async function removeLocalMount(id) {
  await idbDelete(STORE_MOUNTS, id);
  await clearScopedListingCaches();
  await notifySwRefresh();
}

export async function clearAllLocalMounts() {
  const mounts = await listLocalMounts();
  for (const m of mounts) await idbDelete(STORE_MOUNTS, m.id);
  await clearScopedListingCaches();
  await notifySwRefresh();
}

export async function queryMountPermission(mount) {
  if (!mount?.handle) return "denied";
  try {
    if (typeof mount.handle.queryPermission !== "function") return "granted";
    return await mount.handle.queryPermission({ mode: "read" });
  } catch {
    return "denied";
  }
}

export async function getMountPermissionSummary() {
  const mounts = await listLocalMounts();
  const granted = [];
  const needsPermission = [];
  for (const m of mounts) {
    const state = await queryMountPermission(m);
    if (state === "granted") granted.push(m);
    else needsPermission.push(m);
  }
  return { mounts, granted, needsPermission };
}

export async function requestPermissionForMounts(mounts) {
  let okCount = 0;
  for (const m of mounts) {
    if (!m?.handle || typeof m.handle.requestPermission !== "function") continue;
    try {
      const res = await m.handle.requestPermission({ mode: "read" });
      if (res === "granted") okCount++;
    } catch {}
  }
  await ensureLocalSwReady();
  await notifySwRefresh();
  return okCount;
}

export async function ensureMountGrantedById(id) {
  const mounts = await listLocalMounts();
  const m = mounts.find((x) => x.id === id);
  if (!m?.handle) return false;
  const cur = await queryMountPermission(m);
  if (cur === "granted") return true;
  if (typeof m.handle.requestPermission === "function") {
    try {
      const res = await m.handle.requestPermission({ mode: "read" });
      if (res === "granted") {
        await notifySwRefresh();
        return true;
      }
    } catch {}
  }
  return false;
}

export async function clearScopedListingCaches() {
  try {
    const db = await openDb();
    await new Promise((resolve, reject) => {
      const tx = db.transaction(STORE_CACHE, "readwrite");
      tx.objectStore(STORE_CACHE).clear();
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error);
    });
  } catch {}
}

async function walkDir(dirHandle, prefix, files, dirs, onProgress) {
  const subDirs = [];
  const fileHandles = [];
  let hasAny = false;
  for await (const [name, handle] of dirHandle.entries()) {
    hasAny = true;
    if (handle.kind === "directory") subDirs.push([name, handle]);
    else if (handle.kind === "file") fileHandles.push([name, handle]);
  }
  if (!hasAny && prefix) {
    dirs.push(prefix.replace(/\/$/, ""));
  }
  const BATCH = 32;
  for (let i = 0; i < fileHandles.length; i += BATCH) {
    const chunk = fileHandles.slice(i, i + BATCH);
    const items = await Promise.all(
      chunk.map(async ([name, h]) => {
        try {
          const f = await h.getFile();
          return { path: prefix + name, size: f.size };
        } catch {
          return null;
        }
      })
    );
    for (const it of items) {
      if (it) files.push(it);
    }
    if (onProgress) onProgress(files.length);
  }
  for (const [name, h] of subDirs) {
    await walkDir(h, prefix + name + "/", files, dirs, onProgress);
  }
}

async function resolveTargetInMount(mount, target) {
  if (mount.kind === "file") {
    if (mount.name !== target) return null;
    const f = await mount.handle.getFile();
    return { kind: "file", path: mount.name, size: f.size };
  }
  if (mount.kind !== "directory") return null;
  const prefix = mount.prefix || "";
  if (prefix) {
    const cleanPrefix = prefix.replace(/\/$/, "");
    if (target === cleanPrefix) {
      return { kind: "directory", handle: mount.handle, prefix };
    }
    if (!target.startsWith(prefix)) return null;
  }
  const sub = prefix ? target.slice(prefix.length) : target;
  const parts = sub.split("/").filter(Boolean);
  if (!parts.length) return { kind: "directory", handle: mount.handle, prefix };
  try {
    let dir = mount.handle;
    for (let i = 0; i < parts.length - 1; i++) {
      dir = await dir.getDirectoryHandle(parts[i]);
    }
    const last = parts[parts.length - 1];
    try {
      const subDir = await dir.getDirectoryHandle(last);
      return { kind: "directory", handle: subDir, prefix: `${target}/` };
    } catch {
      const fh = await dir.getFileHandle(last);
      const f = await fh.getFile();
      return { kind: "file", path: target, size: f.size };
    }
  } catch {
    return null;
  }
}

// Builds `/local/?list` scoped ONLY to the launched game (+ its update/DLC + cafeLibs/mlc01/sys if present),
// caching each indexed folder in IndexedDB so subsequent launches are instant even in 10+ game libraries.
export async function buildScopedLocalListing(targetRelPaths, onProgress) {
  const { granted } = await getMountPermissionSummary();
  const targets = [...new Set(targetRelPaths.map((p) => p.replace(/^\/+|\/+$/g, "")).filter(Boolean))];
  // Include optional shared system directories if present (tiny compared to full game libraries)
  const extraSystemTargets = ["cafeLibs", "mlc01/sys"];
  for (const sys of extraSystemTargets) {
    if (!targets.includes(sys)) targets.push(sys);
  }

  const files = [];
  const dirs = [];
  const seen = new Set();
  let totalCount = 0;

  for (const target of targets) {
    let matchedMount = null;
    let resolved = null;
    for (const m of granted) {
      const r = await resolveTargetInMount(m, target);
      if (r) {
        matchedMount = m;
        resolved = r;
        break;
      }
    }
    if (!resolved || !matchedMount) continue;

    if (resolved.kind === "file") {
      if (!seen.has(resolved.path)) {
        seen.add(resolved.path);
        files.push({ path: resolved.path, size: resolved.size });
        totalCount++;
        if (onProgress) onProgress(totalCount, target);
      }
      continue;
    }

    const cacheKey = `scope:${matchedMount.id}:${target}`;
    let entry = null;
    try {
      entry = await idbGet(STORE_CACHE, cacheKey);
    } catch {}

    if (entry && Array.isArray(entry.files)) {
      for (const f of entry.files) {
        if (!seen.has(f.path)) {
          seen.add(f.path);
          files.push(f);
        }
      }
      for (const d of entry.dirs || []) dirs.push(d);
      totalCount += entry.files.length;
      if (onProgress) onProgress(totalCount, target);
      continue;
    }

    const localFiles = [];
    const localDirs = [];
    let lastReport = 0;
    await walkDir(resolved.handle, resolved.prefix, localFiles, localDirs, (n) => {
      const now = performance.now();
      if (onProgress && now - lastReport > 80) {
        lastReport = now;
        onProgress(totalCount + n, target);
      }
    });
    totalCount += localFiles.length;
    if (onProgress) onProgress(totalCount, target);

    try {
      await idbPut(STORE_CACHE, { key: cacheKey, files: localFiles, dirs: localDirs, updatedAt: Date.now() });
    } catch {}

    for (const f of localFiles) {
      if (!seen.has(f.path)) {
        seen.add(f.path);
        files.push(f);
      }
    }
    for (const d of localDirs) dirs.push(d);
  }

  try {
    await idbPut(STORE_CACHE, { key: "listing", files, dirs, updatedAt: Date.now() });
  } catch {}
  await notifySwRefresh();
  return { files, dirs };
}

export async function readLocalMountFile(mount, relPath) {
  try {
    if (mount.kind === "file") {
      const f = await mount.handle.getFile();
      return await f.arrayBuffer();
    }
    const prefix = mount.prefix || "";
    const sub = prefix && relPath.startsWith(prefix) ? relPath.slice(prefix.length) : relPath;
    const parts = sub.split("/").filter(Boolean);
    let dir = mount.handle;
    for (let i = 0; i < parts.length - 1; i++) {
      dir = await dir.getDirectoryHandle(parts[i]);
    }
    const fh = await dir.getFileHandle(parts[parts.length - 1]);
    const f = await fh.getFile();
    return await f.arrayBuffer();
  } catch {
    return null;
  }
}

// Direct Worker + FileReaderSync bridge for /local/ reads (bypasses Sync XHR & Service Worker IPC).
const LFS_SAB_SIZE = 16384 + 4 * 1048576; // 16 KiB header/paths + 4 x 1 MiB data slots
let localFsWorker = null;
let localFsSab = null;

export async function prepareLocalFsBridge(listing = null) {
  if (typeof SharedArrayBuffer === "undefined" || typeof Worker === "undefined") {
    window.__cemuLocalFsInit = null;
    return false;
  }
  try {
    if (!localFsSab) localFsSab = new SharedArrayBuffer(LFS_SAB_SIZE);
    new Int32Array(localFsSab, 0, 64).fill(0);
    if (!localFsWorker) {
      localFsWorker = new Worker("/localfs_worker.js");
    }
    // Pre-resolve single-file mounts (.wua/.wud/.wux) so every pthread can read them via
    // local FileReaderSync with 0 IPC hops (no worker round-trip, no XHR, no Service Worker).
    const preloadedFiles = {};
    const { granted } = await getMountPermissionSummary();
    for (const m of granted) {
      if (m.kind === "file" && m.handle && m.name) {
        try {
          preloadedFiles[m.name] = await m.handle.getFile();
        } catch {}
      }
    }
    const listingJson = listing ? JSON.stringify(listing) : "";
    localFsWorker.postMessage({
      type: "init",
      sab: localFsSab,
      listingJson,
      preloadedFiles,
    });
    window.__cemuLocalFsInit = {
      sab: localFsSab,
      worker: localFsWorker,
      preloadedFiles,
    };
    return true;
  } catch (err) {
    console.warn("[LocalFS] direct worker bridge unavailable, using SW fallback:", err);
    window.__cemuLocalFsInit = null;
    return false;
  }
}
