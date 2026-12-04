// Cemu Web page: Cemu-like main window (game list, menus, settings), emulator launch, audio.
// The wasm side mounts OPFS at /opfs via WasmFS, so /opfs/games/<group>/<title>/... is visible to
// Cemu with synchronous reads from its worker threads.
import { CemuAudioOutput } from "./audio.js";
import { buildLibrary, collectPicked, importFiles, regionName } from "./library.js";

const $ = (id) => document.getElementById(id);
const query = new URLSearchParams(location.search);

// ---------- settings ----------

const DEFAULTS = {
  theme: "dark",
  view: "list",
  sortKey: "name",
  sortDesc: false,
  httpSource: true,
  confirmStop: true,
  renderer: "webgpu",
  scaling: "contain",
  filter: "smooth",
  overlayPos: "off",
  ovFps: true,
  ovDraws: false,
  ovCpu: true,
  ovJit: false,
  ovAudio: false,
  notify: true,
  jit: true,
};
const settings = { ...DEFAULTS, ...JSON.parse(localStorage.getItem("cemu.settings") || "{}") };
// migrate the old per-key flags
if (localStorage.getItem("cemu.nojit") === "1") settings.jit = false;
if (localStorage.getItem("cemu.perfOverlay") === "1" && settings.overlayPos === "off") settings.overlayPos = "tl";

function saveSettings() {
  localStorage.setItem("cemu.settings", JSON.stringify(settings));
}

// per-title data: favorite, custom name, play time, last played
const titleData = JSON.parse(localStorage.getItem("cemu.titles") || "{}");
function tdata(titleId) {
  if (!titleData[titleId]) {
    titleData[titleId] = { fav: false, name: "", playMin: 0, last: +localStorage.getItem("cemu.lastPlayed." + titleId) || 0 };
  }
  return titleData[titleId];
}
function saveTitleData() {
  localStorage.setItem("cemu.titles", JSON.stringify(titleData));
}

function applyTheme() {
  let t = settings.theme;
  if (t === "system") t = matchMedia("(prefers-color-scheme: light)").matches ? "light" : "dark";
  document.documentElement.dataset.theme = t;
}
matchMedia("(prefers-color-scheme: light)").addEventListener("change", applyTheme);

// ---------- log ----------

const LOG_MAX = 600;
window.cemuErrors = [];
window.cemuLogLines = [];
let logDirty = false;

function log(msg) {
  if (typeof msg !== "string") msg = String(msg);
  if (/error|dummy|skipping|failed|invalid|readback|streamout range|small RT|pipeline|out of range/i.test(msg) && window.cemuErrors.length < 2000)
    window.cemuErrors.push(msg);
  if (msg.startsWith("[trace]")) {
    (window.cemuTrace = window.cemuTrace || []).push(msg);
    return;
  }
  const lines = window.cemuLogLines;
  lines.push(msg);
  if (lines.length > LOG_MAX) lines.splice(0, lines.length - LOG_MAX);
  if (!logDirty) {
    logDirty = true;
    requestAnimationFrame(flushLog);
  }
}

function flushLog() {
  logDirty = false;
  if ($("logDrawer").hidden) return;
  const el = $("log");
  const atBottom = el.scrollTop + el.clientHeight >= el.scrollHeight - 20;
  el.textContent = window.cemuLogLines.join("\n");
  if (atBottom) el.scrollTop = el.scrollHeight;
}

function setStatus(text) {
  $("status").textContent = text;
}

// ---------- game list ----------

let library = [];
let selectedKey = null;

const displayName = (g) => tdata(g.titleId).name || g.metaName;

function playTimeText(min) {
  if (!min) return "Chưa chơi";
  if (min < 60) return `${min} phút`;
  return `${Math.floor(min / 60)} giờ ${min % 60} phút`;
}

function lastPlayedText(t) {
  if (!t) return "Chưa bao giờ";
  const days = Math.floor((Date.now() - t) / 86400000);
  if (days === 0) return "Hôm nay";
  if (days === 1) return "Hôm qua";
  return new Date(t).toLocaleDateString("vi-VN");
}

