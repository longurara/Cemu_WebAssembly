// Cemu Web page: imports game folders into the origin private file system (OPFS) and runs the
// emulator. The wasm side mounts OPFS at /opfs via WasmFS, so /opfs/games/<folder>/... is visible
// to Cemu with synchronous reads from its worker threads.
const $ = (id) => document.getElementById(id);
const logEl = $("log");
const LOG_MAX = 400;
let logLines = [];

// warnings/errors are also kept separately (the visible log is trimmed), see window.cemuErrors
window.cemuErrors = [];
function log(msg) {
  if (typeof msg === "string" && /error|dummy|skipping|failed|invalid|readback|streamout range|small RT|pipeline|out of range/i.test(msg) && window.cemuErrors.length < 2000)
    window.cemuErrors.push(msg);
  if (typeof msg === "string" && msg.startsWith("[trace]")) {
    (window.cemuTrace = window.cemuTrace || []).push(msg);
    return;
  }
  logLines.push(msg);
  if (logLines.length > LOG_MAX) logLines = logLines.slice(-LOG_MAX);
  logEl.textContent = logLines.join("\n");
  logEl.scrollTop = logEl.scrollHeight;
}

async function opfsRoot() {
  return navigator.storage.getDirectory();
}

async function getDir(parent, name, create = true) {
  return parent.getDirectoryHandle(name, { create });
}

// ---------- import ----------

function setProgress(done, total, text) {
  const p = $("progress");
  p.hidden = total === 0;
  p.max = total || 1;
  p.value = done;
  $("importStatus").textContent = text || "";
}

async function fileExistsWithSize(dir, name, size) {
  try {
    const fh = await dir.getFileHandle(name);
    const f = await fh.getFile();
    return f.size === size;
  } catch {
    return false;
  }
}

async function writeStreamToOPFS(dir, name, stream) {
  const fh = await dir.getFileHandle(name, { create: true });
  const w = await fh.createWritable();
  await stream.pipeTo(w);
}

// collect files of a picked directory: [{path, size, file()}]
async function collectPicked(dirHandle, prefix = "", out = []) {
  for await (const [name, h] of dirHandle.entries()) {
    if (h.kind === "directory") await collectPicked(h, prefix + name + "/", out);
    else {
      const f = await h.getFile();
      out.push({ path: prefix + name, size: f.size, open: async () => f.stream() });
    }
  }
  return out;
}

async function importFiles(groupName, files) {
  const games = await getDir(await opfsRoot(), "games");
  const group = await getDir(games, groupName);
  const total = files.reduce((a, f) => a + f.size, 0);
  let done = 0;
  const t0 = performance.now();
  for (const f of files) {
    const parts = f.path.split("/");
    let dir = group;
    for (const p of parts.slice(0, -1)) dir = await getDir(dir, p);
    const name = parts[parts.length - 1];
    if (!(await fileExistsWithSize(dir, name, f.size))) {
      await writeStreamToOPFS(dir, name, await f.open());
    }
    done += f.size;
    const mbps = done / 1e6 / ((performance.now() - t0) / 1000);
    setProgress(done, total, `${(done / 1e9).toFixed(2)} / ${(total / 1e9).toFixed(2)} GB  (${mbps.toFixed(0)} MB/s)  ${f.path}`);
  }
  setProgress(0, 0, `Đã nạp "${groupName}" (${(total / 1e9).toFixed(2)} GB)`);
  await refreshGames();
}

$("importBtn").onclick = async () => {
  if (!window.showDirectoryPicker) {
    alert("Trình duyệt không hỗ trợ chọn thư mục (cần Chrome/Edge).");
    return;
  }
  const handle = await window.showDirectoryPicker({ mode: "read" });
  const files = await collectPicked(handle);
  log(`import ${handle.name}: ${files.length} files`);
  await importFiles(handle.name, files);
};

async function devListing() {
  try {
    const r = await fetch("/rom/?list");
    if (!r.ok) return null;
    const j = await r.json();
    return j.files.length ? j : null;
  } catch {
    return null;
  }
}

