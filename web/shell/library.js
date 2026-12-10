// Game library: titles mounted directly from local disk (/local/ Service Worker, zero-copy),
// titles imported into OPFS, and titles served over HTTP (dev server /rom).
// Supports both extracted folders (code/ content/ meta/) and .wua archives.
import { openWuaFromFile, openWuaFromUrl } from "./wua.js";
import { getMountPermissionSummary, removeLocalMount } from "./localfs.js";

async function opfsRoot() {
  return navigator.storage.getDirectory();
}

async function getDir(parent, name, create = true) {
  return parent.getDirectoryHandle(name, { create });
}

async function opfsReadFile(dirHandle, relPath) {
  try {
    const parts = relPath.split("/");
    let d = dirHandle;
    for (const p of parts.slice(0, -1)) d = await d.getDirectoryHandle(p);
    const f = await (await d.getFileHandle(parts[parts.length - 1])).getFile();
    return await f.arrayBuffer();
  } catch {
    return null;
  }
}

function expandWuaEntries(archive, info) {
  if (!archive) return [];
  return archive.listTitles().map((t) => ({
    folder: `${info.folder}/${t.subPath}`,
    archiveName: info.folder,
    format: "wua",
    subPath: t.subPath,
    wuaTitleId: t.titleId,
    wuaVersion: t.version,
    wuaKind: t.kind,
    source: info.source,
    mountId: info.mountId || null,
    launchPath: info.launchPath,
    gameUrl: info.gameUrl,
    fileSize: info.fileSize,
    read: (rel) => archive.readFile(`${t.subPath}/${rel}`),
    remove: info.remove,
  }));
}

async function hasMetaXml(dirHandle) {
  try {
    const meta = await dirHandle.getDirectoryHandle("meta");
    await meta.getFileHandle("meta.xml");
    return true;
  } catch {
    return false;
  }
}

const STANDALONE_ROM_RE = /\.(wud|wux|wuhb|iso|rpx|elf)$/i;

function makeStandaloneRomEntry({ name, relPath, source, mountId = null, launchPath, gameUrl, fileSize = 0, remove = null }) {
  const ext = (name.match(/\.([a-z0-9]+)$/i)?.[1] || "rom").toLowerCase();
  const baseName = name.replace(/\.[^.]+$/, "");
  const idMatch = name.match(/([0-9a-f]{16})/i);
  // Deterministic fallback ID so standalone .wud/.wux/.wuhb/.rpx appear cleanly in the list
  let synthId = idMatch ? idMatch[1].toLowerCase() : "";
  if (!synthId) {
    let h = 0x811c9dc5;
    for (let i = 0; i < relPath.length; i++) {
      h = Math.imul(h ^ relPath.charCodeAt(i), 0x01000193) >>> 0;
    }
    synthId = "00050000" + h.toString(16).padStart(8, "0");
  }
  return {
    folder: relPath,
    archiveName: name,
    format: ext,
    standalone: true,
    standaloneMeta: {
      titleId: synthId,
      version: 0,
      name: baseName,
      region: 0,
      productCode: ext.toUpperCase(),
      companyCode: "",
      publisher: "",
    },
    source,
    mountId,
    launchPath,
    gameUrl,
    fileSize,
    read: async () => null,
    remove,
  };
}

async function scanMlcSystemTitlesInDir(mlcHandle, mlcPrefix, mountId, removeFn, out) {
  for (const sub of ["sys", "usr"]) {
    try {
      const rootSub = await mlcHandle.getDirectoryHandle(sub);
      const titleDir = await rootSub.getDirectoryHandle("title");
      for await (const [hiName, hiHandle] of titleDir.entries()) {
        if (hiHandle.kind !== "directory" || !/^[0-9a-f]{8}$/i.test(hiName)) continue;
        for await (const [loName, loHandle] of hiHandle.entries()) {
          if (loHandle.kind !== "directory" || !/^[0-9a-f]{8}$/i.test(loName)) continue;
          if (!(await hasMetaXml(loHandle))) continue;
          const rel = `${mlcPrefix}/${sub}/title/${hiName}/${loName}`;
          out.push({
            folder: rel,
            format: "dir",
            source: "local",
            isSystem: sub === "sys",
            mountId,
            launchPath: `/game/${rel}`,
            gameUrl: "/local",
            read: (r) => opfsReadFile(loHandle, r),
            remove: removeFn,
          });
        }
      }
    } catch {}
  }
}