function sortedFiltered() {
  const filter = $("search").value.trim().toLowerCase();
  const list = library.filter((g) => !filter || displayName(g).toLowerCase().includes(filter) || g.titleId.includes(filter));
  const key = {
    name: (g) => displayName(g).toLowerCase(),
    version: (g) => g.version,
    dlc: (g) => (g.dlc ? 1 : 0),
    played: (g) => tdata(g.titleId).playMin,
    last: (g) => tdata(g.titleId).last,
    region: (g) => regionName(g.base.meta.region),
    titleId: (g) => g.titleId,
  }[settings.sortKey] || ((g) => displayName(g));
  const dir = settings.sortDesc ? -1 : 1;
  return list.sort((a, b) => {
    const fa = tdata(a.titleId).fav, fb = tdata(b.titleId).fav;
    if (fa !== fb) return fa ? -1 : 1; // favorites on top, like Cemu
    const ka = key(a), kb = key(b);
    return (ka < kb ? -1 : ka > kb ? 1 : 0) * dir;
  });
}

function iconEl(g, cls = "") {
  if (g.icon) {
    const img = document.createElement("img");
    img.src = g.icon;
    img.alt = "";
    if (cls) img.className = cls;
    return img;
  }
  const d = document.createElement("div");
  d.className = "noicon";
  return d;
}

function bindItem(el, g) {
  el.dataset.key = g.key;
  el.onclick = () => select(g.key);
  el.ondblclick = () => launchGame(g);
  el.oncontextmenu = (e) => {
    e.preventDefault();
    select(g.key);
    openContextMenu(g, e.clientX, e.clientY);
  };
}

function renderLibrary() {
  const list = sortedFiltered();
  const tbody = $("games");
  tbody.innerHTML = "";
  const grid = $("iconGrid");
  grid.innerHTML = "";
  const iconView = settings.view === "icons";
  $("listWrap").hidden = iconView;
  grid.hidden = !iconView;
  document.querySelectorAll(".game-list th[data-sort]").forEach((th) => {
    th.classList.toggle("sorted", th.dataset.sort === settings.sortKey);
    th.classList.toggle("desc", th.dataset.sort === settings.sortKey && settings.sortDesc);
  });

  for (const g of list) {
    const td = tdata(g.titleId);
    if (iconView) {
      const cell = document.createElement("div");
      cell.className = "icon-cell" + (g.key === selectedKey ? " selected" : "");
      const name = document.createElement("span");
      name.textContent = (td.fav ? "★ " : "") + displayName(g);
      cell.append(iconEl(g), name);
      bindItem(cell, g);
      grid.append(cell);
      continue;
    }
    const tr = document.createElement("tr");
    if (g.key === selectedKey) tr.classList.add("selected");
    const cells = [
      "",
      "",
      g.update ? `${g.version}` : `${g.version}`,
      g.dlc ? "có" : "",
      playTimeText(td.playMin),
      lastPlayedText(td.last),
      regionName(g.base.meta.region),
      g.titleId.toUpperCase(),
      "",
    ];
    for (const c of cells) {
      const cell = document.createElement("td");
      cell.textContent = c;
      tr.append(cell);
    }
    tr.children[0].className = "icon";
    tr.children[0].append(iconEl(g));
    const nameCell = tr.children[1];
    if (td.fav) {
      const star = document.createElement("span");
      star.className = "fav";
      star.textContent = "★";
      nameCell.append(star);
    }
    const nm = document.createElement("span");
    nm.className = "game-name";
    nm.textContent = displayName(g);
    nameCell.append(nm);
    if (g.source === "http") {
      const src = document.createElement("span");
      src.className = "src";
      src.textContent = "(máy chủ)";
      nameCell.append(src);
    }
    bindItem(tr, g);
    tbody.append(tr);
  }
  $("emptyState").hidden = library.length > 0;
  renderRecent();
  setStatus(library.length ? `${library.length} game` : "Không có game");
}

function select(key) {
  selectedKey = key;
  document.querySelectorAll("[data-key].selected").forEach((r) => r.classList.remove("selected"));
  document.querySelectorAll(`[data-key="${CSS.escape(key)}"]`).forEach((r) => {
    r.classList.add("selected");
    r.scrollIntoView({ block: "nearest" });
  });
}

