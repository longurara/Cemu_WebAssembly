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

function patchMiiDataName(miiHex, miiName) {
  if (!miiHex || miiHex.length !== 192) return buildDefaultMiiData(miiName);
  const data = new Uint8Array(96);
  for (let i = 0; i < 96; i++) data[i] = parseInt(miiHex.slice(i * 2, i * 2 + 2), 16) || 0;
  const dv = new DataView(data.buffer);
  const s = (miiName || "default").slice(0, 10);
  for (let i = 0; i < 10; i++) dv.setUint16(0x1a + i * 2, i < s.length ? s.charCodeAt(i) : 0, true);
  // Zero trailing CRC bytes and recompute FFL CRC-16 at 0x5E..0x5F
  data[94] = 0;
  data[95] = 0;
  const crc = fflCrc16(data);
  data[94] = (crc >> 8) & 0xff;
  data[95] = crc & 0xff;
  return hexBytes(data);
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
  kv.MiiData = patchMiiDataName(kv.MiiData, acc.miiName);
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
  if (accounts.length === 0) {
    const def = {
      persistentId: "80000001", miiName: "default", birthYear: 1995, birthMonth: 1, birthDay: 1,
      gender: 1, email: "", country: 0x31, accountId: "", raw: {},
    };
    try { await writeOpfsText(`${ACT_BASE}/80000001/account.dat`, serializeAccountDat(def)); } catch {}
    accounts.unshift(def);
  }
  return accounts.sort((a, b) => a.persistentId.localeCompare(b.persistentId));
}

export async function createAccount(miiName, customPersistentId = null) {
  const list = await listAccounts();
  const used = new Set(list.map((a) => parseInt(a.persistentId, 16)));
  let nextId = 0x80000001;
  if (customPersistentId !== null && customPersistentId !== "") {
    const parsed = typeof customPersistentId === "number"
      ? customPersistentId
      : parseInt(String(customPersistentId).replace(/^0x/i, ""), 16);
    if (!Number.isFinite(parsed) || parsed < 0x80000001 || parsed > 0xffffffff) {
      throw new Error("Persistent ID must be in hex range 80000001..FFFFFFFF");
    }
    if (used.has(parsed >>> 0)) {
      throw new Error(`Account ${parsed.toString(16).padStart(8, "0")} already exists`);
    }
    nextId = parsed >>> 0;
  } else {
    while (used.has(nextId)) nextId++;
  }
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
  const list = await listAccounts();
  if (list.length <= 1) return false;
  return removeOpfsEntry(`${ACT_BASE}/${persistentId}`);
}

// ---------- Bundled Native Assets: 236 Default GameProfiles & 4 Shared Fonts ----------

const DEFAULT_PROFILES_VER_KEY = "cemu.defaultProfiles.ver";
const DEFAULT_PROFILES_VER = "cemu-2.6-v1";
const SHARED_FONT_FILES = ["CafeStd.ttf", "CafeKr.ttf", "CafeTw.ttf", "CafeCn.ttf"];

export async function ensureDefaultGameProfilesInstalled() {
  try {
    if (localStorage.getItem(DEFAULT_PROFILES_VER_KEY) === DEFAULT_PROFILES_VER) {
      const check = await readOpfsBytes("cemu/gameProfiles/default/00050000101c9400.ini");
      if (check && check.byteLength > 0) return { installed: 0, cached: true };
    }
    const r = await fetch("/assets/default-game-profiles.json");
    if (!r.ok) return { installed: 0, cached: false };
    const data = await r.json();
    const files = data?.files || {};
    const names = Object.keys(files);
    const dir = await getOpfsDir("cemu/gameProfiles/default", true);
    const enc = new TextEncoder();
    const BATCH = 24;
    for (let i = 0; i < names.length; i += BATCH) {
      await Promise.all(
        names.slice(i, i + BATCH).map(async (name) => {
          const fh = await dir.getFileHandle(name, { create: true });
          const w = await fh.createWritable();
          await w.write(enc.encode(files[name]));
          await w.close();
        })
      );
    }
    localStorage.setItem(DEFAULT_PROFILES_VER_KEY, DEFAULT_PROFILES_VER);
    return { installed: names.length, cached: false };
  } catch {
    return { installed: 0, cached: false };
  }
}

