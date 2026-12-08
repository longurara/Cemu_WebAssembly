// Native Cemu dialogs & managers for Cemu Web:
// - Graphic Packs (Options -> Graphic packs): dynamic condition presets, resizable split, live shader reload, URL download
// - Edit Game Profile (Right-click game -> Edit game profile): General, Graphic (API + shaderMul true/min/false), Controllers 1..8
// - Hotkey Settings (Options -> Hotkey settings): Keyboard + Controller hotkey 2-column table + modifier + Exit fullscreen
// - Title & Save Manager (Tools -> Title Manager): prefix filter, sort, Install to MLC, WUA Creator, SHA-256 Verify, Account Save Transfer
// - Account Settings Tab (General settings -> Account): custom Persistent ID, Country, Online validator, delete default if >1
import { t } from "./i18n.js";
import { icon } from "./icons.js";
import { codeName } from "./input.js";
import { regionName } from "./library.js";
import {
  listAccounts, createAccount, saveAccount, deleteAccount,
  loadGameProfile, saveGameProfile,
  listSaves, exportSaveZip, importSaveZip, transferSaveBetweenAccounts, deleteSave, clearShaderCache,
  listOnlineFiles, verifyTitleIntegrity, installTitleToMlc, readOpfsBytes, removeOpfsEntry,
} from "./opfs_tools.js";
import {
  scanGraphicPacks, setPackEnabled, setPackPreset, updatePackPresetVisibility,
  importGraphicPackZip, importGraphicPackFiles, downloadCommunityGraphicPacks,
  downloadGraphicPackFromUrl, clearAllGraphicPacks,
} from "./gfxpacks.js";

const $ = (id) => document.getElementById(id);
const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));

// ---------- Wasm C-String Helpers (SharedArrayBuffer-safe!) ----------

export function readCString(mod, ptr) {
  ptr = ptr >>> 0;
  if (!ptr || !mod?.HEAPU8) return "";
  const u8 = mod.HEAPU8;
  let end = ptr;
  while (u8[end] !== 0) end++;
  return new TextDecoder().decode(u8.subarray(ptr, end).slice());
}

export function writeScratchStr(mod, str, slot = 0) {
  const ptr = (slot === 0 ? mod?._cemu_web_debug_psovr_buf?.() : mod?._cemu_web_nfc_path_buf?.()) >>> 0;
  const cap = slot === 0 ? 65535 : 511;
  if (!ptr || !mod?.HEAPU8) return 0;
  const bytes = new TextEncoder().encode(String(str ?? ""));
  const n = Math.min(bytes.length, cap);
  mod.HEAPU8.set(bytes.subarray(0, n), ptr);
  mod.HEAPU8[ptr + n] = 0;
  return ptr;
}

// ---------- Hotkeys (Keyboard + Controller) ----------

const HK_KEY = "cemu.hotkeys";
const CTRL_HK_KEY = "cemu.hotkeys.ctrl";
const CTRL_MOD_KEY = "cemu.hotkeys.ctrlMod";

export const DEFAULT_HOTKEYS = {
  fullscreen: { code: "Enter", alt: true, ctrl: false, shift: false },
  exitFullscreen: { code: "Escape", alt: false, ctrl: false, shift: false },
  pause: { code: "KeyP", alt: true, ctrl: false, shift: false },
  screenshot: { code: "F12", alt: false, ctrl: false, shift: false },
  fastForward: { code: "F4", alt: false, ctrl: false, shift: false },
  onlyGamepad: { code: "Tab", alt: false, ctrl: false, shift: true },
  padView: { code: "F9", alt: false, ctrl: false, shift: false },
  mute: { code: "KeyM", alt: true, ctrl: false, shift: false },
  stop: { code: "F10", alt: true, ctrl: false, shift: false },
};

export const DEFAULT_CTRL_HOTKEYS = {
  fullscreen: "GP_B9",
  exitFullscreen: "",
  pause: "GP_B4",
  screenshot: "GP_B5",
  fastForward: "GP_B7",
  onlyGamepad: "GP_B11",
  padView: "GP_B10",
  mute: "",
  stop: "",
};

const HK_ROWS = [
  ["fullscreen", "hk.fullscreen"],
  ["exitFullscreen", "hk.exitFullscreen"],
  ["pause", "hk.pause"],
  ["screenshot", "hk.screenshot"],
  ["fastForward", "hk.fastForward"],
  ["onlyGamepad", "hk.onlyGamepad"],
  ["padView", "hk.padView"],
  ["mute", "hk.mute"],
  ["stop", "hk.stop"],
];

export function loadHotkeys() {
  try {
    const raw = JSON.parse(localStorage.getItem(HK_KEY) || "{}");
    const out = {};
    for (const [k, def] of Object.entries(DEFAULT_HOTKEYS)) {
      out[k] = raw[k] === null ? null : { ...def, ...(raw[k] || {}) };
    }
    return out;
  } catch {
    return JSON.parse(JSON.stringify(DEFAULT_HOTKEYS));
  }
}

export function saveHotkeys(hk) {
  localStorage.setItem(HK_KEY, JSON.stringify(hk));
}

export function loadCtrlHotkeys() {
  try {
    const raw = JSON.parse(localStorage.getItem(CTRL_HK_KEY) || "{}");
    return { ...DEFAULT_CTRL_HOTKEYS, ...raw };
  } catch {
    return { ...DEFAULT_CTRL_HOTKEYS };
  }
}

export function saveCtrlHotkeys(chk) {
  localStorage.setItem(CTRL_HK_KEY, JSON.stringify(chk));
}

export function loadCtrlHotkeyMod() {
  const v = localStorage.getItem(CTRL_MOD_KEY);
  return v === null ? "GP_B8" : v;
}

export function saveCtrlHotkeyMod(v) {
  localStorage.setItem(CTRL_MOD_KEY, v || "");
}

export function formatHotkey(hk) {
  if (!hk || !hk.code) return "";
  const parts = [];
  if (hk.ctrl) parts.push("Ctrl");
  if (hk.alt) parts.push("Alt");
  if (hk.shift) parts.push("Shift");
  parts.push(codeName(hk.code));
  return parts.join("+");
}

export function matchHotkey(e, hk) {
  if (!hk || !hk.code) return false;
  return e.code === hk.code && !!e.ctrlKey === !!hk.ctrl && !!e.altKey === !!hk.alt && !!e.shiftKey === !!hk.shift;
}

export function downloadBlob(blob, filename) {
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = filename;
  a.click();
  setTimeout(() => URL.revokeObjectURL(url), 5000);
}