async function listLocalTitles() {
  const out = [];
  const wuaTasks = [];
  const { granted } = await getMountPermissionSummary();

  for (const m of granted) {
    if (!m.handle) continue;
    const removeFn = async () => {
      await removeLocalMount(m.id);
    };

    if (m.kind === "file") {
      if (/\.wua$/i.test(m.name)) {
        wuaTasks.push(
          (async () => {
            try {
              const file = await m.handle.getFile();
              const archive = await openWuaFromFile(file);
              return expandWuaEntries(archive, {
                folder: m.name,
                source: "local",
                mountId: m.id,
                launchPath: `/game/${m.name}`,
                gameUrl: "/local",
                fileSize: file.size,
                remove: removeFn,
              });
            } catch {
              return [];
            }
          })()
        );
      } else if (STANDALONE_ROM_RE.test(m.name)) {
        try {
          const file = await m.handle.getFile();
          out.push(makeStandaloneRomEntry({
            name: m.name,
            relPath: m.name,
            source: "local",
            mountId: m.id,
            launchPath: `/game/${m.name}`,
            gameUrl: "/local",
            fileSize: file.size,
            remove: removeFn,
          }));
        } catch {}
      }
      continue;
    }

    if (m.kind !== "directory") continue;

    // Single unpacked game folder (e.g., MARIO KART 8 [Game] [000500001010ec00])
    if (m.prefix) {
      out.push({
        folder: m.name,
        format: "dir",
        source: "local",
        mountId: m.id,
        launchPath: `/game/${m.name}`,
        gameUrl: "/local",
        read: (rel) => opfsReadFile(m.handle, rel),
        remove: removeFn,
      });
      continue;
    }

    // Parent folder containing multiple unpacked game folders, .wua/.wud/.wux/.wuhb/.rpx files, and/or mlc01
    try {
      for await (const [childName, child] of m.handle.entries()) {
        if (child.kind === "file" && /\.wua$/i.test(childName)) {
          wuaTasks.push(
            (async () => {
              try {
                const file = await child.getFile();
                const archive = await openWuaFromFile(file);
                return expandWuaEntries(archive, {
                  folder: childName,
                  source: "local",
                  mountId: m.id,
                  launchPath: `/game/${childName}`,
                  gameUrl: "/local",
                  fileSize: file.size,
                  remove: removeFn,
                });
              } catch {
                return [];
              }
            })()
          );
        } else if (child.kind === "file" && STANDALONE_ROM_RE.test(childName)) {
          try {
            const file = await child.getFile();
            out.push(makeStandaloneRomEntry({
              name: childName,
              relPath: childName,
              source: "local",
              mountId: m.id,
              launchPath: `/game/${childName}`,
              gameUrl: "/local",
              fileSize: file.size,
              remove: removeFn,
            }));
          } catch {}
        } else if (child.kind === "directory") {
          if (childName.toLowerCase() === "mlc01") {
            await scanMlcSystemTitlesInDir(child, childName, m.id, removeFn, out);
            continue;
          }
          if (await hasMetaXml(child)) {
            out.push({
              folder: childName,
              format: "dir",
              source: "local",
              mountId: m.id,
              launchPath: `/game/${childName}`,
              gameUrl: "/local",
              read: (rel) => opfsReadFile(child, rel),
              remove: removeFn,
            });
          } else {
            // Also scan 1 level deeper for .wua/.wud/.wux/.wuhb/.rpx or mlc01 inside a subfolder
            try {
              for await (const [subName, subHandle] of child.entries()) {
                if (subHandle.kind === "directory" && subName.toLowerCase() === "mlc01") {
                  await scanMlcSystemTitlesInDir(subHandle, `${childName}/${subName}`, m.id, removeFn, out);
                } else if (subHandle.kind === "file" && /\.wua$/i.test(subName)) {
                  wuaTasks.push(
                    (async () => {
                      try {
                        const file = await subHandle.getFile();
                        const archive = await openWuaFromFile(file);
                        return expandWuaEntries(archive, {
                          folder: subName,
                          source: "local",
                          mountId: m.id,
                          launchPath: `/game/${childName}/${subName}`,
                          gameUrl: "/local",
                          fileSize: file.size,
                          remove: removeFn,
                        });
                      } catch {
                        return [];
                      }
                    })()
                  );
                } else if (subHandle.kind === "file" && STANDALONE_ROM_RE.test(subName)) {
                  try {
                    const file = await subHandle.getFile();
                    out.push(makeStandaloneRomEntry({
                      name: subName,
                      relPath: `${childName}/${subName}`,
                      source: "local",
                      mountId: m.id,
                      launchPath: `/game/${childName}/${subName}`,
                      gameUrl: "/local",
                      fileSize: file.size,
                      remove: removeFn,
                    }));
                  } catch {}
                }
              }
            } catch {}
          }
        }
      }
    } catch {}
  }

  const wuaLists = await Promise.all(wuaTasks);
  for (const list of wuaLists) out.push(...list);
  return out;
}

