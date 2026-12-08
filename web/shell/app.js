// Cemu Web page: native Cemu main window (File/Options/Tools/CPU/NFC/Debug/Help, 6 settings tabs,
// 8-player Input settings with HTML5 Gamepad API, Separate GamePad view, Graphic Packs, Game Profiles,
// Hotkeys, Title & Save Manager, Amiibo/NFC, Screenshots, Memory Searcher, USB Portals & Debug Tools).
import { CemuAudioOutput, enumerateAudioDevices } from "./audio.js";
import { CemuNetBridge } from "./net.js";
import { buildLibrary, collectPicked, importFiles, importWuaFiles, regionName } from "./library.js";
import { openWuaFromFile } from "./wua.js";
import {
  ensureLocalSwReady, supportsDirectMount, addLocalDirectoryMount, addLocalFileMount,
  listLocalMounts, removeLocalMount,
  clearAllLocalMounts, getMountPermissionSummary, requestPermissionForMounts,
  ensureMountGrantedById, buildScopedLocalListing, clearScopedListingCaches,
  prepareLocalFsBridge,
} from "./localfs.js";
import { MotionManager } from "./motion.js";
import { t, applyI18n, getLang, setLang, LANGUAGES, CONSOLE_LANGUAGES } from "./i18n.js";
import { icon, applyIcons } from "./icons.js";
import {
  InputMapper, MAX_PLAYERS, CTRL_TYPE_CODE, layoutForType, codeName, defaultProfile,
  loadProfiles, saveProfiles, loadControllers, saveControllers,
  getActiveName, setActiveName, listConnectedGamepads,
} from "./input.js";
import {
  loadGameProfile, clearShaderCache, clearSpotPassCache, getRecentNfc, stageNfcFile, exportNfcFile,
  exportFullBackupZip, importFullBackupZip, readOpfsText,
  ensureDefaultGameProfilesInstalled, ensureSharedFontsInstalled,
} from "./opfs_tools.js";
import { buildGfxPacksEnv } from "./gfxpacks.js";
import { initDialogs, matchHotkey, readCString, downloadBlob } from "./dialogs.js";
import { initToolsUi } from "./tools_ui.js";
import { createVirtualGamePad } from "./vpad.js";

const $ = (id) => document.getElementById(id);
const query = new URLSearchParams(location.search);
const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));

// ---------- settings ----------

const isLocalDevHost = /^(localhost|127\.0\.0\.1|\[::1\])$/.test(location.hostname);

const DEFAULTS = {
  theme: "dark",
  view: "list",
  sortKey: "name",
  sortDesc: false,
  httpSource: isLocalDevHost,
  loadMode: "ask", // "ask" | "direct" | "opfs"
  confirmStop: true,
  fullscreenMenubar: true,
  rememberPadPos: true,
  saveScreenshot: true,
  keepAwake: true,
  bootSound: true,
  consoleLang: 1, // English
  accountId: "80000001",
  netService: 0, // Offline
  netRelayUrl: "",
  proxyServer: "",
  renderer: "webgpu",
  powerPref: "default",
  vsync: 1,
  asyncCompile: true,
  drawdoneSync: false,
  perfPreset: "standard",
  renderScale: 100,
  shadowScale: 100,
  halfResTextures: false,
  disableStrictMul: false,
  disableAniso: false,
  lowEndBlit: false,
  texCacheBudgetMB: 0,
  jitSimdPs: true,
  overrideGamma: false,
  targetGamma: 2.2,
  displayGamma: 2.2,
  displaySrgb: false,
  upscaleFilter: 1, // Bicubic
  downscaleFilter: 0, // Bilinear
  scaling: "contain",
  padView: false,
  padLayout: "pip",
  onlyGamepad: false,
  vpad: false,
  vpadOpacity: 60,
  controllerType: "gamepad",
  audioDelay: 4,
  audioChannels: "stereo",
  audioOutDevice: "",
  micInDevice: "",
  padAudioEnabled: true,
  padVolume: 70,
  padMuted: false,
  portalVolume: 70,
  realMic: false,
  micVolume: 100,
  overlayPos: "off",
  overlayColor: "#ffffff",
  overlayScale: "100",
  overlayAlpha: 100,
  ovFps: true,
  ovDraws: false,
  ovCpu: true,
  ovRam: false,
  ovJit: false,
  ovAudio: false,
  notifyPos: "bl",
  notifyColor: "#ffffff",
  notifyScale: "100",
  notifyAlpha: 100,
  notify: true,
  notifyProfile: true,
  notifyShader: true,
  notifyFriends: true,
  cpuMode: 4, // Auto
  timerShift: 3, // 1x
  jit: true,
  upsideDown: false,
  logEnabled: true,
  advancedPpcLog: false,
  logFlagsHex: "0",
  dumpFlags: 0,
  audioAuxOnly: false,
  gdbEnable: false,
  gdbPort: 1337,
  usbMask: 0,
};
const rawSavedSettings = JSON.parse(localStorage.getItem("cemu.settings") || "{}");
const settings = { ...DEFAULTS, ...rawSavedSettings };
// Migrate old default httpSource=true on non-localhost static hosts so /rom/?list doesn't spam 404s
if (!isLocalDevHost && rawSavedSettings.loadMode === undefined && rawSavedSettings.httpSource === true) {
  settings.httpSource = false;
}
// Migrate old default vsync=0 once to Host-Driven VSync (1) to eliminate 60Hz beat-frequency micro-stutter
if (!rawSavedSettings.vsyncV2 && rawSavedSettings.vsync === 0) {
  settings.vsync = 1;
  settings.vsyncV2 = true;
  localStorage.setItem("cemu.settings", JSON.stringify(settings));
}
if (query.has("vsync")) settings.vsync = Math.max(0, Math.min(3, +query.get("vsync") || 0));
if (localStorage.getItem("cemu.nojit") === "1") settings.jit = false;
if (localStorage.getItem("cemu.perfOverlay") === "1" && settings.overlayPos === "off") settings.overlayPos = "tl";