function renderRecent() {
  const menu = $("recentMenu");
  menu.innerHTML = "";
  library
    .filter((g) => tdata(g.titleId).last)
    .sort((a, b) => tdata(b.titleId).last - tdata(a.titleId).last)
    .slice(0, 8)
    .forEach((g) => {
      const b = document.createElement("button");
      b.className = "needs-idle";
      b.textContent = displayName(g);
      b.onclick = () => launchGame(g);
      b.disabled = !!running;
      menu.append(b);
    });
}

async function refreshGames() {
  if (running) return;
  setStatus("Đang quét game…");
  try {
    library = await buildLibrary({ httpBase: query.get("gameurl") || "/rom", includeHttp: settings.httpSource });
  } catch (e) {
    log("lỗi khi quét game: " + e);
    library = [];
  }
  renderLibrary();
}

document.querySelectorAll(".game-list th[data-sort]").forEach((th) => {
  th.onclick = () => {
    if (settings.sortKey === th.dataset.sort) settings.sortDesc = !settings.sortDesc;
    else {
      settings.sortKey = th.dataset.sort;
      settings.sortDesc = false;
    }
    saveSettings();
    renderLibrary();
  };
});
$("search").addEventListener("input", renderLibrary);

// ---------- context menu ----------

let ctxGame = null;

function openContextMenu(g, x, y) {
  ctxGame = g;
  const m = $("ctxMenu");
  $("ctxFav").textContent = tdata(g.titleId).fav ? "✓" : "";
  $("ctxRemove").disabled = g.source !== "opfs";
  m.hidden = false;
  const r = m.getBoundingClientRect();
  m.style.left = Math.min(x, innerWidth - r.width - 4) + "px";
  m.style.top = Math.min(y, innerHeight - r.height - 4) + "px";
}

$("ctxMenu").addEventListener("click", async (e) => {
  const b = e.target.closest("[data-ctx]");
  if (!b || b.disabled || !ctxGame) return;
  const g = ctxGame;
  const td = tdata(g.titleId);
  $("ctxMenu").hidden = true;
  switch (b.dataset.ctx) {
    case "start":
      launchGame(g);
      break;
    case "favorite":
      td.fav = !td.fav;
      saveTitleData();
      renderLibrary();
      break;
    case "rename": {
      const n = prompt("Tên hiển thị (để trống = tên gốc):", displayName(g));
      if (n !== null) {
        td.name = n.trim() === g.metaName ? "" : n.trim();
        saveTitleData();
        renderLibrary();
      }
      break;
    }
    case "copyid":
      navigator.clipboard.writeText(g.titleId.toUpperCase());
      setStatus("Đã sao chép Title ID");
      break;
    case "resetTime":
      td.playMin = 0;
      saveTitleData();
      renderLibrary();
      break;
    case "remove": {
      const parts = [g.base, g.update, g.dlc].filter((p) => p && p.e.source === "opfs");
      if (!confirm(`Xóa vĩnh viễn "${displayName(g)}" (${parts.length} thư mục: game/cập nhật/DLC) khỏi bộ nhớ trình duyệt?\nKhông thể hoàn tác; bạn sẽ phải nạp lại từ thư mục gốc.`)) break;
      for (const p of parts) await p.e.remove();
      setStatus(`Đã xóa "${displayName(g)}"`);
      await refreshGames();
      break;
    }
    case "refresh":
      refreshGames();
      break;
  }
});

// ---------- import ----------

function setProgress(done, total, text) {
  $("importBox").hidden = total === 0 && !text;
  const p = $("progress");
  p.hidden = total === 0;
  p.max = total || 1;
  p.value = done;
  $("importStatus").textContent = text || "";
}