async function listOpfsTitles() {
  const out = [];
  const wuaTasks = [];
  let games = null;
  try {
    games = await getDir(await opfsRoot(), "games", false);
  } catch {}
  if (games) {
  for await (const [groupName, group] of games.entries()) {
    if (group.kind === "file" && STANDALONE_ROM_RE.test(groupName)) {
      const file = await group.getFile();
      out.push(makeStandaloneRomEntry({
        name: groupName,
        relPath: groupName,
        source: "opfs",
        launchPath: `/opfs/games/${groupName}`,
        gameUrl: null,
        fileSize: file.size,
        remove: async () => { await games.removeEntry(groupName); },
      }));
      continue;
    }
    if (group.kind === "file" && /\.wua$/i.test(groupName)) {
      wuaTasks.push(
        (async () => {
          const file = await group.getFile();
          const archive = await openWuaFromFile(file);
          return expandWuaEntries(archive, {
            folder: groupName,
            source: "opfs",
            launchPath: `/opfs/games/${groupName}`,
            gameUrl: null,
            fileSize: file.size,
            remove: async () => {
              await games.removeEntry(groupName);
            },
          });
        })()
      );
      continue;
    }
    if (group.kind !== "directory") continue;
    // Support single game folders imported directly into /opfs/games/<GameFolder>/(meta/meta.xml)
    if (await hasMetaXml(group)) {
      out.push({
        folder: groupName,
        format: "dir",
        source: "opfs",
        launchPath: `/opfs/games/${groupName}`,
        gameUrl: null,
        read: (rel) => opfsReadFile(group, rel),
        remove: async () => {
          await games.removeEntry(groupName, { recursive: true });
        },
      });
      continue;
    }
    for await (const [titleName, title] of group.entries()) {
      if (title.kind === "file" && /\.wua$/i.test(titleName)) {
        wuaTasks.push(
          (async () => {
            const file = await title.getFile();
            const archive = await openWuaFromFile(file);
            return expandWuaEntries(archive, {
              folder: titleName,
              source: "opfs",
              launchPath: `/opfs/games/${groupName}/${titleName}`,
              gameUrl: null,
              fileSize: file.size,
              remove: async () => {
                try {
                  await group.removeEntry(titleName);
                } catch {}
                for await (const _ of group.keys()) return;
                try {
                  await games.removeEntry(groupName, { recursive: true });
                } catch {}
              },
            });
          })()
        );
      } else if (title.kind === "directory") {
        out.push({
          folder: titleName,
          format: "dir",
          source: "opfs",
          launchPath: `/opfs/games/${groupName}/${titleName}`,
          gameUrl: null,
          read: (rel) => opfsReadFile(title, rel),
          remove: async () => {
            await group.removeEntry(titleName, { recursive: true });
            // drop the group folder once it is empty
            for await (const _ of group.keys()) return;
            await games.removeEntry(groupName, { recursive: true });
          },
        });
      }
    }
  }
  }
  const wuaLists = await Promise.all(wuaTasks);
  for (const list of wuaLists) out.push(...list);

  // Also scan titles installed inside /opfs/cemu/mlc01/usr/title/{high}/{low}
  try {
    const mlcTitle = await getDir(
      await getDir(await getDir(await getDir(await opfsRoot(), "cemu", false), "mlc01", false), "usr", false),
      "title",
      false
    );
    for await (const [hiName, hiHandle] of mlcTitle.entries()) {
      if (hiHandle.kind !== "directory" || !/^[0-9a-f]{8}$/i.test(hiName)) continue;
      for await (const [loName, loHandle] of hiHandle.entries()) {
        if (loHandle.kind !== "directory" || !/^[0-9a-f]{8}$/i.test(loName)) continue;
        if (!(await hasMetaXml(loHandle))) continue;
        out.push({
          folder: `mlc01/usr/title/${hiName}/${loName}`,
          format: "mlc",
          source: "opfs",
          launchPath: `/opfs/cemu/mlc01/usr/title/${hiName}/${loName}`,
          gameUrl: null,
          read: (rel) => opfsReadFile(loHandle, rel),
          remove: async () => {
            await hiHandle.removeEntry(loName, { recursive: true });
          },
        });
      }
    }
  } catch {}
  return out;
}