export function initDialogs(ctx) {
  // ctx: { settings, saveSettings, getLibrary, displayName, getProfiles, isRunning, getModule,
  //        launchGame, showDialog, setStatus, notify, updateMenus, refreshGames }

  // =========================================================================
  // 1. GRAPHIC PACKS DIALOG
  // =========================================================================
  let gfxPacks = [];
  let selectedPack = null;

  // Resizable split pane
  (() => {
    const handle = $("gfxSplitHandle");
    const tree = $("gfxTree");
    const split = $("gfxSplit");
    if (!handle || !tree || !split) return;
    let drag = false;
    handle.addEventListener("mousedown", (e) => {
      drag = true;
      handle.classList.add("dragging");
      e.preventDefault();
    });
    window.addEventListener("mousemove", (e) => {
      if (!drag) return;
      const r = split.getBoundingClientRect();
      const pct = Math.max(24, Math.min(76, ((e.clientX - r.left) / r.width) * 100));
      tree.style.width = pct.toFixed(1) + "%";
    });
    window.addEventListener("mouseup", () => {
      if (!drag) return;
      drag = false;
      handle.classList.remove("dragging");
    });
  })();

  function buildTree(packs) {
    const root = { folders: new Map(), items: [] };
    for (const p of packs) {
      const parts = p.virtualPath.split("/").filter(Boolean);
      let node = root;
      for (let i = 0; i < parts.length - 1; i++) {
        const seg = parts[i];
        if (!node.folders.has(seg)) node.folders.set(seg, { folders: new Map(), items: [] });
        node = node.folders.get(seg);
      }
      node.items.push({ label: parts[parts.length - 1] || p.name, pack: p });
    }
    return root;
  }

  function itemSort(items) {
    return [...items].sort((a, b) => a.label.localeCompare(b.label));
  }

  function maybeShowRestartBanner(p) {
    const b = $("gfxRestartBanner");
    if (b && ctx.isRunning() && p?.requiresRestart) b.hidden = false;
  }

  function renderTreeNode(node, parentEl, expandAll) {
    for (const [name, child] of [...node.folders.entries()].sort((a, b) => a[0].localeCompare(b[0]))) {
      const det = document.createElement("details");
      det.className = "tree-folder";
      if (expandAll) det.open = true;
      const sum = document.createElement("summary");
      sum.textContent = name;
      det.append(sum);
      renderTreeNode(child, det, expandAll);
      parentEl.append(det);
    }
    for (const item of itemSort(node.items)) {
      const p = item.pack;
      const row = document.createElement("div");
      const cls = ["tree-pack"];
      if (selectedPack?.relPath === p.relPath) cls.push("selected");
      if (p.enabled) cls.push("pack-active");
      if (p.compatible === false) cls.push("pack-incompat");
      row.className = cls.join(" ");
      if (p.compatible === false && p.compatReason) row.title = t("gp.incompat", { reason: p.compatReason });
      const cb = document.createElement("input");
      cb.type = "checkbox";
      cb.checked = !!p.enabled;
      cb.disabled = p.compatible === false;
      cb.onclick = (e) => {
        e.stopPropagation();
        setPackEnabled(p, cb.checked);
        maybeShowRestartBanner(p);
        renderGfxTree();
      };
      const lbl = document.createElement("span");
      lbl.textContent = item.label;
      row.append(cb, lbl);
      row.onclick = () => {
        selectedPack = p;
        renderGfxTree();
        renderGfxDetail();
      };
      parentEl.append(row);
    }
  }

  function renderGfxTree() {
    const treeEl = $("gfxTree");
    treeEl.innerHTML = "";
    if (!gfxPacks.length) {
      treeEl.innerHTML = `<p class="muted" style="padding:12px">${esc(t("gp.empty"))}</p>`;
      return;
    }
    const q = $("gfxFilter").value.trim().toLowerCase();
    const installedOnly = $("gfxInstalledOnly").checked;
    const installedIds = new Set(ctx.getLibrary().map((g) => g.titleId.toLowerCase()));

    const filtered = gfxPacks.filter((p) => {
      if (installedOnly && installedIds.size > 0 && !p.universal) {
        if (!p.titleIds.some((id) => installedIds.has(id))) return false;
      }
      if (q) {
        const hitPath = p.virtualPath.toLowerCase().includes(q) || p.name.toLowerCase().includes(q);
        const hitId = p.titleIds.some((id) => id.includes(q));
        if (!hitPath && !hitId) return false;
      }
      return true;
    });

    if (!filtered.length) {
      treeEl.innerHTML = `<p class="muted" style="padding:12px">—</p>`;
      return;
    }
    const root = buildTree(filtered);
    renderTreeNode(root, treeEl, q.length > 0 || filtered.length <= 25);
  }

  function renderGfxDetail() {
    const el = $("gfxDetail");
    el.innerHTML = "";
    const p = selectedPack;
    if (!p) {
      el.innerHTML = `<p class="muted">${esc(t("gp.selectHint"))}</p>`;
      return;
    }
    updatePackPresetVisibility(p);
    const title = document.createElement("h3");
    title.style.margin = "0";
    title.textContent = p.name;
    const meta = document.createElement("div");
    meta.className = "muted";
    meta.style.fontSize = "11.5px";
    const flags = [];
    if (p.hasShaders) flags.push("Shaders");
    if (p.hasTextureRules) flags.push("Textures");
    if (p.requiresRestart) flags.push("Restart required");
    meta.textContent = `${p.virtualPath}  ·  v${p.version || "?"}${flags.length ? "  ·  " + flags.join(", ") : ""}`;
    el.append(title, meta);

    if (p.compatible === false) {
      const warn = document.createElement("div");
      warn.className = "gfx-compat-warn";
      warn.textContent = t("gp.incompat", { reason: p.compatReason || "version mismatch" });
      el.append(warn);
    }

    const desc = document.createElement("p");
    desc.style.margin = "0";
    desc.style.whiteSpace = "pre-wrap";
    desc.textContent = p.description || "";
    el.append(desc);

    if (p.categories.length) {
      const box = document.createElement("fieldset");
      const leg = document.createElement("legend");
      leg.textContent = t("gp.presets");
      box.append(leg);
      const wrap = document.createElement("div");
      wrap.className = "gfx-presets";
      for (const cat of p.categories) {
        const visOpts = p.presets.filter((pr) => pr.category === cat && pr.visible !== false);
        if (!visOpts.length) continue;
        const lab = document.createElement("label");
        const sp = document.createElement("span");
        sp.textContent = cat || t("gp.presets");
        const sel = document.createElement("select");
        for (const o of visOpts) {
          sel.append(new Option(o.name, o.name, false, p.activePresets[cat] === o.name));
        }
        sel.onchange = () => {
          setPackPreset(p, cat, sel.value);
          updatePackPresetVisibility(p);
          maybeShowRestartBanner(p);
          renderGfxDetail();
        };
        lab.append(sp, sel);
        wrap.append(lab);
      }
      box.append(wrap);
      el.append(box);
    }
  }

  // Spacebar toggles selected pack checkbox
  $("gfxTree").addEventListener("keydown", (e) => {
    if (e.code === "Space" && selectedPack && selectedPack.compatible !== false) {
      e.preventDefault();
      setPackEnabled(selectedPack, !selectedPack.enabled);
      maybeShowRestartBanner(selectedPack);
      renderGfxTree();
    }
  });

  async function refreshGfxPacks() {
    gfxPacks = await scanGraphicPacks();
    if (selectedPack) selectedPack = gfxPacks.find((p) => p.relPath === selectedPack.relPath) || null;
    renderGfxTree();
    renderGfxDetail();
  }

  async function openGfxPacks(filterText = "") {
    $("gfxFilter").value = filterText || "";
    $("gfxInstalledOnly").checked = !filterText && ctx.getLibrary().length > 0;
    $("gfxStatus").textContent = t("gp.note");
    if ($("gfxRestartBanner")) $("gfxRestartBanner").hidden = true;
    selectedPack = null;
    await refreshGfxPacks();
    $("gfxPacksDlg").showModal();
  }

  $("gfxFilter").addEventListener("input", renderGfxTree);
  $("gfxInstalledOnly").addEventListener("change", renderGfxTree);
  $("gfxImportZip").onclick = () => $("gfxZipInput").click();
  $("gfxImportFolder").onclick = () => $("gfxFolderInput").click();

  $("gfxReloadShaders")?.addEventListener("click", () => {
    const mod = ctx.getModule?.();
    if (mod?._cemu_web_reload_graphic_packs) {
      mod._cemu_web_reload_graphic_packs();
      $("gfxStatus").textContent = t("gp.reloaded");
      ctx.notify("gfxReload", t("gp.reloaded"), { iconName: "layers", ttl: 2400 });
    }
  });

  $("gfxDownloadUrl")?.addEventListener("click", async () => {
    const url = (prompt(t("gp.urlPrompt"), "") || "").trim();
    if (!url) return;
    $("gfxDownloadUrl").disabled = true;
    $("gfxStatus").textContent = t("gp.downloading");
    try {
      const n = await downloadGraphicPackFromUrl(url, (d, tot) => {
        $("gfxStatus").textContent = tot > 1 ? t("gp.importing", { done: d, total: tot }) : t("gp.downloading");
      });
      await refreshGfxPacks();
      $("gfxStatus").textContent = t("gp.imported", { n, packs: gfxPacks.length });
    } catch (err) {
      $("gfxStatus").textContent = String(err?.message || err);
    } finally {
      $("gfxDownloadUrl").disabled = false;
    }
  });

  $("gfxZipInput").onchange = async (e) => {
    const f = e.target.files?.[0];
    e.target.value = "";
    if (!f) return;
    $("gfxStatus").textContent = t("gp.importing", { done: 0, total: "?" });
    try {
      const n = await importGraphicPackZip(await f.arrayBuffer(), (d, tot) => {
        $("gfxStatus").textContent = t("gp.importing", { done: d, total: tot });
      });
      await refreshGfxPacks();
      $("gfxStatus").textContent = t("gp.imported", { n, packs: gfxPacks.length });
    } catch (err) {
      $("gfxStatus").textContent = String(err);
    }
  };

  $("gfxFolderInput").onchange = async (e) => {
    const files = [...(e.target.files || [])];
    e.target.value = "";
    if (!files.length) return;
    $("gfxStatus").textContent = t("gp.importing", { done: 0, total: files.length });
    try {
      const n = await importGraphicPackFiles(files, (d, tot) => {
        $("gfxStatus").textContent = t("gp.importing", { done: d, total: tot });
      });
      await refreshGfxPacks();
      $("gfxStatus").textContent = t("gp.imported", { n, packs: gfxPacks.length });
    } catch (err) {
      $("gfxStatus").textContent = String(err);
    }
  };

  $("gfxDownload").onclick = async () => {
    $("gfxDownload").disabled = true;
    $("gfxStatus").textContent = t("gp.downloading");
    try {
      const n = await downloadCommunityGraphicPacks((done, total, name) => {
        $("gfxStatus").textContent = total > 1 ? t("gp.importing", { done, total }) : `${t("gp.downloading")} (${name})`;
      });
      await refreshGfxPacks();
      $("gfxStatus").textContent = t("gp.imported", { n, packs: gfxPacks.length });
    } catch (err) {
      $("gfxStatus").textContent = t("gp.dlFail", { err: err.message || err });
    } finally {
      $("gfxDownload").disabled = false;
    }
  };

  $("gfxClear").onclick = async () => {
    if (!confirm(t("gp.clearConfirm"))) return;
    await clearAllGraphicPacks();
    selectedPack = null;
    await refreshGfxPacks();
    $("gfxStatus").textContent = t("gp.note");
  };

  // =========================================================================
  // 2. EDIT GAME PROFILE DIALOG (Controllers 1..8 + Graphics API + min shaderMul)
  // =========================================================================
  let editingGame = null;

  $("gpTabs").addEventListener("click", (e) => {
    const b = e.target.closest("[data-gptab]");
    if (!b) return;
    const tab = b.dataset.gptab;
    $("gpTabs").querySelectorAll("button").forEach((x) => x.classList.toggle("active", x.dataset.gptab === tab));
    $("gameProfileDlg").querySelectorAll("section[data-gppage]").forEach((s) => s.classList.toggle("active", s.dataset.gppage === tab));
  });

  async function openGameProfile(g) {
    editingGame = g;
    $("gpDlgTitle").textContent = `${t("prof.title")} — ${ctx.displayName(g)}`;
    const gp = await loadGameProfile(g.titleId);
    $("gpLoadLibs").checked = gp.loadSharedLibraries !== false;
    $("gpStartPad").checked = !!gp.startWithPadView;
    $("gpCpuMode").value = gp.cpuMode || "Auto";
    $("gpQuantum").value = String(gp.threadQuantum || "45000");
    if ($("gpGraphicsApi")) $("gpGraphicsApi").value = String(gp.graphicsApi ?? -1);
    $("gpShaderMul").value = ["true", "min", "false"].includes(gp.accurateShaderMul) ? gp.accurateShaderMul : "true";

    const list = $("gpControllersList");
    list.innerHTML = "";
    const profNames = Object.keys(ctx.getProfiles()).sort();
    const ctrls = Array.isArray(gp.controllers) ? gp.controllers : [];
    for (let i = 0; i < 8; i++) {
      const slotCfg = ctrls[i] || (i === 0 ? { type: gp.controllerType || "", profile: gp.controllerProfile || "" } : { type: "", profile: "" });
      const row = document.createElement("div");
      row.className = "inline-row";
      row.style.justifyContent = "space-between";
      const lbl = document.createElement("span");
      lbl.style.minWidth = "86px";
      lbl.textContent = t("prof.ctrlSlot", { n: i + 1 });
      const selType = document.createElement("select");
      selType.dataset.gpctrlType = String(i);
      selType.style.flex = "1";
      for (const [val, lk] of [["", "prof.useGlobal"], ["gamepad", "in.type.gamepad"], ["pro", "in.type.pro"], ["classic", "in.type.classic"], ["wiimote", "in.type.wiimote"], ["none", "in.type.none"]]) {
        selType.append(new Option(t(lk), val, false, (slotCfg.type || "") === val));
      }
      const selProf = document.createElement("select");
      selProf.dataset.gpctrlProf = String(i);
      selProf.style.flex = "1";
      selProf.append(new Option(t("prof.useGlobal"), "", false, !slotCfg.profile));
      for (const name of profNames) selProf.append(new Option(name, name, false, slotCfg.profile === name));
      row.append(lbl, selType, selProf);
      list.append(row);
    }
    $("gameProfileDlg").showModal();
  }

  $("gpSaveBtn").onclick = async () => {
    if (!editingGame) return;
    const controllers = [];
    for (let i = 0; i < 8; i++) {
      const tEl = $("gpControllersList").querySelector(`[data-gpctrl-type="${i}"]`);
      const pEl = $("gpControllersList").querySelector(`[data-gpctrl-prof="${i}"]`);
      controllers.push({ type: tEl?.value || "", profile: pEl?.value || "" });
    }
    await saveGameProfile(editingGame.titleId, {
      loadSharedLibraries: $("gpLoadLibs").checked,
      startWithPadView: $("gpStartPad").checked,
      cpuMode: $("gpCpuMode").value,
      threadQuantum: $("gpQuantum").value,
      graphicsApi: Number($("gpGraphicsApi")?.value ?? -1),
      accurateShaderMul: $("gpShaderMul").value,
      controllerType: controllers[0].type,
      controllerProfile: controllers[0].profile,
      controllers,
    }, ctx.displayName(editingGame));
    $("gameProfileDlg").close();
    ctx.setStatus("prof.saved");
  };

  // =========================================================================
  // 3. HOTKEY SETTINGS DIALOG (Keyboard + Controller 2-column)
  // =========================================================================
  let hotkeys = loadHotkeys();
  let ctrlHotkeys = loadCtrlHotkeys();
  let ctrlHotkeyMod = loadCtrlHotkeyMod();
  let hkCapture = null; // { key, kind: "kb" | "ctrl" }
  let hkGpRaf = 0;

  function renderHotkeys() {
    if ($("hkModifier")) $("hkModifier").value = ctrlHotkeyMod;
    const tbody = $("hkBody");
    tbody.innerHTML = "";
    for (const [key, labelKey] of HK_ROWS) {
      const tr = document.createElement("tr");
      const td1 = document.createElement("td");
      td1.textContent = t(labelKey);

      const tdKb = document.createElement("td");
      const bKb = document.createElement("button");
      const waitKb = hkCapture?.kind === "kb" && hkCapture.key === key;
      bKb.className = "bind" + (waitKb ? " waiting" : "");
      bKb.style.width = "100%";
      bKb.dataset.hk = key;
      bKb.dataset.hkkind = "kb";
      bKb.textContent = waitKb ? t("in.waiting", { s: "…" }) : formatHotkey(hotkeys[key]);
      tdKb.append(bKb);

      const tdGp = document.createElement("td");
      const bGp = document.createElement("button");
      const waitGp = hkCapture?.kind === "ctrl" && hkCapture.key === key;
      bGp.className = "bind" + (waitGp ? " waiting" : "");
      bGp.style.width = "100%";
      bGp.dataset.hk = key;
      bGp.dataset.hkkind = "ctrl";
      const modPrefix = ctrlHotkeyMod && ctrlHotkeys[key] ? `${codeName(ctrlHotkeyMod)}+` : "";
      bGp.textContent = waitGp ? t("in.waiting", { s: "GP" }) : (ctrlHotkeys[key] ? modPrefix + codeName(ctrlHotkeys[key]) : "");
      tdGp.append(bGp);

      tr.append(td1, tdKb, tdGp);
      tbody.append(tr);
    }
  }

  function pollCtrlHotkeyCapture() {
    if (hkCapture?.kind !== "ctrl" || !$("hotkeyDlg").open) { hkGpRaf = 0; return; }
    const pads = navigator.getGamepads ? navigator.getGamepads() : [];
    for (const gp of pads) {
      if (!gp || !gp.connected) continue;
      for (let i = 0; i < gp.buttons.length; i++) {
        if (gp.buttons[i]?.pressed || gp.buttons[i]?.value > 0.5) {
          const code = "GP_B" + i;
          if (code === ctrlHotkeyMod) continue; // ignore holding the modifier itself
          ctrlHotkeys[hkCapture.key] = code;
          saveCtrlHotkeys(ctrlHotkeys);
          hkCapture = null;
          hkGpRaf = 0;
          renderHotkeys();
          return;
        }
      }
    }
    hkGpRaf = requestAnimationFrame(pollCtrlHotkeyCapture);
  }

  $("hkModifier")?.addEventListener("change", (e) => {
    ctrlHotkeyMod = e.target.value;
    saveCtrlHotkeyMod(ctrlHotkeyMod);
    renderHotkeys();
  });

  $("hkBody").addEventListener("click", (e) => {
    const b = e.target.closest("[data-hk]");
    if (!b) return;
    hkCapture = { key: b.dataset.hk, kind: b.dataset.hkkind || "kb" };
    renderHotkeys();
    if (hkCapture.kind === "ctrl" && !hkGpRaf) hkGpRaf = requestAnimationFrame(pollCtrlHotkeyCapture);
  });

  $("hkBody").addEventListener("contextmenu", (e) => {
    const b = e.target.closest("[data-hk]");
    if (!b) return;
    e.preventDefault();
    hkCapture = null;
    if (b.dataset.hkkind === "ctrl") {
      ctrlHotkeys[b.dataset.hk] = "";
      saveCtrlHotkeys(ctrlHotkeys);
    } else {
      hotkeys[b.dataset.hk] = null;
      saveHotkeys(hotkeys);
    }
    renderHotkeys();
  });

  $("hkDefaults").onclick = () => {
    hkCapture = null;
    hotkeys = JSON.parse(JSON.stringify(DEFAULT_HOTKEYS));
    ctrlHotkeys = { ...DEFAULT_CTRL_HOTKEYS };
    ctrlHotkeyMod = "GP_B8";
    saveHotkeys(hotkeys);
    saveCtrlHotkeys(ctrlHotkeys);
    saveCtrlHotkeyMod(ctrlHotkeyMod);
    renderHotkeys();
  };

  $("hotkeyDlg").addEventListener("close", () => {
    hkCapture = null;
    if (hkGpRaf) { cancelAnimationFrame(hkGpRaf); hkGpRaf = 0; }
  });

  window.addEventListener("keydown", (e) => {
    if (!hkCapture) return;
    if (hkCapture.kind === "ctrl") {
      if (e.code === "Escape") {
        e.preventDefault();
        e.stopImmediatePropagation();
        hkCapture = null;
        renderHotkeys();
      }
      return;
    }
    if (["ControlLeft", "ControlRight", "ShiftLeft", "ShiftRight", "AltLeft", "AltRight", "MetaLeft", "MetaRight"].includes(e.code)) return;
    e.preventDefault();
    e.stopImmediatePropagation();
    if (e.code !== "Escape" || hkCapture.key === "exitFullscreen") {
      hotkeys[hkCapture.key] = { code: e.code, ctrl: e.ctrlKey, alt: e.altKey, shift: e.shiftKey };
      saveHotkeys(hotkeys);
    }
    hkCapture = null;
    renderHotkeys();
  }, true);

  function openHotkeys() {
    hkCapture = null;
    hotkeys = loadHotkeys();
    ctrlHotkeys = loadCtrlHotkeys();
    ctrlHotkeyMod = loadCtrlHotkeyMod();
    renderHotkeys();
    $("hotkeyDlg").showModal();
  }

  // =========================================================================
  // 4. TITLE & SAVE MANAGER DIALOG (Filter, Sort, MLC Install, WUA, Verify, Transfer)
  // =========================================================================
  let pendingSaveImportId = null;
  let tmSortKey = "name";
  let tmSortDesc = false;
  let wuaPollTimer = 0;

  $("tmTabs").addEventListener("click", (e) => {
    const b = e.target.closest("[data-tmtab]");
    if (!b) return;
    selectTmTab(b.dataset.tmtab);
  });

  function selectTmTab(tab) {
    $("tmTabs").querySelectorAll("button").forEach((x) => x.classList.toggle("active", x.dataset.tmtab === tab));
    $("titleMgrDlg").querySelectorAll("section[data-tmpage]").forEach((s) => s.classList.toggle("active", s.dataset.tmpage === tab));
  }

  function nameForTitleId(tid) {
    const low = tid.slice(8).toLowerCase();
    const g = ctx.getLibrary().find((x) => x.titleId.slice(8).toLowerCase() === low);
    return g ? ctx.displayName(g) : tid.toUpperCase();
  }

  async function runVerifyTitle(g) {
    ctx.showDialog(t("ctx.verifyTitle"), `<p id="verifyProgText" class="muted">Verifying SHA-256…</p><div id="verifyOut"></div>`);
    try {
      const res = await verifyTitleIntegrity(g, (done, total, path) => {
        const el = $("verifyProgText");
        if (el) el.textContent = `Hashing ${done}/${total}: ${path}`;
      });
      const el = $("verifyProgText");
      if (el) {
        el.innerHTML = `<span class="status-pill ${res.ok ? "ok" : "err"}">${res.ok ? "Integrity OK" : "Issues Found"}</span> · ${res.checkedFiles} files (${(res.totalBytes / 1e6).toFixed(1)} MB) · Combined SHA-256: <code class="mono">${res.combinedHash.slice(0, 24)}…</code>`;
      }
      const out = $("verifyOut");
      if (out) {
        if (res.missing.length) {
          out.innerHTML = `<p style="color:#f87171">Missing/unreadable: ${res.missing.map(esc).join(", ")}</p>`;
        } else {
          const rows = res.files.slice(0, 30).map((f) => `<tr><td class="mono">${esc(f.path)}</td><td>${(f.size / 1024).toFixed(1)} KB</td><td class="mono">${f.sha256.slice(0, 16)}…</td></tr>`).join("");
          out.innerHTML = `<div style="max-height:240px;overflow:auto"><table class="data-table"><thead><tr><th>File</th><th>Size</th><th>SHA-256</th></tr></thead><tbody>${rows}</tbody></table></div>`;
        }
      }
    } catch (err) {
      const el = $("verifyProgText");
      if (el) el.textContent = "Error: " + (err?.message || err);
    }
  }

  async function startWuaConversion(g) {
    const mod = ctx.getModule?.();
    if (!mod?._cemu_web_wua_begin) {
      ctx.showDialog(
        t("tm.convertWua"),
        `<p>WUA archive packing uses Cemu's native ZArchiveWriter in WebAssembly. Launch any game first (or keep Cemu running) and then run Convert to .wua from Title Manager.</p>`
      );
      return;
    }
    const entries = [];
    const addPart = (part, tid) => {
      if (!part?.e?.launchPath) return;
      const ver = part.meta?.version ?? 0;
      entries.push(`${tid.toLowerCase()}_v${ver}|${part.e.launchPath}`);
    };
    addPart(g.base, g.titleId);
    if (g.update) addPart(g.update, "0005000e" + g.titleId.slice(8));
    if (g.dlc) addPart(g.dlc, "0005000c" + g.titleId.slice(8));
    if (!entries.length) return;

    const safeName = ctx.displayName(g).replace(/[^a-zA-Z0-9._ -]/g, "_").slice(0, 48) || g.titleId;
    const outWuaPath = `/opfs/cemu/wua_tmp/${safeName}.wua`;
    const pSpec = writeScratchStr(mod, entries.join("\n"), 0);
    const pOut = writeScratchStr(mod, outWuaPath, 1);
    const ok = mod._cemu_web_wua_begin(pSpec, pOut);
    const box = $("tmWuaBox");
    box.hidden = false;
    if (!ok) {
      const st = JSON.parse(readCString(mod, mod._cemu_web_wua_status_json()) || "{}");
      $("tmWuaStatus").textContent = "WUA error: " + (st.error || "failed to start");
      return;
    }
    const stepLoop = async () => {
      const cont = mod._cemu_web_wua_step();
      const st = JSON.parse(readCString(mod, mod._cemu_web_wua_status_json()) || "{}");
      const pct = st.totalBytes > 0 ? st.doneBytes / st.totalBytes : 0;
      $("tmWuaProg").value = pct;
      $("tmWuaStatus").textContent = `Packing .wua: ${st.fileIdx}/${st.fileCount} files (${(st.doneBytes / 1e6).toFixed(1)} / ${(st.totalBytes / 1e6).toFixed(1)} MB)`;
      if (cont) {
        wuaPollTimer = setTimeout(stepLoop, 15);
      } else {
        wuaPollTimer = 0;
        if (st.ok) {
          $("tmWuaStatus").textContent = `Done! Downloading ${safeName}.wua…`;
          const bytes = await readOpfsBytes(`cemu/wua_tmp/${safeName}.wua`);
          if (bytes) downloadBlob(new Blob([bytes], { type: "application/octet-stream" }), `${safeName}.wua`);
          await removeOpfsEntry(`cemu/wua_tmp/${safeName}.wua`);
          box.hidden = true;
        } else {
          $("tmWuaStatus").textContent = "WUA failed: " + (st.error || "unknown");
        }
      }
    };
    stepLoop();
  }

  $("tmWuaCancel")?.addEventListener("click", () => {
    clearTimeout(wuaPollTimer);
    ctx.getModule?.()?._cemu_web_wua_cancel?.();
    if ($("tmWuaBox")) $("tmWuaBox").hidden = true;
  });

  function parseTmQuery(q) {
    const out = { text: [], titleid: "", type: "", region: "" };
    for (const tok of q.trim().toLowerCase().split(/\s+/).filter(Boolean)) {
      if (tok.startsWith("titleid:")) out.titleid = tok.slice(8);
      else if (tok.startsWith("type:")) out.type = tok.slice(5);
      else if (tok.startsWith("region:")) out.region = tok.slice(7);
      else out.text.push(tok);
    }
    return out;
  }

  async function renderTitleMgr(focusTitleId = null) {
    const tBody = $("tmTitlesBody");
    tBody.innerHTML = "";
    const lib = ctx.getLibrary();
    const q = parseTmQuery($("tmSearch")?.value || "");
    const flatRows = [];
    for (const g of lib) {
      const reg = regionName(g.base.meta.region);
      const parts = [
        { kind: g.isSystem ? "System" : "Base", entry: g.base, tid: g.titleId, ver: g.base.meta.version, game: g, reg },
        g.update && { kind: "Update", entry: g.update, tid: "0005000e" + g.titleId.slice(8), ver: g.update.meta.version, game: g, reg },
        g.dlc && { kind: "DLC", entry: g.dlc, tid: "0005000c" + g.titleId.slice(8), ver: g.dlc.meta.version, game: g, reg },
      ].filter(Boolean);
      for (const r of parts) {
        r.name = ctx.displayName(g);
        r.format = (r.entry.e.format || "folder").toUpperCase();
        r.loc = g.source === "http" ? t("fromServer") : (g.source === "local" ? t("fromLocal") : "OPFS");
        if (q.titleid && !r.tid.toLowerCase().includes(q.titleid)) continue;
        if (q.type && !r.kind.toLowerCase().includes(q.type)) continue;
        if (q.region && !r.reg.toLowerCase().includes(q.region)) continue;
        if (q.text.length && !q.text.every((w) => r.name.toLowerCase().includes(w) || r.tid.toLowerCase().includes(w))) continue;
        flatRows.push(r);
      }
    }

    const dir = tmSortDesc ? -1 : 1;
    flatRows.sort((a, b) => {
      const ka = tmSortKey === "ver" ? (+a.ver || 0) : String(a[tmSortKey] || "").toLowerCase();
      const kb = tmSortKey === "ver" ? (+b.ver || 0) : String(b[tmSortKey] || "").toLowerCase();
      return (ka < kb ? -1 : ka > kb ? 1 : 0) * dir;
    });

    for (const r of flatRows) {
      const g = r.game;
      const tr = document.createElement("tr");
      const fmtBadge = r.format === "WUA" ? '<span class="wua-badge" style="margin:0">WUA</span>' : `<span class="badge">${esc(r.format)}</span>`;
      tr.innerHTML = `<td>${esc(r.name)}</td>
        <td><span class="badge">${esc(r.kind)}</span></td>
        <td>${r.ver}</td>
        <td>${esc(r.reg)}</td>
        <td>${fmtBadge}</td>
        <td><span class="muted">${esc(r.loc)}</span></td>
        <td class="mono">${r.tid.toUpperCase()}</td>
        <td class="tm-actions"></td>`;
      const act = tr.lastElementChild;
      if ((r.kind === "Base" || r.kind === "System") && !ctx.isRunning()) {
        const bRun = document.createElement("button");
        bRun.className = "win-btn sm primary";
        bRun.textContent = t("ctx.start");
        bRun.onclick = () => { $("titleMgrDlg").close(); ctx.launchGame(g); };
        act.append(bRun);
      }
      if (r.kind === "Base") {
        const bVer = document.createElement("button");
        bVer.className = "win-btn sm";
        bVer.textContent = t("tm.verify");
        bVer.onclick = () => runVerifyTitle(g);
        act.append(bVer);

        if (r.format !== "WUA") {
          const bWua = document.createElement("button");
          bWua.className = "win-btn sm";
          bWua.textContent = t("tm.convertWua");
          bWua.onclick = () => startWuaConversion(g);
          act.append(bWua);
        }

        const bSave = document.createElement("button");
        bSave.className = "win-btn sm";
        bSave.textContent = t("tm.import");
        bSave.onclick = () => { pendingSaveImportId = g.titleId; $("saveZipInput").click(); };
        act.append(bSave);
      }
      if ((r.entry.e.source === "opfs" || r.entry.e.source === "local") && !ctx.isRunning()) {
        const bDel = document.createElement("button");
        bDel.className = "win-btn sm";
        bDel.textContent = r.entry.e.source === "local" ? t("tm.unlink") : t("tm.delete");
        bDel.onclick = async () => {
          const msg = r.entry.e.source === "local"
            ? t("remove.confirmLocal", { name: r.name })
            : `${t("tm.delete")} ${r.name} (${r.kind})?`;
          if (!confirm(msg)) return;
          await r.entry.e.remove();
          await ctx.refreshGames();
          await renderTitleMgr();
        };
        act.append(bDel);
      }
      tBody.append(tr);
    }

    // Target account select for Saves tab
    const accSel = $("tmSaveTargetAcc");
    if (accSel) {
      accSel.innerHTML = "";
      accSel.append(new Option("(Keep ZIP paths)", ""));
      for (const a of accounts) {
        accSel.append(new Option(`${a.miiName} (${a.persistentId})`, a.persistentId, false, a.persistentId === ctx.settings.accountId));
      }
    }

    const sBody = $("tmSavesBody");
    sBody.innerHTML = "";
    const saves = await listSaves();
    if (focusTitleId && !saves.some((s) => s.titleId === focusTitleId.toLowerCase())) {
      saves.unshift({ titleId: focusTitleId.toLowerCase(), fileCount: 0, size: 0, accounts: [] });
    }
    let totalSaveBytes = 0;
    if (!saves.length) {
      sBody.innerHTML = `<tr><td colspan="4" class="muted" style="text-align:center; padding:18px">${esc(t("tm.noSaves"))}</td></tr>`;
    } else {
      for (const s of saves) {
        totalSaveBytes += s.size || 0;
        const tr = document.createElement("tr");
        const sizeKb = ((s.size || 0) / 1024).toFixed(1) + " KB";
        const accList = s.accounts?.length ? ` · [${s.accounts.join(", ")}]` : "";
        tr.innerHTML = `<td>${esc(nameForTitleId(s.titleId))}</td>
          <td class="mono">${s.titleId.toUpperCase()}</td>
          <td>${esc(t("tm.files", { n: s.fileCount }))} · ${sizeKb}${esc(accList)}</td>
          <td class="tm-actions"></td>`;
        const act = tr.lastElementChild;
        if (s.fileCount > 0) {
          const bExp = document.createElement("button");
          bExp.className = "win-btn sm";
          bExp.textContent = t("tm.export");
          bExp.onclick = async () => {
            const blob = await exportSaveZip(s.titleId);
            if (blob) {
              downloadBlob(blob, `cemu_save_${s.titleId}.zip`);
              ctx.setStatus("tm.saveExported", { id: s.titleId.toUpperCase() });
            }
          };
          act.append(bExp);

          if (accounts.length >= 2) {
            const bTx = document.createElement("button");
            bTx.className = "win-btn sm";
            bTx.textContent = t("tm.transfer");
            bTx.onclick = () => openSaveTransfer(s);
            act.append(bTx);
          }
        }
        const bImp = document.createElement("button");
        bImp.className = "win-btn sm";
        bImp.textContent = t("tm.import");
        bImp.onclick = () => { pendingSaveImportId = s.titleId; $("saveZipInput").click(); };
        act.append(bImp);
        if (s.fileCount > 0) {
          const bDel = document.createElement("button");
          bDel.className = "win-btn sm";
          bDel.textContent = t("tm.delete");
          bDel.onclick = async () => {
            if (!confirm(t("tm.deleteSaveConfirm", { id: s.titleId.toUpperCase() }))) return;
            await deleteSave(s.titleId);
            await renderTitleMgr();
          };
          act.append(bDel);
        }
        sBody.append(tr);
      }
    }
    if ($("tmFooterStats")) {
      $("tmFooterStats").textContent = `${t("tm.footer", { count: flatRows.length })} · Saves: ${saves.length} (${(totalSaveBytes / 1024).toFixed(1)} KB)`;
    }
  }

  // Save Transfer modal
  let pendingTxSave = null;
  function openSaveTransfer(s) {
    pendingTxSave = s;
    $("saveTransferInfo").textContent = `${nameForTitleId(s.titleId)} (${s.titleId.toUpperCase()})`;
    const fromSel = $("saveTxFrom");
    const toSel = $("saveTxTo");
    fromSel.innerHTML = "";
    toSel.innerHTML = "";
    for (const a of accounts) {
      fromSel.append(new Option(`${a.miiName} (${a.persistentId})`, a.persistentId));
      toSel.append(new Option(`${a.miiName} (${a.persistentId})`, a.persistentId));
    }
    if (s.accounts?.[0]) fromSel.value = s.accounts[0];
    const other = accounts.find((a) => a.persistentId !== fromSel.value);
    if (other) toSel.value = other.persistentId;
    $("saveTransferDlg").showModal();
  }

  $("saveTxOk")?.addEventListener("click", async () => {
    if (!pendingTxSave) return;
    const fromId = $("saveTxFrom").value;
    const toId = $("saveTxTo").value;
    if (!fromId || !toId || fromId === toId) return;
    try {
      const n = await transferSaveBetweenAccounts(pendingTxSave.titleId, fromId, toId, { copy: $("saveTxCopy").checked });
      $("saveTransferDlg").close();
      ctx.setStatus("tm.saveImported", { n, id: pendingTxSave.titleId.toUpperCase() });
      await renderTitleMgr();
    } catch (err) {
      alert(String(err?.message || err));
    }
  });

  $("tmSearch")?.addEventListener("input", () => renderTitleMgr());
  $("tmRefresh")?.addEventListener("click", async () => {
    await ctx.refreshGames();
    await renderTitleMgr();
  });
  $("titleMgrDlg").querySelectorAll("th[data-tmsort]").forEach((th) => {
    th.onclick = () => {
      if (tmSortKey === th.dataset.tmsort) tmSortDesc = !tmSortDesc;
      else { tmSortKey = th.dataset.tmsort; tmSortDesc = false; }
      renderTitleMgr();
    };
  });

  $("tmInstallBtn")?.addEventListener("click", () => {
    if (ctx.isRunning()) return;
    $("mlcInstallInput")?.click();
  });

  $("mlcInstallInput")?.addEventListener("change", async (e) => {
    const files = [...(e.target.files || [])];
    e.target.value = "";
    if (!files.length) return;
    try {
      const res = await installTitleToMlc(files, {
        confirmOverwrite: async (info) => confirm(`Title ${info.titleId.toUpperCase()} (v${info.existingVersion}) is already installed in MLC. Overwrite with v${info.newVersion}?`),
        onProgress: (done, total, p) => ctx.setStatus("import.progress", { done: String(done), total: String(total), mbps: "MLC", path: p }),
      });
      if (res.installed) {
        await ctx.refreshGames();
        await renderTitleMgr();
        ctx.notify("mlcInstall", `Installed ${res.titleId.toUpperCase()} (${res.fileCount} files)`, { iconName: "database", ttl: 3500 });
      }
    } catch (err) {
      ctx.showDialog(t("tm.install"), `<p>${esc(String(err?.message || err))}</p>`);
    }
  });

  $("saveZipInput").onchange = async (e) => {
    const f = e.target.files?.[0];
    e.target.value = "";
    if (!f || !pendingSaveImportId) return;
    const tid = pendingSaveImportId;
    pendingSaveImportId = null;
    try {
      const targetAccountId = $("tmSaveTargetAcc")?.value || "";
      const n = await importSaveZip(tid, await f.arrayBuffer(), { targetAccountId });
      ctx.setStatus("tm.saveImported", { n, id: tid.toUpperCase() });
      await renderTitleMgr();
    } catch (err) {
      alert(String(err));
    }
  };

  $("tmClearAllCache").onclick = async () => {
    if (!confirm(t("tm.clearAllCache") + "?")) return;
    const n = await clearShaderCache(null);
    ctx.setStatus("status.cacheCleared", { n });
  };

  async function openTitleMgr(tab = "titles", focusTitleId = null) {
    selectTmTab(tab);
    await renderTitleMgr(focusTitleId);
    $("titleMgrDlg").showModal();
  }

  // =========================================================================
  // 5. ACCOUNT SETTINGS TAB & OPTIONS -> ACTIVE ACCOUNT MENU
  // =========================================================================
  let accounts = [];

  async function refreshOnlineBadge() {
    const badge = $("accOnlineBadge");
    if (!badge) return;
    const mod = ctx.getModule?.();
    if (mod?._cemu_web_validate_online_files_json) {
      try {
        const pid = parseInt(ctx.settings.accountId || "80000001", 16) >>> 0;
        const v = JSON.parse(readCString(mod, mod._cemu_web_validate_online_files_json(pid)));
        if (v.valid) {
          badge.className = "status-pill ok";
          badge.textContent = "Online Ready (OTP + SEEPROM + Account OK)";
        } else {
          badge.className = "status-pill warn";
          badge.textContent = `Missing: OTP=${v.otp}, SEEPROM=${v.seeprom}, Acc=${v.accountError}`;
        }
        return;
      } catch {}
    }
    const files = await listOnlineFiles();
    const hasOtp = files.find((f) => f.key === "otp")?.exists;
    const hasSeeprom = files.find((f) => f.key === "seeprom")?.exists;
    if (hasOtp && hasSeeprom) {
      badge.className = "status-pill ok";
      badge.textContent = "otp.bin & seeprom.bin present";
    } else {
      badge.className = "status-pill warn";
      badge.textContent = `Missing: ${[!hasOtp && "otp.bin", !hasSeeprom && "seeprom.bin"].filter(Boolean).join(", ")}`;
    }
  }

  async function refreshAccountsUi() {
    accounts = await listAccounts();
    if (!accounts.some((a) => a.persistentId === ctx.settings.accountId)) {
      ctx.settings.accountId = accounts[0]?.persistentId || "80000001";
      ctx.saveSettings();
    }
    const sel = $("accSelect");
    if (sel) {
      sel.innerHTML = "";
      for (const a of accounts) {
        sel.append(new Option(`${a.miiName} (${a.persistentId})`, a.persistentId, false, a.persistentId === ctx.settings.accountId));
      }
      sel.disabled = !!ctx.isRunning();
      $("accCreate").disabled = !!ctx.isRunning();
      $("accDelete").disabled = !!ctx.isRunning() || accounts.length <= 1;
    }
    const active = accounts.find((a) => a.persistentId === ctx.settings.accountId) || accounts[0];
    if (active && $("accPid")) {
      $("accPid").value = active.persistentId;
      $("accMiiName").value = active.miiName;
      $("accYear").value = active.birthYear;
      $("accMonth").value = active.birthMonth;
      $("accDay").value = active.birthDay;
      $("accGender").value = String(active.gender ? 1 : 0);
      if ($("accCountry")) $("accCountry").value = String(active.country || 49);
      $("accEmail").value = active.email || "";
    }
    document.querySelectorAll('#netServiceRadios input[name="netService"]').forEach((r) => {
      r.checked = +r.value === (+ctx.settings.netService || 0);
      r.disabled = !!ctx.isRunning();
    });
    refreshOnlineBadge();
    // Options -> Active account submenu
    const menu = $("accountMenu");
    if (menu) {
      menu.innerHTML = "";
      for (const a of accounts) {
        const b = document.createElement("button");
        b.disabled = !!ctx.isRunning();
        b.innerHTML = `<i></i><span>${esc(a.miiName)} (${a.persistentId})</span><span class="check">${a.persistentId === ctx.settings.accountId ? icon("check") : ""}</span>`;
        b.onclick = () => {
          ctx.settings.accountId = a.persistentId;
          ctx.saveSettings();
          refreshAccountsUi();
          if (ctx.isRunning()) ctx.setStatus("status.nextRun");
        };
        menu.append(b);
      }
    }
  }

  $("accSelect").onchange = (e) => {
    ctx.settings.accountId = e.target.value;
    ctx.saveSettings();
    refreshAccountsUi();
  };
  $("accCreate").onclick = () => {
    $("accNewName").value = "Player";
    $("accNewPid").value = "";
    $("accCreateDlg").showModal();
    requestAnimationFrame(() => $("accNewName").focus());
  };
  $("accNewOk")?.addEventListener("click", async () => {
    const name = ($("accNewName").value || "").trim().slice(0, 10);
    if (!name) return;
    const rawPid = ($("accNewPid").value || "").trim().toLowerCase();
    const customPid = /^[0-9a-f]{8}$/.test(rawPid) ? rawPid : null;
    try {
      const acc = await createAccount(name, customPid);
      ctx.settings.accountId = acc.persistentId;
      ctx.saveSettings();
      $("accCreateDlg").close();
      await refreshAccountsUi();
    } catch (err) {
      alert(String(err?.message || err));
    }
  });
  $("accDelete").onclick = async () => {
    const cur = accounts.find((a) => a.persistentId === ctx.settings.accountId);
    if (!cur || accounts.length <= 1) return;
    if (!confirm(t("set.acc.deleteConfirm", { name: cur.miiName }))) return;
    await deleteAccount(cur.persistentId);
    const next = accounts.find((a) => a.persistentId !== cur.persistentId);
    ctx.settings.accountId = next?.persistentId || "80000001";
    ctx.saveSettings();
    await refreshAccountsUi();
  };
  $("accSave").onclick = async () => {
    const cur = accounts.find((a) => a.persistentId === ctx.settings.accountId);
    if (!cur) return;
    cur.miiName = ($("accMiiName").value || "default").trim().slice(0, 10) || "default";
    cur.birthYear = Math.max(1900, Math.min(2026, +$("accYear").value || 1995));
    cur.birthMonth = Math.max(1, Math.min(12, +$("accMonth").value || 1));
    cur.birthDay = Math.max(1, Math.min(31, +$("accDay").value || 1));
    cur.gender = +$("accGender").value ? 1 : 0;
    if ($("accCountry")) cur.country = +$("accCountry").value || 49;
    cur.email = $("accEmail").value.trim();
    await saveAccount(cur);
    await refreshAccountsUi();
    ctx.setStatus("set.acc.saved");
  };
  $("accValidateOnline")?.addEventListener("click", refreshOnlineBadge);
  $("netServiceRadios").addEventListener("change", (e) => {
    if (e.target.name !== "netService") return;
    ctx.settings.netService = +e.target.value;
    ctx.saveSettings();
  });

  return {
    openGfxPacks,
    openGameProfile,
    openHotkeys,
    openTitleMgr,
    runVerifyTitle,
    refreshAccountsUi,
    refreshOnlineBadge,
    getAccounts: () => accounts,
    getHotkeys: () => hotkeys,
    getCtrlHotkeys: () => ctrlHotkeys,
    getCtrlHotkeyMod: () => ctrlHotkeyMod,
    isCapturingHotkey: () => !!hkCapture,
  };
}
