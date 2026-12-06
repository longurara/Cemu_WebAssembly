// Cemu Web page: Cemu-like main window (game list, menus, settings, input settings), emulator launch, audio.
// The wasm side mounts OPFS at /opfs via WasmFS, so /opfs/games/<group>/<title>/... is visible to
// Cemu with synchronous reads from its worker threads.
import { CemuAudioOutput } from "./audio.js";
import { CemuNetBridge } from "./net.js";
import { buildLibrary, collectPicked, importFiles, regionName } from "./library.js";
import { t, applyI18n, getLang, setLang, LANGUAGES } from "./i18n.js";
import { icon, applyIcons } from "./icons.js";
import { InputMapper, LAYOUT, codeName, defaultProfile, loadProfiles, saveProfiles, getActiveName, setActiveName } from "./input.js";

const $ = (id) => document.getElementById(id);
const query = new URLSearchParams(location.search);
const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));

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
if (localStorage.getItem("cemu.nojit") === "1") settings.jit = false;
if (localStorage.getItem("cemu.perfOverlay") === "1" && settings.overlayPos === "off") settings.overlayPos = "tl";

function saveSettings() {
  localStorage.setItem("cemu.settings", JSON.stringify(settings));
}

// per-title data: favorite, custom name, play time, last played
const titleData = JSON.parse(localStorage.getItem("cemu.titles") || "{}");
function tdata(titleId) {
  if (!titleData[titleId]) titleData[titleId] = { fav: false, name: "", playMin: 0, last: +localStorage.getItem("cemu.lastPlayed." + titleId) || 0 };
  return titleData[titleId];
}
function saveTitleData() {
  localStorage.setItem("cemu.titles", JSON.stringify(titleData));
}