// list base games of an HTTP game source (dev server or service worker) and offer to run them
async function showHttpGames(baseUrl) {
  const j = await (await fetch(baseUrl + "/?list")).json();
  const titles = new Set();
  for (const f of j.files) {
    const m = f.path.match(/^([^/]+)\/code\//);
    if (m && !/\[(Update|DLC)\]/i.test(m[1])) titles.add(m[1]);
  }
  const ul = $("games");
  for (const t of titles) {
    const li = document.createElement("li");
    const b = document.createElement("button");
    b.textContent = "Chạy";
    b.onclick = () => startEmulator(`/game/${t}`, baseUrl);
    li.append(b, " ", t, " (trực tiếp)");
    ul.append(li);
  }
}

$("importDevBtn").onclick = async () => {
  const j = await devListing();
  if (!j) return;
  const files = j.files.map((f) => ({
    path: f.path,
    size: f.size,
    open: async () => (await fetch("/rom/" + f.path.split("/").map(encodeURIComponent).join("/"))).body,
  }));
  log(`import (dev) ${j.name}: ${files.length} files`);
  await importFiles(j.name, files);
};

// ---------- game list ----------

async function refreshGames() {
  const ul = $("games");
  ul.innerHTML = "";
  let games;
  try {
    games = await getDir(await opfsRoot(), "games", false);
  } catch {
    return;
  }
  for await (const [groupName, group] of games.entries()) {
    if (group.kind !== "directory") continue;
    for await (const [titleName, title] of group.entries()) {
      if (title.kind !== "directory") continue;
      let hasCode = false;
      try {
        await title.getDirectoryHandle("code");
        hasCode = true;
      } catch {}
      if (!hasCode) continue;
      // only offer base games ([Game] or title id 00050000...)
      if (/\[(Update|DLC)\]/i.test(titleName)) continue;
      const li = document.createElement("li");
      const b = document.createElement("button");
      b.textContent = "Chạy";
      b.onclick = () => startEmulator(`/opfs/games/${groupName}/${titleName}`);
      li.append(b, " ", titleName);
      ul.append(li);
    }
  }
}

// ---------- emulator ----------

let started = false;

function handleOutput(line) {
  const m = line.match(/frames\/s: (\d+)\s+total frames: (\d+)\s+draws: (\d+)\s+guest MHz: ([\d.]+)/);
  if (m) {
    $("stats").textContent = `FPS ${m[1]}  |  khung hình ${m[2]}  |  draw calls ${m[3]}  |  CPU khách ${m[4]} MHz`;
    window.cemuStats = { fps: +m[1], frames: +m[2], draws: +m[3], mhz: +m[4] };
    return;
  }
  log(line);
}

async function startEmulator(path, gameUrl) {
  if (started) return;
  started = true;
  log(`start ${path}`);
  const module = await CemuModule({
    locateFile: (p) => "/build/" + p,
    print: handleOutput,
    printErr: handleOutput,
    canvas: $("canvas"),
    preRun: [(m) => {
      m.ENV.CEMU_USER_DIR = "/opfs/cemu";
      if (gameUrl) m.ENV.CEMU_GAME_URL = gameUrl;
      if (navigator.gpu && !new URLSearchParams(location.search).has("nogpu")) m.ENV.CEMU_WEB_CANVAS = "1";
      {
        const q = new URLSearchParams(location.search);
        if (q.has("rtstats") || q.has("showfmt")) m.ENV.CEMU_WEB_RTSTATS = "1";
        if (q.has("showfmt")) m.ENV.CEMU_WEB_SHOWFMT = q.get("showfmt");
        if (q.has("showw")) m.ENV.CEMU_WEB_SHOWW = q.get("showw");
      }
    }],
  });
  window.cemu = module;
  // keyboard -> emulated GamePad (mapping in controller0.xml)
  const gameKeys = new Set([88, 90, 83, 65, 81, 69, 49, 51, 13, 8, 84, 71, 70, 72, 37, 38, 39, 40, 73, 74, 75, 76]);
  const onKey = (down) => (e) => {
    if (e.target instanceof HTMLInputElement) return;
    module._cemu_web_set_key(e.keyCode, down ? 1 : 0);
    if (gameKeys.has(e.keyCode)) e.preventDefault();
  };
  window.addEventListener("keydown", onKey(true));
  window.addEventListener("keyup", onKey(false));
  window.addEventListener("blur", () => gameKeys.forEach((k) => module._cemu_web_set_key(k, 0)));
  module.callMain([path]);
}

// ---------- init ----------

(async () => {
  if (!crossOriginIsolated) log("CẢNH BÁO: trang không cross-origin isolated, wasm threads sẽ không chạy");
  if (!navigator.gpu) log("Ghi chú: trình duyệt không có WebGPU");
  await refreshGames();
  if (await devListing()) await showHttpGames("/rom");
  const q = new URLSearchParams(location.search);
  if (q.get("autostart")) startEmulator(q.get("autostart"), q.get("gameurl") || "/rom");
})();