export async function httpListing(baseUrl) {
  try {
    const r = await fetch(baseUrl + "/?list");
    if (!r.ok) return null;
    const j = await r.json();
    return j.files && j.files.length ? j : null;
  } catch {
    return null;
  }
}

const encPath = (p) => p.split("/").map(encodeURIComponent).join("/");

async function listHttpTitles(baseUrl) {
  const j = await httpListing(baseUrl);
  if (!j) return [];
  const folders = new Set();
  const sysFolders = new Set();
  const wuaFiles = [];
  const standaloneFiles = [];
  for (const f of j.files) {
    if (/\.wua$/i.test(f.path)) {
      wuaFiles.push(f);
      continue;
    }
    if (STANDALONE_ROM_RE.test(f.path) && !/\/code\//i.test(f.path)) {
      standaloneFiles.push(f);
      continue;
    }
    const sm = f.path.match(/^((?:[^/]+\/)?mlc01\/sys\/title\/[0-9a-f]{8}\/[0-9a-f]{8})\/meta\/meta\.xml$/i);
    if (sm) {
      sysFolders.add(sm[1]);
      continue;
    }
    const m = f.path.match(/^([^/]+)\/meta\/meta\.xml$/i);
    if (m) folders.add(m[1]);
  }
  const makeHttpDir = (folder, isSystem) => ({
    folder,
    format: "dir",
    source: "http",
    isSystem,
    launchPath: `/game/${folder}`,
    gameUrl: baseUrl,
    read: async (rel) => {
      try {
        const r = await fetch(`${baseUrl}/${encPath(folder + "/" + rel)}`);
        return r.ok ? await r.arrayBuffer() : null;
      } catch {
        return null;
      }
    },
    remove: null,
  });
  const dirEntries = [
    ...[...folders].map((f) => makeHttpDir(f, false)),
    ...[...sysFolders].map((f) => makeHttpDir(f, true)),
    ...standaloneFiles.map((f) => makeStandaloneRomEntry({
      name: f.path.split("/").pop(),
      relPath: f.path,
      source: "http",
      launchPath: `/game/${f.path}`,
      gameUrl: baseUrl,
      fileSize: f.size,
      remove: null,
    })),
  ];

  const wuaLists = await Promise.all(
    wuaFiles.map(async (f) => {
      try {
        const archive = await openWuaFromUrl(`${baseUrl}/${encPath(f.path)}`, f.size);
        return expandWuaEntries(archive, {
          folder: f.path.split("/").pop(),
          source: "http",
          launchPath: `/game/${f.path}`,
          gameUrl: baseUrl,
          fileSize: f.size,
          remove: null,
        });
      } catch {
        return [];
      }
    })
  );
  for (const list of wuaLists) dirEntries.push(...list);
  return dirEntries;
}

// ---------- metadata ----------

const CONSOLE_LANG_TAGS = ["ja", "en", "fr", "de", "it", "es", "zhs", "ko", "nl", "pt", "ru", "zht"];

function getPreferredMetaLangSuffix() {
  try {
    const s = JSON.parse(localStorage.getItem("cemu.settings") || "{}");
    const idx = Number(s.consoleLang ?? 1);
    return CONSOLE_LANG_TAGS[idx] || "en";
  } catch {
    return "en";
  }
}

function parseXml(buf, hexVersion = false) {
  if (!buf) return null;
  const doc = new DOMParser().parseFromString(new TextDecoder().decode(buf), "application/xml");
  const get = (tag) => (doc.getElementsByTagName(tag)[0]?.textContent || "").trim();
  const lang = getPreferredMetaLangSuffix();
  const name = (
    get(`longname_${lang}`) ||
    get(`shortname_${lang}`) ||
    get("longname_en") ||
    get("shortname_en") ||
    get("longname_ja") ||
    get("shortname_ja") ||
    ""
  ).replace(/\s*\n\s*/g, " ");
  return {
    titleId: get("title_id").toLowerCase(),
    version: parseInt(get("title_version"), hexVersion ? 16 : 10) || 0, // app.xml stores it as hexBinary
    name,
    region: parseInt(get("region"), 16) || 0,
    productCode: get("product_code"),
    companyCode: get("company_code"),
    publisher: get(`publisher_${lang}`) || get("publisher_en") || get("publisher_ja"),
  };
}