export async function ensureSharedFontsInstalled(onProgress = null) {
  try {
    const existing = await readOpfsBytes("cemu/resources/sharedFonts/CafeStd.ttf");
    if (existing && existing.byteLength > 100000) return { installed: 0, cached: true };
    const dir = await getOpfsDir("cemu/resources/sharedFonts", true);
    let installed = 0;
    for (let i = 0; i < SHARED_FONT_FILES.length; i++) {
      const name = SHARED_FONT_FILES[i];
      onProgress?.(`Downloading shared font ${name}...`, i, SHARED_FONT_FILES.length);
      const r = await fetch(`/assets/sharedFonts/${name}`);
      if (!r.ok) continue;
      const buf = new Uint8Array(await r.arrayBuffer());
      const fh = await dir.getFileHandle(name, { create: true });
      const w = await fh.createWritable();
      await w.write(buf);
      await w.close();
      installed++;
    }
    onProgress?.("", 0, 0);
    return { installed, cached: false };
  } catch {
    onProgress?.("", 0, 0);
    return { installed: 0, cached: false };
  }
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
    graphicsApi: "Default", // Default | WebGPU (Vulkan)
    accurateShaderMul: "true", // true | min | false
    controllerType: "", // "" = global default, or "gamepad"|"pro"|"classic"|"wiimote"
    controllerProfile: "", // "" = global default, or profile name (Controller 1)
    controllers: ["", "", "", "", "", "", "", ""], // Controller 1..8 overrides
  };
}

function parseGameProfileIniInto(text, out) {
  if (!text) return;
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
    else if (k === "graphics_api") out.graphicsApi = v;
    else if (k === "accurateshadermul") {
      const lv = v.toLowerCase();
      out.accurateShaderMul = lv === "min" ? "min" : (lv === "false" || lv === "0" ? "false" : "true");
    } else if (/^controller([1-8])$/.test(k)) {
      const idx = parseInt(k.slice(10), 10) - 1;
      out.controllers[idx] = v;
      if (idx === 0) out.controllerProfile = v;
    }
  }
}

export async function loadGameProfile(titleId) {
  const id = titleId.toLowerCase();
  const out = defaultGameProfile();
  const defText = await readOpfsText(`cemu/gameProfiles/default/${id}.ini`);
  parseGameProfileIniInto(defText, out);
  const userText = await readOpfsText(`cemu/gameProfiles/${id}.ini`);
  parseGameProfileIniInto(userText, out);
  const webAll = loadWebGameProfiles();
  if (webAll[id]) {
    Object.assign(out, webAll[id]);
    if (!Array.isArray(out.controllers) || out.controllers.length !== 8) {
      out.controllers = [out.controllerProfile || "", "", "", "", "", "", "", ""];
    }
  }
  return out;
}

export async function saveGameProfile(titleId, gp, gameName = "") {
  const id = titleId.toLowerCase();
  const ctrls = Array.isArray(gp.controllers) && gp.controllers.length === 8
    ? [...gp.controllers]
    : [gp.controllerProfile || "", "", "", "", "", "", "", ""];
  if (gp.controllerProfile !== undefined && !ctrls[0]) ctrls[0] = gp.controllerProfile;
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
  if (gp.graphicsApi && gp.graphicsApi !== "Default") lines.push(`graphics_api = ${gp.graphicsApi}`);
  lines.push(`accurateShaderMul = ${gp.accurateShaderMul === "false" ? "false" : gp.accurateShaderMul === "min" ? "min" : "true"}`);
  lines.push("");
  lines.push("[Controller]");
  for (let i = 0; i < 8; i++) {
    if (ctrls[i]) lines.push(`controller${i + 1} = ${ctrls[i]}`);
  }
  lines.push("");
  await writeOpfsText(`cemu/gameProfiles/${id}.ini`, lines.join("\n"));

  const webAll = loadWebGameProfiles();
  webAll[id] = {
    startWithPadView: !!gp.startWithPadView,
    cpuMode: gp.cpuMode || "Auto",
    graphicsApi: gp.graphicsApi || "Default",
    accurateShaderMul: gp.accurateShaderMul || "true",
    controllerType: gp.controllerType || "",
    controllerProfile: ctrls[0] || "",
    controllers: ctrls,
  };
  saveWebGameProfiles(webAll);
}

// ---------- Save Manager & Shader Cache Manager ----------