async function importFolder() {
  if (running) return;
  if (!window.showDirectoryPicker) {
    showDialog("Không hỗ trợ", "<p>Trình duyệt không hỗ trợ chọn thư mục. Hãy dùng Chrome hoặc Edge bản mới.</p>");
    return;
  }
  let handle;
  try {
    handle = await window.showDirectoryPicker({ mode: "read" });
  } catch {
    return; // cancelled
  }
  setProgress(0, 0, "Đang đọc thư mục…");
  const files = await collectPicked(handle);
  log(`import ${handle.name}: ${files.length} files`);
  const total = await importFiles(handle.name, files, (done, all, mbps, path) =>
    setProgress(done, all, `Đang nạp ${(done / 1e9).toFixed(2)} / ${(all / 1e9).toFixed(2)} GB (${mbps.toFixed(0)} MB/s) — ${path}`)
  );
  setProgress(0, 0, "");
  setStatus(`Đã nạp "${handle.name}" (${(total / 1e9).toFixed(2)} GB)`);
  await refreshGames();
}

// ---------- emulator ----------

let module = null;
let running = null;
let audio = null;
const gameKeys = new Set([88, 90, 83, 65, 81, 69, 49, 51, 13, 8, 84, 71, 70, 72, 37, 38, 39, 40, 73, 74, 75, 76]);
const perf = { fps: 0, frames: 0, draws: 0, mhz: 0, jit: "", shaders: 0, booted: false };

function handleOutput(line) {
  let m = line.match(/frames\/s: (\d+)\s+total frames: (\d+)\s+draws: (\d+)\s+guest MHz: ([\d.]+)/);
  if (m) {
    const draws = +m[3];
    Object.assign(perf, { fps: +m[1], frames: +m[2], drawsPerSec: draws - perf.draws, draws, mhz: +m[4] });
    window.cemuStats = { fps: perf.fps, frames: perf.frames, draws: perf.draws, mhz: perf.mhz };
    updatePerf();
    return;
  }
  m = line.match(/jit funcs: (\d+) in (\d+) modules \((\d+) KB, (\d+) failed\)/);
  if (m) {
    perf.jit = `${m[1]} hàm, ${(m[3] / 1024).toFixed(1)} MB`;
    return;
  }
  if (line.startsWith("[Cemu] fiber switches/s")) return;
  m = line.match(/shaders \d+ \((\d+) new\)/);
  if (m && +m[1] > 0) {
    perf.shaders += +m[1];
    if (!perf.booted) notify("shaders", `Đang biên dịch shader… ${perf.shaders}`);
  }
  log(line);
}

// Cemu-style bottom-left notifications
const notes = new Map();
function notify(id, text, { icon = null, ttl = 0 } = {}) {
  if (!settings.notify) return;
  let n = notes.get(id);
  if (!n) {
    n = document.createElement("div");
    $("notifyOverlay").append(n);
    notes.set(id, n);
  }
  n.classList.remove("fade");
  n.textContent = "";
  if (icon) {
    const img = document.createElement("img");
    img.src = icon;
    n.append(img);
  }
  n.append(text);
  clearTimeout(n.timer);
  if (ttl) n.timer = setTimeout(() => dismissNote(id), ttl);
}
function dismissNote(id) {
  const n = notes.get(id);
  if (!n) return;
  n.classList.add("fade");
  notes.delete(id);
  setTimeout(() => n.remove(), 600);
}

function updatePerf() {
  if (!running) return;
  if (!perf.booted && perf.draws > 0 && perf.fps > 0) {
    perf.booted = true;
    dismissNote("boot");
    if (perf.shaders) notify("shaders", `Đã biên dịch ${perf.shaders} shader`, { ttl: 3000 });
    else dismissNote("shaders");
  }
  const fps = $("fpsLabel");
  fps.textContent = `FPS: ${perf.fps}`;
  fps.className = "sb-field " + (perf.fps >= 50 ? "good" : perf.fps >= 25 || !perf.booted ? "" : "warn");
  $("cpuLabel").textContent = `CPU: ${perf.mhz.toFixed(0)} MHz`;
  renderOverlay();
  updateAudioLabel();
}