export function regionName(r) {
  const names = [];
  if (r & 1) names.push("JPN");
  if (r & 2) names.push("USA");
  if (r & 4) names.push("EUR");
  if (names.length === 3 || r === 0xffffffff) return "Toàn cầu";
  return names.join("/") || "—";
}

// meta/iconTex.tga: uncompressed 24/32 bpp, usually 128x128 with bottom-left origin
function decodeTga(buf) {
  if (!buf || buf.byteLength < 18) return null;
  const b = new Uint8Array(buf);
  const idLen = b[0], type = b[2];
  const w = b[12] | (b[13] << 8), h = b[14] | (b[15] << 8), bpp = b[16], desc = b[17];
  if (type !== 2 || (bpp !== 32 && bpp !== 24) || !w || !h) return null;
  const px = bpp / 8, start = 18 + idLen;
  if (b.length < start + w * h * px) return null;
  const topDown = (desc & 0x20) !== 0;
  const canvas = document.createElement("canvas");
  canvas.width = w;
  canvas.height = h;
  const ctx = canvas.getContext("2d");
  const img = ctx.createImageData(w, h);
  for (let y = 0; y < h; y++) {
    const srcRow = topDown ? y : h - 1 - y;
    for (let x = 0; x < w; x++) {
      const s = start + (srcRow * w + x) * px, d = (y * w + x) * 4;
      img.data[d] = b[s + 2];
      img.data[d + 1] = b[s + 1];
      img.data[d + 2] = b[s];
      img.data[d + 3] = px === 4 ? b[s + 3] : 255;
    }
  }
  ctx.putImageData(img, 0, 0);
  return canvas.toDataURL();
}

// Groups base game + update + DLC by the low half of the title id.
// meta.xml of updates/DLC carries the base title id; code/app.xml (or WUA title folder name) has the real one.
export async function buildLibrary({ httpBase = "/rom", includeHttp = true } = {}) {
  const entries = [...(await listLocalTitles()), ...(await listOpfsTitles())];
  if (includeHttp) entries.push(...(await listHttpTitles(httpBase)));
  const metas = await Promise.all(
    entries.map(async (e) => {
      if (e.standalone && e.standaloneMeta) {
        return { e, meta: { ...e.standaloneMeta }, kind: "00050000" };
      }
      const [meta, app] = await Promise.all([
        e.read("meta/meta.xml").then(parseXml),
        e.read("code/app.xml").then((b) => parseXml(b, true)),
      ]);
      const realId = (app && app.titleId.length === 16 ? app.titleId : null) || e.wuaTitleId || null;
      let kind = realId ? realId.slice(0, 8) : null;
      if (!kind) {
        if (/\[update\]/i.test(e.folder)) kind = "0005000e";
        else if (/\[dlc\]/i.test(e.folder) || (!app && meta)) kind = "0005000c";
      }
      if (meta) {
        if (!meta.titleId && realId) meta.titleId = realId;
        if (app && app.version) meta.version = app.version;
        else if (e.wuaVersion) meta.version = e.wuaVersion;
      }
      return { e, meta, kind };
    })
  );

  const bases = [];
  const updates = [];
  const dlcs = [];
  for (const item of metas) {
    const { e, meta, kind } = item;
    if (!meta || meta.titleId.length !== 16) continue;
    const high = kind || meta.titleId.slice(0, 8);
    const low = meta.titleId.slice(8);
    const rec = { e, meta, high, low };
    if (high === "0005000e") updates.push(rec);
    else if (high === "0005000c") dlcs.push(rec);
    else bases.push(rec);
  }

  const pickPartner = (pool, base) => {
    // 1. Prefer update/DLC bundled in the exact same .wua file
    const sameArchive = pool
      .filter((p) => p.e.launchPath === base.e.launchPath && p.low === base.low)
      .sort((a, b) => b.meta.version - a.meta.version);
    if (sameArchive.length) return sameArchive[0];
    // 2. Otherwise highest-version update/DLC from the same source
    const sameSource = pool
      .filter((p) => p.e.source === base.e.source && p.low === base.low)
      .sort((a, b) => b.meta.version - a.meta.version);
    if (sameSource.length) return sameSource[0];
    // 3. Cross-source merge (e.g., Base in local/http + Update/DLC installed to OPFS MLC)
    const anySource = pool
      .filter((p) => p.low === base.low)
      .sort((a, b) => b.meta.version - a.meta.version);
    return anySource[0] || null;
  };

  const usedKeys = new Set();
  const list = bases.map((b, idx) => {
    const baseKey = `${b.e.source}:${b.high}:${b.low}`;
    const key = usedKeys.has(baseKey) ? `${baseKey}:${b.e.format || "dir"}:${idx}` : baseKey;
    usedKeys.add(key);
    const upd = pickPartner(updates, b);
    const dlc = pickPartner(dlcs, b);
    return {
      key,
      source: b.e.source,
      format: b.e.format || "dir",
      isSystem: !!b.e.isSystem || b.high === "00050010" || b.high === "00050030",
      base: { e: b.e, meta: b.meta },
      update: upd,
      dlc,
    };
  });

  await Promise.all(list.map(async (g) => (g.icon = decodeTga(await g.base.e.read("meta/iconTex.tga")))));
  for (const g of list) {
    g.titleId = g.base.meta.titleId;
    g.metaName = g.base.meta.name || g.base.e.folder;
    g.version = g.update ? g.update.meta.version : g.base.meta.version;
    g.dlcVersion = g.dlc ? (g.dlc.meta.version || 0) : null;
  }
  list._rawEntries = { bases, updates, dlcs };
  return list;
}