function saveSettings() {
  settings.vsyncV2 = true;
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

// ---------- log (20,000-line ring buffer + channel/text filter + download + pop-out) ----------

const LOG_MAX = 20000;
window.cemuErrors = [];
window.cemuLogLines = [];
let logDirty = false;
let logPopoutWin = null;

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

function getFilteredLogLines() {
  const ch = $("logChannelFilter")?.value || "";
  const q = ($("logSearch")?.value || "").trim().toLowerCase();
  let list = window.cemuLogLines;
  if (ch === "error") {
    list = list.filter((l) => /error|warn|fail|invalid|crash|exception/i.test(l));
  } else if (ch) {
    list = list.filter((l) => l.includes(ch));
  }
  if (q) list = list.filter((l) => l.toLowerCase().includes(q));
  return list;
}

function flushLog() {
  logDirty = false;
  const drawerOpen = !$("logDrawer").hidden;
  const popOpen = !!(logPopoutWin && !logPopoutWin.closed);
  if (!drawerOpen && !popOpen) return;
  const lines = getFilteredLogLines();
  const tail = lines.length > 2500 ? lines.slice(lines.length - 2500) : lines;
  const text = tail.join("\n");
  if ($("logCountSpan")) $("logCountSpan").textContent = `${lines.length} / ${window.cemuLogLines.length}`;
  if (drawerOpen) {
    const el = $("log");
    const atBottom = el.scrollTop + el.clientHeight >= el.scrollHeight - 20;
    el.textContent = text;
    if (atBottom) el.scrollTop = el.scrollHeight;
  }
  if (popOpen) {
    const pre = logPopoutWin.document.getElementById("popLog");
    if (pre) {
      const atBot = pre.scrollTop + pre.clientHeight >= pre.scrollHeight - 20;
      pre.textContent = text;
      if (atBot) pre.scrollTop = pre.scrollHeight;
    }
  }
}

$("logChannelFilter")?.addEventListener("change", flushLog);
$("logSearch")?.addEventListener("input", flushLog);
$("logClearBtn")?.addEventListener("click", () => {
  window.cemuLogLines.length = 0;
  flushLog();
});
$("logDownloadBtn")?.addEventListener("click", () => {
  downloadBlob(new Blob([window.cemuLogLines.join("\n") + "\n"], { type: "text/plain" }), "log.txt");
});
$("logPopoutBtn")?.addEventListener("click", () => {
  if (logPopoutWin && !logPopoutWin.closed) { logPopoutWin.focus(); return; }
  logPopoutWin = window.open("", "cemu_web_log", "width=860,height=520");
  if (!logPopoutWin) return;
  logPopoutWin.document.title = "Cemu Web — Log";
  logPopoutWin.document.body.style.cssText = "margin:0;background:#191919;color:#d4d4d4;font:11.5px/1.35 Consolas,monospace;";
  logPopoutWin.document.body.innerHTML = `<pre id="popLog" style="margin:0;padding:8px;height:100vh;box-sizing:border-box;overflow:auto;white-space:pre-wrap;"></pre>`;
  flushLog();
});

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
    if (fa !== fb) return fa ? -1 : 1;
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

// ---------- game list columns (resizable, reorderable, hideable) ----------

const DEFAULT_COLS = {
  order: ["icon", "name", "version", "dlc", "played", "last", "region", "titleId"],
  hidden: {},
  widths: {},
};

let colCfg = (() => {
  try {
    const raw = JSON.parse(localStorage.getItem("cemu.cols") || "{}");
    const order = Array.isArray(raw.order) && raw.order.length === DEFAULT_COLS.order.length
      ? raw.order : [...DEFAULT_COLS.order];
    return { order, hidden: { ...(raw.hidden || {}) }, widths: { ...(raw.widths || {}) } };
  } catch {
    return { order: [...DEFAULT_COLS.order], hidden: {}, widths: {} };
  }
})();

function saveColCfg() {
  localStorage.setItem("cemu.cols", JSON.stringify(colCfg));
}

function applyGameTableColumns() {
  const headRow = $("gameTableHead");
  if (!headRow) return;
  const thByCol = {};
  headRow.querySelectorAll("th[data-col]").forEach((th) => { thByCol[th.dataset.col] = th; });
  for (const col of colCfg.order) {
    const th = thByCol[col];
    if (!th) continue;
    headRow.append(th);
    th.hidden = !!colCfg.hidden[col];
    th.style.width = colCfg.widths[col] ? colCfg.widths[col] + "px" : "";
    if (col !== "icon" && !th.querySelector(".col-resizer")) {
      const rz = document.createElement("div");
      rz.className = "col-resizer";
      rz.addEventListener("mousedown", (e) => {
        e.stopPropagation();
        e.preventDefault();
        const startX = e.clientX;
        const startW = th.getBoundingClientRect().width;
        const onMove = (ev) => {
          const w = Math.max(48, Math.round(startW + (ev.clientX - startX)));
          th.style.width = w + "px";
          colCfg.widths[col] = w;
        };
        const onUp = () => {
          window.removeEventListener("mousemove", onMove);
          window.removeEventListener("mouseup", onUp);
          saveColCfg();
        };
        window.addEventListener("mousemove", onMove);
        window.addEventListener("mouseup", onUp);
      });
      th.append(rz);
    }
    if (col !== "icon") {
      th.draggable = true;
      th.ondragstart = (e) => { e.dataTransfer.setData("text/plain", col); };
      th.ondragover = (e) => { e.preventDefault(); th.classList.add("col-drag-over"); };
      th.ondragleave = () => th.classList.remove("col-drag-over");
      th.ondrop = (e) => {
        e.preventDefault();
        th.classList.remove("col-drag-over");
        const srcCol = e.dataTransfer.getData("text/plain");
        if (!srcCol || srcCol === col || srcCol === "icon") return;
        const from = colCfg.order.indexOf(srcCol);
        const to = colCfg.order.indexOf(col);
        if (from >= 0 && to >= 0) {
          colCfg.order.splice(from, 1);
          colCfg.order.splice(to, 0, srcCol);
          saveColCfg();
          applyGameTableColumns();
          renderLibrary();
        }
      };
    }
  }
  if (thByCol.fill) headRow.append(thByCol.fill);
}

$("gameTableHead")?.addEventListener("contextmenu", (e) => {
  e.preventDefault();
  const menu = $("colCtxMenu");
  if (!menu) return;
  menu.innerHTML = "";
  const colNames = {
    version: "col.version", dlc: "col.dlc", played: "col.played",
    last: "col.last", region: "col.region", titleId: "col.titleId",
  };
  for (const [col, i18nKey] of Object.entries(colNames)) {
    const b = document.createElement("button");
    const vis = !colCfg.hidden[col];
    b.innerHTML = `<i></i><span>${esc(t(i18nKey))}</span><span class="check">${check(vis)}</span>`;
    b.onclick = () => {
      colCfg.hidden[col] = vis;
      saveColCfg();
      applyGameTableColumns();
      renderLibrary();
      menu.hidden = true;
    };
    menu.append(b);
  }
  menu.append(document.createElement("hr"));
  const rst = document.createElement("button");
  rst.innerHTML = `<i data-icon="undo"></i><span>${esc(t("cols.reset"))}</span>`;
  applyIcons(rst);
  rst.onclick = () => {
    colCfg = { order: [...DEFAULT_COLS.order], hidden: {}, widths: {} };
    saveColCfg();
    applyGameTableColumns();
    renderLibrary();
    menu.hidden = true;
  };
  menu.append(rst);
  menu.hidden = false;
  const r = menu.getBoundingClientRect();
  menu.style.left = Math.min(e.clientX, innerWidth - r.width - 4) + "px";
  menu.style.top = Math.min(e.clientY, innerHeight - r.height - 4) + "px";
});

function renderLibrary() {
  applyGameTableColumns();
  const list = sortedFiltered();
  const tbody = $("games");
  tbody.innerHTML = "";
  const grid = $("iconGrid");
  grid.innerHTML = "";
  const iconView = settings.view === "icons" || settings.view === "small";
  grid.classList.toggle("small", settings.view === "small");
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
    if (td.fav) tr.classList.add("fav-row");

    const dlcText = g.dlc ? (g.dlcVersion > 0 ? `v${g.dlcVersion}` : t("yes")) : "";
    for (const col of colCfg.order) {
      const cell = document.createElement("td");
      cell.hidden = !!colCfg.hidden[col];
      if (col === "icon") {
        cell.className = "icon";
        cell.append(iconEl(g));
      } else if (col === "name") {
        if (td.fav) cell.append(favStar());
        const nm = document.createElement("span");
        nm.className = "game-name";
        nm.textContent = displayName(g);
        cell.append(nm);
        const fmtUpper = (g.format || "").toUpperCase();
        if (fmtUpper && fmtUpper !== "FOLDER") {
          const badge = document.createElement("span");
          badge.className = "wua-badge";
          badge.textContent = fmtUpper;
          cell.append(badge);
        }
        if (g.source === "local") {
          const badge = document.createElement("span");
          badge.className = "local-badge";
          badge.textContent = t("fromLocal");
          cell.append(badge);
        } else if (g.source === "http") {
          const src = document.createElement("span");
          src.className = "src";
          src.textContent = t("fromServer");
          cell.append(src);
        }
      } else if (col === "version") {
        cell.textContent = String(g.version);
      } else if (col === "dlc") {
        cell.textContent = dlcText;
      } else if (col === "played") {
        cell.textContent = playTimeText(td.playMin);
      } else if (col === "last") {
        cell.textContent = lastPlayedText(td.last);
      } else if (col === "region") {
        cell.textContent = regionText(g.base.meta.region);
      } else if (col === "titleId") {
        cell.className = "mono";
        cell.textContent = g.titleId.toUpperCase();
      }
      tr.append(cell);
    }
    tr.append(document.createElement("td"));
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

let pendingPermMounts = [];

async function updateLocalPermBanner() {
  const banner = $("localPermBanner");
  if (!banner) return;
  try {
    const { needsPermission } = await getMountPermissionSummary();
    pendingPermMounts = needsPermission;
    if (!needsPermission.length || running) {
      banner.hidden = true;
      return;
    }
    const names = needsPermission.map((m) => m.name).slice(0, 3).join(", ") +
      (needsPermission.length > 3 ? ` (+${needsPermission.length - 3})` : "");
    $("localPermText").textContent = t("local.permNeed", { n: needsPermission.length, names });
    banner.hidden = false;
  } catch {
    banner.hidden = true;
  }
}

$("localPermGrant")?.addEventListener("click", async () => {
  if (!pendingPermMounts.length) return;
  await requestPermissionForMounts(pendingPermMounts);
  await refreshGames();
});

$("localPermClear")?.addEventListener("click", async () => {
  await clearAllLocalMounts();
  await refreshGames();
});

async function refreshGames() {
  if (running) return;
  setStatus("status.scanning");
  try {
    const includeHttp = settings.httpSource || query.has("gameurl");
    library = await buildLibrary({ httpBase: query.get("gameurl") || "/rom", includeHttp, consoleLang: +settings.consoleLang ?? 1 });
  } catch (e) {
    log("game scan failed: " + e);
    library = [];
  }
  await updateLocalPermBanner();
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
  m.querySelectorAll(".ctx-game-only").forEach((el) => { el.hidden = !g; });
  if (g) {
    $("ctxFav").innerHTML = tdata(g.titleId).fav ? icon("check") : "";
    const canRemove = g.source === "opfs" || g.source === "local";
    $("ctxRemove").disabled = !canRemove;
    const rmSpan = $("ctxRemove").querySelector("span");
    if (rmSpan) rmSpan.textContent = g.source === "local" ? t("ctx.unlink") : t("ctx.remove");
  }
  $("ctxStyleList").innerHTML = check(settings.view === "list");
  $("ctxStyleIcons").innerHTML = check(settings.view === "icons");
  $("ctxStyleSmall").innerHTML = check(settings.view === "small");
  m.hidden = false;
  const r = m.getBoundingClientRect();
  m.style.left = Math.min(x, innerWidth - r.width - 4) + "px";
  m.style.top = Math.min(y, innerHeight - r.height - 4) + "px";
}

// Right-click empty area of game list / icon grid shows Refresh & Style
for (const el of [$("listWrap"), $("iconGrid")]) {
  el?.addEventListener("contextmenu", (e) => {
    if (e.target.closest("[data-key]") || e.target.closest("thead")) return;
    e.preventDefault();
    openContextMenu(null, e.clientX, e.clientY);
  });
}

// Styled Rename modal
let renameTargetGame = null;
function openRenameDialog(g) {
  renameTargetGame = g;
  $("renameInput").value = displayName(g);
  $("renameDlg").showModal();
  requestAnimationFrame(() => { $("renameInput").focus(); $("renameInput").select(); });
}
$("renameOk")?.addEventListener("click", () => {
  if (!renameTargetGame) return;
  const g = renameTargetGame;
  const td = tdata(g.titleId);
  const val = ($("renameInput").value || "").trim();
  td.name = val === g.metaName ? "" : val;
  saveTitleData();
  renderLibrary();
  $("renameDlg").close();
});
$("renameInput")?.addEventListener("keydown", (e) => {
  if (e.key === "Enter") { e.preventDefault(); $("renameOk").click(); }
});

async function copyTitleImage(g) {
  if (!g?.icon) return;
  try {
    const resp = await fetch(g.icon);
    const blob = await resp.blob();
    if (navigator.clipboard?.write && window.ClipboardItem) {
      await navigator.clipboard.write([new ClipboardItem({ [blob.type || "image/png"]: blob })]);
      setStatus("status.copiedImg");
    }
  } catch (err) {
    log("copy image failed: " + err);
  }
}

function openWikiForGame(g) {
  const pc = g.base.meta.productCode || "";
  const cc = g.base.meta.companyCode || "";
  const lastTok = pc.split("-").filter(Boolean).pop() || "";
  if (lastTok && cc.length >= 2) {
    window.open(`https://wiki.cemu.info/wiki/${encodeURIComponent(lastTok + cc.slice(-2))}`, "_blank", "noopener");
  } else {
    window.open(`https://wiki.cemu.info/index.php?search=${encodeURIComponent(displayName(g))}`, "_blank", "noopener");
  }
}

$("ctxMenu").addEventListener("click", async (e) => {
  const b = e.target.closest("[data-ctx]");
  if (!b || b.disabled) return;
  const g = ctxGame;
  const td = g ? tdata(g.titleId) : null;
  $("ctxMenu").hidden = true;
  switch (b.dataset.ctx) {
    case "start":
      if (g) launchGame(g);
      break;
    case "favorite":
      if (!g) break;
      td.fav = !td.fav;
      saveTitleData();
      renderLibrary();
      break;
    case "rename":
      if (g) openRenameDialog(g);
      break;
    case "wiki":
      if (g) openWikiForGame(g);
      break;
    case "gfxPacks":
      if (g) dialogs.openGfxPacks(g.titleId);
      break;
    case "gameProfile":
      if (g) dialogs.openGameProfile(g);
      break;
    case "saveMgr":
      if (g) dialogs.openTitleMgr("saves", g.titleId);
      break;
    case "verifyTitle":
      if (g) dialogs.runVerifyTitle(g);
      break;
    case "clearCache": {
      if (!g) break;
      if (!confirm(t("ctx.clearCacheConfirm", { name: displayName(g) }))) break;
      const n = await clearShaderCache(g.titleId);
      setStatus("status.cacheCleared", { n });
      break;
    }
    case "copyName":
      if (!g) break;
      navigator.clipboard.writeText(displayName(g));
      setStatus("status.copiedName");
      break;
    case "copyid":
      if (!g) break;
      navigator.clipboard.writeText(g.titleId.toUpperCase());
      setStatus("status.copiedId");
      break;
    case "copyImg":
      if (g) await copyTitleImage(g);
      break;
    case "copyLink": {
      if (!g) break;
      const u = new URL(location.href);
      u.search = "";
      u.searchParams.set("autostart", g.base.e.launchPath);
      if (g.base.e.gameUrl) u.searchParams.set("gameurl", g.base.e.gameUrl);
      await navigator.clipboard.writeText(u.toString());
      setStatus("status.copiedLink");
      break;
    }
    case "resetTime":
      if (!g) break;
      td.playMin = 0;
      saveTitleData();
      renderLibrary();
      break;
    case "remove": {
      if (!g) break;
      if (g.source === "local") {
        const rawParts = [g.base, g.update, g.dlc].filter((p) => p && p.e.source === "local");
        const unique = [];
        const seenMounts = new Set();
        for (const p of rawParts) {
          const id = p.e.mountId || p.e.launchPath;
          if (!seenMounts.has(id)) {
            seenMounts.add(id);
            unique.push(p);
          }
        }
        if (!confirm(t("remove.confirmLocal", { name: displayName(g) }))) break;
        for (const p of unique) await p.e.remove();
        await refreshGames();
        setStatus("status.removed", { name: displayName(g) });
        break;
      }
      const rawParts = [g.base, g.update, g.dlc].filter((p) => p && p.e.source === "opfs");
      const unique = [];
      const seenPaths = new Set();
      for (const p of rawParts) {
        if (!seenPaths.has(p.e.launchPath)) {
          seenPaths.add(p.e.launchPath);
          unique.push(p);
        }
      }
      const confirmKey = g.format === "wua" ? "remove.confirmWua" : "remove.confirm";
      if (!confirm(t(confirmKey, { name: displayName(g), n: unique.length }))) break;
      for (const p of unique) await p.e.remove();
      await refreshGames();
      setStatus("status.removed", { name: displayName(g) });
      break;
    }
    case "refresh":
      clearScopedListingCaches().then(() => refreshGames());
      break;
    case "style":
      settings.view = b.dataset.style;
      saveSettings();
      updateMenus();
      renderLibrary();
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

function promptLoadMode(onChoose) {
  const dlg = $("loadModeDlg");
  $("loadModeRemember").checked = false;
  const pick = (mode) => {
    if ($("loadModeRemember").checked) {
      settings.loadMode = mode;
      saveSettings();
    }
    dlg.close();
    // Call synchronously inside this click handler to preserve Chrome File Picker user-activation
    onChoose(mode);
  };
  $("loadModeDirect").onclick = () => pick("direct");
  $("loadModeOpfs").onclick = () => pick("opfs");
  dlg.showModal();
}

async function mountFolderDirectHandle(handle) {
  setProgress(0, 0, t("import.reading"));
  try {
    await addLocalDirectoryMount(handle);
    log(`direct-link folder: ${handle.name} (0 MB copied)`);
  } finally {
    setProgress(0, 0, "");
  }
  await refreshGames();
  setStatus("status.linked", { name: handle.name });
}

async function copyFolderToOpfsHandle(handle) {
  setProgress(0, 0, t("import.reading"));
  try {
    const files = await collectPicked(handle);
    log(`import ${handle.name}: ${files.length} files`);
    const total = await importFiles(handle.name, files, (done, all, mbps, path) =>
      setProgress(done, all, t("import.progress", { done: (done / 1e9).toFixed(2), total: (all / 1e9).toFixed(2), mbps: mbps.toFixed(0), path }))
    );
    setProgress(0, 0, "");
    await refreshGames();
    setStatus("status.imported", { name: handle.name, gb: (total / 1e9).toFixed(2) });
  } finally {
    setProgress(0, 0, "");
  }
}

async function pickFolderWithMode(mode) {
  if (running) return;
  if (!window.showDirectoryPicker) {
    showDialog(t("import.unsupportedTitle"), `<p>${esc(t("import.unsupported"))}</p>`);
    return;
  }
  let handle;
  try {
    handle = await window.showDirectoryPicker({ mode: "read" });
  } catch {
    return;
  }
  if (mode === "direct") await mountFolderDirectHandle(handle);
  else await copyFolderToOpfsHandle(handle);
}

function importFolder() {
  if (running) return;
  if (!window.showDirectoryPicker) {
    showDialog(t("import.unsupportedTitle"), `<p>${esc(t("import.unsupported"))}</p>`);
    return;
  }
  if (settings.loadMode === "direct" && supportsDirectMount()) {
    pickFolderWithMode("direct");
  } else if (settings.loadMode === "opfs" || !supportsDirectMount()) {
    pickFolderWithMode("opfs");
  } else {
    promptLoadMode((mode) => pickFolderWithMode(mode));
  }
}

let importingWua = false;

async function mountWuaDirectHandles(handles) {
  if (running || importingWua || !handles.length) return;
  importingWua = true;
  try {
    setProgress(0, 0, t("import.validatingWua"));
    const linked = [];
    const errors = [];
    for (const fh of handles) {
      if (!/\.(wua|wud|wux|wuhb|iso|rpx|elf)$/i.test(fh.name)) {
        errors.push({ name: fh.name, reason: "ext" });
        continue;
      }
      try {
        if (/\.wua$/i.test(fh.name)) {
          const file = await fh.getFile();
          const archive = await openWuaFromFile(file);
          if (!archive) {
            errors.push({ name: fh.name, reason: "invalid" });
            continue;
          }
          if (!archive.listTitles().length) {
            errors.push({ name: fh.name, reason: "empty" });
            continue;
          }
        }
        await addLocalFileMount(fh);
        linked.push(fh.name);
      } catch (err) {
        errors.push({ name: fh.name, reason: String(err?.message || err) });
      }
    }
    setProgress(0, 0, "");
    if (linked.length) {
      const names = linked.join(", ");
      log(`direct-link wua: ${names} (0 MB copied)`);
      await refreshGames();
      setStatus("status.linked", { name: names });
    }
    if (errors.length) {
      const lines = errors.map((e) => {
        if (e.reason === "invalid") return t("import.wuaInvalid", { name: e.name });
        if (e.reason === "empty") return t("import.wuaEmpty", { name: e.name });
        if (e.reason === "ext") return t("import.wuaExt", { name: e.name });
        return `${e.name}: ${e.reason}`;
      });
      showDialog(t("import.wuaErrTitle"), lines.map((l) => `<p>${esc(l)}</p>`).join(""));
    }
  } finally {
    setProgress(0, 0, "");
    importingWua = false;
  }
}

async function pickWuaDirect() {
  if (running || importingWua) return;
  if (typeof window.showOpenFilePicker !== "function") {
    $("wuaFileInput").click();
    return;
  }
  let handles;
  try {
    handles = await window.showOpenFilePicker({
      multiple: true,
      types: [{ description: "Wii U Game Files (.wua/.wud/.wux/.wuhb/.iso/.rpx/.elf)", accept: { "application/octet-stream": [".wua", ".wud", ".wux", ".wuhb", ".iso", ".rpx", ".elf"] } }],
    });
  } catch {
    return;
  }
  if (handles && handles.length) await mountWuaDirectHandles(handles);
}

function importWua() {
  if (running || importingWua) return;
  const canDirect = typeof window.showOpenFilePicker === "function" && supportsDirectMount();
  if (settings.loadMode === "direct" && canDirect) {
    pickWuaDirect();
  } else if (settings.loadMode === "opfs" || !canDirect) {
    $("wuaFileInput").click();
  } else {
    promptLoadMode((mode) => (mode === "direct" ? pickWuaDirect() : $("wuaFileInput").click()));
  }
}

async function handleWuaImport(fileList) {
  if (running || importingWua || !fileList || !fileList.length) return;
  const files = [...fileList];
  importingWua = true;
  try {
    const needBytes = files.reduce((a, f) => a + (f.size || 0), 0);
    if (navigator.storage?.estimate && needBytes > 0) {
      try {
        const est = await navigator.storage.estimate();
        const free = (est.quota || 0) - (est.usage || 0);
        if (est.quota && needBytes > free) {
          showDialog(
            t("import.wuaErrTitle"),
            `<p>${esc(t("import.quotaExceeded", { need: (needBytes / 1e9).toFixed(2), free: Math.max(0, free / 1e9).toFixed(2) }))}</p>`
          );
          return;
        }
      } catch {}
    }
    setProgress(0, 0, t("import.validatingWua"));
    const res = await importWuaFiles(files, (done, all, mbps, name) =>
      setProgress(done, all, t("import.progress", { done: (done / 1e9).toFixed(2), total: (all / 1e9).toFixed(2), mbps: mbps.toFixed(0), path: name }))
    );
    setProgress(0, 0, "");
    if (res.imported.length || res.skipped.length) {
      const names = [...res.imported.map((x) => x.name), ...res.skipped].join(", ");
      log(`import wua: ${names} (${(res.totalBytes / 1e6).toFixed(1)} MB)`);
      await refreshGames();
      setStatus("status.imported", { name: names, gb: (res.totalBytes / 1e9).toFixed(2) });
    }
    if (res.errors.length) {
      const lines = res.errors.map((e) => {
        if (e.reason === "invalid") return t("import.wuaInvalid", { name: e.name });
        if (e.reason === "empty") return t("import.wuaEmpty", { name: e.name });
        if (e.reason === "ext") return t("import.wuaExt", { name: e.name });
        return `${e.name}: ${e.reason}`;
      });
      showDialog(t("import.wuaErrTitle"), lines.map((l) => `<p>${esc(l)}</p>`).join(""));
    }
  } finally {
    setProgress(0, 0, "");
    importingWua = false;
  }
}

$("wuaFileInput").onchange = (e) => {
  const files = e.target.files ? [...e.target.files] : [];
  e.target.value = "";
  if (files.length) handleWuaImport(files);
};

// Drag-and-drop .wua files onto the game library
(() => {
  const view = $("libraryView");
  const overlay = $("libDropOverlay");
  let depth = 0;
  const hasFiles = (e) => e.dataTransfer?.types && [...e.dataTransfer.types].includes("Files");
  view.addEventListener("dragenter", (e) => {
    if (running || !hasFiles(e)) return;
    e.preventDefault();
    depth++;
    overlay.hidden = false;
  });
  view.addEventListener("dragover", (e) => {
    if (running || !hasFiles(e)) return;
    e.preventDefault();
    e.dataTransfer.dropEffect = "copy";
  });
  view.addEventListener("dragleave", () => {
    depth = Math.max(0, depth - 1);
    if (depth === 0) overlay.hidden = true;
  });
  view.addEventListener("drop", async (e) => {
    depth = 0;
    overlay.hidden = true;
    if (running) return;
    e.preventDefault();
    const items = e.dataTransfer?.items ? [...e.dataTransfer.items] : [];
    const fallbackFiles = e.dataTransfer?.files ? [...e.dataTransfer.files] : [];
    const handlePromises = items
      .filter((it) => typeof it.getAsFileSystemHandle === "function")
      .map((it) => it.getAsFileSystemHandle().catch(() => null));
    const handles = (await Promise.all(handlePromises)).filter(Boolean);

    const runWithHandles = async (mode) => {
      const dirHandles = handles.filter((h) => h.kind === "directory");
      const fileHandles = handles.filter((h) => h.kind === "file");
      if (mode === "direct") {
        for (const dh of dirHandles) await mountFolderDirectHandle(dh);
        if (fileHandles.length) await mountWuaDirectHandles(fileHandles);
      } else {
        for (const dh of dirHandles) await copyFolderToOpfsHandle(dh);
        if (fileHandles.length) {
          const files = await Promise.all(fileHandles.map((fh) => fh.getFile()));
          await handleWuaImport(files);
        }
      }
    };

    if (handles.length && supportsDirectMount()) {
      if (settings.loadMode === "direct") await runWithHandles("direct");
      else if (settings.loadMode === "opfs") await runWithHandles("opfs");
      else promptLoadMode((mode) => runWithHandles(mode));
    } else if (fallbackFiles.length) {
      handleWuaImport(fallbackFiles);
    }
  });
})();

// ---------- emulator ----------

let module = null;
let running = null;
let paused = false;
let audio = null;
let wakeLock = null;
const input = new InputMapper();
const motion = new MotionManager();
const vpad = createVirtualGamePad($("vpadOverlay"), input);
window.cemuInput = input;
window.cemuMotion = motion;
const perf = { fps: 0, frames: 0, draws: 0, drawsPerSec: 0, mhz: 0, jit: null, shaders: 0, booted: false };

async function syncWakeLock() {
  if (!navigator.wakeLock) return;
  if (running && settings.keepAwake && document.visibilityState === "visible") {
    if (!wakeLock) {
      try { wakeLock = await navigator.wakeLock.request("screen"); } catch {}
    }
  } else if (wakeLock) {
    try { await wakeLock.release(); } catch {}
    wakeLock = null;
  }
}
document.addEventListener("visibilitychange", syncWakeLock);

function handleOutput(line) {
  if (line.startsWith("[Cemu] frames/s") || line.startsWith("[Cemu] jit funcs") || line.startsWith("[WebGPU] frame pace") || line.startsWith("[WebGPU] ms/s") || line.startsWith("[WebGPU] readback forced") || line.startsWith("[WebGPU] gpu thread") || line.startsWith("[WebGPU] cp ops") || line.startsWith("[WebGPU] detail") || line.startsWith("[WebGPU] passes") || line.startsWith("[WebGPU] draw breakdown") || line.startsWith("[WebGPU] streamout draws") || line.startsWith("[Cemu] fiber") || line.startsWith("[Cemu] guest thread") || line.startsWith("[Cemu] guest HLE") || line.startsWith("[Cemu] FPS:") || line.startsWith("[wasmjit]")) {
    const s = (window.cemuStatLines = window.cemuStatLines || []);
    s.push(Math.round(performance.now() / 1000) + " " + line);
    if (s.length > 2000) s.splice(0, s.length - 2000);
    if (!query.has("prof") && !line.startsWith("[Cemu] frames/s") && !line.startsWith("[Cemu] jit funcs")) return;
  }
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
    perf.jit = { f: +m[1], mb: (m[3] / 1024).toFixed(1) };
    if (!query.has("prof")) return;
  }
  if (line.startsWith("[Cemu] fiber switches/s") && !query.has("prof")) return;
  m = line.match(/shaders \d+ \((\d+) new\)/);
  if (m && +m[1] > 0) {
    perf.shaders += +m[1];
    if (!perf.booted && settings.notifyShader) notify("shaders", t("boot.shaders", { n: perf.shaders }), { iconName: "hourglass" });
  }
  log(line);
}

// Cemu-style notifications (with color, opacity, scale, friend-list gating)
const notes = new Map();
function notify(id, text, { img = null, iconName = null, ttl = 0 } = {}) {
  if (!settings.notify || settings.notifyPos === "off") return;
  const ov = $("notifyOverlay");
  ov.className = "notify-overlay " + (settings.notifyPos || "bl");
  let n = notes.get(id);
  if (!n) {
    n = document.createElement("div");
    ov.append(n);
    notes.set(id, n);
  }
  n.classList.remove("fade");
  n.style.color = settings.notifyColor || "#ffffff";
  n.style.opacity = String((+settings.notifyAlpha || 100) / 100);
  n.style.fontSize = Math.round(13 * (+settings.notifyScale || 100) / 100) + "px";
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

let cachedGpuName = "";
function updateWindowTitle() {
  if (!running) return;
  if (!cachedGpuName && module?._cemu_web_get_gpu_name) {
    const gn = readCString(module, module._cemu_web_get_gpu_name());
    if (gn && gn !== "WebGPU") cachedGpuName = gn;
  }
  const parts = [running.name];
  if (running.titleId) parts.push(`[${running.titleId.toUpperCase()}]`);
  if (running.regionLabel || running.version != null) {
    parts.push(`[${[running.regionLabel, running.version != null ? "v" + running.version : ""].filter(Boolean).join(" ")}]`);
  }
  parts.push(`[${perf.fps} FPS]`);
  if (cachedGpuName) parts.push(`[${cachedGpuName}]`);
  const full = parts.join(" ");
  $("titleInfo").textContent = full;
  document.title = `${running.name} [${perf.fps} FPS] — Cemu Web`;
  if ($("padFpsSpan")) $("padFpsSpan").textContent = settings.padView ? `(${perf.fps} FPS)` : "";
}

function updatePerf() {
  if (!running) return;
  if (!perf.booted && perf.draws > 0 && perf.fps > 0) {
    perf.booted = true;
    dismissNote("boot");
    if (perf.shaders && settings.notifyShader) notify("shaders", t("boot.shadersDone", { n: perf.shaders }), { iconName: "check", ttl: 3000 });
    else dismissNote("shaders");
  }
  const fps = $("fpsLabel");
  fps.textContent = `FPS: ${perf.fps}`;
  fps.className = "sb-field " + (perf.fps >= 50 ? "good" : perf.fps >= 25 || !perf.booted ? "" : "warn");
  $("cpuLabel").textContent = `CPU: ${perf.mhz.toFixed(0)} MHz`;
  updateWindowTitle();
  renderOverlay();
  updateAudioLabel();
}

function renderOverlay() {
  const ov = $("perfOverlay");
  ov.hidden = !running || settings.overlayPos === "off";
  if (ov.hidden) return;
  ov.className = "perf-overlay " + settings.overlayPos;
  ov.style.color = settings.overlayColor || "#ffffff";
  ov.style.opacity = String((+settings.overlayAlpha || 100) / 100);
  ov.style.fontSize = Math.round(13 * (+settings.overlayScale || 100) / 100) + "px";
  const lines = [];
  if (settings.ovFps) lines.push(`${t("ov.fps")}: ${perf.fps}`);
  if (settings.ovDraws) lines.push(`${t("ov.draws")}: ${perf.drawsPerSec || 0}`);
  if (settings.ovCpu) lines.push(`${t("ov.cpu")}: ${perf.mhz.toFixed(0)} MHz`);
  if (settings.ovRam && module?._cemu_web_get_mem_mb) lines.push(`${t("ov.ram")}: ${module._cemu_web_get_mem_mb()} MB`);
  if (settings.ovJit) lines.push(`${t("ov.jit")}: ${settings.jit ? (perf.jit ? t("ov.jitVal", perf.jit) : "…") : t("set.pos.off")}`);
  if (settings.ovAudio) lines.push(`${t("ov.audio")}: ${audioStateText()}`);
  ov.textContent = lines.join("\n");
  ov.hidden = lines.length === 0;
}

// ---------- Dual Screen (Separate GamePad View & Only GamePad Mode) ----------

function applyScreenMode() {
  input.setOnlyGamepad(settings.onlyGamepad);
  const btn = $("screenBtn");
  if (btn) {
    btn.hidden = !running;
    btn.textContent = t(settings.onlyGamepad ? "sb.screenGamepad" : "sb.screenTv");
    btn.title = t("sb.screenTitle");
    btn.classList.toggle("active", !!settings.onlyGamepad);
  }
  const padBtn = $("padViewBtn");
  if (padBtn) {
    padBtn.hidden = !running;
    padBtn.title = t("sb.padBtnTitle");
    padBtn.classList.toggle("active", !!settings.padView);
  }
  const dock = $("padDock");
  if (dock) dock.hidden = !running || !settings.padView;
  $("stage").classList.toggle("side-pad", !!settings.padView && settings.padLayout === "side");
  module?._cemu_web_set_pad_open?.(settings.padView ? 1 : 0);
}

function toggleOnlyGamepad() {
  settings.onlyGamepad = !settings.onlyGamepad;
  saveSettings();
  applyScreenMode();
  updateMenus();
  const msgKey = settings.onlyGamepad ? "status.screenGamepad" : "status.screenTv";
  setStatus(msgKey);
  if (running) notify("screen", t(msgKey), { iconName: "gamepad", ttl: 2200 });
}

function togglePadView() {
  settings.padView = !settings.padView;
  saveSettings();
  applyScreenMode();
  updateMenus();
  const msgKey = settings.padView ? "status.padViewOn" : "status.padViewOff";
  setStatus(msgKey);
  if (running) notify("padView", t(msgKey), { iconName: "dualScreen", ttl: 2200 });
}

// Draggable & resizable floating PiP GamePad dock (+ persisted rect + Pop-out mirror window)
let padPopoutWin = null;
function restorePadRect() {
  if (!settings.rememberPadPos || settings.padLayout === "side") return;
  try {
    const r = JSON.parse(localStorage.getItem("cemu.padRect") || "null");
    if (!r) return;
    const dock = $("padDock");
    if (r.width >= 240 && r.width <= 1600) dock.style.width = r.width + "px";
    if (typeof r.left === "number" && typeof r.top === "number") {
      dock.style.left = Math.max(0, r.left) + "px";
      dock.style.top = Math.max(0, r.top) + "px";
      dock.style.right = "auto";
      dock.style.bottom = "auto";
    }
  } catch {}
}
function savePadRect() {
  if (!settings.rememberPadPos || settings.padLayout === "side") return;
  const dock = $("padDock");
  if (!dock || dock.hidden) return;
  const rect = {
    left: parseFloat(dock.style.left),
    top: parseFloat(dock.style.top),
    width: Math.round(dock.getBoundingClientRect().width),
  };
  localStorage.setItem("cemu.padRect", JSON.stringify(rect));
}

(() => {
  let drag = null;
  let resize = null;
  $("padDockBar").addEventListener("mousedown", (e) => {
    if (e.target.closest("button") || settings.padLayout === "side") return;
    const dock = $("padDock");
    const r = dock.getBoundingClientRect();
    const sr = $("stage").getBoundingClientRect();
    drag = { ox: e.clientX - r.left, oy: e.clientY - r.top, sr };
    e.preventDefault();
  });
  $("padResizeHandle")?.addEventListener("mousedown", (e) => {
    if (settings.padLayout === "side") return;
    const dock = $("padDock");
    resize = { startX: e.clientX, startW: dock.getBoundingClientRect().width };
    e.preventDefault();
    e.stopPropagation();
  });
  window.addEventListener("mousemove", (e) => {
    if (drag) {
      const dock = $("padDock");
      const left = Math.max(0, Math.min(drag.sr.width - dock.offsetWidth, e.clientX - drag.sr.left - drag.ox));
      const top = Math.max(0, Math.min(drag.sr.height - dock.offsetHeight, e.clientY - drag.sr.top - drag.oy));
      dock.style.left = left + "px";
      dock.style.top = top + "px";
      dock.style.right = "auto";
      dock.style.bottom = "auto";
    } else if (resize) {
      const dock = $("padDock");
      const w = Math.max(240, Math.min(window.innerWidth - 32, Math.round(resize.startW + (e.clientX - resize.startX))));
      dock.style.width = w + "px";
    }
  });
  window.addEventListener("mouseup", () => {
    if (drag || resize) { drag = null; resize = null; savePadRect(); }
  });
  $("padLayoutBtn").onclick = () => {
    settings.padLayout = settings.padLayout === "side" ? "pip" : "side";
    saveSettings();
    applyScreenMode();
    if (settings.padLayout === "pip") restorePadRect();
  };
  $("padShotBtn").onclick = () => takeScreenshot(true);
  $("padPopoutBtn")?.addEventListener("click", () => {
    if (padPopoutWin && !padPopoutWin.closed) { padPopoutWin.focus(); return; }
    const pad = $("padCanvas");
    if (!pad || typeof pad.captureStream !== "function") return;
    padPopoutWin = window.open("", "cemu_web_gamepad", "width=854,height=480");
    if (!padPopoutWin) return;
    padPopoutWin.document.title = "Wii U GamePad — Cemu Web";
    padPopoutWin.document.body.style.cssText = "margin:0;background:#000;overflow:hidden;display:grid;place-items:center;height:100vh;";
    const vid = padPopoutWin.document.createElement("video");
    vid.autoplay = true; vid.muted = true; vid.playsInline = true;
    vid.style.cssText = "width:100%;height:100%;object-fit:contain;cursor:pointer;";
    vid.srcObject = pad.captureStream(60);
    // Forward touch/mouse events from pop-out window back to GamePad touch input!
    const sendTouch = (ev, down) => {
      const r = vid.getBoundingClientRect();
      if (!r.width || !r.height) return;
      const x = Math.round(((ev.clientX - r.left) / r.width) * 854);
      const y = Math.round(((ev.clientY - r.top) / r.height) * 480);
      module?._cemu_web_set_pad_mouse?.(x, y, down ? 1 : 0);
    };
    let down = false;
    vid.addEventListener("mousedown", (ev) => { if (ev.button === 0) { down = true; sendTouch(ev, true); } });
    vid.addEventListener("mousemove", (ev) => { if (down) sendTouch(ev, true); });
    padPopoutWin.addEventListener("mouseup", (ev) => { if (down) { down = false; sendTouch(ev, false); } });
    padPopoutWin.document.body.append(vid);
  });
})();

// Dynamic TV WebGPU swapchain resize observer (quantized to clean 16:9 tiers to avoid log-drawer churn)
if (typeof ResizeObserver !== "undefined") {
  let tvRzTimer = 0;
  let lastTvW = 1280, lastTvH = 720;
  new ResizeObserver(() => {
    if (!running || !module?._cemu_web_set_window_size) return;
    clearTimeout(tvRzTimer);
    tvRzTimer = setTimeout(() => {
      const c = $("canvas");
      const r = c?.getBoundingClientRect();
      if (!r || r.width < 100 || r.height < 100) return;
      const dpr = Math.min(2, window.devicePixelRatio || 1);
      const effW = Math.round(r.width * dpr);
      const [w, h] = effW >= 2200 ? [2560, 1440] : (effW >= 1500 ? [1920, 1080] : [1280, 720]);
      if (w !== lastTvW || h !== lastTvH) {
        lastTvW = w; lastTvH = h;
        module._cemu_web_set_window_size(w, h, dpr);
      }
    }, 200);
  }).observe($("stage"));
}

function applyLiveVideoSettings() {
  $("stage").classList.toggle("fill", settings.scaling === "fill");
  $("stage").classList.toggle("pixelated", +settings.upscaleFilter === 3);
  if (module) {
    module._cemu_web_set_vsync?.(+settings.vsync || 0);
    module._cemu_web_set_upside_down?.(settings.upsideDown ? 1 : 0);
    module._cemu_web_set_gamma?.(settings.overrideGamma ? 1 : 0, +settings.targetGamma || 2.2, settings.displaySrgb ? 0.0 : (+settings.displayGamma || 2.2));
    module._cemu_web_set_scale_filter?.(+settings.upscaleFilter || 0, +settings.downscaleFilter || 0);
    module._cemu_web_set_perf_flags?.(
      settings.disableAniso ? 1 : 0,
      settings.lowEndBlit ? 1 : 0,
      +settings.texCacheBudgetMB || 0,
      settings.drawdoneSync ? 1 : 0
    );
  }
  applyScreenMode();
}

const PERF_PRESETS = {
  standard: {
    renderScale: 100, shadowScale: 100, halfResTextures: false, disableStrictMul: false,
    disableAniso: false, lowEndBlit: false, texCacheBudgetMB: 0, drawdoneSync: false,
    upscaleFilter: 1, audioDelay: 4,
  },
  balanced: {
    renderScale: 75, shadowScale: 50, halfResTextures: false, disableStrictMul: false,
    disableAniso: true, lowEndBlit: true, texCacheBudgetMB: 384, drawdoneSync: false,
    upscaleFilter: 0, audioDelay: 6,
  },
  potato: {
    renderScale: 67, shadowScale: 25, halfResTextures: true, disableStrictMul: true,
    disableAniso: true, lowEndBlit: true, texCacheBudgetMB: 256, drawdoneSync: false,
    upscaleFilter: 0, audioDelay: 8,
  },
  ultra360: {
    renderScale: 50, shadowScale: 25, halfResTextures: true, disableStrictMul: true,
    disableAniso: true, lowEndBlit: true, texCacheBudgetMB: 192, drawdoneSync: false,
    upscaleFilter: 0, audioDelay: 8,
  },
};
const PERF_CYCLE_ORDER = ["standard", "balanced", "potato", "ultra360"];

function detectMatchingPerfPreset() {
  for (const [name, p] of Object.entries(PERF_PRESETS)) {
    if (
      +settings.renderScale === p.renderScale &&
      +settings.shadowScale === p.shadowScale &&
      !!settings.halfResTextures === p.halfResTextures &&
      !!settings.disableStrictMul === p.disableStrictMul &&
      !!settings.disableAniso === p.disableAniso &&
      !!settings.lowEndBlit === p.lowEndBlit &&
      +settings.texCacheBudgetMB === p.texCacheBudgetMB
    ) {
      return name;
    }
  }
  return "custom";
}

function syncPerfInputsInDialog() {
  const dlg = $("settingsDlg");
  if (!dlg || !dlg.open) return;
  for (const k of ["perfPreset", "renderScale", "shadowScale", "halfResTextures", "disableStrictMul", "disableAniso", "lowEndBlit", "texCacheBudgetMB", "drawdoneSync", "upscaleFilter", "audioDelay", "jitSimdPs"]) {
    const el = dlg.querySelector(`[data-set="${k}"]`);
    if (!el) continue;
    if (el.type === "checkbox") el.checked = !!settings[k];
    else el.value = String(settings[k]);
  }
  if ($("audioDelayOut")) $("audioDelayOut").textContent = `${+settings.audioDelay * 12} ms`;
}

function applyPerfPreset(name, announce = true) {
  const p = PERF_PRESETS[name];
  if (!p) return;
  const needRestart = running && (
    +settings.renderScale !== p.renderScale ||
    +settings.shadowScale !== p.shadowScale ||
    !!settings.halfResTextures !== p.halfResTextures ||
    !!settings.disableStrictMul !== p.disableStrictMul
  );
  Object.assign(settings, p, { perfPreset: name });
  if (name === "potato" || name === "ultra360") {
    // Only drop to single-core recompiler on 2-core machines; keep Auto/Multi on 4+ core N100/i3
    if (navigator.hardwareConcurrency && navigator.hardwareConcurrency <= 2 && +settings.cpuMode === 4) {
      settings.cpuMode = 1;
    }
  }
  audio?.setDelayBlocks(+settings.audioDelay);
  saveSettings();
  applyLiveVideoSettings();
  syncPerfInputsInDialog();
  updateMenus();
  if (announce) {
    const modeLbl = t("perf.short." + name);
    const key = needRestart ? "perf.statusSetNextRun" : "perf.statusSet";
    setStatus(key, { mode: modeLbl });
    notify("perf", t(key, { mode: modeLbl }), { iconName: "speed", ttl: 3000 });
  }
}

function renderPerfModeUi() {
  const cur = settings.perfPreset || detectMatchingPerfPreset();
  const btn = $("perfModeBtn");
  const lbl = $("perfModeLabel");
  if (lbl) lbl.textContent = t("perf.short." + cur);
  if (btn) btn.classList.toggle("active", cur !== "standard");
  const menu = $("perfModeMenu");
  if (!menu) return;
  const presetRows = [
    ["standard", t("perf.standard")],
    ["balanced", t("perf.balanced")],
    ["potato", t("perf.potato")],
    ["ultra360", t("perf.ultra360")],
  ].map(([id, text]) =>
    `<button data-action="setPerfPreset" data-preset="${id}"><span>${esc(text)}</span><span class="check">${check(cur === id)}</span></button>`
  ).join("");
  const toggleRows = [
    ["halfResTextures", t("set.halfResTextures")],
    ["disableStrictMul", t("set.disableStrictMul")],
    ["disableAniso", t("set.disableAniso")],
    ["lowEndBlit", t("set.lowEndBlit")],
  ].map(([flag, text]) =>
    `<button data-action="togglePerfFlag" data-flag="${flag}"><span>${esc(text)}</span><span class="check">${check(!!settings[flag])}</span></button>`
  ).join("");
  menu.innerHTML = presetRows + "<hr>" + toggleRows;
}

// ---------- Screenshot capture (crisp WebGPU readback -> Clipboard + PNG) ----------

function takeScreenshot(padView = false) {
  if (!running || !module?._cemu_web_request_screenshot) return;
  const beforeSeq = module._cemu_web_screenshot_seq();
  module._cemu_web_request_screenshot(padView ? 1 : 0);
  let tries = 0;
  const poll = setInterval(() => {
    tries++;
    if (tries > 60) { clearInterval(poll); return; }
    if (module._cemu_web_screenshot_seq() === beforeSeq) return;
    clearInterval(poll);
    const w = module._cemu_web_screenshot_w();
    const h = module._cemu_web_screenshot_h();
    const ptr = module._cemu_web_screenshot_ptr() >>> 0;
    if (!w || !h || !ptr) return;
    const rgba = new Uint8ClampedArray(module.HEAPU8.buffer, ptr, w * h * 4).slice();
    const c = document.createElement("canvas");
    c.width = w; c.height = h;
    c.getContext("2d").putImageData(new ImageData(rgba, w, h), 0, 0);
    c.toBlob(async (blob) => {
      if (!blob) return;
      let copied = false;
      try {
        if (navigator.clipboard?.write && window.ClipboardItem) {
          await navigator.clipboard.write([new ClipboardItem({ "image/png": blob })]);
          copied = true;
        }
      } catch {}
      if (settings.saveScreenshot) {
        const d = new Date();
        const pad2 = (n) => String(n).padStart(2, "0");
        const fn = `Screenshot_${d.getFullYear()}-${pad2(d.getMonth() + 1)}-${pad2(d.getDate())}_${pad2(d.getHours())}-${pad2(d.getMinutes())}-${pad2(d.getSeconds())}${padView ? "_GamePad" : ""}.png`;
        const url = URL.createObjectURL(blob);
        const a = document.createElement("a");
        a.href = url; a.download = fn; a.click();
        setTimeout(() => URL.revokeObjectURL(url), 4000);
        setStatus("status.screenshotOk");
        notify("shot", t("status.screenshotOk"), { iconName: "camera", ttl: 2400 });
      } else if (copied) {
        setStatus("status.screenshotClip");
        notify("shot", t("status.screenshotClip"), { iconName: "camera", ttl: 2400 });
      }
    }, "image/png");
  }, 30);
}

// ---------- NFC / Amiibo ----------

function renderNfcMenu() {
  const host = $("nfcRecentList");
  if (!host) return;
  host.innerHTML = "";
  const list = getRecentNfc();
  if (!list.length) {
    const b = document.createElement("button");
    b.disabled = true;
    b.textContent = t("nfc.recentEmpty");
    host.append(b);
    return;
  }
  for (const item of list) {
    const b = document.createElement("button");
    b.disabled = !running;
    b.innerHTML = `<i data-icon="nfc"></i><span>${esc(item.name)}</span>`;
    applyIcons(b);
    b.onclick = () => triggerNfcPath(item.wasmPath, item.name);
    host.append(b);
  }
}

function triggerNfcPath(wasmPath, label) {
  if (!running || !module?._cemu_web_touch_nfc) return;
  const ptr = module._cemu_web_nfc_path_buf();
  const bytes = new TextEncoder().encode(wasmPath + "\0");
  module.HEAPU8.set(bytes.subarray(0, 511), ptr);
  const err = module._cemu_web_touch_nfc(ptr);
  if (err === 0) {
    setStatus("status.nfcOk", { name: label });
    notify("nfc", t("status.nfcOk", { name: label }), { iconName: "nfc", ttl: 2800 });
  } else {
    setStatus("status.nfcErr", { code: err });
    notify("nfc", t("status.nfcErr", { code: err }), { iconName: "nfc", ttl: 3000 });
  }
}

async function handleNfcFile(file) {
  if (!file || !running) return;
  const wasmPath = await stageNfcFile(file.name, await file.arrayBuffer());
  renderNfcMenu();
  triggerNfcPath(wasmPath, file.name);
}

$("nfcFileInput").onchange = (e) => {
  const f = e.target.files?.[0];
  e.target.value = "";
  if (f) handleNfcFile(f);
};

// Drag-and-drop Amiibo .bin onto game stage (matches native wxAmiiboDropTarget!)
$("stage").addEventListener("dragover", (e) => {
  if (!running) return;
  e.preventDefault();
  $("stage").classList.add("drop-active");
});
$("stage").addEventListener("dragleave", () => $("stage").classList.remove("drop-active"));
$("stage").addEventListener("drop", (e) => {
  $("stage").classList.remove("drop-active");
  if (!running) return;
  e.preventDefault();
  const f = e.dataTransfer?.files?.[0];
  if (f) handleNfcFile(f);
});

// ---------- CPU Timer Speed & Debug Log Flags ----------

const TIMER_SPEEDS = [
  [0, "8x"], [1, "4x"], [2, "2x"], [3, "1x"], [4, "0.5x"], [5, "0.25x"], [6, "0.125x"],
];

function setTimerShift(shift) {
  settings.timerShift = shift;
  saveSettings();
  module?._cemu_web_set_timer_shift?.(shift);
  updateMenus();
  const label = TIMER_SPEEDS.find((x) => x[0] === shift)?.[1] || "1x";
  setStatus("status.timerSpeed", { s: label });
  if (running) notify("speed", t("status.timerSpeed", { s: label }), { iconName: "speed", ttl: 2000 });
}

// Native Cemu log channels matching Cemu/src/Cemu/Logging/CemuLogging.h (enum class LogType)
const LOG_GROUPS = [
  ["COS / Core", [
    [2, "Unsupported API calls"],
    [61, "Invalid API usage"],
    [17, "Coreinit Logging (OSReport)"],
    [0, "coreinit File-Access API"],
    [3, "coreinit Thread-Synchronization API"],
    [8, "coreinit Memory API"],
    [15, "coreinit MP API"],
    [16, "coreinit Thread API"],
    [18, "coreinit Memory Mapping API"],
    [22, "coreinit Alarm API"],
    [1, "GX2 API"],
    [4, "Audio (AX/SND) API"],
    [5, "Input (VPAD/KPAD) API"],
    [6, "Socket / nsysnet API"],
    [7, "nn_save API"],
    [9, "H264 Decoder API"],
    [13, "nn_nfp (Amiibo) API"],
    [20, "nn_aoc (DLC) API"],
    [21, "nn_pdm API"],
    [23, "nn_olv API"],
    [24, "nn_fp (Friends) API"],
    [25, "nn_boss (SpotPass) API"],
    [26, "nn_sl API"],
    [39, "ProcUI API"],
    [40, "PRUDP API"],
    [41, "nlibcurl API"],
    [43, "NFC API"],
    [44, "NTAG API"],
    [45, "SWKBD API"],
    [46, "DSU Provider"],
    [60, "Recompiler"],
  ]],
  ["IPC", [
    [19, "PPC IPC"],
  ]],
  ["Latte / GPU", [
    [10, "OpenGL / Renderer debug"],
    [11, "Texture cache warnings"],
    [12, "Vulkan / WebGPU validation"],
    [14, "Graphic pack patches"],
    [29, "Texture readback"],
  ]],
];

function getLogFlagsBigInt() {
  if (!settings.logEnabled) return 0n;
  try { return BigInt("0x" + (settings.logFlagsHex || "0")); } catch { return 0n; }
}
function applyLogFlags() {
  if (!module?._cemu_web_set_log_flags) return;
  const v = getLogFlagsBigInt();
  module._cemu_web_set_log_flags(Number(v & 0xffffffffn), Number((v >> 32n) & 0xffffffffn));
  module._cemu_web_set_advanced_ppc_log?.(settings.advancedPpcLog ? 1 : 0);
}

// ---------- Launch Game ----------

let launching = false;

async function launchGame(g) {
  if (running || launching) return;
  launching = true;
  try {
    if (g.base.e.gameUrl === "/local") {
      setStatus("status.scanning");
      const swOk = await ensureLocalSwReady();
      const mountIds = [...new Set([g.base, g.update, g.dlc].map((p) => p?.e.mountId).filter(Boolean))];
      for (const mid of mountIds) {
        const granted = await ensureMountGrantedById(mid);
        if (!granted) {
          showDialog(t("import.unsupportedTitle"), `<p>${esc(t("local.permDenied"))}</p>`);
          await updateLocalPermBanner();
          return;
        }
      }
      const localTargets = [g.base, g.update, g.dlc]
        .filter((p) => p && p.e.gameUrl === "/local" && p.e.launchPath)
        .map((p) => p.e.launchPath.replace(/^\/game\//, ""));
      setProgress(0, 0, t("local.indexing", { n: 0, name: displayName(g) }));
      let scopedListing = null;
      try {
        scopedListing = await buildScopedLocalListing(localTargets, (n, target) => {
          setProgress(0, 0, t("local.indexing", { n, name: target }));
        });
      } finally {
        setProgress(0, 0, "");
      }
      const directOk = await prepareLocalFsBridge(scopedListing);
      if (!directOk && !swOk) {
        showDialog(
          t("import.unsupportedTitle"),
          `<p>${esc(t("local.swFailed"))}</p><p style="margin-top:8px"><button class="win-btn primary" onclick="location.reload()">Reload (F5)</button></p>`
        );
        return;
      }
    }
    const td = tdata(g.titleId);
    td.last = Date.now();
    saveTitleData();
    const gp = await loadGameProfile(g.titleId);
    const extraTitles = [...new Set(
      [g.update?.e.launchPath, g.dlc?.e.launchPath].filter((p) => p && p !== g.base.e.launchPath)
    )];
    await startEmulator(g.base.e.launchPath, g.base.e.gameUrl, {
      name: displayName(g),
      icon: g.icon,
      titleId: g.titleId,
      version: g.version,
      regionLabel: regionText(g.base.meta.region),
      gameProfile: gp,
      subPath: g.base.e.subPath || "",
      extraTitles,
    });
  } catch (err) {
    log(`launch failed: ${err?.stack || err}`);
    showDialog(t("import.unsupportedTitle"), `<p>${esc(String(err?.message || err))}</p>`);
  } finally {
    launching = false;
  }
}

async function startEmulator(path, gameUrl, info = {}) {
  if (running) return;
  const gp = info.gameProfile || null;
  if (gp?.startWithPadView) settings.onlyGamepad = true;

  // Auto-install bundled open-source Wii U system fonts into OPFS if not present
  ensureSharedFontsInstalled().catch(() => {});

  // Apply per-game controller overrides (all 8 players) if set
  const activeSlots = controllers.map((c) => ({ ...c, extraDevices: [...(c.extraDevices || [])] }));
  let hasProfileCtrlOverride = false;
  if (Array.isArray(gp?.controllers)) {
    for (let i = 0; i < Math.min(MAX_PLAYERS, gp.controllers.length); i++) {
      const ov = gp.controllers[i];
      if (ov?.type) { activeSlots[i].type = ov.type; hasProfileCtrlOverride = true; }
      if (ov?.profile && profiles[ov.profile]) { activeSlots[i].profile = ov.profile; hasProfileCtrlOverride = true; }
    }
  } else {
    if (gp?.controllerType) { activeSlots[0].type = gp.controllerType; hasProfileCtrlOverride = true; }
    if (gp?.controllerProfile && profiles[gp.controllerProfile]) { activeSlots[0].profile = gp.controllerProfile; hasProfileCtrlOverride = true; }
  }
  input.setControllers(activeSlots, profiles);

  const gfxEnv = await buildGfxPacksEnv();
  cachedGpuName = "";
  running = { path, ...info, hasProfileCtrlOverride };
  ensureAudio();
  log(`start ${path}`);
  $("libraryView").hidden = true;
  $("gameView").hidden = false;
  const name = info.name || decodeURIComponent(path.split("/").pop());
  running.name = name;
  updateWindowTitle();
  $("fpsLabel").hidden = false;
  $("cpuLabel").hidden = false;
  applyLiveVideoSettings();
  if (settings.padView) restorePadRect();
  paused = false;
  updatePauseUi();
  applyVpadUi();
  updateMenus();
  syncWakeLock();
  setStatus("status.running");
  notify("boot", t("boot.starting", { name }), { img: info.icon, iconName: info.icon ? null : "play" });
  if (settings.notifyProfile) {
    notify("ctrl", t("boot.profile", { name: activeSlots[0].profile }), { iconName: "gamepad", ttl: 2600 });
  }
  if (input.profile.mouseLook) showLockHint(false);

  if (info.titleId) {
    setInterval(() => {
      if (document.visibilityState !== "visible") return;
      tdata(info.titleId).playMin++;
      saveTitleData();
    }, 60000);
  }

  const noJit = !settings.jit || +settings.cpuMode === 0 || gp?.cpuMode === "Single-core interpreter" || query.has("nojit");
  const useNullGpu = settings.renderer !== "webgpu" || gp?.graphicsApi === 0 || query.has("nogpu");
  const ctrlListEnv = query.get("controller") === "pro"
    ? "pro,none,none,none,none,none,none,none"
    : activeSlots.map((s) => s.type || "none").join(",");
  const wiimoteExtEnv = activeSlots.map((s) => {
    const pr = profiles[s.profile] || profiles.default || defaultProfile();
    return (pr.wiimoteNunchuk ? 1 : 0) | (pr.wiimoteMotionPlus !== false ? 2 : 0);
  }).join(",");
  const chCode = settings.audioChannels === "mono" ? 0 : (settings.audioChannels === "surround" ? 2 : 1);
  const logFlagsBig = getLogFlagsBigInt();

  module = await CemuModule({
    locateFile: (p) => "/build/" + p,
    print: handleOutput,
    printErr: handleOutput,
    canvas: $("canvas"),
    preRun: [(m) => {
      m.ENV.CEMU_USER_DIR = "/opfs/cemu";
      if (gameUrl) m.ENV.CEMU_GAME_URL = gameUrl;
      if (info.subPath) m.ENV.CEMU_WEB_LAUNCH_SUBPATH = info.subPath;
      if (info.extraTitles?.length) m.ENV.CEMU_WEB_EXTRA_TITLES = info.extraTitles.join("\n");
      if (navigator.gpu && !useNullGpu) {
        m.ENV.CEMU_WEB_CANVAS = "1";
        m.ENV.CEMU_WEB_PAD_CANVAS = "1";
      }
      if (settings.powerPref && settings.powerPref !== "default") m.ENV.CEMU_WEB_POWER_PREF = settings.powerPref;
      if (noJit) m.ENV.CEMU_NOJIT = "1";
      m.ENV.CEMU_WEB_CONTROLLERS = ctrlListEnv;
      m.ENV.CEMU_WEB_WIIMOTE_EXT = wiimoteExtEnv;
      m.ENV.CEMU_WEB_CONSOLE_LANG = String(+settings.consoleLang ?? 1);
      m.ENV.CEMU_WEB_CPU_MODE = String(+settings.cpuMode ?? 4);
      m.ENV.CEMU_WEB_ACCOUNT_ID = settings.accountId || "80000001";
      m.ENV.CEMU_WEB_NET_SERVICE = String(+settings.netService || 0);
      if (settings.proxyServer) m.ENV.CEMU_WEB_PROXY_SERVER = settings.proxyServer;
      m.ENV.CEMU_WEB_AUDIO_DELAY = String(+settings.audioDelay || 4);
      m.ENV.CEMU_WEB_TV_CHANNELS = String(chCode);
      m.ENV.CEMU_WEB_TV_VOLUME = String(getVolume());
      m.ENV.CEMU_WEB_PAD_VOLUME = String(+settings.padVolume ?? 70);
      m.ENV.CEMU_WEB_PORTAL_VOLUME = String(+settings.portalVolume ?? 70);
      m.ENV.CEMU_WEB_BOOT_SOUND = settings.bootSound !== false ? "1" : "0";
      m.ENV.CEMU_WEB_AUDIO_AUX_ONLY = settings.audioAuxOnly ? "1" : "0";
      m.ENV.CEMU_WEB_VSYNC = String(+settings.vsync || 0);
      m.ENV.CEMU_WEB_UPSIDE_DOWN = settings.upsideDown ? "1" : "0";
      m.ENV.CEMU_WEB_DRAWDONE_SYNC = (settings.drawdoneSync || query.has("drawdonesync")) ? "1" : "0";
      m.ENV.CEMU_WEB_ASYNC_COMPILE = settings.asyncCompile ? "1" : "0";
      m.ENV.CEMU_WEB_RENDER_SCALE = String(query.has("renderscale") ? +query.get("renderscale") : (+settings.renderScale || 100));
      m.ENV.CEMU_WEB_SHADOW_SCALE = String(query.has("shadowscale") ? +query.get("shadowscale") : (+settings.shadowScale || 100));
      m.ENV.CEMU_WEB_HALF_RES_TEX = (settings.halfResTextures || query.has("halfres")) ? "1" : "0";
      m.ENV.CEMU_WEB_NO_ANISO = (settings.disableAniso || query.has("noaniso")) ? "1" : "0";
      m.ENV.CEMU_WEB_NO_STRICT_MUL = (settings.disableStrictMul || query.has("nostrictmul")) ? "1" : "0";
      m.ENV.CEMU_WEB_LOW_END_BLIT = (settings.lowEndBlit || query.has("lowendblit")) ? "1" : "0";
      m.ENV.CEMU_WEB_TEX_BUDGET_MB = String(+settings.texCacheBudgetMB || 0);
      m.ENV.CEMU_WEB_JIT_SIMD_PS = settings.jitSimdPs !== false ? "1" : "0";
      m.ENV.CEMU_WEB_GAMMA = `${settings.overrideGamma ? 1 : 0},${+settings.targetGamma || 2.2},${settings.displaySrgb ? 0 : (+settings.displayGamma || 2.2)}`;
      m.ENV.CEMU_WEB_SCALE_FILTER = `${+settings.upscaleFilter || 0},${+settings.downscaleFilter || 0}`;
      m.ENV.CEMU_WEB_TIMER_SHIFT = String(+settings.timerShift ?? 3);
      m.ENV.CEMU_WEB_PAD_OPEN = settings.padView ? "1" : "0";
      m.ENV.CEMU_WEB_ADVANCED_PPC_LOG = settings.advancedPpcLog ? "1" : "0";
      if (settings.dumpFlags) m.ENV.CEMU_WEB_DUMP_FLAGS = String(+settings.dumpFlags);
      if (settings.usbMask) m.ENV.CEMU_WEB_EMULATED_USB = String(+settings.usbMask);
      if (settings.gdbEnable) {
        m.ENV.CEMU_WEB_GDB_ENABLE = "1";
        m.ENV.CEMU_WEB_GDB_PORT = String(+settings.gdbPort || 1337);
      }
      if (gfxEnv) m.ENV.CEMU_WEB_GFX_PACKS = gfxEnv;
      if (logFlagsBig > 0n && !query.has("logflags")) m.ENV.CEMU_LOG_FLAGS = "0x" + logFlagsBig.toString(16);

      if (query.has("rtstats") || query.has("showfmt")) m.ENV.CEMU_WEB_RTSTATS = "1";
      if (query.has("showfmt")) m.ENV.CEMU_WEB_SHOWFMT = query.get("showfmt");
      if (query.has("showw")) m.ENV.CEMU_WEB_SHOWW = query.get("showw");
      if (query.has("psovr")) m.ENV.CEMU_WEB_PSOVR = query.get("psovr");
      if (query.has("drawdonesync")) m.ENV.CEMU_WEB_DRAWDONE_SYNC = "1";
      if (query.has("fbkexact")) m.ENV.CEMU_WEB_FBK_EXACT = "1";
      if (query.has("nodirectbc")) m.ENV.CEMU_WEB_NO_DIRECT_BC = "1";
      if (query.has("dumpshaders")) m.ENV.CEMU_WEB_DUMP_FAILED_SHADERS = "1";
      if (query.has("hlestats")) m.ENV.CEMU_WEB_HLESTATS = "1";
      if (query.has("prof")) m.ENV.CEMU_WEB_PROF = "1";
      if (query.has("dumpgs")) m.ENV.CEMU_WEB_DUMP_GS = "1";
      if (query.has("logflags")) m.ENV.CEMU_LOG_FLAGS = query.get("logflags");
    }],
  });
  window.cemu = module;
  window.cemuSetPsOverride = (spec) => {
    const bytes = new TextEncoder().encode(spec + "\0");
    const ptr = module._cemu_web_debug_psovr_buf();
    module.HEAPU8.set(bytes.subarray(0, 65535), ptr);
    module._cemu_web_debug_set_psovr(ptr);
  };
  if (audio) audio.module = module;
  input.attach(module, $("canvas"), $("padCanvas"));
  motion.attach(module);
  applyLiveVideoSettings();
  const netBridge = new CemuNetBridge();
  const relayUrl = (settings.netRelayUrl || "").trim();
  if (!query.has("nonet") && (isLocalDevHost || query.has("wsnet") || relayUrl)) {
    netBridge.attach(module, relayUrl || null);
  } else {
    netBridge.markOffline(module);
  }
  window.__cemuNetBridge = netBridge;
  module.callMain([path]);
}

// ---------- Wii U System UI Bridge (swkbd, nn::erreula, native overlay notifications) ----------

const swkbdDlg = $("swkbdDlg");
const swkbdInput = $("swkbdInput");
const swkbdInfo = $("swkbdInfo");
const swkbdCount = $("swkbdCount");
let swkbdMaxLen = 64;
let swkbdKeyboardOnly = false;
let swkbdInitialText = "";

function pushSwkbdTextToWasm(text, confirm) {
  if (!module?._cemu_web_swkbd_buf || !module?._cemu_web_swkbd_set_text) return;
  const bytes = new TextEncoder().encode(String(text || ""));
  const maxBytes = 16383;
  const n = Math.min(bytes.length, maxBytes);
  const ptr = module._cemu_web_swkbd_buf();
  module.HEAPU8.set(bytes.subarray(0, n), ptr);
  module.HEAPU8[ptr + n] = 0;
  module._cemu_web_swkbd_set_text(ptr, confirm ? 1 : 0);
}

function updateSwkbdCounter() {
  if (swkbdCount && swkbdInput) {
    swkbdCount.textContent = `${swkbdInput.value.length} / ${swkbdMaxLen}`;
  }
}

swkbdInput?.addEventListener("input", () => {
  if (swkbdInput.value.length > swkbdMaxLen) {
    swkbdInput.value = swkbdInput.value.slice(0, swkbdMaxLen);
  }
  updateSwkbdCounter();
  if (swkbdKeyboardOnly) pushSwkbdTextToWasm(swkbdInput.value, false);
});

swkbdInput?.addEventListener("keydown", (e) => {
  if (e.key === "Enter") {
    e.preventDefault();
    pushSwkbdTextToWasm(swkbdInput.value, true);
    if (swkbdDlg?.open) swkbdDlg.close();
  }
});

$("swkbdClear")?.addEventListener("click", () => {
  if (!swkbdInput) return;
  swkbdInput.value = "";
  updateSwkbdCounter();
  if (swkbdKeyboardOnly) pushSwkbdTextToWasm("", false);
  swkbdInput.focus();
});

$("swkbdOk")?.addEventListener("click", () => {
  if (!swkbdInput) return;
  pushSwkbdTextToWasm(swkbdInput.value, true);
  if (swkbdDlg?.open) swkbdDlg.close();
});

swkbdDlg?.addEventListener("cancel", (e) => {
  // Submitting initial text on Escape prevents games from waiting forever on SwkbdIsDecideOkButton
  e.preventDefault();
  pushSwkbdTextToWasm(swkbdInput ? swkbdInput.value : swkbdInitialText, true);
  swkbdDlg.close();
});

window.__cemuOnSwkbdAppear = (initialText, infoText, maxLen, keyboardOnly) => {
  input.releaseAll();
  if (document.pointerLockElement) document.exitPointerLock?.();
  swkbdMaxLen = Math.max(1, Math.min(4095, Number(maxLen) || 64));
  swkbdKeyboardOnly = !!keyboardOnly;
  swkbdInitialText = String(initialText || "");
  if (swkbdInfo) {
    const info = String(infoText || "").trim();
    swkbdInfo.textContent = info;
    swkbdInfo.hidden = !info;
  }
  if (swkbdInput) {
    swkbdInput.maxLength = swkbdMaxLen;
    swkbdInput.value = swkbdInitialText.slice(0, swkbdMaxLen);
  }
  updateSwkbdCounter();
  if (swkbdDlg && !swkbdDlg.open) swkbdDlg.showModal();
  requestAnimationFrame(() => {
    swkbdInput?.focus();
    swkbdInput?.select();
  });
};

window.__cemuOnSwkbdDisappear = () => {
  if (swkbdDlg?.open) swkbdDlg.close();
};

const erreulaDlg = $("erreulaDlg");
const erreulaTitle = $("erreulaTitle");
const erreulaCode = $("erreulaCode");
const erreulaText = $("erreulaText");
const erreulaBtn1 = $("erreulaBtn1");
const erreulaBtn2 = $("erreulaBtn2");

function selectErrEulaButton(idx) {
  module?._cemu_web_erreula_select?.(idx);
  if (erreulaDlg?.open) erreulaDlg.close();
}

erreulaBtn1?.addEventListener("click", () => selectErrEulaButton(0));
erreulaBtn2?.addEventListener("click", () => selectErrEulaButton(1));
erreulaDlg?.addEventListener("cancel", (e) => {
  e.preventDefault();
  selectErrEulaButton(0);
});

window.__cemuOnErrEulaAppear = (errorType, errorCode, title, text, btn1, btn2) => {
  input.releaseAll();
  if (document.pointerLockElement) document.exitPointerLock?.();
  if (erreulaTitle) erreulaTitle.textContent = (title && title.trim()) ? title : t("sys.erreulaDefault");
  if (erreulaCode) {
    if (errorCode && errorCode > 0) {
      const hi = String(Math.floor(errorCode / 10000)).padStart(3, "0");
      const lo = String(errorCode % 10000).padStart(4, "0");
      erreulaCode.textContent = t("sys.errCode", { code: `${hi}-${lo}` });
      erreulaCode.hidden = false;
    } else {
      erreulaCode.hidden = true;
    }
  }
  if (erreulaText) {
    const body = (text && text.trim()) ? text : (errorCode > 0 ? "" : t("sys.unknownErr"));
    erreulaText.textContent = body;
  }
  // ErrorDialogType: 0=Code, 1=Text, 2=TextOneButton, 3=TextTwoButton
  if (erreulaBtn1) {
    erreulaBtn1.textContent = (btn1 && btn1.trim()) ? btn1 : (errorType >= 2 ? "Yes" : t("dlg.ok"));
  }
  if (erreulaBtn2) {
    if (errorType === 3) {
      erreulaBtn2.textContent = (btn2 && btn2.trim()) ? btn2 : "No";
      erreulaBtn2.hidden = false;
    } else {
      erreulaBtn2.hidden = true;
    }
  }
  if (erreulaDlg && !erreulaDlg.open) erreulaDlg.showModal();
  requestAnimationFrame(() => erreulaBtn1?.focus());
};

window.__cemuOnErrEulaDisappear = () => {
  if (erreulaDlg?.open) erreulaDlg.close();
};

window.__cemuPushNotification = (text, durationMs) => {
  if (!text) return;
  const s = String(text);
  if (!settings.notifyFriends && /friend|online|playing/i.test(s)) return;
  notify("cemu_" + Date.now(), s, { iconName: "info", ttl: Math.max(1500, Math.min(10000, Number(durationMs) || 3500)) });
};

window.__cemuOnBootProgress = (stage, cur, total) => {
  if (!running || perf.booted) return;
  if (total > 0) {
    const pct = Math.min(100, Math.round((cur / total) * 100));
    notify("boot", `${stage}: ${cur}/${total} (${pct}%)`, { img: running.icon, iconName: running.icon ? null : "hourglass" });
  } else if (stage) {
    notify("boot", String(stage), { img: running.icon, iconName: running.icon ? null : "hourglass" });
  }
};

window.__cemuRefreshGameList = () => {
  if (!running) refreshGames();
};

window.__cemuShowSystemError = (title, msg) => {
  if (!msg) return;
  notify("cemu_err", `${title ? title + ": " : ""}${msg}`, { iconName: "info", ttl: 6000 });
};

function setPaused(on) {
  if (!running) return;
  paused = !!on;
  module?._cemu_web_set_paused?.(paused ? 1 : 0);
  audio?.setPaused(paused);
  updatePauseUi();
  setStatus(paused ? "status.paused" : "status.running");
}

function togglePause() {
  if (!running) return;
  setPaused(!paused);
}

function updatePauseUi() {
  const badge = $("pauseBadge");
  if (badge) {
    badge.textContent = t("pause.badge");
    badge.hidden = !running || !paused;
  }
  const btn = $("pauseBtn");
  if (btn) {
    btn.hidden = !running;
    btn.textContent = paused ? t("file.resume") : t("file.pause");
    btn.classList.toggle("active", paused);
  }
  const mtxt = $("pauseMenuText");
  if (mtxt) mtxt.textContent = paused ? t("file.resume") : t("file.pause");
}

function applyVpadUi() {
  vpad.setOpacity(+settings.vpadOpacity || 60);
  vpad.setEnabled(!!running && !!settings.vpad);
  const btn = $("vpadBtn");
  if (btn) {
    btn.hidden = !running;
    btn.classList.toggle("active", !!settings.vpad);
  }
  const out = $("vpadOpacityOut");
  if (out) out.textContent = `${+settings.vpadOpacity || 60}%`;
}

function toggleVpad() {
  settings.vpad = !settings.vpad;
  saveSettings();
  applyVpadUi();
  updateMenus();
}

function stopEmulator() {
  if (!running) return;
  if (settings.confirmStop && !confirm(t("stop.confirm"))) return;
  audio?.setRealMic(false);
  location.assign(location.pathname);
}

// mouse-look hint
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
input.onGamepadChange = (gp, connected) => {
  if (connected) {
    setStatus("status.gamepadConnected", { name: gp.id });
    if (running) notify("gp", t("status.gamepadConnected", { name: gp.id.slice(0, 40) }), { iconName: "gamepad", ttl: 2600 });
  } else {
    setStatus("status.gamepadDisconnected");
  }
  if ($("inputDlg").open) renderGamepadDeviceList();
};

// ---------- keyboard & hotkeys ----------

const isTyping = (e) => e.target instanceof HTMLInputElement || e.target instanceof HTMLSelectElement || e.target instanceof HTMLTextAreaElement;

window.addEventListener("keydown", (e) => {
  if (dialogs.isCapturingHotkey()) return;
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
  if (e.key === "F5") return e.preventDefault(), refreshGames();
  if (e.ctrlKey && e.key.toLowerCase() === "o") return e.preventDefault(), e.shiftKey ? importFolder() : importWua();

  // Configurable native Cemu hotkeys
  if (!isTyping(e) && !e.repeat) {
    const hks = dialogs.getHotkeys();
    if (matchHotkey(e, hks.exitFullscreen) && document.fullscreenElement) return e.preventDefault(), document.exitFullscreen();
    if ((e.key === "F11" || matchHotkey(e, hks.fullscreen)) && running) return e.preventDefault(), toggleFullscreen();
    if (matchHotkey(e, hks.pause) && running) return e.preventDefault(), togglePause();
    if (matchHotkey(e, hks.screenshot) && running) return e.preventDefault(), takeScreenshot(false);
    if (matchHotkey(e, hks.fastForward) && running) return e.preventDefault(), setTimerShift(settings.timerShift < 3 ? 3 : 1);
    if (matchHotkey(e, hks.onlyGamepad) || (e.code === "Tab" && e.ctrlKey)) return e.preventDefault(), toggleOnlyGamepad();
    if (matchHotkey(e, hks.padView)) return e.preventDefault(), togglePadView();
    if (matchHotkey(e, hks.mute)) return e.preventDefault(), setMuted(!getMuted());
    if (matchHotkey(e, hks.stop) && running) return e.preventDefault(), stopEmulator();
  }

  if (!running) {
    if (isTyping(e)) return;
    const list = sortedFiltered();
    if (!list.length) return;
    const i = list.findIndex((g) => g.key === selectedKey);
    if (e.key === "ArrowDown" || e.key === "ArrowUp") {
      e.preventDefault();
      const n = list[Math.max(0, Math.min(list.length - 1, (i < 0 ? 0 : i) + (e.key === "ArrowDown" ? 1 : -1)))];
      if (n) select(n.key);
    } else if (e.key === "Home") {
      e.preventDefault();
      select(list[0].key);
    } else if (e.key === "End") {
      e.preventDefault();
      select(list[list.length - 1].key);
    } else if (e.key === "PageDown" || e.key === "PageUp") {
      e.preventDefault();
      const step = 8 * (e.key === "PageDown" ? 1 : -1);
      const idx = Math.max(0, Math.min(list.length - 1, (i < 0 ? 0 : i) + step));
      select(list[idx].key);
    } else if (e.key === "Enter" && i >= 0) launchGame(list[i]);
    return;
  }
  if (isTyping(e)) return;
  ensureAudio();
  if (e.repeat) return e.preventDefault();
  if (input.input(e.code, true)) e.preventDefault();
});
window.addEventListener("keyup", (e) => {
  if (input.capture || dialogs.isCapturingHotkey()) return;
  input.input(e.code, false);
});

// ---------- audio ----------

async function applyRealMicSetting(on) {
  const txt = $("micStatusText");
  if (!on) {
    await audio?.setRealMic(false);
    if (txt) txt.textContent = t("set.realMicNote");
    return;
  }
  if (!running || !audio) {
    if (txt) txt.textContent = t("set.realMicNote");
    return;
  }
  const res = await audio.setRealMic(true);
  if (res.active) {
    if (txt) txt.textContent = t("set.micActive");
  } else {
    settings.realMic = false;
    saveSettings();
    const cb = document.querySelector('[data-set="realMic"]');
    if (cb) cb.checked = false;
    if (txt) txt.textContent = t("set.micDenied", { err: res.error || "denied" });
  }
}

function ensureAudio() {
  if (!running) return;
  if (!audio) {
    audio = new CemuAudioOutput(module);
    audio.setChannelMode(settings.audioChannels || "stereo");
    audio.setDelayBlocks(+settings.audioDelay || 4);
    audio.setPadEnabled(settings.padAudioEnabled !== false);
    audio.setPadVolume(+settings.padVolume ?? 70);
    audio.setPadMuted(!!settings.padMuted);
    audio.setPortalVolume(+settings.portalVolume ?? 70);
    audio.setMicVolume(+settings.micVolume || 100);
    if (settings.audioOutDevice) audio.setOutputDevice(settings.audioOutDevice).catch(() => {});
    if (settings.micInDevice) audio.setMicDevice(settings.micInDevice);
    audio.onMicRequestedChange = (req) => {
      if ($("micReqBadge")) $("micReqBadge").hidden = !req;
    };
    audio.setPaused(paused);
    window.cemuAudio = audio;
    syncVolumeUi();
    if (settings.realMic) applyRealMicSetting(true);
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
  const delay = +settings.audioDelay || 4;
  $("audioDelayOut").textContent = `${delay * 12} ms`;
  if ($("padVolOut")) $("padVolOut").textContent = `${+settings.padVolume ?? 70}%`;
  if ($("portalVolOut")) $("portalVolOut").textContent = `${+settings.portalVolume ?? 70}%`;
  if ($("micVolOut")) $("micVolOut").textContent = `${+settings.micVolume || 100}%`;
  if ($("vpadOpacityOut")) $("vpadOpacityOut").textContent = `${+settings.vpadOpacity || 60}%`;
  if ($("ovAlphaOut")) $("ovAlphaOut").textContent = `${+settings.overlayAlpha || 100}%`;
  if ($("notifyAlphaOut")) $("notifyAlphaOut").textContent = `${+settings.notifyAlpha || 100}%`;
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
  if (!e.target.closest("#colCtxMenu") && $("colCtxMenu")) $("colCtxMenu").hidden = true;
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

function renderConsoleLangMenus() {
  const menu = $("consoleLangMenu");
  const sel = $("consoleLangSelect");
  menu.innerHTML = "";
  sel.innerHTML = "";
  for (const [id, label] of CONSOLE_LANGUAGES) {
    const b = document.createElement("button");
    b.disabled = !!running;
    b.innerHTML = `<i></i><span>${label}</span><span class="check">${check(+settings.consoleLang === id)}</span>`;
    b.onclick = () => {
      settings.consoleLang = id;
      saveSettings();
      updateMenus();
    };
    menu.append(b);
    sel.append(new Option(label, String(id), false, +settings.consoleLang === id));
  }
  sel.disabled = !!running;
}

function renderCpuMenus() {
  const tm = $("timerSpeedMenu");
  tm.innerHTML = "";
  for (const [shift, label] of TIMER_SPEEDS) {
    const b = document.createElement("button");
    b.innerHTML = `<i></i><span>${label}</span><span class="check">${check(+settings.timerShift === shift)}</span>`;
    b.onclick = () => setTimerShift(shift);
    tm.append(b);
  }
  const cm = $("cpuModeMenu");
  cm.innerHTML = "";
  const modes = [
    [4, "cpu.mode.auto"], [3, "cpu.mode.multi"], [1, "cpu.mode.single"], [0, "cpu.mode.interp"],
  ];
  for (const [val, key] of modes) {
    const b = document.createElement("button");
    b.disabled = !!running;
    b.innerHTML = `<i></i><span>${esc(t(key))}</span><span class="check">${check(+settings.cpuMode === val)}</span>`;
    b.onclick = () => {
      settings.cpuMode = val;
      settings.jit = val !== 0;
      saveSettings();
      updateMenus();
    };
    cm.append(b);
  }
}

function renderDebugLogMenu() {
  const m = $("debugLogMenu");
  m.innerHTML = "";

  const bEn = document.createElement("button");
  bEn.innerHTML = `<i></i><span>Enable logging</span><span class="check">${check(settings.logEnabled !== false)}</span>`;
  bEn.onclick = () => {
    settings.logEnabled = settings.logEnabled === false;
    saveSettings();
    applyLogFlags();
    renderDebugLogMenu();
  };
  m.append(bEn);

  const bAdv = document.createElement("button");
  bAdv.innerHTML = `<i></i><span>Advanced PPC logging</span><span class="check">${check(!!settings.advancedPpcLog)}</span>`;
  bAdv.onclick = () => {
    settings.advancedPpcLog = !settings.advancedPpcLog;
    saveSettings();
    applyLogFlags();
    renderDebugLogMenu();
  };
  m.append(bAdv, document.createElement("hr"));

  let cur = 0n;
  try { cur = BigInt("0x" + (settings.logFlagsHex || "0")); } catch {}
  for (const [groupName, items] of LOG_GROUPS) {
    const host = document.createElement("div");
    host.className = "submenu-host";
    const trig = document.createElement("button");
    trig.className = "has-sub";
    trig.innerHTML = `<i></i><span>${esc(groupName)}</span><span class="arrow">${icon("chevron")}</span>`;
    const sub = document.createElement("div");
    sub.className = "menu-items submenu";
    for (const [bit, label] of items) {
      const mask = 1n << BigInt(bit);
      const on = (cur & mask) !== 0n;
      const b = document.createElement("button");
      b.innerHTML = `<i></i><span>${esc(label)}</span><span class="check">${check(on)}</span>`;
      b.onclick = () => {
        const next = on ? (cur & ~mask) : (cur | mask);
        settings.logFlagsHex = next.toString(16);
        saveSettings();
        applyLogFlags();
        renderDebugLogMenu();
      };
      sub.append(b);
    }
    host.append(trig, sub);
    m.append(host);
  }
}

$("debugDumpMenu")?.addEventListener("click", (e) => {
  const b = e.target.closest("[data-dump-bit]");
  if (!b) return;
  const bit = +b.dataset.dumpBit;
  settings.dumpFlags = (+settings.dumpFlags || 0) ^ bit;
  saveSettings();
  module?._cemu_web_set_dump_flags?.(+settings.dumpFlags);
  updateMenus();
});

function updateMenus() {
  document.querySelectorAll(".needs-run").forEach((b) => (b.disabled = !running));
  document.querySelectorAll(".needs-idle").forEach((b) => (b.disabled = !!running));
  document.querySelectorAll('[data-action="import"], [data-action="importWua"], [data-action="refresh"], [data-action="backupImport"]').forEach((b) => (b.disabled = !!running));
  $("jitCheck").innerHTML = check(settings.jit);
  $("statsCheck").innerHTML = check(settings.overlayPos !== "off");
  $("onlyGamepadCheck").innerHTML = check(settings.onlyGamepad);
  $("padViewCheck").innerHTML = check(settings.padView);
  if ($("vpadCheck")) $("vpadCheck").innerHTML = check(settings.vpad);
  if ($("audioAuxCheck")) $("audioAuxCheck").innerHTML = check(!!settings.audioAuxOnly);
  const df = +settings.dumpFlags || 0;
  if ($("dumpTexCheck")) $("dumpTexCheck").innerHTML = check(!!(df & 1));
  if ($("dumpShaderCheck")) $("dumpShaderCheck").innerHTML = check(!!(df & 2));
  if ($("dumpRecompCheck")) $("dumpRecompCheck").innerHTML = check(!!(df & 4));
  if ($("dumpHttpCheck")) $("dumpHttpCheck").innerHTML = check(!!(df & 8));
  updatePauseUi();
  applyVpadUi();
  $("upsideDownCheck").innerHTML = check(settings.upsideDown);
  $("themeCheck").innerHTML = check(document.documentElement.dataset.theme === "dark");
  $("viewListCheck").innerHTML = check(settings.view === "list");
  $("viewIconsCheck").innerHTML = check(settings.view === "icons");
  $("viewSmallCheck").innerHTML = check(settings.view === "small");
  renderLangMenu();
  renderConsoleLangMenus();
  renderPerfModeUi();
  renderCpuMenus();
  renderDebugLogMenu();
  renderNfcMenu();
  dialogs?.refreshAccountsUi();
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

let fsCursorTimer = 0;
function resetFsCursorTimer() {
  document.body.classList.remove("fs-hide-cursor");
  clearTimeout(fsCursorTimer);
  if (document.fullscreenElement) {
    fsCursorTimer = setTimeout(() => {
      if (document.fullscreenElement && !document.querySelector(".menu.open")) {
        document.body.classList.add("fs-hide-cursor");
      }
    }, 3000);
  }
}

function toggleFullscreen() {
  if (document.fullscreenElement) document.exitFullscreen();
  else (settings.fullscreenMenubar ? document.documentElement : $("stage")).requestFullscreen().catch(() => {});
}
document.addEventListener("fullscreenchange", () => {
  const isFs = !!document.fullscreenElement;
  document.body.classList.toggle("fs-hide-chrome", isFs);
  if (!isFs) {
    document.body.classList.remove("fs-show-menu", "fs-hide-cursor");
    clearTimeout(fsCursorTimer);
  } else {
    resetFsCursorTimer();
  }
  module?._cemu_web_set_fullscreen?.(isFs ? 1 : 0);
});
window.addEventListener("mousemove", (e) => {
  if (!document.fullscreenElement) return;
  resetFsCursorTimer();
  if (!settings.fullscreenMenubar) return;
  if (e.clientY <= 28) document.body.classList.add("fs-show-menu");
  else if (e.clientY > 52 && !document.querySelector(".menu.open")) document.body.classList.remove("fs-show-menu");
});
$("canvas").addEventListener("dblclick", () => {
  if (!input.profile.mouseLook) toggleFullscreen();
});

function changeLanguage(code) {
  setLang(code);
  applyI18n();
  updateCompatBanner();
  updateMenus();
  if (!running) renderLibrary();
  else {
    renderOverlay();
    updateAudioLabel();
    applyScreenMode();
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
  const hasJspi = typeof WebAssembly !== "undefined" && typeof WebAssembly.Suspending === "function";
  const licenses = [
    "Cemu (Mozilla Public License 2.0) — https://github.com/cemu-project/Cemu",
    "ZArchive (MIT) — Wii U Archive (.wua) compression",
    "naga (Apache-2.0 / MIT) — GLSL/SPIR-V to WGSL shader translator",
    "Dear ImGui (MIT) — Overlay & debug primitives",
    "fmt (MIT), pugixml (MIT), zstd (BSD-3-Clause), libcurl (curl), OpenSSL (Apache-2.0)",
    "libih264d (Apache-2.0) — Android AOSP H.264 Software Decoder (NOTICE preserved)",
    "Google Noto Sans / Roboto (SIL OFL / Apache-2.0) — Bundled Wii U shared fonts",
  ].join("\n");
  showDialog(
    t("about.title"),
    `<div class="about-head"><div class="about-logo"></div>
       <div><b style="font-size:15px">Cemu Web (Cemu 2.6)</b><br><span class="muted">${esc(t("about.subtitle"))}</span></div></div>
     <p>${esc(t("about.tech"))}</p>
     <p class="muted">${esc(t("about.legal"))}</p>
     <p class="muted">${esc(t("about.env", { gpu: yn(navigator.gpu), coi: yn(crossOriginIsolated), jspi: yn(hasJspi), cpu: navigator.hardwareConcurrency }))}</p>
     <details style="margin-top:8px"><summary style="cursor:pointer">${esc(t("about.licenses"))}</summary><div class="license-box">${esc(licenses)}</div></details>`
  );
}

let compatDismissed = false;
function updateCompatBanner() {
  const banner = $("compatBanner");
  if (!banner || compatDismissed) return;
  const missing = [];
  if (!window.crossOriginIsolated || typeof SharedArrayBuffer === "undefined") {
    missing.push("SharedArrayBuffer / COOP-COEP");
  }
  if (typeof WebAssembly === "undefined" || typeof WebAssembly.Suspending !== "function") {
    missing.push("WebAssembly JSPI");
  }
  if (!("gpu" in navigator)) {
    missing.push("WebGPU");
  }
  if (!missing.length) {
    banner.hidden = true;
    return;
  }
  const pills = missing.map((m) => `<span class="compat-pill">${esc(m)}</span>`).join(" ");
  $("compatText").innerHTML = t("compat.missing", { items: pills });
  banner.hidden = false;
}
$("compatClose")?.addEventListener("click", () => {
  compatDismissed = true;
  if ($("compatBanner")) $("compatBanner").hidden = true;
});

// ---------- Full Backup & Restore ----------

function openBackupDialog() {
  $("backupIncludeSaves").checked = true;
  $("backupDlg").showModal();
}

$("backupExportConfirm")?.addEventListener("click", async () => {
  const includeSaves = !!$("backupIncludeSaves").checked;
  $("backupDlg").close();
  try {
    setStatus("status.scanning");
    const res = await exportFullBackupZip({ includeSaves });
    const url = URL.createObjectURL(res.blob);
    const a = document.createElement("a");
    const stamp = new Date().toISOString().slice(0, 10);
    a.href = url;
    a.download = `cemu-web-backup-${stamp}.zip`;
    a.click();
    setTimeout(() => URL.revokeObjectURL(url), 5000);
    setStatus("backup.exported", { mb: (res.totalBytes / 1e6).toFixed(2), n: res.opfsFiles });
    log(`backup exported: ${res.keyCount} settings keys, ${res.opfsFiles} OPFS files (${(res.totalBytes / 1e3).toFixed(1)} KB)`);
  } catch (err) {
    showDialog(t("backup.errTitle"), `<p>${esc(String(err?.message || err))}</p>`);
  }
});

$("backupZipInput")?.addEventListener("change", async (e) => {
  const file = e.target.files?.[0];
  e.target.value = "";
  if (!file || running) return;
  try {
    const res = await importFullBackupZip(await file.arrayBuffer());
    showDialog(
      t("backup.restoredTitle"),
      `<p>${esc(t("backup.restoredBody", { keys: res.restoredKeys, files: res.restoredFiles }))}</p>
       <p style="margin-top:10px"><button class="win-btn primary" onclick="location.reload()">${esc(t("backup.reloadBtn"))}</button></p>`
    );
  } catch (err) {
    const msg = err?.message === "invalid_backup" ? t("backup.invalid") : String(err?.message || err);
    showDialog(t("backup.errTitle"), `<p>${esc(msg)}</p>`);
  }
});

// ---------- settings window (6 native Cemu tabs) ----------

let currentTab = "general";

async function renderGamePathsList() {
  const host = $("gamePathsList");
  if (!host) return;
  host.innerHTML = "";
  const mounts = await listLocalMounts();
  if (!mounts.length) {
    host.innerHTML = `<div class="path-item muted">${esc(t("set.noGamePaths"))}</div>`;
    return;
  }
  for (const m of mounts) {
    const row = document.createElement("div");
    row.className = "path-item";
    row.innerHTML = `<span>${esc(m.name)} <span class="muted">(${esc(m.kind)})</span></span>`;
    const btn = document.createElement("button");
    btn.type = "button";
    btn.className = "win-btn sm";
    btn.textContent = t("set.removePath");
    btn.disabled = !!running;
    btn.onclick = async () => {
      await removeLocalMount(m.id);
      await renderGamePathsList();
      await refreshGames();
    };
    row.append(btn);
    host.append(row);
  }
}

$("addGamePathBtn")?.addEventListener("click", () => {
  if (running) return;
  $("settingsDlg").close();
  importFolder();
});

async function refreshAudioDeviceSelects() {
  const outSel = $("audioOutDevice");
  const inSel = $("micInDevice");
  if (!outSel && !inSel) return;
  const { outputs, inputs } = await enumerateAudioDevices();
  if (outSel) {
    outSel.innerHTML = `<option value="">${esc(t("set.deviceDefault"))}</option>`;
    for (const d of outputs) {
      outSel.append(new Option(d.label || `Output ${d.deviceId.slice(0, 8)}`, d.deviceId, false, settings.audioOutDevice === d.deviceId));
    }
  }
  if (inSel) {
    inSel.innerHTML = `<option value="">${esc(t("set.deviceDefault"))}</option>`;
    for (const d of inputs) {
      inSel.append(new Option(d.label || `Mic ${d.deviceId.slice(0, 8)}`, d.deviceId, false, settings.micInDevice === d.deviceId));
    }
  }
}

function openSettings(tab = "general") {
  const dlg = $("settingsDlg");
  dlg.querySelectorAll("[data-set]").forEach((el) => {
    const k = el.dataset.set;
    if (k === "volume" || k === "muted" || k === "lang") return;
    if (el.type === "checkbox") el.checked = !!settings[k];
    else el.value = settings[k] ?? "";
  });
  if ($("displayGammaInput")) $("displayGammaInput").disabled = !!settings.displaySrgb;
  renderLangMenu();
  renderConsoleLangMenus();
  renderGamePathsList();
  refreshAudioDeviceSelects();
  dialogs.refreshAccountsUi();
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
  if (k === "perfPreset") {
    if (el.value === "custom") {
      settings.perfPreset = "custom";
      saveSettings();
      updateMenus();
      return;
    }
    return applyPerfPreset(el.value, true);
  }
  const before = settings[k];
  if (el.type === "checkbox") settings[k] = el.checked;
  else if (el.type === "number" || el.type === "range" || k === "renderScale" || k === "shadowScale" || k === "texCacheBudgetMB") settings[k] = +el.value;
  else settings[k] = el.value;

  if (k === "renderScale" || k === "shadowScale" || k === "halfResTextures" || k === "disableStrictMul" || k === "disableAniso" || k === "lowEndBlit" || k === "texCacheBudgetMB") {
    settings.perfPreset = detectMatchingPerfPreset();
    const ps = $("settingsDlg")?.querySelector('[data-set="perfPreset"]');
    if (ps) ps.value = settings.perfPreset;
  }

  if (k === "displaySrgb" && $("displayGammaInput")) $("displayGammaInput").disabled = !!settings.displaySrgb;
  if (k === "cpuMode") settings.jit = +settings.cpuMode !== 0;
  if (k === "jit") settings.cpuMode = settings.jit ? (+settings.cpuMode || 4) : 0;
  if (k === "audioDelay") {
    $("audioDelayOut").textContent = `${+settings.audioDelay * 12} ms`;
    audio?.setDelayBlocks(+settings.audioDelay);
  }
  if (k === "audioChannels") audio?.setChannelMode(settings.audioChannels);
  if (k === "audioOutDevice") audio?.setOutputDevice(settings.audioOutDevice).catch(() => {});
  if (k === "micInDevice") audio?.setMicDevice(settings.micInDevice);
  if (k === "padAudioEnabled") audio?.setPadEnabled(settings.padAudioEnabled);
  if (k === "padVolume") {
    if ($("padVolOut")) $("padVolOut").textContent = `${+settings.padVolume}%`;
    audio?.setPadVolume(+settings.padVolume);
  }
  if (k === "padMuted") audio?.setPadMuted(settings.padMuted);
  if (k === "portalVolume") {
    if ($("portalVolOut")) $("portalVolOut").textContent = `${+settings.portalVolume}%`;
    audio?.setPortalVolume(+settings.portalVolume);
  }
  if (k === "micVolume") {
    if ($("micVolOut")) $("micVolOut").textContent = `${+settings.micVolume}%`;
    audio?.setMicVolume(+settings.micVolume);
  }
  if (k === "realMic") applyRealMicSetting(settings.realMic);
  if (k === "vpad" || k === "vpadOpacity") applyVpadUi();
  if (k === "overlayAlpha" && $("ovAlphaOut")) $("ovAlphaOut").textContent = `${+settings.overlayAlpha}%`;
  if (k === "notifyAlpha" && $("notifyAlphaOut")) $("notifyAlphaOut").textContent = `${+settings.notifyAlpha}%`;
  if (k === "keepAwake") syncWakeLock();

  saveSettings();
  applyTheme();
  applyLiveVideoSettings();
  renderOverlay();
  updateMenus();
  if (!running && (k === "view" || k === "httpSource" || k === "consoleLang")) (k === "httpSource" || k === "consoleLang") ? refreshGames() : renderLibrary();
  if (running && (k === "jit" || k === "jitSimdPs" || k === "cpuMode" || k === "renderer" || k === "powerPref" || k === "renderScale" || k === "shadowScale" || k === "halfResTextures" || k === "disableStrictMul" || k === "consoleLang" || k === "gdbEnable" || k === "gdbPort") && before !== settings[k]) setStatus("status.nextRun");
});

// ---------- input settings window (Controllers 1..4 + Keyboard/Mouse + Gamepad API) ----------

let profiles = loadProfiles();
let controllers = loadControllers(settings.controllerType);
let activeSlot = 0;
let bindMode = "kbm"; // "kbm" | "gp"
let captureEl = null;
let captureTimer = null;
let stickRaf = 0;

const currentSlot = () => controllers[activeSlot];
const profileName = () => {
  const n = currentSlot().profile;
  return profiles[n] ? n : "default";
};
const profile = () => profiles[profileName()];

function commitControllers() {
  saveProfiles(profiles);
  saveControllers(controllers);
  setActiveName(controllers[0].profile || "default");
  settings.controllerType = controllers[0].type;
  saveSettings();
  input.setControllers(controllers, profiles);
}

function renderProfiles() {
  const sel = $("profileSelect");
  sel.innerHTML = "";
  const curName = profileName();
  for (const name of Object.keys(profiles).sort((a, b) => (a === "default" ? -1 : b === "default" ? 1 : a.localeCompare(b))))
    sel.append(new Option(name, name, false, name === curName));
  $("profileDelete").disabled = curName === "default";
}

function renderGamepadDeviceList() {
  const slot = currentSlot();
  const pads = listConnectedGamepads();
  const sel = $("inGpIndex");
  sel.innerHTML = "";
  for (let i = 0; i < MAX_PLAYERS; i++) {
    const p = pads.find((x) => x.index === i);
    const label = p ? `#${i + 1}: ${p.id.slice(0, 34)}` : t("in.gpSlot", { n: i + 1 });
    sel.append(new Option(label, String(i), false, slot.gamepadIndex === i));
  }
  const activePad = pads.find((x) => x.index === slot.gamepadIndex) || (activeSlot === 0 ? pads[0] : null);
  const st = $("inGpStatus");
  if (activePad) {
    const hasVib = !!(activePad.vibrationActuator || activePad.hapticActuators?.length);
    st.innerHTML = `<span class="gp-dot on"></span><span>${esc(activePad.id.slice(0, 42))}${hasVib ? " · Rumble" : ""}</span>`;
  } else {
    st.innerHTML = `<span class="gp-dot"></span><span>${esc(t("in.gpNone"))}</span>`;
  }
  // Extra combined devices bar
  const extraEl = $("inExtraDevices");
  if (extraEl) {
    extraEl.innerHTML = `<span class="muted" style="font-size:11.5px">${esc(t("in.extraDevices"))}:</span>`;
    const extras = slot.extraDevices || [];
    extras.forEach((d, idx) => {
      const chip = document.createElement("span");
      chip.className = "dev-chip";
      const lbl = d.api === "kbm" ? "Keyboard / Mouse" : `Gamepad #${(d.gamepadIndex || 0) + 1}`;
      chip.innerHTML = `<span>${esc(lbl)}</span><button type="button" data-rm-extra="${idx}" title="Remove">×</button>`;
      extraEl.append(chip);
    });
    const addBtn = document.createElement("button");
    addBtn.type = "button";
    addBtn.className = "win-btn sm";
    addBtn.textContent = t("in.addDevice");
    addBtn.onclick = () => {
      if (!Array.isArray(slot.extraDevices)) slot.extraDevices = [];
      const wantKbm = slot.api === "gamepad" && !slot.extraDevices.some((x) => x.api === "kbm");
      if (wantKbm) {
        slot.extraDevices.push({ api: "kbm", gamepadIndex: 0 });
      } else {
        const nextIdx = (slot.gamepadIndex + slot.extraDevices.length + 1) % 4;
        slot.extraDevices.push({ api: "gamepad", gamepadIndex: nextIdx });
      }
      commitControllers();
      renderGamepadDeviceList();
    };
    extraEl.append(addBtn);
  }
}

$("inExtraDevices")?.addEventListener("click", (e) => {
  const b = e.target.closest("[data-rm-extra]");
  if (!b) return;
  const slot = currentSlot();
  slot.extraDevices?.splice(+b.dataset.rmExtra, 1);
  commitControllers();
  renderGamepadDeviceList();
});

function syncDeadzoneRings(p) {
  const dzL = Math.max(0, Math.min(50, p.deadzoneL ?? p.deadzone ?? 15));
  const dzR = Math.max(0, Math.min(50, p.deadzoneR ?? p.deadzone ?? 15));
  if ($("stickLDzRing")) { $("stickLDzRing").style.width = (dzL * 1.6) + "%"; $("stickLDzRing").style.height = (dzL * 1.6) + "%"; }
  if ($("stickRDzRing")) { $("stickRDzRing").style.width = (dzR * 1.6) + "%"; $("stickRDzRing").style.height = (dzR * 1.6) + "%"; }
}

function renderMapping() {
  const slot = currentSlot();
  const p = profile();
  $("controllerTabs").querySelectorAll("button").forEach((b) => b.classList.toggle("active", +b.dataset.slot === activeSlot));
  if ($("inGameOverrideWarn")) $("inGameOverrideWarn").hidden = !running?.hasProfileCtrlOverride;
  $("inControllerType").value = slot.type;
  $("inApi").value = slot.api;
  renderGamepadDeviceList();

  const disabled = slot.type === "none";
  $("inDisabledMsg").hidden = !disabled;
  $("inActiveWrap").hidden = disabled;

  if (!disabled) {
    $("bindModeKbm").classList.toggle("active", bindMode === "kbm");
    $("bindModeGp").classList.toggle("active", bindMode === "gp");
    const grid = $("mapGrid");
    grid.innerHTML = "";
    const activeMap = bindMode === "gp" ? p.gpMap : p.map;
    const counts = {};
    for (const c of Object.values(activeMap)) if (c) counts[c] = (counts[c] || 0) + 1;
    for (const [groupKey, rows] of layoutForType(slot.type)) {
      const g = document.createElement("div");
      g.className = "map-group";
      g.innerHTML = `<h4>${esc(t(groupKey))}</h4>`;
      for (const [label, id] of rows) {
        const row = document.createElement("div");
        row.className = "map-row";
        const name = document.createElement("span");
        name.textContent = label.startsWith("in.") ? t(label) : label;
        const b = document.createElement("button");
        b.className = "bind" + (counts[activeMap[id]] > 1 ? " dupe" : "");
        b.dataset.bind = id;
        b.textContent = codeName(activeMap[id]);
        b.title = activeMap[id] || "";
        row.append(name, b);
        g.append(row);
      }
      grid.append(g);
    }

    const setSld = (id, outId, val, unit = "%") => {
      if ($(id)) $(id).value = val;
      if ($(outId)) $(outId).textContent = val + unit;
    };
    setSld("inDeadzoneL", "inDeadzoneLOut", p.deadzoneL ?? p.deadzone ?? 15);
    setSld("inRangeL", "inRangeLOut", p.rangeL ?? p.range ?? 100);
    setSld("inDeadzoneR", "inDeadzoneROut", p.deadzoneR ?? p.deadzone ?? 15);
    setSld("inRangeR", "inRangeROut", p.rangeR ?? p.range ?? 100);
    setSld("inDeadzoneTrig", "inDeadzoneTrigOut", p.deadzoneTrigger ?? 10);
    setSld("inRangeTrig", "inRangeTrigOut", p.rangeTrigger ?? 100);
    setSld("inRumbleStrength", "inRumbleStrengthOut", p.rumbleStrength ?? 70);
    syncDeadzoneRings(p);

    $("inSwapAB").checked = !!p.swapAB;
    $("inRumble").checked = p.rumble !== false;
    if ($("inToggleScreenWrap")) $("inToggleScreenWrap").hidden = slot.type !== "gamepad";
    if ($("inToggleScreen")) $("inToggleScreen").checked = !!p.toggleScreen;

    if ($("inWiimoteBox")) {
      $("inWiimoteBox").hidden = slot.type !== "wiimote";
      $("inWmMpls").checked = p.wiimoteMotionPlus !== false;
      $("inWmNunchuk").checked = !!p.wiimoteNunchuk;
      $("inWmIrMouse").checked = p.wiimoteIrMouse !== false;
      setSld("inPacketDelay", "inPacketDelayOut", p.packetDelay ?? 0, " ms");
    }

    $("inMouseBox").hidden = activeSlot !== 0;
    $("inMouseLook").checked = !!p.mouseLook;
    $("inSens").value = p.sensitivity;
    $("inSensOut").textContent = p.sensitivity + "%";
    $("inInvertY").checked = !!p.invertY;
    $("inTouch").checked = p.touch !== false;
    $("inGyro").checked = p.gyro !== false;
    $("inMotionBox").hidden = false;
    if ($("inMotionPlayer")) $("inMotionPlayer").value = String(motion.targetPlayer || 0);
    renderMotionUi();
  }
  renderProfiles();
}

function renderMotionUi(errMsg = "") {
  const stEl = $("inMotionStatus");
  const btnConn = $("inMotionConnect");
  const btnDisc = $("inMotionDisconnect");
  const chkSens = $("inMotionSensor");
  const liveEl = $("inMotionLive");
  if (!stEl || !btnConn || !btnDisc || !chkSens) return;
  const st = motion.getStatus();
  btnConn.disabled = !motion.supportsWebHid();
  btnDisc.hidden = st.source !== "webhid";
  chkSens.checked = !!st.deviceMotionOn;
  chkSens.disabled = !motion.supportsDeviceMotion();
  if (errMsg) {
    stEl.innerHTML = `<span class="gp-dot"></span> ${esc(t("in.motionErr", { err: errMsg }))}`;
  } else if (st.source === "webhid") {
    stEl.innerHTML = `<span class="gp-dot on"></span> ${esc(t("in.motionConnected", { name: st.name }))}`;
  } else if (st.source === "devicemotion") {
    stEl.innerHTML = `<span class="gp-dot on"></span> ${esc(t("in.motionSensorOn"))}`;
  } else if (!motion.supportsWebHid()) {
    stEl.innerHTML = `<span class="gp-dot"></span> ${esc(t("in.motionNoWebHid"))}`;
  } else {
    stEl.innerHTML = `<span class="gp-dot"></span> ${esc(t("in.motionIdle"))}`;
  }
  if (liveEl && !st.connected) liveEl.hidden = true;
}

motion.onChange = () => renderMotionUi();

$("inMotionConnect")?.addEventListener("click", async () => {
  try {
    const ok = await motion.connectWebHid();
    if (ok) renderMotionUi();
  } catch (err) {
    renderMotionUi(err?.message || String(err));
  }
});

$("inMotionDisconnect")?.addEventListener("click", async () => {
  await motion.disconnectWebHid();
  renderMotionUi();
});

$("inMotionSensor")?.addEventListener("change", async (e) => {
  try {
    await motion.setDeviceMotion(e.target.checked);
    renderMotionUi();
  } catch (err) {
    e.target.checked = false;
    renderMotionUi(err?.message || String(err));
  }
});

$("inMotionCalibrate")?.addEventListener("click", async () => {
  await motion.calibrateGyro(35);
  setStatus("in.calibrated");
});

$("inMotionPlayer")?.addEventListener("change", (e) => {
  motion.setTargetPlayer(+e.target.value || 0);
});

function updateStickPreview() {
  if (!$("inputDlg").open) { stickRaf = 0; return; }
  stickRaf = requestAnimationFrame(updateStickPreview);
  const ml = $("inMotionLive");
  if (ml) {
    const ms = motion.getLiveState();
    if (ms.active) {
      ml.hidden = false;
      ml.textContent = `Gyro (rad/s): X ${ms.gx.toFixed(2)}  Y ${ms.gy.toFixed(2)}  Z ${ms.gz.toFixed(2)}   |   Accel (g): X ${ms.ax.toFixed(2)}  Y ${ms.ay.toFixed(2)}  Z ${ms.az.toFixed(2)}`;
    } else {
      ml.hidden = true;
    }
  }
  const slot = currentSlot();
  const st = input.getGamepadLiveState(slot.gamepadIndex) || (activeSlot === 0 ? input.getGamepadLiveState(0) : null);
  const lk = $("stickLKnob"), rk = $("stickRKnob"), lb = $("gpLiveBtns");
  if (!st) {
    if (lk) { lk.style.left = "50%"; lk.style.top = "50%"; }
    if (rk) { rk.style.left = "50%"; rk.style.top = "50%"; }
    if (lb) lb.textContent = "";
    return;
  }
  lk.style.left = (50 + Math.max(-1, Math.min(1, st.lx)) * 40) + "%";
  lk.style.top = (50 + Math.max(-1, Math.min(1, st.ly)) * 40) + "%";
  rk.style.left = (50 + Math.max(-1, Math.min(1, st.rx)) * 40) + "%";
  rk.style.top = (50 + Math.max(-1, Math.min(1, st.ry)) * 40) + "%";
  lb.textContent = st.pressed.length ? st.pressed.map((i) => codeName("GP_B" + i)).join(", ") : "";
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
  const allIds = [...$("mapGrid").querySelectorAll("[data-bind]")].map((x) => +x.dataset.bind);
  const curIdx = allIds.indexOf(id);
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
    const isGpCode = code.startsWith("GP_");
    if (isGpCode) {
      profile().gpMap[id] = code;
      bindMode = "gp";
    } else {
      profile().map[id] = code;
      bindMode = "kbm";
    }
    commitControllers();
    renderMapping();
    if ($("inAutoAdvance")?.checked && curIdx >= 0 && curIdx + 1 < allIds.length) {
      const nextBtn = $("mapGrid").querySelector(`[data-bind="${allIds[curIdx + 1]}"]`);
      if (nextBtn) setTimeout(() => startBindCapture(nextBtn), 80);
    }
  });
}

input.onCaptureCancel = () => {
  clearInterval(captureTimer);
  captureEl = null;
  renderMapping();
};

$("controllerTabs").addEventListener("click", (e) => {
  const b = e.target.closest("[data-slot]");
  if (!b) return;
  if (captureEl) cancelBindCapture();
  activeSlot = +b.dataset.slot;
  renderMapping();
});
$("bindModeKbm").onclick = () => { bindMode = "kbm"; renderMapping(); };
$("bindModeGp").onclick = () => { bindMode = "gp"; renderMapping(); };
$("mapGrid").addEventListener("click", (e) => {
  const b = e.target.closest("[data-bind]");
  if (b) startBindCapture(b);
});
$("mapGrid").addEventListener("contextmenu", (e) => {
  const b = e.target.closest("[data-bind]");
  if (!b) return;
  e.preventDefault();
  if (captureEl) cancelBindCapture();
  delete (bindMode === "gp" ? profile().gpMap : profile().map)[+b.dataset.bind];
  commitControllers();
  renderMapping();
});
$("inControllerType").onchange = (e) => {
  const newType = e.target.value;
  // Wii U allows at most one VPAD (GamePad); demote any other slot that had GamePad
  if (newType === "gamepad") {
    for (let i = 0; i < controllers.length; i++) {
      if (i !== activeSlot && controllers[i].type === "gamepad") {
        controllers[i].type = "pro";
        module?._cemu_web_set_controller?.(i, CTRL_TYPE_CODE.pro);
      }
    }
  }
  currentSlot().type = newType;
  commitControllers();
  module?._cemu_web_set_controller?.(activeSlot, CTRL_TYPE_CODE[newType] ?? 0);
  renderMapping();
  if (running) {
    const label = t("in.type." + newType);
    setStatus("status.controllerChanged", { p: activeSlot + 1, type: label });
    notify("controller", t("status.controllerChanged", { p: activeSlot + 1, type: label }), { iconName: "gamepad", ttl: 2400 });
  }
};
$("inApi").onchange = (e) => { currentSlot().api = e.target.value; commitControllers(); };
$("inGpIndex").onchange = (e) => { currentSlot().gamepadIndex = +e.target.value; commitControllers(); renderGamepadDeviceList(); };

const bindStickSlider = (id, outId, prop, unit = "%", legacyProp = null) => {
  $(id)?.addEventListener("input", (e) => {
    const v = +e.target.value;
    profile()[prop] = v;
    if (legacyProp) profile()[legacyProp] = v;
    if ($(outId)) $(outId).textContent = v + unit;
    syncDeadzoneRings(profile());
    commitControllers();
  });
};
bindStickSlider("inDeadzoneL", "inDeadzoneLOut", "deadzoneL", "%", "deadzone");
bindStickSlider("inRangeL", "inRangeLOut", "rangeL", "%", "range");
bindStickSlider("inDeadzoneR", "inDeadzoneROut", "deadzoneR", "%");
bindStickSlider("inRangeR", "inRangeROut", "rangeR", "%");
bindStickSlider("inDeadzoneTrig", "inDeadzoneTrigOut", "deadzoneTrigger", "%");
bindStickSlider("inRangeTrig", "inRangeTrigOut", "rangeTrigger", "%");
bindStickSlider("inRumbleStrength", "inRumbleStrengthOut", "rumbleStrength", "%");
bindStickSlider("inPacketDelay", "inPacketDelayOut", "packetDelay", " ms");

$("inSwapAB").onchange = (e) => { profile().swapAB = e.target.checked; commitControllers(); };
$("inRumble").onchange = (e) => { profile().rumble = e.target.checked; commitControllers(); };
$("inToggleScreen")?.addEventListener("change", (e) => { profile().toggleScreen = e.target.checked; commitControllers(); });
$("inTestRumble")?.addEventListener("click", () => { input.testRumble(activeSlot); });
$("inClearAll")?.addEventListener("click", () => {
  if (captureEl) cancelBindCapture();
  const targetMap = bindMode === "gp" ? profile().gpMap : profile().map;
  for (const k of Object.keys(targetMap)) delete targetMap[k];
  commitControllers();
  renderMapping();
});
$("inCalibrate")?.addEventListener("click", async () => {
  input.calibrateSlot(activeSlot);
  commitControllers();
  await motion.calibrateGyro(25);
  setStatus("in.calibrated");
});

const syncWiimoteExt = () => {
  const p = profile();
  commitControllers();
  module?._cemu_web_set_wiimote_ext?.(activeSlot, p.wiimoteNunchuk ? 1 : 0, p.wiimoteMotionPlus !== false ? 1 : 0);
};
$("inWmMpls")?.addEventListener("change", (e) => { profile().wiimoteMotionPlus = e.target.checked; syncWiimoteExt(); });
$("inWmNunchuk")?.addEventListener("change", (e) => { profile().wiimoteNunchuk = e.target.checked; syncWiimoteExt(); });
$("inWmIrMouse")?.addEventListener("change", (e) => { profile().wiimoteIrMouse = e.target.checked; commitControllers(); });

$("inMouseLook").onchange = (e) => { profile().mouseLook = e.target.checked; commitControllers(); };
$("inSens").oninput = (e) => { profile().sensitivity = +e.target.value; $("inSensOut").textContent = e.target.value + "%"; commitControllers(); };
$("inInvertY").onchange = (e) => { profile().invertY = e.target.checked; commitControllers(); };
$("inTouch").onchange = (e) => { profile().touch = e.target.checked; commitControllers(); };
$("inGyro").onchange = (e) => { profile().gyro = e.target.checked; commitControllers(); };
$("profileSelect").onchange = (e) => {
  currentSlot().profile = e.target.value;
  commitControllers();
  renderMapping();
};
$("profileSave")?.addEventListener("click", () => {
  commitControllers();
  setStatus("prof.saved");
});
$("profileSaveAs").onclick = () => {
  const cur = profileName();
  const n = (prompt(t("in.saveAsPrompt"), cur === "default" ? "" : cur) || "").trim();
  if (!n) return;
  profiles[n] = JSON.parse(JSON.stringify(profile()));
  currentSlot().profile = n;
  commitControllers();
  renderMapping();
};
$("profileDelete").onclick = () => {
  const cur = profileName();
  if (cur === "default" || !confirm(t("in.deleteConfirm", { name: cur }))) return;
  delete profiles[cur];
  for (const c of controllers) if (c.profile === cur) c.profile = "default";
  commitControllers();
  renderMapping();
};
$("inDefaults").onclick = () => {
  profiles[profileName()] = defaultProfile();
  commitControllers();
  renderMapping();
};
$("inputDlg").addEventListener("close", () => {
  if (captureEl) cancelBindCapture();
  if (stickRaf) { cancelAnimationFrame(stickRaf); stickRaf = 0; }
});

function openInput() {
  profiles = loadProfiles();
  controllers = loadControllers(settings.controllerType);
  renderMapping();
  $("inputDlg").showModal();
  if (!stickRaf) stickRaf = requestAnimationFrame(updateStickPreview);
}

// ---------- initialize secondary native Cemu dialogs & Desktop/Debug Tools ----------

const dialogs = initDialogs({
  settings,
  saveSettings,
  getLibrary: () => library,
  displayName,
  getProfiles: () => profiles,
  isRunning: () => !!running,
  getModule: () => module,
  launchGame,
  showDialog,
  setStatus,
  notify,
  updateMenus,
  refreshGames,
});

const tools = initToolsUi({
  settings,
  saveSettings,
  isRunning: () => !!running,
  getModule: () => module,
  getRunningInfo: () => running,
  getAccounts: () => dialogs.getAccounts(),
  importFolder,
  importWua,
  openGfxPacks: () => dialogs.openGfxPacks(running?.titleId || ""),
  openInput,
  openSettings,
  changeLanguage,
  applyTheme,
  setStatus,
  notify,
  showDialog,
  refreshOnlineBadge: () => dialogs.refreshOnlineBadge(),
});

// Controller Hotkeys (Gamepad button + optional Modifier)
input.onControllerHotkey = (code, downNow) => {
  if (input.capture || dialogs.isCapturingHotkey() || document.querySelector("dialog[open]")) return;
  const modBtn = dialogs.getCtrlHotkeyMod();
  if (modBtn && !downNow.has(modBtn)) return;
  if (modBtn && code === modBtn) return;
  const chks = dialogs.getCtrlHotkeys();
  for (const [act, bound] of Object.entries(chks)) {
    if (bound && bound === code) {
      if (act === "fullscreen" && running) toggleFullscreen();
      else if (act === "exitFullscreen" && document.fullscreenElement) document.exitFullscreen();
      else if (act === "pause" && running) togglePause();
      else if (act === "screenshot" && running) takeScreenshot(false);
      else if (act === "fastForward" && running) setTimerShift(settings.timerShift < 3 ? 3 : 1);
      else if (act === "onlyGamepad") toggleOnlyGamepad();
      else if (act === "padView") togglePadView();
      else if (act === "mute") setMuted(!getMuted());
      else if (act === "stop" && running) stopEmulator();
      break;
    }
  }
};

async function exportCrashlogFile() {
  let content = "";
  if (module?._cemu_web_dump_crashlog) {
    try {
      module._cemu_web_dump_crashlog();
      const txt = await readOpfsText("cemu/crashlog.txt");
      if (txt) content = txt;
    } catch {}
  }
  if (!content) {
    content = [
      `Cemu Web Crashlog / Diagnostic Report (${new Date().toISOString()})`,
      `UA: ${navigator.userAgent}`,
      `COI: ${crossOriginIsolated} | WebGPU: ${!!navigator.gpu} | Threads: ${navigator.hardwareConcurrency}`,
      `Running: ${running ? `${running.name} (${running.titleId || ""})` : "Idle"}`,
      "",
      "--- Recent Log ---",
      ...window.cemuLogLines.slice(-1500),
    ].join("\n");
  }
  downloadBlob(new Blob([content], { type: "text/plain" }), `cemu_web_crashlog_${Date.now()}.txt`);
}

// ---------- actions ----------

const actions = {
  importWua,
  import: importFolder,
  installMlc: () => { if (!running) $("mlcInstallInput")?.click(); },
  onlineFiles: () => tools.openOnlineFiles(),
  memSearcher: () => tools.openMemSearcher(),
  usbDevices: () => tools.openUsbDevices(),
  dlMgr: () => tools.openDlMgr(),
  ppcThreads: () => tools.openPpcThreads(),
  audioDbg: () => tools.openAudioDbg(),
  texCache: () => tools.openTexCache(),
  ppcDbg: () => tools.openPpcDbg(),
  gettingStarted: () => tools.openGettingStarted(),
  exportCrashlog: exportCrashlogFile,
  dumpRam: () => {
    if (module?._cemu_web_dump_ram?.()) {
      notify("dumpRam", "RAM (MEM1/MEM2) dumped to /opfs/cemu/dump/ram", { iconName: "memory", ttl: 3200 });
    }
  },
  dumpRpx: () => {
    if (module?._cemu_web_dump_rpx?.()) {
      notify("dumpRpx", "Current RPX dumped to /opfs/cemu/dump/rpx", { iconName: "package", ttl: 3200 });
    }
  },
  audioAuxOnly: () => {
    settings.audioAuxOnly = !settings.audioAuxOnly;
    saveSettings();
    module?._cemu_web_set_audio_aux_only?.(settings.audioAuxOnly ? 1 : 0);
    updateMenus();
  },
  exportNfc: async () => {
    const rec = getRecentNfc();
    if (!rec.length) { showDialog("NFC", "<p>No staged Amiibo / NFC file found yet.</p>"); return; }
    const bytes = await exportNfcFile(rec[0].wasmPath);
    if (bytes) downloadBlob(new Blob([bytes], { type: "application/octet-stream" }), rec[0].name || "amiibo.bin");
  },
  refresh: refreshGames,
  pause: togglePause,
  stop: stopEmulator,
  fullscreen: toggleFullscreen,
  padView: togglePadView,
  onlyGamepad: toggleOnlyGamepad,
  vpad: toggleVpad,
  gfxPacks: () => dialogs.openGfxPacks(running?.titleId || ""),
  titleMgr: () => dialogs.openTitleMgr("titles"),
  hotkeys: () => dialogs.openHotkeys(),
  screenshot: () => takeScreenshot(false),
  scanNfc: () => $("nfcFileInput").click(),
  clearCache: async () => {
    if (!confirm(t("file.clearCache") + "?")) return;
    const n = await clearShaderCache(null);
    setStatus("status.cacheCleared", { n });
  },
  clearSpotPass: async () => {
    if (running) return;
    await clearSpotPassCache();
    setStatus("status.spotPassCleared");
  },
  backupExport: () => openBackupDialog(),
  backupImport: () => { if (!running) $("backupZipInput")?.click(); },
  upsideDown: () => {
    settings.upsideDown = !settings.upsideDown;
    saveSettings();
    applyLiveVideoSettings();
    updateMenus();
  },
  dumpThreads: () => {
    module?._cemu_web_dump_threads?.();
    if ($("logDrawer").hidden) toggleLog();
  },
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
    settings.cpuMode = settings.jit ? 4 : 0;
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
  cyclePerfPreset: () => {
    const cur = settings.perfPreset || detectMatchingPerfPreset();
    const idx = PERF_CYCLE_ORDER.indexOf(cur);
    const next = PERF_CYCLE_ORDER[(idx + 1) % PERF_CYCLE_ORDER.length];
    applyPerfPreset(next, true);
  },
  setPerfPreset: (b) => {
    if (b.dataset.preset) applyPerfPreset(b.dataset.preset, true);
  },
  togglePerfFlag: (b) => {
    const flag = b.dataset.flag;
    if (!flag) return;
    settings[flag] = !settings[flag];
    settings.perfPreset = detectMatchingPerfPreset();
    saveSettings();
    applyLiveVideoSettings();
    syncPerfInputsInDialog();
    updateMenus();
    const isRestartFlag = (flag === "halfResTextures" || flag === "disableStrictMul");
    if (running && isRestartFlag) setStatus("status.nextRun");
    else setStatus("perf.statusSet", { mode: t("perf.short." + settings.perfPreset) });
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
  input.setControllers(controllers, profiles);
  applyIcons();
  applyI18n();
  updateCompatBanner();
  applyTheme();
  applyScreenMode();
  ensureLocalSwReady();
  // Install bundled default gameProfiles (236 titles) into OPFS once in background
  ensureDefaultGameProfilesInstalled().catch(() => {});
  await dialogs.refreshAccountsUi();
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
  if (settings.perfPreset === "standard" && !localStorage.getItem("cemu.crosHintShown")) {
    const isCompact = /CrOS/i.test(navigator.userAgent) ||
      (navigator.deviceMemory && navigator.deviceMemory <= 4) ||
      (navigator.hardwareConcurrency && navigator.hardwareConcurrency <= 4);
    if (isCompact) {
      localStorage.setItem("cemu.crosHintShown", "1");
      notify("perf", t("perf.crosHint"), { iconName: "speed", ttl: 7000 });
    }
  }
  if (!localStorage.getItem("cemu.firstRunDone") && library.length === 0 && !isLocalDevHost) {
    tools.openGettingStarted();
  }
})();