function renderOverlay() {
  const ov = $("perfOverlay");
  ov.hidden = !running || settings.overlayPos === "off";
  if (ov.hidden) return;
  ov.className = "perf-overlay " + settings.overlayPos;
  const lines = [];
  if (settings.ovFps) lines.push(`FPS: ${perf.fps}`);
  if (settings.ovDraws) lines.push(`Draw calls/giây: ${perf.drawsPerSec || 0}`);
  if (settings.ovCpu) lines.push(`CPU: ${perf.mhz.toFixed(0)} MHz`);
  if (settings.ovJit) lines.push(`JIT: ${settings.jit ? perf.jit || "…" : "tắt"}`);
  if (settings.ovAudio) lines.push(`Âm thanh: ${audioStateText()}`);
  ov.textContent = lines.join("\n");
  ov.hidden = lines.length === 0;
}

function applyStageSettings() {
  $("stage").classList.toggle("fill", settings.scaling === "fill");
  $("stage").classList.toggle("pixelated", settings.filter === "pixelated");
}

async function launchGame(g) {
  if (running) return;
  const td = tdata(g.titleId);
  td.last = Date.now();
  saveTitleData();
  await startEmulator(g.base.e.launchPath, g.base.e.gameUrl, { name: displayName(g), icon: g.icon, titleId: g.titleId });
}

async function startEmulator(path, gameUrl, info = {}) {
  if (running) return;
  running = { path, ...info };
  ensureAudio(); // the click/key that started the game is a user gesture
  log(`start ${path}`);
  $("libraryView").hidden = true;
  $("gameView").hidden = false;
  const name = info.name || decodeURIComponent(path.split("/").pop());
  $("titleInfo").textContent = name;
  document.title = `${name} — Cemu Web`;
  $("fpsLabel").hidden = false;
  $("cpuLabel").hidden = false;
  applyStageSettings();
  updateMenus();
  setStatus("Đang chạy");
  notify("boot", `Đang khởi động ${name}…`, { icon: info.icon });

  // play time, counted per minute like Cemu's "You've played"
  if (info.titleId) {
    setInterval(() => {
      if (document.visibilityState !== "visible" && perf.fps === 0) return;
      tdata(info.titleId).playMin++;
      saveTitleData();
    }, 60000);
  }

  module = await CemuModule({
    locateFile: (p) => "/build/" + p,
    print: handleOutput,
    printErr: handleOutput,
    canvas: $("canvas"),
    preRun: [(m) => {
      m.ENV.CEMU_USER_DIR = "/opfs/cemu";
      if (gameUrl) m.ENV.CEMU_GAME_URL = gameUrl;
      if (navigator.gpu && settings.renderer === "webgpu" && !query.has("nogpu")) m.ENV.CEMU_WEB_CANVAS = "1";
      if (!settings.jit || query.has("nojit")) m.ENV.CEMU_NOJIT = "1";
      if (query.has("rtstats") || query.has("showfmt")) m.ENV.CEMU_WEB_RTSTATS = "1";
      if (query.has("showfmt")) m.ENV.CEMU_WEB_SHOWFMT = query.get("showfmt");
      if (query.has("showw")) m.ENV.CEMU_WEB_SHOWW = query.get("showw");
    }],
  });
  window.cemu = module;
  if (audio) audio.module = module;
  window.addEventListener("blur", () => gameKeys.forEach((k) => module._cemu_web_set_key(k, 0)));
  module.callMain([path]);
}

function stopEmulator() {
  if (!running) return;
  if (settings.confirmStop && !confirm("Dừng emulator và quay lại danh sách game?")) return;
  location.assign(location.pathname); // wasm threads cannot be torn down cleanly; reload the page
}

// ---------- keyboard ----------

function onGameKey(down, e) {
  if (e.target instanceof HTMLInputElement || e.target instanceof HTMLSelectElement) return;
  if (down) ensureAudio();
  if (!module) return;
  module._cemu_web_set_key(e.keyCode, down ? 1 : 0);
  if (gameKeys.has(e.keyCode)) e.preventDefault();
}