// ---------- import into OPFS ----------

async function fileExistsWithSize(dir, name, size) {
  try {
    const f = await (await dir.getFileHandle(name)).getFile();
    return f.size === size;
  } catch {
    return false;
  }
}

async function streamToWritable(readable, writable, onBytes) {
  const reader = readable.getReader();
  try {
    while (true) {
      const { value, done } = await reader.read();
      if (done) break;
      await writable.write(value);
      if (onBytes) onBytes(value.byteLength);
    }
    await writable.close();
  } catch (err) {
    try {
      await writable.abort();
    } catch {}
    throw err;
  }
}

// Copy a File into OPFS at `path` (array of names under the OPFS root). Runs in a worker with a
// sync access handle so memory stays bounded (Safari crashes with main-thread createWritable on
// large files); falls back to createWritable where workers/sync handles are unavailable.
let copyWorker = null;
let copyWorkerBroken = false;
let copySeq = 0;
const copyJobs = new Map();

function getCopyWorker() {
  if (copyWorkerBroken) return null;
  if (copyWorker) return copyWorker;
  try {
    copyWorker = new Worker(new URL("./opfs_copy_worker.js", import.meta.url));
  } catch {
    copyWorkerBroken = true;
    return null;
  }
  copyWorker.onmessage = (e) => {
    const job = copyJobs.get(e.data.id);
    if (!job) return;
    if (e.data.type === "progress") job.onBytes(e.data.bytes);
    else {
      copyJobs.delete(e.data.id);
      if (e.data.type === "done") job.resolve();
      else job.reject(Object.assign(new Error(e.data.message), { unsupported: !!e.data.unsupported }));
    }
  };
  copyWorker.onerror = (e) => {
    copyWorkerBroken = true;
    copyWorker = null;
    const err = Object.assign(new Error(e.message || "copy worker failed"), { unsupported: true });
    for (const job of copyJobs.values()) job.reject(err);
    copyJobs.clear();
  };
  return copyWorker;
}

async function copyFileToOpfs(path, file, onBytes) {
  const worker = getCopyWorker();
  if (worker) {
    let reported = 0;
    try {
      await new Promise((resolve, reject) => {
        const id = ++copySeq;
        copyJobs.set(id, {
          resolve,
          reject,
          onBytes: (n) => {
            reported += n;
            onBytes?.(n);
          },
        });
        worker.postMessage({ id, file, path });
      });
      return;
    } catch (err) {
      if (!err.unsupported) throw err;
      copyWorkerBroken = true;
      if (reported) onBytes?.(-reported);
    }
  }
  let dir = await opfsRoot();
  for (const p of path.slice(0, -1)) dir = await getDir(dir, p);
  const writable = await (await dir.getFileHandle(path[path.length - 1], { create: true })).createWritable();
  await streamToWritable(file.stream(), writable, onBytes);
}