function applyTheme() {
  let th = settings.theme;
  if (th === "system") th = matchMedia("(prefers-color-scheme: light)").matches ? "light" : "dark";
  document.documentElement.dataset.theme = th;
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

// status text is stored as key+vars so a language switch can re-render it
let statusMsg = ["status.ready"];
function setStatus(key, vars) {
  statusMsg = [key, vars];
  $("status").textContent = t(key, vars);
}

// ---------- game list ----------

let library = [];
let selectedKey = null;

const displayName = (g) => tdata(g.titleId).name || g.metaName;

function playTimeText(min) {
  if (!min) return t("neverPlayed");
  if (min < 60) return t("minutes", { m: min });
  return t("hoursMinutes", { h: Math.floor(min / 60), m: min % 60 });
}

function lastPlayedText(ts) {
  if (!ts) return t("never");
  const days = Math.floor((Date.now() - ts) / 86400000);
  if (days === 0) return t("today");
  if (days === 1) return t("yesterday");
  return new Date(ts).toLocaleDateString(getLang() === "vi" ? "vi-VN" : "en-US");
}

const regionText = (r) => {
  const s = regionName(r);
  return s === "Toàn cầu" ? t("region.all") : s;
};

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

function iconEl(g) {
  if (g.icon) {
    const img = document.createElement("img");
    img.src = g.icon;
    img.alt = "";
    img.draggable = false;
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

function favStar() {
  const s = document.createElement("span");
  s.className = "fav";
  s.innerHTML = icon("star");
  return s;
}

function renderLibrary() {
  const list = sortedFiltered();
  const tbody = $("games");
  tbody.innerHTML = "";
  const grid = $("iconGrid");
  grid.innerHTML = "";
  const iconView = settings.view === "icons";
  $("listWrap").hidden = iconView || library.length === 0;
  grid.hidden = !iconView || library.length === 0;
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
      if (td.fav) name.append(favStar());
      name.append(displayName(g));
      cell.append(iconEl(g), name);
      bindItem(cell, g);
      grid.append(cell);
      continue;
    }
    const tr = document.createElement("tr");
    if (g.key === selectedKey) tr.classList.add("selected");
    const cells = ["", "", String(g.version), g.dlc ? t("yes") : "", playTimeText(td.playMin), lastPlayedText(td.last), regionText(g.base.meta.region), g.titleId.toUpperCase(), ""];
    for (const c of cells) {
      const cell = document.createElement("td");
      cell.textContent = c;
      tr.append(cell);
    }
    tr.children[0].className = "icon";
    tr.children[0].append(iconEl(g));
    const nameCell = tr.children[1];
    if (td.fav) nameCell.append(favStar());
    const nm = document.createElement("span");
    nm.className = "game-name";
    nm.textContent = displayName(g);
    nameCell.append(nm);
    if (g.source === "http") {
      const src = document.createElement("span");
      src.className = "src";
      src.textContent = t("fromServer");
      nameCell.append(src);
    }
    tr.children[7].className = "mono";
    bindItem(tr, g);
    tbody.append(tr);
  }
  $("emptyState").hidden = library.length > 0;
  renderRecent();
  if (!running) setStatus(library.length ? "status.games" : "status.noGames", { n: library.length });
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
  const recent = library
    .filter((g) => tdata(g.titleId).last)
    .sort((a, b) => tdata(b.titleId).last - tdata(a.titleId).last)
    .slice(0, 8);
  if (!recent.length) {
    const b = document.createElement("button");
    b.disabled = true;
    b.textContent = t("file.recentEmpty");
    menu.append(b);
  }
  for (const g of recent) {
    const b = document.createElement("button");
    if (g.icon) {
      const img = document.createElement("img");
      img.src = g.icon;
      img.className = "menu-thumb";
      b.append(img);
    } else b.append(document.createElement("i"));
    b.append(displayName(g));
    b.onclick = () => launchGame(g);
    b.disabled = !!running;
    menu.append(b);
  }
}

async function refreshGames() {
  if (running) return;
  setStatus("status.scanning");
  try {
    library = await buildLibrary({ httpBase: query.get("gameurl") || "/rom", includeHttp: settings.httpSource });
  } catch (e) {
    log("game scan failed: " + e);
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
  $("ctxFav").innerHTML = tdata(g.titleId).fav ? icon("check") : "";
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
      const n = prompt(t("rename.prompt"), displayName(g));
      if (n !== null) {
        td.name = n.trim() === g.metaName ? "" : n.trim();
        saveTitleData();
        renderLibrary();
      }
      break;
    }
    case "copyid":
      navigator.clipboard.writeText(g.titleId.toUpperCase());
      setStatus("status.copiedId");
      break;
    case "resetTime":
      td.playMin = 0;
      saveTitleData();
      renderLibrary();
      break;
    case "remove": {
      const parts = [g.base, g.update, g.dlc].filter((p) => p && p.e.source === "opfs");
      if (!confirm(t("remove.confirm", { name: displayName(g), n: parts.length }))) break;
      for (const p of parts) await p.e.remove();
      await refreshGames();
      setStatus("status.removed", { name: displayName(g) });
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
    showDialog(t("import.unsupportedTitle"), `<p>${esc(t("import.unsupported"))}</p>`);
    return;
  }
  let handle;
  try {
    handle = await window.showDirectoryPicker({ mode: "read" });
  } catch {
    return; // cancelled
  }
  setProgress(0, 0, t("import.reading"));
  const files = await collectPicked(handle);
  log(`import ${handle.name}: ${files.length} files`);
  const total = await importFiles(handle.name, files, (done, all, mbps, path) =>
    setProgress(done, all, t("import.progress", { done: (done / 1e9).toFixed(2), total: (all / 1e9).toFixed(2), mbps: mbps.toFixed(0), path }))
  );
  setProgress(0, 0, "");
  await refreshGames();
  setStatus("status.imported", { name: handle.name, gb: (total / 1e9).toFixed(2) });
}

// ---------- emulator ----------

let module = null;
let running = null;
let audio = null;
const input = new InputMapper();
window.cemuInput = input;
const perf = { fps: 0, frames: 0, draws: 0, drawsPerSec: 0, mhz: 0, jit: null, shaders: 0, booted: false };

function handleOutput(line) {
  // per-second stat lines, kept for profiling (window.cemuStatLines)
  if (line.startsWith("[Cemu] frames/s") || line.startsWith("[Cemu] jit funcs") || line.startsWith("[WebGPU] ms/s") || line.startsWith("[WebGPU] readback forced") || line.startsWith("[WebGPU] gpu thread") || line.startsWith("[WebGPU] cp ops") || line.startsWith("[WebGPU] detail") || line.startsWith("[WebGPU] passes") || line.startsWith("[WebGPU] draw breakdown") || line.startsWith("[Cemu] fiber") || line.startsWith("[Cemu] guest thread") || line.startsWith("[Cemu] guest HLE")) {
    const s = (window.cemuStatLines = window.cemuStatLines || []);
    s.push(Math.round(performance.now() / 1000) + " " + line);
    if (s.length > 2000) s.splice(0, s.length - 2000);
  }
  let m =line.match(/frames\/s: (\d+)\s+total frames: (\d+)\s+draws: (\d+)\s+guest MHz: ([\d.]+)/);
  if (m) {
    const draws = +m[3];
    Object.assign(perf, { fps: +m[1], frames: +m[2], drawsPerSec: draws - perf.draws, draws, mhz: +m[4] });
    window.cemuStats = { fps: perf.fps, frames: perf.frames, draws: perf.draws, mhz: perf.mhz };
    updatePerf();
    return;
  }
  m = line.match(/jit funcs: (\d+) in (\d+) modules \((\d+) KB, (\d+) failed\)/);
  if (m) {
    perf.jit = { n: +m[1], mb: (m[3] / 1024).toFixed(1) };
    return;
  }
  if (line.startsWith("[Cemu] fiber switches/s")) return;
  m = line.match(/shaders \d+ \((\d+) new\)/);
  if (m && +m[1] > 0) {
    perf.shaders += +m[1];
    if (!perf.booted) notify("shaders", t("boot.shaders", { n: perf.shaders }), { iconName: "hourglass" });
  }
  log(line);
}

// Cemu-style bottom-left notifications
const notes = new Map();
function notify(id, text, { img = null, iconName = null, ttl = 0 } = {}) {
  if (!settings.notify) return;
  let n = notes.get(id);
  if (!n) {
    n = document.createElement("div");
    $("notifyOverlay").append(n);
    notes.set(id, n);
  }
  n.classList.remove("fade");
  n.innerHTML = "";
  if (img) {
    const im = document.createElement("img");
    im.src = img;
    n.append(im);
  } else if (iconName) n.insertAdjacentHTML("beforeend", icon(iconName));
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
    if (perf.shaders) notify("shaders", t("boot.shadersDone", { n: perf.shaders }), { iconName: "check", ttl: 3000 });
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
  if (settings.ovFps) lines.push(`${t("ov.fps")}: ${perf.fps}`);
  if (settings.ovDraws) lines.push(`${t("ov.draws")}: ${perf.drawsPerSec || 0}`);
  if (settings.ovCpu) lines.push(`${t("ov.cpu")}: ${perf.mhz.toFixed(0)} MHz`);
  if (settings.ovJit) lines.push(`${t("ov.jit")}: ${settings.jit ? (perf.jit ? t("ov.jitFuncs", perf.jit) : "…") : t("off")}`);
  if (settings.ovAudio) lines.push(`${t("ov.audio")}: ${audioStateText()}`);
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
  running.name = name;
  $("titleInfo").textContent = name;
  document.title = `${name} — Cemu Web`;
  $("fpsLabel").hidden = false;
  $("cpuLabel").hidden = false;
  applyStageSettings();
  updateMenus();
  setStatus("status.running");
  notify("boot", t("boot.starting", { name }), { img: info.icon, iconName: info.icon ? null : "play" });
  if (input.profile.mouseLook) showLockHint(false);

  // play time, counted per minute like Cemu's "You've played"
  if (info.titleId) {
    setInterval(() => {
      if (document.visibilityState !== "visible") return;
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
      if (query.has("psovr")) m.ENV.CEMU_WEB_PSOVR = query.get("psovr");
      if (query.has("drawdonesync")) m.ENV.CEMU_WEB_DRAWDONE_SYNC = "1";
      if (query.has("fbkexact")) m.ENV.CEMU_WEB_FBK_EXACT = "1"; // fresh copy per draw for render-target feedback (slow)
      if (query.has("nodirectbc")) m.ENV.CEMU_WEB_NO_DIRECT_BC = "1"; // buffer cache uploads always ordered in the command stream
      if (query.has("dumpshaders")) m.ENV.CEMU_WEB_DUMP_FAILED_SHADERS = "1"; // print GLSL of shaders naga rejects
      if (query.has("hlestats")) m.ENV.CEMU_WEB_HLESTATS = "1";
      if (query.has("prof")) m.ENV.CEMU_WEB_PROF = "1"; // renderer ms/s timers (cost ~20% of the draw path)
      if (query.has("dumpgs")) m.ENV.CEMU_WEB_DUMP_GS = "1"; // print GLSL of geometry shaders (trace "gss" lines)
      if (query.has("logflags")) m.ENV.CEMU_LOG_FLAGS = query.get("logflags");
    }],
  });
  window.cemu = module;
  // debug: replace pixel shader outputs at runtime, same syntax as ?psovr= ("hash|cond|expr;;...", "" = off)
  window.cemuSetPsOverride = (spec) => {
    const bytes = new TextEncoder().encode(spec + "\0");
    const ptr = module._cemu_web_debug_psovr_buf();
    module.HEAPU8.set(bytes.subarray(0, 65535), ptr);
    module._cemu_web_debug_set_psovr(ptr);
  };
  if (audio) audio.module = module;
  input.attach(module, $("canvas"));
  if (!query.has("nonet")) {
    const netBridge = new CemuNetBridge();
    netBridge.attach(module);
    window.__cemuNetBridge = netBridge;
  }
  module.callMain([path]);
}