window.addEventListener("keydown", (e) => {
  if (document.querySelector("dialog[open]")) return;
  if (e.key === "Escape") {
    closeMenus();
    $("ctxMenu").hidden = true;
  }
  if (e.key === "F8") return e.preventDefault(), toggleLog();
  if ((e.key === "F11" || (e.key === "Enter" && e.altKey)) && running) return e.preventDefault(), toggleFullscreen();
  if (e.key === "F5") return e.preventDefault(), refreshGames();
  if (e.ctrlKey && e.key.toLowerCase() === "o") return e.preventDefault(), importFolder();
  if (!running && !(e.target instanceof HTMLInputElement)) {
    const list = sortedFiltered();
    const i = list.findIndex((g) => g.key === selectedKey);
    if (e.key === "ArrowDown" || e.key === "ArrowUp") {
      e.preventDefault();
      const n = list[Math.max(0, Math.min(list.length - 1, i + (e.key === "ArrowDown" ? 1 : -1)))];
      if (n) select(n.key);
    } else if (e.key === "Enter" && i >= 0) launchGame(list[i]);
    return;
  }
  onGameKey(true, e);
});
window.addEventListener("keyup", (e) => onGameKey(false, e));

// ---------- audio ----------

function ensureAudio() {
  if (!running) return;
  if (!audio) {
    audio = new CemuAudioOutput(module);
    window.cemuAudio = audio;
    syncVolumeUi();
  }
  audio.resume().catch((e) => log("audio: " + e));
}

function audioStateText() {
  if (!audio) return "chưa bật";
  return { off: "chưa bật", suspended: "tạm dừng (bấm vào trang)", waiting: "chờ game…", on: audio.muted ? "tắt tiếng" : `bật (${audio.volume}%)` }[audio.state];
}

function updateAudioLabel() {
  const st = audio ? audio.state : "off";
  const el = $("audioLabel");
  el.hidden = !running || st === "on";
  el.textContent = "Âm thanh: " + audioStateText();
}

const getVolume = () => (audio ? audio.volume : +(localStorage.getItem("cemu.volume") ?? 70));
const getMuted = () => (audio ? audio.muted : localStorage.getItem("cemu.muted") === "1");

function setVolume(v) {
  if (audio) {
    audio.setVolume(v);
    if (audio.muted && v > 0) audio.setMuted(false);
  } else {
    localStorage.setItem("cemu.volume", String(v));
    if (v > 0) localStorage.setItem("cemu.muted", "0");
  }
  syncVolumeUi();
}

function setMuted(m) {
  if (audio) audio.setMuted(m);
  else localStorage.setItem("cemu.muted", m ? "1" : "0");
  syncVolumeUi();
  updateAudioLabel();
}

function syncVolumeUi() {
  const vol = getVolume(), muted = getMuted();
  $("volume").value = vol;
  $("muteBtn").textContent = muted || vol === 0 ? "🔇" : vol < 40 ? "🔉" : "🔊";
  const sv = document.querySelector('[data-set="volume"]');
  sv.value = vol;
  $("volOut").textContent = vol + "%";
  document.querySelector('[data-set="muted"]').checked = muted;
}

$("volume").addEventListener("input", (e) => setVolume(+e.target.value));
$("muteBtn").onclick = () => setMuted(!getMuted());
document.addEventListener("pointerdown", () => ensureAudio(), true);

// ---------- menus ----------

function closeMenus() {
  document.querySelectorAll(".menu.open").forEach((m) => m.classList.remove("open"));
}

document.querySelectorAll(".menu-title").forEach((t) => {
  t.addEventListener("click", (e) => {
    const menu = t.parentElement;
    const wasOpen = menu.classList.contains("open");
    closeMenus();
    $("ctxMenu").hidden = true;
    if (!wasOpen) menu.classList.add("open");
    e.stopPropagation();
  });
  t.addEventListener("mouseenter", () => {
    if (document.querySelector(".menu.open") && !t.parentElement.classList.contains("open")) {
      closeMenus();
      t.parentElement.classList.add("open");
    }
  });
});
document.addEventListener("click", (e) => {
  if (!e.target.closest(".has-sub")) closeMenus();
  if (!e.target.closest("#ctxMenu")) $("ctxMenu").hidden = true;
});
document.addEventListener("contextmenu", (e) => {
  if (!e.target.closest("[data-key]") && !e.target.closest("input")) e.preventDefault();
});

