// OPFS storage utilities matching native Cemu directories under /opfs/cemu:
// - Wii U Accounts (mlc01/usr/save/system/act/{id}/account.dat)
// - Per-game Profiles (gameProfiles/{titleId}.ini + web controller overrides)
// - Save Data & Shader Cache Manager (with zero-dependency ZIP export/import)
// - NFC / Amiibo file staging (/opfs/cemu/nfc/)

export async function opfsRoot() {
  return navigator.storage.getDirectory();
}

export async function getOpfsDir(relPath, create = false) {
  let d = await opfsRoot();
  for (const part of relPath.split("/").filter(Boolean)) {
    d = await d.getDirectoryHandle(part, { create });
  }
  return d;
}

export async function readOpfsBytes(relPath) {
  try {
    const parts = relPath.split("/").filter(Boolean);
    const dir = await getOpfsDir(parts.slice(0, -1).join("/"), false);
    const fh = await dir.getFileHandle(parts[parts.length - 1]);
    return new Uint8Array(await (await fh.getFile()).arrayBuffer());
  } catch {
    return null;
  }
}

export async function readOpfsText(relPath) {
  const b = await readOpfsBytes(relPath);
  return b ? new TextDecoder().decode(b) : null;
}

export async function writeOpfsBytes(relPath, data) {
  const parts = relPath.split("/").filter(Boolean);
  const dir = await getOpfsDir(parts.slice(0, -1).join("/"), true);
  const fh = await dir.getFileHandle(parts[parts.length - 1], { create: true });
  const w = await fh.createWritable();
  await w.write(data);
  await w.close();
}

export async function writeOpfsText(relPath, text) {
  await writeOpfsBytes(relPath, new TextEncoder().encode(text));
}

export async function removeOpfsEntry(relPath) {
  try {
    const parts = relPath.split("/").filter(Boolean);
    const dir = await getOpfsDir(parts.slice(0, -1).join("/"), false);
    await dir.removeEntry(parts[parts.length - 1], { recursive: true });
    return true;
  } catch {
    return false;
  }
}

export async function collectOpfsFiles(dirHandle, prefix = "") {
  const out = [];
  for await (const [name, handle] of dirHandle.entries()) {
    const p = prefix ? `${prefix}/${name}` : name;
    if (handle.kind === "directory") {
      out.push(...(await collectOpfsFiles(handle, p)));
    } else {
      const f = await handle.getFile();
      out.push({ path: p, file: f, size: f.size, handle });
    }
  }
  return out;
}

// ---------- Zero-dependency ZIP read/write ----------

const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) c = (c & 1) ? (0xedb88320 ^ (c >>> 1)) : (c >>> 1);
    t[i] = c >>> 0;
  }
  return t;
})();