function stopEmulator() {
  if (!running) return;
  if (settings.confirmStop && !confirm(t("stop.confirm"))) return;
  location.assign(location.pathname); // wasm threads cannot be torn down cleanly; reload the page
}

// mouse-look hint at the top of the game image
function showLockHint(locked) {
  const h = $("lockHint");
  h.textContent = t(locked ? "mouse.captured" : "mouse.clickToCapture");
  h.hidden = false;
  h.classList.remove("fade");
  clearTimeout(h.timer);
  h.timer = setTimeout(() => h.classList.add("fade"), 3500);
}
input.onPointerLockChange = (locked) => {
  $("mouseLabel").hidden = !locked;
  if (running) showLockHint(locked);
};

// ---------- keyboard ----------

const isTyping = (e) => e.target instanceof HTMLInputElement || e.target instanceof HTMLSelectElement || e.target instanceof HTMLTextAreaElement;

window.addEventListener("keydown", (e) => {
  if (input.capture) {
    e.preventDefault();
    if (e.code === "Escape") return cancelBindCapture();
    input.input(e.code, true);
    return;
  }
  if (document.querySelector("dialog[open]")) return;
  if (e.key === "Escape") {
    closeMenus();
    $("ctxMenu").hidden = true;
  }
  if (e.key === "F8") return e.preventDefault(), toggleLog();
  if ((e.key === "F11" || (e.key === "Enter" && e.altKey)) && running) return e.preventDefault(), toggleFullscreen();
  if (e.key === "F5") return e.preventDefault(), refreshGames();
  if (e.ctrlKey && e.key.toLowerCase() === "o") return e.preventDefault(), importFolder();
  if (!running) {
    if (isTyping(e)) return;
    const list = sortedFiltered();
    const i = list.findIndex((g) => g.key === selectedKey);
    if (e.key === "ArrowDown" || e.key === "ArrowUp") {
      e.preventDefault();
      const n = list[Math.max(0, Math.min(list.length - 1, i + (e.key === "ArrowDown" ? 1 : -1)))];
      if (n) select(n.key);
    } else if (e.key === "Enter" && i >= 0) launchGame(list[i]);
    return;
  }
  if (isTyping(e)) return;
  ensureAudio();
  if (e.repeat) return e.preventDefault();
  if (input.input(e.code, true)) e.preventDefault();
});
window.addEventListener("keyup", (e) => {
  if (input.capture) return;
  input.input(e.code, false);
});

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
  if (!audio) return t("audio.off");
  return { off: t("audio.off"), suspended: t("audio.suspended"), waiting: t("audio.waiting"), on: audio.muted ? t("audio.muted") : t("audio.on", { v: audio.volume }) }[audio.state];
}