function updateMenus() {
  document.querySelectorAll(".needs-run").forEach((b) => (b.disabled = !running));
  document.querySelectorAll('[data-action="import"], [data-action="refresh"]').forEach((b) => (b.disabled = !!running));
  $("jitCheck").textContent = settings.jit ? "✓" : "";
  $("statsCheck").textContent = settings.overlayPos !== "off" ? "✓" : "";
  $("themeCheck").textContent = document.documentElement.dataset.theme === "dark" ? "✓" : "";
  $("viewListCheck").textContent = settings.view === "list" ? "✓" : "";
  $("viewIconsCheck").textContent = settings.view === "icons" ? "✓" : "";
  syncVolumeUi();
  renderRecent();
}

function toggleLog() {
  const d = $("logDrawer");
  d.hidden = !d.hidden;
  if (!d.hidden) {
    flushLog();
    $("log").scrollTop = $("log").scrollHeight;
  }
}

function toggleFullscreen() {
  if (document.fullscreenElement) document.exitFullscreen();
  else $("stage").requestFullscreen().catch(() => {});
}

// ---------- dialogs ----------

function showDialog(title, html) {
  $("dialogTitle").textContent = title;
  $("dialogBody").innerHTML = html;
  $("dialog").showModal();
}
document.querySelectorAll("dialog").forEach((d) =>
  d.addEventListener("click", (e) => {
    if (e.target.closest("[data-close]")) d.close();
  })
);

const CONTROLS = [
  ["Nút", null],
  ["A", "X"], ["B", "Z"], ["X", "S"], ["Y", "A"],
  ["L", "Q"], ["R", "E"], ["ZL", "1"], ["ZR", "3"],
  ["+", "Enter"], ["−", "Backspace"],
  ["D-Pad", null],
  ["Lên", "↑"], ["Xuống", "↓"], ["Trái", "←"], ["Phải", "→"],
  ["Cần trái", null],
  ["Lên", "T"], ["Xuống", "G"], ["Trái", "F"], ["Phải", "H"],
  ["Cần phải", null],
  ["Lên", "I"], ["Xuống", "K"], ["Trái", "J"], ["Phải", "L"],
];

function showControls() {
  const rows = CONTROLS.map(([a, k]) => (k === null ? `<h4>${a}</h4>` : `<div><span>${a}</span><span class="key">${k}</span></div>`)).join("");
  showDialog(
    "Cài đặt điều khiển",
    `<div class="input-head">
       <span>Hồ sơ</span><select disabled><option>controller0</option></select>
       <span>Bộ điều khiển giả lập</span><select disabled><option>Wii U GamePad</option></select>
       <span>API</span><select disabled><option>Bàn phím</option></select>
     </div>
     <div class="keys">${rows}</div>
     <p class="muted note" style="margin-top:10px">Phím được ánh xạ trong <code>controller0.xml</code>. Alt+Enter / F11: toàn màn hình · F8: nhật ký.</p>`
  );
}

function showAbout() {
  showDialog(
    "Giới thiệu Cemu Web",
    `<div class="about-head"><div class="about-logo">C</div>
       <div><b style="font-size:15px">Cemu Web</b><br><span class="muted">Trình giả lập Wii U Cemu, biên dịch sang WebAssembly</span></div></div>
     <p>Đồ họa: WebGPU · CPU: JIT PowerPC → WebAssembly · Âm thanh: WebAudio (AudioWorklet).</p>
     <p class="muted">Dựa trên Cemu (MPL 2.0). Bạn cần tự trích xuất game từ máy Wii U của mình; trang này không chứa hay phân phối game.</p>
     <p class="muted">WebGPU: ${navigator.gpu ? "có" : "không"} · Cross-origin isolated: ${crossOriginIsolated ? "có" : "không"} · Luồng CPU: ${navigator.hardwareConcurrency}</p>`
  );
}