export async function listSaves() {
  const out = [];
  for (const high of ["00050000", "00050002", "00050010", "00050030"]) {
    let dir;
    try { dir = await getOpfsDir(`cemu/mlc01/usr/save/${high}`, false); } catch { continue; }
    for await (const [low, handle] of dir.entries()) {
      if (handle.kind !== "directory" || !/^[0-9a-f]{8}$/i.test(low)) continue;
      const files = await collectOpfsFiles(handle);
      const size = files.reduce((s, f) => s + f.size, 0);
      const accountIds = new Set();
      for (const f of files) {
        const m = f.path.match(/^user\/([0-9a-f]{8})\//i);
        if (m) accountIds.add(m[1].toLowerCase());
      }
      out.push({
        titleId: (high + low).toLowerCase(),
        high,
        low: low.toLowerCase(),
        fileCount: files.length,
        size,
        accounts: [...accountIds].sort(),
      });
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

export async function importSaveZip(titleId, buf, { targetAccountId = "" } = {}) {
  const id = titleId.toLowerCase();
  const high = id.slice(0, 8), low = id.slice(8, 16);
  const entries = await unzipEntries(buf);
  const normTarget = targetAccountId && /^[0-9a-f]{8}$/i.test(targetAccountId) ? targetAccountId.toLowerCase() : "";
  let count = 0;
  for (const e of entries) {
    let rel = e.path.replace(/^\/+/, "");
    const lowPrefix = low + "/";
    const fullPrefix = id + "/";
    if (rel.toLowerCase().startsWith(fullPrefix)) rel = rel.slice(fullPrefix.length);
    else if (rel.toLowerCase().startsWith(lowPrefix)) rel = rel.slice(lowPrefix.length);
    if (!rel) continue;
    if (normTarget) {
      rel = rel.replace(/^user\/[0-9a-f]{8}\//i, `user/${normTarget}/`);
    }
    await writeOpfsBytes(`cemu/mlc01/usr/save/${high}/${low}/${rel}`, e.bytes);
    count++;
  }
  return count;
}

export async function transferSaveBetweenAccounts(titleId, fromAccId, toAccId, { copy = false } = {}) {
  const id = titleId.toLowerCase();
  const high = id.slice(0, 8), low = id.slice(8, 16);
  const from = fromAccId.toLowerCase(), to = toAccId.toLowerCase();
  if (!from || !to || from === to) return 0;
  const srcRel = `cemu/mlc01/usr/save/${high}/${low}/user/${from}`;
  const dstRel = `cemu/mlc01/usr/save/${high}/${low}/user/${to}`;
  const srcDir = await getOpfsDir(srcRel, false);
  const files = await collectOpfsFiles(srcDir);
  if (!files.length) return 0;
  await removeOpfsEntry(dstRel);
  for (const f of files) {
    await writeOpfsBytes(`${dstRel}/${f.path}`, new Uint8Array(await f.file.arrayBuffer()));
  }
  if (!copy) await removeOpfsEntry(srcRel);
  return files.length;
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

export function stageNfcFile(name, arrayBuffer, { preserveExisting = true } = {}) {
  return _stageNfcFile(name, arrayBuffer, preserveExisting);
}

async function _stageNfcFile(name, arrayBuffer, preserveExisting) {
  const safe = (name || "amiibo.bin").replace(/[^a-zA-Z0-9._-]/g, "_");
  const rel = `cemu/nfc/${safe}`;
  const existing = preserveExisting ? await readOpfsBytes(rel) : null;
  if (!existing || existing.byteLength === 0) {
    await writeOpfsBytes(rel, new Uint8Array(arrayBuffer));
  }
  const wasmPath = `/opfs/${rel}`;
  const recent = getRecentNfc().filter((r) => r.wasmPath !== wasmPath);
  recent.unshift({ name: name || safe, wasmPath });
  localStorage.setItem(NFC_RECENT_KEY, JSON.stringify(recent.slice(0, 12)));
  return wasmPath;
}

export async function exportNfcFile(wasmPath) {
  if (!wasmPath || !wasmPath.startsWith("/opfs/")) return null;
  return readOpfsBytes(wasmPath.slice("/opfs/".length));
}

// ---------- keys.txt & Online Files Manager ----------

export async function readKeysTxt() {
  return (await readOpfsText("cemu/keys.txt")) || "";
}

export async function writeKeysTxt(text) {
  await writeOpfsText("cemu/keys.txt", text || "");
}

export const ONLINE_FILE_DEFS = [
  { key: "otp", label: "otp.bin (1024 B)", opfsPath: "cemu/otp.bin", expectedSize: 1024 },
  { key: "seeprom", label: "seeprom.bin (512 B)", opfsPath: "cemu/seeprom.bin", expectedSize: 512 },
  { key: "network_services", label: "network_services.xml", opfsPath: "cemu/network_services.xml", expectedSize: 0 },
  { key: "offlinedb", label: "OfflineDB.zar", opfsPath: "cemu/OfflineDB.zar", expectedSize: 0 },
  { key: "keys", label: "keys.txt (WUD/WUX keys)", opfsPath: "cemu/keys.txt", expectedSize: 0 },
];

export async function listOnlineFiles() {
  const out = [];
  for (const def of ONLINE_FILE_DEFS) {
    const b = await readOpfsBytes(def.opfsPath);
    out.push({
      ...def,
      present: !!(b && b.byteLength > 0),
      size: b ? b.byteLength : 0,
      validSize: !def.expectedSize || (b && b.byteLength === def.expectedSize),
    });
  }
  return out;
}

export async function writeOnlineFile(key, bytes) {
  const def = ONLINE_FILE_DEFS.find((d) => d.key === key);
  if (!def) throw new Error("Unknown online file key");
  await writeOpfsBytes(def.opfsPath, bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes));
}

export async function deleteOnlineFile(key) {
  const def = ONLINE_FILE_DEFS.find((d) => d.key === key);
  if (!def) return false;
  return removeOpfsEntry(def.opfsPath);
}

// ---------- Checksum / Integrity Verifier & Safe Title Installer ----------

export async function sha256Hex(bytes) {
  const digest = await crypto.subtle.digest("SHA-256", bytes);
  return Array.from(new Uint8Array(digest), (b) => b.toString(16).padStart(2, "0")).join("");
}

export async function verifyTitleIntegrity(gameEntry, onProgress = null) {
  const checks = [];
  const critical = ["meta/meta.xml", "code/app.xml", "code/cos.xml", "meta/iconTex.tga"];
  let okCount = 0;
  let totalBytes = 0;
  for (let i = 0; i < critical.length; i++) {
    const rel = critical[i];
    onProgress?.(rel, i, critical.length);
    const buf = await gameEntry.base.e.read(rel);
    if (buf && buf.byteLength > 0) {
      const hash = await sha256Hex(buf);
      checks.push({ path: rel, ok: true, size: buf.byteLength, sha256: hash });
      okCount++;
      totalBytes += buf.byteLength;
    } else {
      checks.push({ path: rel, ok: false, size: 0, sha256: "" });
    }
  }
  let rpxName = "";
  const cosBuf = await gameEntry.base.e.read("code/cos.xml");
  if (cosBuf) {
    const m = new TextDecoder().decode(cosBuf).match(/<argstr[^>]*>([^<]+)<\/argstr>/i);
    if (m) rpxName = m[1].trim();
  }
  if (rpxName) {
    const rpxRel = `code/${rpxName}`;
    onProgress?.(rpxRel, critical.length, critical.length + 1);
    const rpxBuf = await gameEntry.base.e.read(rpxRel);
    if (rpxBuf && rpxBuf.byteLength > 0) {
      const hash = await sha256Hex(rpxBuf);
      checks.push({ path: rpxRel, ok: true, size: rpxBuf.byteLength, sha256: hash });
      okCount++;
      totalBytes += rpxBuf.byteLength;
    } else {
      checks.push({ path: rpxRel, ok: false, size: 0, sha256: "" });
    }
  }
  onProgress?.("", 1, 1);
  return {
    passed: checks.filter((c) => c.path !== "meta/iconTex.tga").every((c) => c.ok),
    okCount,
    totalChecks: checks.length,
    totalBytes,
    checks,
  };
}

export async function installTitleToMlc(files, { onProgress = null, overwrite = true } = {}) {
  // Detect meta/meta.xml and code/app.xml to classify Base/Update/DLC
  const findRel = (suffix) => files.find((f) => f.path.toLowerCase().endsWith(suffix));
  const metaFile = findRel("meta/meta.xml");
  const appFile = findRel("code/app.xml");
  let titleId = "";
  const parseId = async (f) => {
    if (!f) return "";
    const r = await (await f.open()).getReader();
    const chunks = [];
    while (true) {
      const { value, done } = await r.read();
      if (done) break;
      chunks.push(value);
    }
    const merged = new Uint8Array(chunks.reduce((a, c) => a + c.byteLength, 0));
    let off = 0;
    for (const c of chunks) { merged.set(c, off); off += c.byteLength; }
    const txt = new TextDecoder().decode(merged);
    const m = txt.match(/<title_id[^>]*>\s*([0-9a-f]{16})\s*<\/title_id>/i);
    return m ? m[1].toLowerCase() : "";
  };
  titleId = (await parseId(appFile)) || (await parseId(metaFile));
  if (!titleId || titleId.length !== 16) throw new Error("Missing meta/meta.xml or code/app.xml with valid title_id");
  const high = titleId.slice(0, 8), low = titleId.slice(8, 16);
  const targetRel = `cemu/mlc01/usr/title/${high}/${low}`;
  const backupRel = `cemu/mlc01/usr/title/${high}/${low}.__backup`;
  // Check conflict
  let hasExisting = false;
  try { await getOpfsDir(targetRel, false); hasExisting = true; } catch {}
  if (hasExisting && !overwrite) {
    return { conflict: true, titleId, targetRel };
  }
  // Strip common top folder prefix before code/content/meta
  const rootPrefix = metaFile ? metaFile.path.slice(0, metaFile.path.toLowerCase().lastIndexOf("meta/meta.xml")) : "";
  let backupFiles = [];
  if (hasExisting) {
    try {
      const oldDir = await getOpfsDir(targetRel, false);
      backupFiles = await collectOpfsFiles(oldDir);
      for (const bf of backupFiles) {
        await writeOpfsBytes(`${backupRel}/${bf.path}`, new Uint8Array(await bf.file.arrayBuffer()));
      }
      await removeOpfsEntry(targetRel);
    } catch {}
  }
  const totalBytes = files.reduce((s, f) => s + (f.size || 0), 0);
  let doneBytes = 0;
  try {
    for (const f of files) {
      let rel = f.path;
      if (rootPrefix && rel.startsWith(rootPrefix)) rel = rel.slice(rootPrefix.length);
      rel = rel.replace(/^\/+/, "");
      if (!rel || rel.includes("..")) continue;
      const parts = `${targetRel}/${rel}`.split("/").filter(Boolean);
      const dir = await getOpfsDir(parts.slice(0, -1).join("/"), true);
      const fh = await dir.getFileHandle(parts[parts.length - 1], { create: true });
      const w = await fh.createWritable();
      const reader = (await f.open()).getReader();
      while (true) {
        const { value, done } = await reader.read();
        if (done) break;
        await w.write(value);
        doneBytes += value.byteLength;
        onProgress?.(doneBytes, totalBytes, rel);
      }
      await w.close();
    }
    if (hasExisting) await removeOpfsEntry(backupRel);
    return { conflict: false, installed: true, titleId, targetRel, fileCount: files.length, totalBytes };
  } catch (err) {
    // Rollback from backup
    await removeOpfsEntry(targetRel);
    if (hasExisting && backupFiles.length) {
      try {
        const bkDir = await getOpfsDir(backupRel, false);
        for (const bf of await collectOpfsFiles(bkDir)) {
          await writeOpfsBytes(`${targetRel}/${bf.path}`, new Uint8Array(await bf.file.arrayBuffer()));
        }
        await removeOpfsEntry(backupRel);
      } catch {}
    }
    throw err;
  }
}

// ---------- Full Backup & Restore (Settings + Input Profiles + Game Profiles + Accounts + Saves + NFC + Online) ----------

const BACKUP_LS_KEYS = [
  "cemu.settings",
  "cemu.titles",
  "cemu.profiles",
  "cemu.controllers",
  "cemu.hotkeys",
  "cemu.gfxpacks",
  "cemu.gameProfiles",
  "cemu.gameProfiles.web",
  "cemu.lang",
  "cemu.nfc.recent",
  "cemu.padRect",
  "cemu.cols",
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
  opfsFiles += await collectOpfsDirIntoZip("cemu/nfc", "opfs/cemu/nfc", entries);
  opfsFiles += await collectOpfsDirIntoZip("cemu/memorySearcher", "opfs/cemu/memorySearcher", entries);
  for (const def of ONLINE_FILE_DEFS) {
    const b = await readOpfsBytes(def.opfsPath);
    if (b && b.byteLength) {
      entries.push({ path: `opfs/${def.opfsPath}`, bytes: b });
      opfsFiles++;
    }
  }

  let saveFiles = 0;
  if (includeSaves) {
    for (const hi of ["00050000", "00050002", "00050010", "00050030"]) {
      saveFiles += await collectOpfsDirIntoZip(`cemu/mlc01/usr/save/${hi}`, `opfs/cemu/mlc01/usr/save/${hi}`, entries);
    }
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
    rel.startsWith("cemu/mlc01/usr/save/") ||
    rel.startsWith("cemu/nfc/") ||
    rel.startsWith("cemu/memorySearcher/") ||
    ONLINE_FILE_DEFS.some((d) => d.opfsPath === rel)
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