function updateAudioLabel() {
  const st = audio ? audio.state : "off";
  const el = $("audioLabel");
  el.hidden = !running || st === "on";
  el.textContent = t("audio.label", { s: audioStateText() });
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
  $("muteBtn").innerHTML = icon(muted || vol === 0 ? "mute" : vol < 40 ? "volumeLow" : "volume");
  document.querySelector('[data-set="volume"]').value = vol;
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

document.querySelectorAll(".menu-title").forEach((ti) => {
  ti.addEventListener("click", (e) => {
    const menu = ti.parentElement;
    const wasOpen = menu.classList.contains("open");
    closeMenus();
    $("ctxMenu").hidden = true;
    if (!wasOpen) menu.classList.add("open");
    e.stopPropagation();
  });
  ti.addEventListener("mouseenter", () => {
    if (document.querySelector(".menu.open") && !ti.parentElement.classList.contains("open")) {
      closeMenus();
      ti.parentElement.classList.add("open");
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

const check = (on) => (on ? icon("check") : "");

function renderLangMenu() {
  const menu = $("langMenu");
  menu.innerHTML = "";
  const sel = $("langSelect");
  sel.innerHTML = "";
  for (const [code, label] of LANGUAGES) {
    const b = document.createElement("button");
    b.dataset.action = "lang";
    b.dataset.lang = code;
    b.innerHTML = `<i></i><span>${label}</span><span class="check">${check(getLang() === code)}</span>`;
    menu.append(b);
    sel.append(new Option(label, code, false, getLang() === code));
  }
}

function updateMenus() {
  document.querySelectorAll(".needs-run").forEach((b) => (b.disabled = !running));
  document.querySelectorAll('[data-action="import"], [data-action="refresh"]').forEach((b) => (b.disabled = !!running));
  $("jitCheck").innerHTML = check(settings.jit);
  $("statsCheck").innerHTML = check(settings.overlayPos !== "off");
  $("themeCheck").innerHTML = check(document.documentElement.dataset.theme === "dark");
  $("viewListCheck").innerHTML = check(settings.view === "list");
  $("viewIconsCheck").innerHTML = check(settings.view === "icons");
  renderLangMenu();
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
// double-click the game image toggles fullscreen, like Cemu
$("canvas").addEventListener("dblclick", () => {
  if (!input.profile.mouseLook) toggleFullscreen();
});

// switches the whole page to another language without a reload
function changeLanguage(code) {
  setLang(code);
  applyI18n();
  updateMenus();
  if (!running) renderLibrary();
  else {
    renderOverlay();
    updateAudioLabel();
  }
  $("status").textContent = t(statusMsg[0], statusMsg[1]);
  if ($("settingsDlg").open) selectTab(currentTab);
  if ($("inputDlg").open) renderMapping();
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

function showAbout() {
  const yn = (b) => t(b ? "about.yes" : "about.no");
  showDialog(
    t("about.title"),
    `<div class="about-head"><div class="about-logo"></div>
       <div><b style="font-size:15px">Cemu Web</b><br><span class="muted">${esc(t("about.subtitle"))}</span></div></div>
     <p>${esc(t("about.tech"))}</p>
     <p class="muted">${esc(t("about.legal"))}</p>
     <p class="muted">${esc(t("about.env", { gpu: yn(navigator.gpu), coi: yn(crossOriginIsolated), cpu: navigator.hardwareConcurrency }))}</p>`
  );
}

// ---------- settings window ----------

let currentTab = "general";

function openSettings(tab = "general") {
  const dlg = $("settingsDlg");
  dlg.querySelectorAll("[data-set]").forEach((el) => {
    const k = el.dataset.set;
    if (k === "volume" || k === "muted" || k === "lang") return;
    if (el.type === "checkbox") el.checked = !!settings[k];
    else el.value = settings[k];
  });
  renderLangMenu();
  syncVolumeUi();
  selectTab(tab);
  if (navigator.storage?.estimate)
    navigator.storage.estimate().then((s) => {
      $("storageInfo").textContent = t("set.storageUsed", { used: (s.usage / 1e9).toFixed(2), quota: (s.quota / 1e9).toFixed(0) });
    });
  dlg.showModal();
}

function selectTab(tab) {
  currentTab = tab;
  const dlg = $("settingsDlg");
  dlg.querySelectorAll(".tabs button").forEach((b) => b.classList.toggle("active", b.dataset.tab === tab));
  dlg.querySelectorAll("section[data-page]").forEach((s) => s.classList.toggle("active", s.dataset.page === tab));
  $("settingsTitle").textContent = t("set.title." + tab);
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
  if (k === "lang") return changeLanguage(el.value);
  const before = settings[k];
  settings[k] = el.type === "checkbox" ? el.checked : el.value;
  saveSettings();
  applyTheme();
  applyStageSettings();
  renderOverlay();
  updateMenus();
  if (!running && (k === "view" || k === "httpSource")) k === "httpSource" ? refreshGames() : renderLibrary();
  if (running && (k === "jit" || k === "renderer") && before !== settings[k]) setStatus("status.nextRun");
});

// ---------- input settings window ----------

let profiles = loadProfiles();
let profileName = profiles[getActiveName()] ? getActiveName() : "default";
let captureEl = null;
let captureTimer = null;

const profile = () => profiles[profileName];

function commitProfile() {
  saveProfiles(profiles);
  setActiveName(profileName);
  input.setProfile(profile());
}

function renderProfiles() {
  const sel = $("profileSelect");
  sel.innerHTML = "";
  for (const name of Object.keys(profiles).sort((a, b) => (a === "default" ? -1 : b === "default" ? 1 : a.localeCompare(b))))
    sel.append(new Option(name, name, false, name === profileName));
  $("profileDelete").disabled = profileName === "default";
}

function renderMapping() {
  const p = profile();
  const grid = $("mapGrid");
  grid.innerHTML = "";
  // inputs bound to more than one button are flagged
  const counts = {};
  for (const c of Object.values(p.map)) if (c) counts[c] = (counts[c] || 0) + 1;
  for (const [groupKey, rows] of LAYOUT) {
    const g = document.createElement("div");
    g.className = "map-group";
    g.innerHTML = `<h4>${esc(t(groupKey))}</h4>`;
    for (const [label, id] of rows) {
      const row = document.createElement("div");
      row.className = "map-row";
      const name = document.createElement("span");
      name.textContent = label.startsWith("in.") ? t(label) : label;
      const b = document.createElement("button");
      b.className = "bind" + (counts[p.map[id]] > 1 ? " dupe" : "");
      b.dataset.bind = id;
      b.textContent = codeName(p.map[id]);
      b.title = p.map[id] || "";
      row.append(name, b);
      g.append(row);
    }
    grid.append(g);
  }
  $("inMouseLook").checked = p.mouseLook;
  $("inSens").value = p.sensitivity;
  $("inSensOut").textContent = p.sensitivity + "%";
  $("inInvertY").checked = p.invertY;
  $("inTouch").checked = p.touch;
  renderProfiles();
}

function cancelBindCapture() {
  input.cancelCapture();
  clearInterval(captureTimer);
  captureEl = null;
  renderMapping();
}

function startBindCapture(el) {
  if (captureEl) cancelBindCapture();
  captureEl = el;
  const id = +el.dataset.bind;
  let left = 5;
  el.classList.add("waiting");
  el.textContent = t("in.waiting", { s: left });
  captureTimer = setInterval(() => {
    left--;
    if (left <= 0) return cancelBindCapture();
    if (captureEl) captureEl.textContent = t("in.waiting", { s: left });
  }, 1000);
  input.waitForInput((code) => {
    clearInterval(captureTimer);
    captureEl = null;
    profile().map[id] = code;
    commitProfile();
    renderMapping();
  });
}

input.onCaptureCancel = () => {
  clearInterval(captureTimer);
  captureEl = null;
  renderMapping();
};
$("mapGrid").addEventListener("click", (e) => {
  const b = e.target.closest("[data-bind]");
  if (b) startBindCapture(b);
});
$("mapGrid").addEventListener("contextmenu", (e) => {
  const b = e.target.closest("[data-bind]");
  if (!b) return;
  e.preventDefault();
  if (captureEl) cancelBindCapture();
  delete profile().map[+b.dataset.bind];
  commitProfile();
  renderMapping();
});
$("inMouseLook").onchange = (e) => {
  profile().mouseLook = e.target.checked;
  commitProfile();
};
$("inSens").oninput = (e) => {
  profile().sensitivity = +e.target.value;
  $("inSensOut").textContent = e.target.value + "%";
  commitProfile();
};
$("inInvertY").onchange = (e) => {
  profile().invertY = e.target.checked;
  commitProfile();
};
$("inTouch").onchange = (e) => {
  profile().touch = e.target.checked;
  commitProfile();
};
$("profileSelect").onchange = (e) => {
  profileName = e.target.value;
  commitProfile();
  renderMapping();
};
$("profileSaveAs").onclick = () => {
  const n = (prompt(t("in.saveAsPrompt"), profileName === "default" ? "" : profileName) || "").trim();
  if (!n) return;
  profiles[n] = JSON.parse(JSON.stringify(profile()));
  profileName = n;
  commitProfile();
  renderMapping();
};
$("profileDelete").onclick = () => {
  if (profileName === "default" || !confirm(t("in.deleteConfirm", { name: profileName }))) return;
  delete profiles[profileName];
  profileName = "default";
  commitProfile();
  renderMapping();
};
$("inDefaults").onclick = () => {
  profiles[profileName] = defaultProfile();
  commitProfile();
  renderMapping();
};
$("inputDlg").addEventListener("close", () => {
  if (captureEl) cancelBindCapture();
});

function openInput() {
  profiles = loadProfiles();
  if (!profiles[profileName]) profileName = "default";
  renderMapping();
  $("inputDlg").showModal();
}

// ---------- actions ----------

const actions = {
  import: importFolder,
  refresh: refreshGames,
  stop: stopEmulator,
  fullscreen: toggleFullscreen,
  settings: (b) => openSettings(b.dataset.tab),
  input: openInput,
  about: showAbout,
  lang: (b) => changeLanguage(b.dataset.lang),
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
  copylog: () => navigator.clipboard.writeText(window.cemuLogLines.join("\n")).then(() => setStatus("status.copiedLog")),
  jit: () => {
    settings.jit = !settings.jit;
    saveSettings();
    updateMenus();
    setStatus(running ? "status.nextRun" : settings.jit ? "status.jitOn" : "status.jitOff");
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
  applyIcons();
  applyI18n();
  applyTheme();
  updateMenus();
  setStatus("status.ready");
  if (!crossOriginIsolated) log(t("warn.coi"));
  if (!navigator.gpu) log(t("warn.gpu"));
  setInterval(updateAudioLabel, 1000);
  if (query.get("autostart")) {
    const p = query.get("autostart");
    startEmulator(p, query.get("gameurl") || "/rom", { name: decodeURIComponent(p.split("/").pop()).replace(/\s*\[.*$/, "") });
    return;
  }
  await refreshGames();
})();