// settings window
function openSettings(tab = "general") {
  const dlg = $("settingsDlg");
  dlg.querySelectorAll("[data-set]").forEach((el) => {
    const k = el.dataset.set;
    if (k === "volume" || k === "muted") return;
    if (el.type === "checkbox") el.checked = !!settings[k];
    else el.value = settings[k];
  });
  syncVolumeUi();
  selectTab(tab);
  if (navigator.storage?.estimate)
    navigator.storage.estimate().then((s) => {
      $("storageInfo").textContent = `Đã dùng ${(s.usage / 1e9).toFixed(2)} GB / tối đa ${(s.quota / 1e9).toFixed(0)} GB`;
    });
  dlg.showModal();
}

function selectTab(tab) {
  const dlg = $("settingsDlg");
  dlg.querySelectorAll(".tabs button").forEach((b) => b.classList.toggle("active", b.dataset.tab === tab));
  dlg.querySelectorAll("section[data-page]").forEach((s) => s.classList.toggle("active", s.dataset.page === tab));
  const titles = { general: "Cài đặt chung", graphics: "Cài đặt đồ họa", audio: "Cài đặt âm thanh", overlay: "Lớp phủ & thông báo", debug: "Gỡ lỗi" };
  dlg.querySelector(".dlg-title span").textContent = titles[tab];
}

$("settingsTabs").addEventListener("click", (e) => {
  const b = e.target.closest("[data-tab]");
  if (b) selectTab(b.dataset.tab);
});

$("settingsDlg").addEventListener("input", (e) => {
  const el = e.target.closest("[data-set]");
  if (!el) return;
  const k = el.dataset.set;
  if (k === "volume") return setVolume(+el.value);
  if (k === "muted") return setMuted(el.checked);
  const before = settings[k];
  settings[k] = el.type === "checkbox" ? el.checked : el.value;
  saveSettings();
  applyTheme();
  applyStageSettings();
  renderOverlay();
  updateMenus();
  if (!running && (k === "view" || k === "httpSource")) k === "httpSource" ? refreshGames() : renderLibrary();
  if (running && (k === "jit" || k === "renderer") && before !== settings[k]) setStatus("Thay đổi có hiệu lực ở lần chạy sau");
});

// ---------- actions ----------

const actions = {
  import: importFolder,
  refresh: refreshGames,
  stop: stopEmulator,
  fullscreen: toggleFullscreen,
  settings: (b) => openSettings(b.dataset.tab),
  controls: showControls,
  about: showAbout,
  theme: () => {
    settings.theme = document.documentElement.dataset.theme === "dark" ? "light" : "dark";
    saveSettings();
    applyTheme();
    updateMenus();
  },
  view: (b) => {
    settings.view = b.dataset.view;
    saveSettings();
    updateMenus();
    if (!running) renderLibrary();
  },
  log: toggleLog,
  copylog: () => navigator.clipboard.writeText(window.cemuLogLines.join("\n")).then(() => setStatus("Đã sao chép nhật ký")),
  jit: () => {
    settings.jit = !settings.jit;
    saveSettings();
    updateMenus();
    setStatus(running ? "Thay đổi JIT có hiệu lực ở lần chạy sau" : settings.jit ? "JIT: bật" : "JIT: tắt (chậm hơn nhiều)");
  },
  stats: () => {
    settings.overlayPos = settings.overlayPos === "off" ? "tl" : "off";
    saveSettings();
    updateMenus();
    renderOverlay();
  },
};

document.addEventListener("click", (e) => {
  const b = e.target.closest("[data-action]");
  if (!b || b.disabled) return;
  closeMenus();
  actions[b.dataset.action]?.(b);
});

// ---------- init ----------

(async () => {
  applyTheme();
  updateMenus();
  if (!crossOriginIsolated) log("CẢNH BÁO: trang không cross-origin isolated, wasm threads sẽ không chạy");
  if (!navigator.gpu) log("Ghi chú: trình duyệt không có WebGPU, sẽ không có hình ảnh");
  setInterval(updateAudioLabel, 1000);
  if (query.get("autostart")) {
    const p = query.get("autostart");
    startEmulator(p, query.get("gameurl") || "/rom", { name: decodeURIComponent(p.split("/").pop()).replace(/\s*\[.*$/, "") });
    return;
  }
  await refreshGames();
})();