function crc32(bytes) {
  let c = 0xffffffff;
  for (let i = 0; i < bytes.length; i++) c = CRC_TABLE[(c ^ bytes[i]) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}

// files: [{ path: string, bytes: Uint8Array }]
export function makeZip(files) {
  const enc = new TextEncoder();
  const localParts = [];
  const centralParts = [];
  let offset = 0;

  for (const f of files) {
    const nameBytes = enc.encode(f.path.replace(/^\/+/, ""));
    const data = f.bytes instanceof Uint8Array ? f.bytes : new Uint8Array(f.bytes);
    const crc = crc32(data);

    const lh = new Uint8Array(30 + nameBytes.length);
    const lv = new DataView(lh.buffer);
    lv.setUint32(0, 0x04034b50, true);
    lv.setUint16(4, 20, true);
    lv.setUint16(8, 0, true); // store
    lv.setUint32(14, crc, true);
    lv.setUint32(18, data.length, true);
    lv.setUint32(22, data.length, true);
    lv.setUint16(26, nameBytes.length, true);
    lh.set(nameBytes, 30);
    localParts.push(lh, data);

    const ch = new Uint8Array(46 + nameBytes.length);
    const cv = new DataView(ch.buffer);
    cv.setUint32(0, 0x02014b50, true);
    cv.setUint16(4, 20, true);
    cv.setUint16(6, 20, true);
    cv.setUint16(10, 0, true);
    cv.setUint32(16, crc, true);
    cv.setUint32(20, data.length, true);
    cv.setUint32(24, data.length, true);
    cv.setUint16(28, nameBytes.length, true);
    cv.setUint32(42, offset, true);
    ch.set(nameBytes, 46);
    centralParts.push(ch);

    offset += lh.length + data.length;
  }

  let centralSize = 0;
  for (const c of centralParts) centralSize += c.length;
  const eocd = new Uint8Array(22);
  const ev = new DataView(eocd.buffer);
  ev.setUint32(0, 0x06054b50, true);
  ev.setUint16(8, files.length, true);
  ev.setUint16(10, files.length, true);
  ev.setUint32(12, centralSize, true);
  ev.setUint32(16, offset, true);

  return new Blob([...localParts, ...centralParts, eocd], { type: "application/zip" });
}

async function inflateRaw(compressed) {
  const ds = new DecompressionStream("deflate-raw");
  const writer = ds.writable.getWriter();
  writer.write(compressed);
  writer.close();
  const reader = ds.readable.getReader();
  const chunks = [];
  let total = 0;
  while (true) {
    const { value, done } = await reader.read();
    if (done) break;
    chunks.push(value);
    total += value.length;
  }
  const out = new Uint8Array(total);
  let pos = 0;
  for (const c of chunks) { out.set(c, pos); pos += c.length; }
  return out;
}

export async function unzipEntries(buf) {
  const u8 = buf instanceof Uint8Array ? buf : new Uint8Array(buf);
  const dv = new DataView(u8.buffer, u8.byteOffset, u8.byteLength);
  // Locate EOCD
  let eocdOff = -1;
  for (let i = u8.length - 22; i >= Math.max(0, u8.length - 65557); i--) {
    if (dv.getUint32(i, true) === 0x06054b50) { eocdOff = i; break; }
  }
  if (eocdOff < 0) throw new Error("Invalid ZIP archive");
  const entryCount = dv.getUint16(eocdOff + 10, true);
  let cdOff = dv.getUint32(eocdOff + 16, true);
  const dec = new TextDecoder();
  const out = [];

  for (let i = 0; i < entryCount; i++) {
    if (dv.getUint32(cdOff, true) !== 0x02014b50) break;
    const method = dv.getUint16(cdOff + 10, true);
    const compSize = dv.getUint32(cdOff + 20, true);
    const nameLen = dv.getUint16(cdOff + 28, true);
    const extraLen = dv.getUint16(cdOff + 30, true);
    const commentLen = dv.getUint16(cdOff + 32, true);
    const localOff = dv.getUint32(cdOff + 42, true);
    const name = dec.decode(u8.subarray(cdOff + 46, cdOff + 46 + nameLen)).replace(/\\/g, "/");
    cdOff += 46 + nameLen + extraLen + commentLen;
    if (name.endsWith("/") || name.includes("..")) continue;

    const lNameLen = dv.getUint16(localOff + 26, true);
    const lExtraLen = dv.getUint16(localOff + 28, true);
    const dataStart = localOff + 30 + lNameLen + lExtraLen;
    const raw = u8.subarray(dataStart, dataStart + compSize);
    let bytes;
    if (method === 0) bytes = raw.slice();
    else if (method === 8) bytes = await inflateRaw(raw);
    else continue;
    out.push({ path: name, bytes });
  }
  return out;
}

// ---------- Wii U Accounts (mlc01/usr/save/system/act/{id}/account.dat) ----------

const ACT_BASE = "cemu/mlc01/usr/save/system/act";

function hexBytes(u8) {
  return Array.from(u8, (b) => b.toString(16).padStart(2, "0")).join("");
}

function encodeMiiNameHex(str) {
  const s = (str || "default").slice(0, 10);
  let out = "";
  for (let i = 0; i < 11; i++) {
    const code = i < s.length ? s.charCodeAt(i) : 0;
    out += code.toString(16).padStart(4, "0");
  }
  return out;
}

function decodeMiiNameHex(hex) {
  if (!hex || hex.length < 4) return "default";
  let out = "";
  for (let i = 0; i + 4 <= hex.length; i += 4) {
    const code = parseInt(hex.slice(i, i + 4), 16);
    if (!code) break;
    out += String.fromCharCode(code);
  }
  return out || "default";
}

function fflCrc16(bytes) {
  let crc = 0;
  for (let c = 0; c < bytes.length; c++) {
    for (let f = 0; f < 8; f++) {
      crc = (crc & 0x8000) ? (((crc << 1) ^ 0x1021) & 0xffff) : ((crc << 1) & 0xffff);
    }
    crc ^= bytes[c];
  }
  return crc & 0xffff;
}

function buildDefaultMiiData(miiName) {
  const data = new Uint8Array(96);
  const dv = new DataView(data.buffer);
  for (let i = 0; i < 48; i++) dv.setUint16(i * 2, 1, false);
  dv.setUint16(0x3a, 1 | (3 << 9), false);
  dv.setUint16(0x02, 1 | (1 << 12), false);
  dv.setUint32(0x08, 0x33334, false);
  for (let i = 0; i < 48; i++) {
    const v = dv.getUint16(i * 2, false);
    dv.setUint16(i * 2, v, true);
  }
  const s = (miiName || "default").slice(0, 10);
  for (let i = 0; i < 10; i++) dv.setUint16(0x1a + i * 2, i < s.length ? s.charCodeAt(i) : 0, true);
  for (let ctr = 0; ctr < 0x10000; ctr++) {
    dv.setUint32(0x04, ctr, false);
    if (fflCrc16(data) === 0) break;
  }
  return hexBytes(data);
}

function parseAccountDat(text, fallbackId) {
  const kv = {};
  for (const line of text.split(/\r?\n/)) {
    const eq = line.indexOf("=");
    if (eq > 0) kv[line.slice(0, eq).trim()] = line.slice(eq + 1).trim();
  }
  return {
    persistentId: (kv.PersistentId || fallbackId || "80000001").toLowerCase().padStart(8, "0"),
    miiName: decodeMiiNameHex(kv.MiiName),
    birthYear: parseInt(kv.BirthYear || "0", 16) || 1995,
    birthMonth: parseInt(kv.BirthMonth || "0", 16) || 1,
    birthDay: parseInt(kv.BirthDay || "0", 16) || 1,
    gender: parseInt(kv.Gender || "1", 16) || 0,
    email: kv.EmailAddress || "",
    country: parseInt(kv.Country || "31", 16) || 0x31,
    accountId: kv.AccountId || "",
    raw: kv,
  };
}

function serializeAccountDat(acc) {
  const kv = { ...(acc.raw || {}) };
  kv.PersistentId = acc.persistentId.toLowerCase().padStart(8, "0");
  if (!kv.Uuid) {
    const u = new Uint8Array(16);
    crypto.getRandomValues(u);
    kv.Uuid = hexBytes(u);
    kv.TransferableIdBase = "02000004" + kv.Uuid.slice(24, 32);
  }
  kv.MiiName = encodeMiiNameHex(acc.miiName);
  if (!kv.MiiData || kv.MiiData.length !== 192) kv.MiiData = buildDefaultMiiData(acc.miiName);
  kv.BirthYear = (acc.birthYear || 1995).toString(16).padStart(4, "0");
  kv.BirthMonth = (acc.birthMonth || 1).toString(16).padStart(2, "0");
  kv.BirthDay = (acc.birthDay || 1).toString(16).padStart(2, "0");
  kv.Gender = (acc.gender ? 1 : 0).toString(16).padStart(2, "0");
  if (acc.email !== undefined) kv.EmailAddress = acc.email;
  kv.Country = (acc.country ?? 0x31).toString(16).padStart(8, "0");
  if (!kv.AccountId) kv.AccountId = "";
  if (!kv.SimpleAddressId) kv.SimpleAddressId = "00000000";
  if (!kv.TimeZoneId) kv.TimeZoneId = "UTC";
  if (!kv.UtcOffset) kv.UtcOffset = "0000000000000000";
  if (!kv.PrincipalId) kv.PrincipalId = "00000000";
  if (!kv.IsPasswordCacheEnabled) kv.IsPasswordCacheEnabled = "00";
  if (!kv.AccountPasswordCache) kv.AccountPasswordCache = "0".repeat(64);
  return Object.entries(kv).map(([k, v]) => `${k}=${v}`).join("\n") + "\n";
}

export async function listAccounts() {
  const accounts = [];
  try {
    const dir = await getOpfsDir(ACT_BASE, false);
    for await (const [name, handle] of dir.entries()) {
      if (handle.kind !== "directory" || !/^[0-9a-f]{8}$/i.test(name)) continue;
      const text = await readOpfsText(`${ACT_BASE}/${name}/account.dat`);
      if (text) accounts.push(parseAccountDat(text, name));
    }
  } catch {}
  if (!accounts.some((a) => a.persistentId === "80000001")) {
    const def = {
      persistentId: "80000001", miiName: "default", birthYear: 1995, birthMonth: 1, birthDay: 1,
      gender: 1, email: "", country: 0x31, accountId: "", raw: {},
    };
    try { await writeOpfsText(`${ACT_BASE}/80000001/account.dat`, serializeAccountDat(def)); } catch {}
    accounts.unshift(def);
  }
  return accounts.sort((a, b) => a.persistentId.localeCompare(b.persistentId));
}

export async function createAccount(miiName) {
  const list = await listAccounts();
  let nextId = 0x80000001;
  const used = new Set(list.map((a) => parseInt(a.persistentId, 16)));
  while (used.has(nextId)) nextId++;
  const pid = nextId.toString(16).padStart(8, "0");
  const acc = {
    persistentId: pid,
    miiName: (miiName || "Player").trim().slice(0, 10) || "Player",
    birthYear: 1995, birthMonth: 1, birthDay: 1, gender: 1, email: "", country: 0x31, accountId: "", raw: {},
  };
  await writeOpfsText(`${ACT_BASE}/${pid}/account.dat`, serializeAccountDat(acc));
  return acc;
}

export async function saveAccount(acc) {
  await writeOpfsText(`${ACT_BASE}/${acc.persistentId}/account.dat`, serializeAccountDat(acc));
}

export async function deleteAccount(persistentId) {
  if (persistentId === "80000001") return false;
  return removeOpfsEntry(`${ACT_BASE}/${persistentId}`);
}

// ---------- Per-Game Profiles (gameProfiles/{titleId}.ini + web overrides) ----------

const WEB_GP_KEY = "cemu.gameProfiles.web";

function loadWebGameProfiles() {
  try { return JSON.parse(localStorage.getItem(WEB_GP_KEY) || "{}"); } catch { return {}; }
}
function saveWebGameProfiles(all) {
  localStorage.setItem(WEB_GP_KEY, JSON.stringify(all));
}

export function defaultGameProfile() {
  return {
    loadSharedLibraries: true,
    startWithPadView: false,
    cpuMode: "Auto",
    threadQuantum: "45000",
    accurateShaderMul: "true",
    controllerType: "", // "" = global default, or "gamepad"|"pro"|"classic"|"wiimote"
    controllerProfile: "", // "" = global default, or profile name
  };
}

export async function loadGameProfile(titleId) {
  const id = titleId.toLowerCase();
  const out = defaultGameProfile();
  const text = await readOpfsText(`cemu/gameProfiles/${id}.ini`);
  if (text) {
    for (const rawLine of text.split(/\r?\n/)) {
      const line = rawLine.trim();
      if (!line || line.startsWith("#") || line.startsWith("[")) continue;
      const eq = line.indexOf("=");
      if (eq < 0) continue;
      const k = line.slice(0, eq).trim().toLowerCase();
      const v = line.slice(eq + 1).trim();
      if (k === "loadsharedlibraries") out.loadSharedLibraries = v !== "false" && v !== "0";
      else if (k === "startwithpadview") out.startWithPadView = v === "true" || v === "1";
      else if (k === "cpumode") out.cpuMode = v;
      else if (k === "threadquantum") out.threadQuantum = v;
      else if (k === "accurateshadermul") out.accurateShaderMul = v === "false" || v === "0" ? "false" : "true";
      else if (k === "controller1") out.controllerProfile = v;
    }
  }
  const webAll = loadWebGameProfiles();
  if (webAll[id]) Object.assign(out, webAll[id]);
  return out;
}

export async function saveGameProfile(titleId, gp, gameName = "") {
  const id = titleId.toLowerCase();
  const lines = [];
  if (gameName) lines.push(`# ${gameName}`, "");
  lines.push("[General]");
  lines.push(`loadSharedLibraries = ${gp.loadSharedLibraries ? "true" : "false"}`);
  lines.push(`startWithPadView = ${gp.startWithPadView ? "true" : "false"}`);
  lines.push("");
  lines.push("[CPU]");
  lines.push(`cpuMode = ${gp.cpuMode || "Auto"}`);
  lines.push(`threadQuantum = ${gp.threadQuantum || "45000"}`);
  lines.push("");
  lines.push("[Graphics]");
  lines.push(`accurateShaderMul = ${gp.accurateShaderMul === "false" ? "false" : "true"}`);
  lines.push("");
  lines.push("[Controller]");
  if (gp.controllerProfile) lines.push(`controller1 = ${gp.controllerProfile}`);
  lines.push("");
  await writeOpfsText(`cemu/gameProfiles/${id}.ini`, lines.join("\n"));

  const webAll = loadWebGameProfiles();
  webAll[id] = {
    startWithPadView: !!gp.startWithPadView,
    cpuMode: gp.cpuMode || "Auto",
    controllerType: gp.controllerType || "",
    controllerProfile: gp.controllerProfile || "",
  };
  saveWebGameProfiles(webAll);
}

// ---------- Save Manager & Shader Cache Manager ----------

export async function listSaves() {
  const out = [];
  for (const high of ["00050000", "00050010"]) {
    let dir;
    try { dir = await getOpfsDir(`cemu/mlc01/usr/save/${high}`, false); } catch { continue; }
    for await (const [low, handle] of dir.entries()) {
      if (handle.kind !== "directory" || !/^[0-9a-f]{8}$/i.test(low)) continue;
      const files = await collectOpfsFiles(handle);
      const size = files.reduce((s, f) => s + f.size, 0);
      out.push({ titleId: (high + low).toLowerCase(), high, low: low.toLowerCase(), fileCount: files.length, size });
    }
  }
  return out;
}

export async function exportSaveZip(titleId) {
  const id = titleId.toLowerCase();
  const high = id.slice(0, 8), low = id.slice(8, 16);
  const dir = await getOpfsDir(`cemu/mlc01/usr/save/${high}/${low}`, false);
  const files = await collectOpfsFiles(dir);
  if (!files.length) return null;
  const entries = [];
  for (const f of files) {
    entries.push({ path: f.path, bytes: new Uint8Array(await f.file.arrayBuffer()) });
  }
  return makeZip(entries);
}

export async function importSaveZip(titleId, buf) {
  const id = titleId.toLowerCase();
  const high = id.slice(0, 8), low = id.slice(8, 16);
  const entries = await unzipEntries(buf);
  let count = 0;
  for (const e of entries) {
    // Strip leading titleId folder if user zipped the folder itself
    let rel = e.path.replace(/^\/+/, "");
    const lowPrefix = low + "/";
    const fullPrefix = id + "/";
    if (rel.toLowerCase().startsWith(fullPrefix)) rel = rel.slice(fullPrefix.length);
    else if (rel.toLowerCase().startsWith(lowPrefix)) rel = rel.slice(lowPrefix.length);
    if (!rel) continue;
    await writeOpfsBytes(`cemu/mlc01/usr/save/${high}/${low}/${rel}`, e.bytes);
    count++;
  }
  return count;
}

export async function deleteSave(titleId) {
  const id = titleId.toLowerCase();
  return removeOpfsEntry(`cemu/mlc01/usr/save/${id.slice(0, 8)}/${id.slice(8, 16)}`);
}

export async function clearShaderCache(titleId = null) {
  let removed = 0;
  for (const sub of ["cemu/shaderCache/webgpu", "cemu/shaderCache/transferable", "cemu/shaderCache/precompiled", "cemu/cache"]) {
    let dir;
    try { dir = await getOpfsDir(sub, false); } catch { continue; }
    for await (const [name] of dir.entries()) {
      if (titleId && !name.toLowerCase().includes(titleId.toLowerCase())) continue;
      try { await dir.removeEntry(name, { recursive: true }); removed++; } catch {}
    }
  }
  return removed;
}

export async function clearSpotPassCache() {
  return removeOpfsEntry("cemu/mlc01/usr/boss");
}

// ---------- NFC / Amiibo OPFS Staging ----------

const NFC_RECENT_KEY = "cemu.nfc.recent";

export function getRecentNfc() {
  try { return JSON.parse(localStorage.getItem(NFC_RECENT_KEY) || "[]"); } catch { return []; }
}

export function stageNfcFile(name, arrayBuffer) {
  return _stageNfcFile(name, arrayBuffer);
}

async function _stageNfcFile(name, arrayBuffer) {
  const safe = (name || "amiibo.bin").replace(/[^a-zA-Z0-9._-]/g, "_");
  const rel = `cemu/nfc/${safe}`;
  await writeOpfsBytes(rel, new Uint8Array(arrayBuffer));
  const wasmPath = `/opfs/${rel}`;
  const recent = getRecentNfc().filter((r) => r.wasmPath !== wasmPath);
  recent.unshift({ name: name || safe, wasmPath });
  localStorage.setItem(NFC_RECENT_KEY, JSON.stringify(recent.slice(0, 10)));
  return wasmPath;
}

// ---------- Full Backup & Restore (Settings + Input Profiles + Game Profiles + Accounts + Saves) ----------

const BACKUP_LS_KEYS = [
  "cemu.settings",
  "cemu.titles",
  "cemu.profiles",
  "cemu.controllers",
  "cemu.hotkeys",
  "cemu.gfxpacks",
  "cemu.gameProfiles",
  "cemu.lang",
];

async function collectOpfsDirIntoZip(relDir, zipPrefix, entries) {
  let dir;
  try {
    dir = await getOpfsDir(relDir, false);
  } catch {
    return 0;
  }
  const files = await collectOpfsFiles(dir);
  let count = 0;
  for (const f of files) {
    entries.push({
      path: `${zipPrefix}/${f.path}`,
      bytes: new Uint8Array(await f.file.arrayBuffer()),
    });
    count++;
  }
  return count;
}

export async function exportFullBackupZip({ includeSaves = true } = {}) {
  const lsData = {};
  for (const k of BACKUP_LS_KEYS) {
    const v = localStorage.getItem(k);
    if (v !== null) lsData[k] = v;
  }

  const manifest = {
    format: "cemu-web-backup",
    version: 1,
    exportedAt: new Date().toISOString(),
    includeSaves: !!includeSaves,
    localStorage: lsData,
  };

  const entries = [
    {
      path: "cemu-web-backup.json",
      bytes: new TextEncoder().encode(JSON.stringify(manifest, null, 2)),
    },
  ];

  let opfsFiles = 0;
  opfsFiles += await collectOpfsDirIntoZip("cemu/gameProfiles", "opfs/cemu/gameProfiles", entries);
  opfsFiles += await collectOpfsDirIntoZip("cemu/mlc01/usr/save/system/act", "opfs/cemu/mlc01/usr/save/system/act", entries);

  let saveFiles = 0;
  if (includeSaves) {
    saveFiles += await collectOpfsDirIntoZip("cemu/mlc01/usr/save/00050000", "opfs/cemu/mlc01/usr/save/00050000", entries);
    saveFiles += await collectOpfsDirIntoZip("cemu/mlc01/usr/save/00050010", "opfs/cemu/mlc01/usr/save/00050010", entries);
  }

  const blob = makeZip(entries);
  return {
    blob,
    keyCount: Object.keys(lsData).length,
    opfsFiles: opfsFiles + saveFiles,
    saveFiles,
    totalBytes: blob.size,
  };
}

function isSafeBackupOpfsPath(rel) {
  if (!rel || rel.includes("..") || rel.includes("\\") || rel.startsWith("/")) return false;
  return (
    rel.startsWith("cemu/gameProfiles/") ||
    rel.startsWith("cemu/mlc01/usr/save/")
  );
}

export async function importFullBackupZip(arrayBuffer) {
  const entries = await unzipEntries(arrayBuffer);
  const metaEntry = entries.find((e) => e.path.replace(/^\/+/, "") === "cemu-web-backup.json");
  if (!metaEntry) {
    throw new Error("invalid_backup");
  }
  let manifest;
  try {
    manifest = JSON.parse(new TextDecoder().decode(metaEntry.bytes));
  } catch {
    throw new Error("invalid_backup");
  }
  if (!manifest || manifest.format !== "cemu-web-backup" || manifest.version !== 1) {
    throw new Error("invalid_backup");
  }

  let restoredKeys = 0;
  if (manifest.localStorage && typeof manifest.localStorage === "object") {
    for (const k of BACKUP_LS_KEYS) {
      if (typeof manifest.localStorage[k] === "string") {
        localStorage.setItem(k, manifest.localStorage[k]);
        restoredKeys++;
      }
    }
  }

  let restoredFiles = 0;
  for (const e of entries) {
    const clean = e.path.replace(/^\/+/, "");
    if (!clean.startsWith("opfs/")) continue;
    const rel = clean.slice("opfs/".length);
    if (!isSafeBackupOpfsPath(rel)) continue;
    await writeOpfsBytes(rel, e.bytes);
    restoredFiles++;
  }

  return { restoredKeys, restoredFiles, exportedAt: manifest.exportedAt || "" };
}