export async function collectPicked(dirHandle, prefix = "", out = []) {
  for await (const [name, h] of dirHandle.entries()) {
    if (h.kind === "directory") await collectPicked(h, prefix + name + "/", out);
    else {
      const f = await h.getFile();
      out.push({ path: prefix + name, size: f.size, file: f, open: async () => f.stream() });
    }
  }
  return out;
}

// copies files into /games/<groupName>/, skipping files already there with the same size
export async function importFiles(groupName, files, onProgress) {
  const group = await getDir(await getDir(await opfsRoot(), "games"), groupName);
  const total = files.reduce((a, f) => a + f.size, 0);
  let done = 0;
  const t0 = performance.now();
  let lastTick = 0;
  const report = (path, force = false) => {
    const now = performance.now();
    if (!force && now - lastTick < 80) return;
    lastTick = now;
    const sec = Math.max(0.001, (now - t0) / 1000);
    onProgress(done, total, done / 1e6 / sec, path);
  };
  for (const f of files) {
    const parts = f.path.split("/");
    let dir = group;
    for (const p of parts.slice(0, -1)) dir = await getDir(dir, p);
    const name = parts[parts.length - 1];
    if (!(await fileExistsWithSize(dir, name, f.size))) {
      const onBytes = (n) => {
        done += n;
        report(f.path);
      };
      if (f.file) {
        await copyFileToOpfs(["games", groupName, ...parts], f.file, onBytes);
      } else {
        const w = await (await dir.getFileHandle(name, { create: true })).createWritable();
        await streamToWritable(await f.open(), w, onBytes);
      }
    } else {
      done += f.size;
    }
    report(f.path, true);
  }
  return total;
}

// Validates and streams one or more .wua archive files into OPFS /games/wua/<name>.
export async function importWuaFiles(fileList, onProgress) {
  const files = [...fileList];
  const valid = [];
  const errors = [];

  for (const file of files) {
    // Standalone images (.wud/.wux/.wuhb/.iso/.rpx/.elf) are copied as-is into /opfs/games/
    // (the library scans that root for them); only .wua gets ZArchive validation.
    if (STANDALONE_ROM_RE.test(file.name)) {
      if (!file.size) {
        errors.push({ name: file.name, reason: "empty" });
        continue;
      }
      valid.push({ file, titles: [], standalone: true });
      continue;
    }
    if (!/\.wua$/i.test(file.name)) {
      errors.push({ name: file.name, reason: "ext" });
      continue;
    }
    const archive = await openWuaFromFile(file);
    if (!archive) {
      errors.push({ name: file.name, reason: "invalid" });
      continue;
    }
    const titles = archive.listTitles();
    if (!titles.length) {
      errors.push({ name: file.name, reason: "empty" });
      continue;
    }
    valid.push({ file, titles });
  }

  if (!valid.length) {
    return { imported: [], skipped: [], errors, totalBytes: 0 };
  }

  const gamesDir = await getDir(await opfsRoot(), "games");
  const wuaDir = await getDir(gamesDir, "wua");
  const total = valid.reduce((a, x) => a + x.file.size, 0);
  let done = 0;
  const t0 = performance.now();
  let lastTick = 0;
  const report = (name, force = false) => {
    const now = performance.now();
    if (!force && now - lastTick < 80) return;
    lastTick = now;
    const sec = Math.max(0.001, (now - t0) / 1000);
    onProgress?.(done, total, done / 1e6 / sec, name);
  };

  const imported = [];
  const skipped = [];
  for (const { file, titles, standalone } of valid) {
    const destDir = standalone ? gamesDir : wuaDir;
    if (await fileExistsWithSize(destDir, file.name, file.size)) {
      done += file.size;
      skipped.push(file.name);
      report(file.name, true);
      continue;
    }
    try {
      await copyFileToOpfs(standalone ? ["games", file.name] : ["games", "wua", file.name], file, (n) => {
        done += n;
        report(file.name);
      });
      imported.push({ name: file.name, size: file.size, titleCount: standalone ? 1 : titles.length });
      report(file.name, true);
    } catch (err) {
      try {
        await destDir.removeEntry(file.name);
      } catch {}
      errors.push({ name: file.name, reason: String(err?.message || err) });
    }
  }
  return { imported, skipped, errors, totalBytes: done };
}
