// Native Cemu dialogs & managers for Cemu Web:
// - Graphic Packs (Options -> Graphic packs)
// - Edit Game Profile (Right-click game -> Edit game profile)
// - Hotkey Settings (Options -> Hotkey settings)
// - Title & Save Manager (Tools -> Title Manager)
// - Account Settings Tab (General settings -> Account)
import { t } from "./i18n.js";
import { icon } from "./icons.js";
import { codeName } from "./input.js";
import {
  listAccounts, createAccount, saveAccount, deleteAccount,
  loadGameProfile, saveGameProfile,
  listSaves, exportSaveZip, importSaveZip, deleteSave, clearShaderCache,
} from "./opfs_tools.js";
import {
  scanGraphicPacks, setPackEnabled, setPackPreset,
  importGraphicPackZip, importGraphicPackFiles, downloadCommunityGraphicPacks, clearAllGraphicPacks,
} from "./gfxpacks.js";

const $ = (id) => document.getElementById(id);
const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));

// ---------- Hotkeys ----------

const HK_KEY = "cemu.hotkeys";

export const DEFAULT_HOTKEYS = {
  fullscreen: { code: "Enter", alt: true, ctrl: false, shift: false },
  pause: { code: "KeyP", alt: true, ctrl: false, shift: false },
  screenshot: { code: "F12", alt: false, ctrl: false, shift: false },
  fastForward: { code: "F4", alt: false, ctrl: false, shift: false },
  onlyGamepad: { code: "Tab", alt: false, ctrl: false, shift: true },
  padView: { code: "F9", alt: false, ctrl: false, shift: false },
  mute: { code: "KeyM", alt: true, ctrl: false, shift: false },
  stop: { code: "F10", alt: true, ctrl: false, shift: false },
};

const HK_ROWS = [
  ["fullscreen", "hk.fullscreen"],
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

function downloadBlob(blob, filename) {
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = filename;
  a.click();
  setTimeout(() => URL.revokeObjectURL(url), 5000);
}

export function initDialogs(ctx) {
  // ctx: { settings, saveSettings, getLibrary, displayName, getProfiles, isRunning, setStatus, notify, updateMenus, refreshGames }

  // =========================================================================
  // 1. GRAPHIC PACKS DIALOG
  // =========================================================================
  let gfxPacks = [];
  let selectedPack = null;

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
      row.className = "tree-pack" + (selectedPack?.relPath === p.relPath ? " selected" : "");
      const cb = document.createElement("input");
      cb.type = "checkbox";
      cb.checked = !!p.enabled;
      cb.onclick = (e) => {
        e.stopPropagation();
        setPackEnabled(p, cb.checked);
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

  function itemSort(items) {
    return [...items].sort((a, b) => a.label.localeCompare(b.label));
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
    const title = document.createElement("h3");
    title.style.margin = "0";
    title.textContent = p.name;
    const meta = document.createElement("div");
    meta.className = "muted";
    meta.style.fontSize = "11.5px";
    meta.textContent = `${p.virtualPath}  ·  v${p.version || "?"}`;
    const desc = document.createElement("p");
    desc.style.margin = "0";
    desc.style.whiteSpace = "pre-wrap";
    desc.textContent = p.description || "";
    el.append(title, meta, desc);

    if (p.categories.length) {
      const box = document.createElement("fieldset");
      const leg = document.createElement("legend");
      leg.textContent = t("gp.presets");
      box.append(leg);
      const wrap = document.createElement("div");
      wrap.className = "gfx-presets";
      for (const cat of p.categories) {
        const lab = document.createElement("label");
        const sp = document.createElement("span");
        sp.textContent = cat || t("gp.presets");
        const sel = document.createElement("select");
        const opts = p.presets.filter((pr) => pr.category === cat);
        for (const o of opts) {
          sel.append(new Option(o.name, o.name, false, p.activePresets[cat] === o.name));
        }
        sel.onchange = () => setPackPreset(p, cat, sel.value);
        lab.append(sp, sel);
        wrap.append(lab);
      }
      box.append(wrap);
      el.append(box);
    }
  }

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
    selectedPack = null;
    await refreshGfxPacks();
    $("gfxPacksDlg").showModal();
  }

  $("gfxFilter").addEventListener("input", renderGfxTree);
  $("gfxInstalledOnly").addEventListener("change", renderGfxTree);
  $("gfxImportZip").onclick = () => $("gfxZipInput").click();
  $("gfxImportFolder").onclick = () => $("gfxFolderInput").click();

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
  // 2. EDIT GAME PROFILE DIALOG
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
    $("gpShaderMul").value = gp.accurateShaderMul === "false" ? "false" : "true";
    $("gpCtrlType").value = gp.controllerType || "";

    const sel = $("gpCtrlProfile");
    sel.innerHTML = "";
    sel.append(new Option(t("prof.useGlobal"), "", false, !gp.controllerProfile));
    for (const name of Object.keys(ctx.getProfiles()).sort()) {
      sel.append(new Option(name, name, false, gp.controllerProfile === name));
    }
    $("gameProfileDlg").showModal();
  }

  $("gpSaveBtn").onclick = async () => {
    if (!editingGame) return;
    await saveGameProfile(editingGame.titleId, {
      loadSharedLibraries: $("gpLoadLibs").checked,
      startWithPadView: $("gpStartPad").checked,
      cpuMode: $("gpCpuMode").value,
      threadQuantum: $("gpQuantum").value,
      accurateShaderMul: $("gpShaderMul").value,
      controllerType: $("gpCtrlType").value,
      controllerProfile: $("gpCtrlProfile").value,
    }, ctx.displayName(editingGame));
    $("gameProfileDlg").close();
    ctx.setStatus("prof.saved");
  };

  // =========================================================================
  // 3. HOTKEY SETTINGS DIALOG
  // =========================================================================
  let hotkeys = loadHotkeys();
  let hkCaptureKey = null;

  function renderHotkeys() {
    const tbody = $("hkBody");
    tbody.innerHTML = "";
    for (const [key, labelKey] of HK_ROWS) {
      const tr = document.createElement("tr");
      const td1 = document.createElement("td");
      td1.textContent = t(labelKey);
      const td2 = document.createElement("td");
      const btn = document.createElement("button");
      btn.className = "bind" + (hkCaptureKey === key ? " waiting" : "");
      btn.style.width = "100%";
      btn.dataset.hk = key;
      btn.textContent = hkCaptureKey === key ? t("in.waiting", { s: "…" }) : formatHotkey(hotkeys[key]);
      td2.append(btn);
      tr.append(td1, td2);
      tbody.append(tr);
    }
  }

  $("hkBody").addEventListener("click", (e) => {
    const b = e.target.closest("[data-hk]");
    if (!b) return;
    hkCaptureKey = b.dataset.hk;
    renderHotkeys();
  });
  $("hkBody").addEventListener("contextmenu", (e) => {
    const b = e.target.closest("[data-hk]");
    if (!b) return;
    e.preventDefault();
    hkCaptureKey = null;
    hotkeys[b.dataset.hk] = null;
    saveHotkeys(hotkeys);
    renderHotkeys();
  });
  $("hkDefaults").onclick = () => {
    hkCaptureKey = null;
    hotkeys = JSON.parse(JSON.stringify(DEFAULT_HOTKEYS));
    saveHotkeys(hotkeys);
    renderHotkeys();
  };
  $("hotkeyDlg").addEventListener("close", () => { hkCaptureKey = null; });

  window.addEventListener("keydown", (e) => {
    if (!hkCaptureKey) return;
    if (["ControlLeft", "ControlRight", "ShiftLeft", "ShiftRight", "AltLeft", "AltRight", "MetaLeft", "MetaRight"].includes(e.code)) return;
    e.preventDefault();
    e.stopImmediatePropagation();
    if (e.code !== "Escape") {
      hotkeys[hkCaptureKey] = { code: e.code, ctrl: e.ctrlKey, alt: e.altKey, shift: e.shiftKey };
      saveHotkeys(hotkeys);
    }
    hkCaptureKey = null;
    renderHotkeys();
  }, true);

  function openHotkeys() {
    hkCaptureKey = null;
    hotkeys = loadHotkeys();
    renderHotkeys();
    $("hotkeyDlg").showModal();
  }

  // =========================================================================
  // 4. TITLE & SAVE MANAGER DIALOG
  // =========================================================================
  let pendingSaveImportId = null;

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

  async function renderTitleMgr(focusTitleId = null) {
    const tBody = $("tmTitlesBody");
    tBody.innerHTML = "";
    const lib = ctx.getLibrary();
    for (const g of lib) {
      const rows = [
        { kind: "Base", entry: g.base, tid: g.titleId, ver: g.base.meta.version },
        g.update && { kind: "Update", entry: g.update, tid: "0005000e" + g.titleId.slice(8), ver: g.update.meta.version },
        g.dlc && { kind: "DLC", entry: g.dlc, tid: "0005000c" + g.titleId.slice(8), ver: g.dlc.meta.version },
      ].filter(Boolean);
      for (const r of rows) {
        const tr = document.createElement("tr");
        const fmtBadge = r.entry.e.format === "wua" ? ' <span class="wua-badge">WUA</span>' : "";
        const srcTag = g.source === "http" ? t("fromServer") : (g.source === "local" ? t("fromLocal") : "OPFS");
        tr.innerHTML = `<td>${esc(ctx.displayName(g))}${fmtBadge} <span class="muted">${esc(srcTag)}</span></td>
          <td><span class="badge">${r.kind}</span></td>
          <td>${r.ver}</td>
          <td class="mono">${r.tid.toUpperCase()}</td>
          <td class="tm-actions"></td>`;
        const act = tr.lastElementChild;
        if (r.kind === "Base") {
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
              ? t("remove.confirmLocal", { name: ctx.displayName(g) })
              : `${t("tm.delete")} ${ctx.displayName(g)} (${r.kind})?`;
            if (!confirm(msg)) return;
            await r.entry.e.remove();
            await ctx.refreshGames();
            await renderTitleMgr();
          };
          act.append(bDel);
        }
        tBody.append(tr);
      }
    }

    const sBody = $("tmSavesBody");
    sBody.innerHTML = "";
    const saves = await listSaves();
    // If focusTitleId requested and doesn't have save yet, show import row for it
    if (focusTitleId && !saves.some((s) => s.titleId === focusTitleId.toLowerCase())) {
      saves.unshift({ titleId: focusTitleId.toLowerCase(), fileCount: 0, size: 0 });
    }
    if (!saves.length) {
      sBody.innerHTML = `<tr><td colspan="4" class="muted" style="text-align:center; padding:18px">${esc(t("tm.noSaves"))}</td></tr>`;
    } else {
      for (const s of saves) {
        const tr = document.createElement("tr");
        const sizeKb = (s.size / 1024).toFixed(1) + " KB";
        tr.innerHTML = `<td>${esc(nameForTitleId(s.titleId))}</td>
          <td class="mono">${s.titleId.toUpperCase()}</td>
          <td>${esc(t("tm.files", { n: s.fileCount }))} · ${sizeKb}</td>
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
  }

  $("saveZipInput").onchange = async (e) => {
    const f = e.target.files?.[0];
    e.target.value = "";
    if (!f || !pendingSaveImportId) return;
    const tid = pendingSaveImportId;
    pendingSaveImportId = null;
    try {
      const n = await importSaveZip(tid, await f.arrayBuffer());
      ctx.setStatus("tm.saveImported", { n, id: tid.toUpperCase() });
      await renderTitleMgr();
    } catch (err) {
      alert(String(err));
    }
  };

  $("tmClearAllCache").onclick = async () => {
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
      $("accDelete").disabled = !!ctx.isRunning() || ctx.settings.accountId === "80000001";
    }
    const active = accounts.find((a) => a.persistentId === ctx.settings.accountId) || accounts[0];
    if (active && $("accPid")) {
      $("accPid").value = active.persistentId;
      $("accMiiName").value = active.miiName;
      $("accYear").value = active.birthYear;
      $("accMonth").value = active.birthMonth;
      $("accDay").value = active.birthDay;
      $("accGender").value = String(active.gender ? 1 : 0);
      $("accEmail").value = active.email || "";
    }
    document.querySelectorAll('#netServiceRadios input[name="netService"]').forEach((r) => {
      r.checked = +r.value === (+ctx.settings.netService || 0);
      r.disabled = !!ctx.isRunning();
    });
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
  $("accCreate").onclick = async () => {
    const name = (prompt(t("set.acc.createPrompt"), "Player") || "").trim();
    if (!name) return;
    const acc = await createAccount(name);
    ctx.settings.accountId = acc.persistentId;
    ctx.saveSettings();
    await refreshAccountsUi();
  };
  $("accDelete").onclick = async () => {
    const cur = accounts.find((a) => a.persistentId === ctx.settings.accountId);
    if (!cur || cur.persistentId === "80000001") return;
    if (!confirm(t("set.acc.deleteConfirm", { name: cur.miiName }))) return;
    await deleteAccount(cur.persistentId);
    ctx.settings.accountId = "80000001";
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
    cur.email = $("accEmail").value.trim();
    await saveAccount(cur);
    await refreshAccountsUi();
    ctx.setStatus("set.acc.saved");
  };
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
    refreshAccountsUi,
    getAccounts: () => accounts,
    getHotkeys: () => hotkeys,
    isCapturingHotkey: () => !!hkCaptureKey,
  };
}
