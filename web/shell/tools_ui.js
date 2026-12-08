// Native Cemu Desktop Tools & Debug Windows for Cemu Web:
// - Getting Started 2-step Wizard (Help -> Getting started)
// - Online Files & keys.txt Manager (File/Tools -> Online files & keys.txt)
// - Memory Searcher (Tools -> Memory searcher)
// - Emulated USB Devices: Skylanders / Infinity / Dimensions (Tools -> Emulated USB Devices)
// - Download Manager (Tools -> Download Manager)
// - PPC Threads Viewer & Profiler (Debug -> View PPC threads)
// - Audio Debugger / AX Voices (Debug -> View audio debugger)
// - Texture Cache Info (Debug -> View texture cache info)
// - PPC Debugger / Disassembler / Live Assembler / Hex Memory (Debug -> View PPC debugger)
import { t, LANGUAGES, getLang } from "./i18n.js";
import { readCString, writeScratchStr, downloadBlob } from "./dialogs.js";
import {
  listOnlineFiles, writeOnlineFile, deleteOnlineFile, readOpfsBytes, writeOpfsBytes,
  readKeysTxt, writeKeysTxt, readOpfsText, writeOpfsText,
} from "./opfs_tools.js";

const $ = (id) => document.getElementById(id);
const esc = (s) => String(s ?? "").replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));

const MEM_TYPE_NAMES = ["float", "double", "int8", "int16", "int32", "int64", "string"];

function callJson(mod, fnName, ...args) {
  const fn = mod?.[fnName];
  if (!fn) return null;
  try {
    const ptr = fn(...args);
    const txt = readCString(mod, ptr);
    return txt ? JSON.parse(txt) : null;
  } catch {
    return null;
  }
}

export function initToolsUi(ctx) {
  // ctx: { settings, saveSettings, isRunning, getModule, getRunningInfo, getAccounts,
  //        importFolder, importWua, openGfxPacks, openInput, openSettings,
  //        changeLanguage, applyTheme, setStatus, notify, showDialog, refreshOnlineBadge }

  // =========================================================================
  // 1. GETTING STARTED 2-STEP WIZARD
  // =========================================================================
  let gsStep = 1;

  function renderWizard() {
    $("gsPill1")?.classList.toggle("active", gsStep === 1);
    $("gsPill2")?.classList.toggle("active", gsStep === 2);
    if ($("gsStep1")) $("gsStep1").hidden = gsStep !== 1;
    if ($("gsStep2")) $("gsStep2").hidden = gsStep !== 2;
    if ($("gsPrev")) $("gsPrev").hidden = gsStep === 1;
    if ($("gsNext")) $("gsNext").hidden = gsStep === 2;
    if ($("gsFinish")) $("gsFinish").hidden = gsStep !== 2;
  }

  function openGettingStarted() {
    gsStep = 1;
    const langSel = $("gsLangSelect");
    if (langSel) {
      langSel.innerHTML = "";
      for (const [code, label] of LANGUAGES) {
        langSel.append(new Option(label, code, false, getLang() === code));
      }
    }
    if ($("gsThemeSelect")) $("gsThemeSelect").value = ctx.settings.theme || "dark";
    renderWizard();
    $("gettingStartedDlg")?.showModal();
  }

  $("gsPrev")?.addEventListener("click", () => { gsStep = 1; renderWizard(); });
  $("gsNext")?.addEventListener("click", () => { gsStep = 2; renderWizard(); });
  $("gsFinish")?.addEventListener("click", () => {
    localStorage.setItem("cemu.firstRunDone", "1");
    $("gettingStartedDlg")?.close();
  });
  $("gettingStartedDlg")?.addEventListener("close", () => {
    localStorage.setItem("cemu.firstRunDone", "1");
  });
  $("gsAddFolder")?.addEventListener("click", () => { $("gettingStartedDlg").close(); ctx.importFolder(); });
  $("gsImportWua")?.addEventListener("click", () => { $("gettingStartedDlg").close(); ctx.importWua(); });
  $("gsDownloadPacks")?.addEventListener("click", () => { $("gettingStartedDlg").close(); ctx.openGfxPacks(); });
  $("gsOpenInput")?.addEventListener("click", () => { $("gettingStartedDlg").close(); ctx.openInput(); });
  $("gsOpenGfx")?.addEventListener("click", () => { $("gettingStartedDlg").close(); ctx.openSettings("graphics"); });
  $("gsOpenAudio")?.addEventListener("click", () => { $("gettingStartedDlg").close(); ctx.openSettings("audio"); });
  $("gsLangSelect")?.addEventListener("change", (e) => ctx.changeLanguage(e.target.value));
  $("gsThemeSelect")?.addEventListener("change", (e) => {
    ctx.settings.theme = e.target.value;
    ctx.saveSettings();
    ctx.applyTheme();
  });

  // =========================================================================
  // 2. ONLINE FILES & keys.txt MANAGER
  // =========================================================================
  let pendingOnlineKey = null;

  async function renderOnlineFiles() {
    const host = $("onlineFilesList");
    if (!host) return;
    host.innerHTML = "";
    const files = await listOnlineFiles();
    for (const f of files) {
      const row = document.createElement("div");
      row.className = "path-item";
      const badgeCls = f.exists ? "ok" : "warn";
      const info = f.exists ? `${f.size} B` : "Missing";
      row.innerHTML = `<div><b>${esc(f.label)}</b> <span class="muted mono">(${esc(f.relPath)})</span></div>
        <div class="inline-row">
          <span class="status-pill ${badgeCls}">${esc(info)}</span>
          <button type="button" class="win-btn sm" data-of-up="${esc(f.key)}">Upload…</button>
          ${f.exists ? `<button type="button" class="win-btn sm" data-of-dl="${esc(f.key)}">Download</button>` : ""}
          ${f.exists ? `<button type="button" class="win-btn sm" data-of-del="${esc(f.key)}">Delete</button>` : ""}
        </div>`;
      host.append(row);
    }
    const keys = await readKeysTxt();
    if ($("keysTxtArea")) $("keysTxtArea").value = keys;
    if ($("keysTxtStatus")) $("keysTxtStatus").textContent = keys ? `${keys.split(/\r?\n/).filter((l) => l.trim() && !l.trim().startsWith("#")).length} key lines` : "Empty";
  }

  async function openOnlineFiles() {
    await renderOnlineFiles();
    if ($("ofValidateRes")) $("ofValidateRes").textContent = "";
    $("onlineFilesDlg")?.showModal();
  }

  $("onlineFilesList")?.addEventListener("click", async (e) => {
    const up = e.target.closest("[data-of-up]");
    if (up) {
      pendingOnlineKey = up.dataset.ofUp;
      $("onlineFileInput")?.click();
      return;
    }
    const dl = e.target.closest("[data-of-dl]");
    if (dl) {
      const files = await listOnlineFiles();
      const f = files.find((x) => x.key === dl.dataset.ofDl);
      if (f) {
        const bytes = await readOpfsBytes(f.relPath);
        if (bytes) downloadBlob(new Blob([bytes]), f.relPath.split("/").pop());
      }
      return;
    }
    const del = e.target.closest("[data-of-del]");
    if (del) {
      if (!confirm(`Delete ${del.dataset.ofDel}?`)) return;
      await deleteOnlineFile(del.dataset.ofDel);
      await renderOnlineFiles();
      ctx.refreshOnlineBadge?.();
    }
  });

  $("onlineFileInput")?.addEventListener("change", async (e) => {
    const file = e.target.files?.[0];
    e.target.value = "";
    if (!file || !pendingOnlineKey) return;
    const key = pendingOnlineKey;
    pendingOnlineKey = null;
    await writeOnlineFile(key, new Uint8Array(await file.arrayBuffer()));
    await renderOnlineFiles();
    ctx.refreshOnlineBadge?.();
  });

  $("keysTxtSave")?.addEventListener("click", async () => {
    await writeKeysTxt($("keysTxtArea")?.value || "");
    if ($("keysTxtStatus")) $("keysTxtStatus").textContent = "Saved to /opfs/cemu/keys.txt";
  });

  $("ofValidateBtn")?.addEventListener("click", async () => {
    const out = $("ofValidateRes");
    const mod = ctx.getModule?.();
    if (mod?._cemu_web_validate_online_files_json) {
      const pid = parseInt(ctx.settings.accountId || "80000001", 16) >>> 0;
      const v = callJson(mod, "_cemu_web_validate_online_files_json", pid);
      if (v && out) {
        out.textContent = v.valid
          ? `VALID (Account ${v.accountId || v.persistentId}, OTP=${v.otp}, SEEPROM=${v.seeprom})`
          : `INVALID — OTP:${v.otp} SEEPROM:${v.seeprom} Account:${v.accountError}${v.missingFiles?.length ? " Missing: " + v.missingFiles.join(", ") : ""}`;
      }
      ctx.refreshOnlineBadge?.();
      return;
    }
    const files = await listOnlineFiles();
    const okOtp = files.find((f) => f.key === "otp")?.exists;
    const okSeep = files.find((f) => f.key === "seeprom")?.exists;
    if (out) out.textContent = okOtp && okSeep ? "otp.bin & seeprom.bin found in OPFS (launch a game for full crypto validation)." : "Missing otp.bin and/or seeprom.bin.";
    ctx.refreshOnlineBadge?.();
  });

  // =========================================================================
  // 3. MEMORY SEARCHER TOOL
  // =========================================================================
  let memStored = []; // [{ desc, addr (hex string), type (int), val, freeze }]
  let memHasScan = false;
  let memTimer = 0;

  function memStoreKey() {
    const tid = ctx.getRunningInfo?.()?.titleId || "global";
    return `cemu.memsearch.${tid}`;
  }

  async function loadStoredMem() {
    try {
      const raw = localStorage.getItem(memStoreKey());
      if (raw) { memStored = JSON.parse(raw); return; }
      const tid = ctx.getRunningInfo?.()?.titleId;
      if (tid) {
        const ini = await readOpfsText(`cemu/memorySearcher/${tid}.ini`);
        if (ini) { memStored = parseMemIni(ini); return; }
      }
    } catch {}
    memStored = [];
  }

  function saveStoredMem() {
    try { localStorage.setItem(memStoreKey(), JSON.stringify(memStored)); } catch {}
    const tid = ctx.getRunningInfo?.()?.titleId;
    if (tid) writeOpfsText(`cemu/memorySearcher/${tid}.ini`, formatMemIni(memStored)).catch(() => {});
  }

  function formatMemIni(entries) {
    const lines = ["# Cemu Web Memory Searcher Entries"];
    entries.forEach((e, i) => {
      lines.push(`[Entry_${i}]`);
      lines.push(`description = ${e.desc || ""}`);
      lines.push(`address = 0x${String(e.addr).replace(/^0x/i, "").toUpperCase()}`);
      lines.push(`type = ${MEM_TYPE_NAMES[e.type] || "int32"}`);
      lines.push(`value = ${e.val ?? "0"}`);
      lines.push(`freeze = ${e.freeze ? "true" : "false"}`);
      lines.push("");
    });
    return lines.join("\n");
  }

  function parseMemIni(text) {
    const out = [];
    let cur = null;
    for (const raw of text.split(/\r?\n/)) {
      const line = raw.trim();
      if (!line || line.startsWith("#") || line.startsWith(";")) continue;
      if (line.startsWith("[") && line.endsWith("]")) {
        cur = { desc: "", addr: "10000000", type: 4, val: "0", freeze: false };
        out.push(cur);
        continue;
      }
      if (!cur) continue;
      const eq = line.indexOf("=");
      if (eq < 0) continue;
      const k = line.slice(0, eq).trim().toLowerCase();
      const v = line.slice(eq + 1).trim();
      if (k === "description") cur.desc = v;
      else if (k === "address") cur.addr = v.replace(/^0x/i, "").toLowerCase();
      else if (k === "type") {
        const idx = MEM_TYPE_NAMES.indexOf(v.toLowerCase());
        cur.type = idx >= 0 ? idx : 4;
      } else if (k === "value") cur.val = v;
      else if (k === "freeze") cur.freeze = v.toLowerCase() === "true" || v === "1";
    }
    return out;
  }

  function syncFreezeToWasm(entry) {
    const mod = ctx.getModule?.();
    if (!mod?._cemu_web_mem_freeze_set) return;
    const addr = parseInt(entry.addr, 16) >>> 0;
    const pVal = writeScratchStr(mod, String(entry.val ?? "0"), 0);
    mod._cemu_web_mem_freeze_set(addr, entry.type | 0, pVal, entry.freeze ? 1 : 0);
  }

  function renderMemResults() {
    const mod = ctx.getModule?.();
    const tbody = $("memResultsBody");
    if (!tbody) return;
    if (!mod?._cemu_web_mem_search_results_json) {
      tbody.innerHTML = `<tr><td colspan="3" class="muted" style="text-align:center;padding:16px">Launch a game to scan live Wii U memory.</td></tr>`;
      return;
    }
    const res = callJson(mod, "_cemu_web_mem_search_results_json", 0, 200);
    if (!res) return;
    if ($("memCountInfo")) $("memCountInfo").textContent = `${res.total} matches (${MEM_TYPE_NAMES[res.type] || ""})`;
    if ($("memFilterBtn")) $("memFilterBtn").disabled = !memHasScan || res.total === 0;
    tbody.innerHTML = "";
    for (const item of res.items || []) {
      const tr = document.createElement("tr");
      tr.innerHTML = `<td class="mono">0x${esc(item.addr.toUpperCase())}</td><td class="mono">${esc(item.val)}</td><td><button type="button" class="win-btn sm">Store</button></td>`;
      const storeFn = () => {
        if (!memStored.some((s) => s.addr.toLowerCase() === item.addr.toLowerCase())) {
          memStored.push({ desc: `Addr_${item.addr.toUpperCase()}`, addr: item.addr.toLowerCase(), type: res.type | 0, val: item.val, freeze: false });
          saveStoredMem();
          renderMemStored();
        }
      };
      tr.ondblclick = storeFn;
      tr.querySelector("button").onclick = storeFn;
      tbody.append(tr);
    }
  }

  function renderMemStored() {
    const mod = ctx.getModule?.();
    const tbody = $("memStoredBody");
    if (!tbody) return;
    tbody.innerHTML = "";
    memStored.forEach((e, idx) => {
      if (mod?._cemu_web_mem_read_str && !e.freeze) {
        const curVal = readCString(mod, mod._cemu_web_mem_read_str(parseInt(e.addr, 16) >>> 0, e.type | 0));
        if (curVal && curVal !== "?") e.val = curVal;
      }
      const tr = document.createElement("tr");
      tr.innerHTML = `<td><input type="checkbox" data-mfrz="${idx}" ${e.freeze ? "checked" : ""}></td>
        <td><input type="text" data-mdesc="${idx}" value="${esc(e.desc)}" style="width:105px"></td>
        <td class="mono">0x${esc(e.addr.toUpperCase())}</td>
        <td>${esc(MEM_TYPE_NAMES[e.type] || "int32")}</td>
        <td><input type="text" data-mval="${idx}" value="${esc(e.val)}" class="mono" style="width:84px"></td>
        <td><button type="button" class="win-btn sm" data-mdel="${idx}">×</button></td>`;
      tbody.append(tr);
    });
  }

  function refreshMemValuesInPlace() {
    if (!$("memSearcherDlg")?.open) return;
    const mod = ctx.getModule?.();
    if (!mod?._cemu_web_mem_read_str) return;
    // Update stored values without destroying focused input fields
    memStored.forEach((e, idx) => {
      const inp = $("memStoredBody")?.querySelector(`input[data-mval="${idx}"]`);
      if (!inp || document.activeElement === inp || e.freeze) return;
      const curVal = readCString(mod, mod._cemu_web_mem_read_str(parseInt(e.addr, 16) >>> 0, e.type | 0));
      if (curVal && curVal !== "?") { e.val = curVal; inp.value = curVal; }
    });
    if (memHasScan) renderMemResults();
  }

  async function openMemSearcher() {
    await loadStoredMem();
    renderMemResults();
    renderMemStored();
    $("memSearcherDlg")?.showModal();
    clearInterval(memTimer);
    memTimer = setInterval(refreshMemValuesInPlace, 250);
  }

  $("memSearcherDlg")?.addEventListener("close", () => { clearInterval(memTimer); memTimer = 0; });

  $("memSearchBtn")?.addEventListener("click", () => {
    const mod = ctx.getModule?.();
    if (!mod?._cemu_web_mem_search_first) return;
    const type = +$("memType").value;
    const cmp = Math.min(5, +$("memCmp").value);
    const pVal = writeScratchStr(mod, $("memValue").value.trim(), 0);
    const cnt = mod._cemu_web_mem_search_first(type, cmp, pVal) >>> 0;
    memHasScan = true;
    if ($("memCountInfo")) $("memCountInfo").textContent = `${cnt} matches`;
    renderMemResults();
  });

  $("memFilterBtn")?.addEventListener("click", () => {
    const mod = ctx.getModule?.();
    if (!mod?._cemu_web_mem_search_next || !memHasScan) return;
    const cmp = +$("memCmp").value;
    const pVal = writeScratchStr(mod, $("memValue").value.trim(), 0);
    const cnt = mod._cemu_web_mem_search_next(cmp, pVal) >>> 0;
    if ($("memCountInfo")) $("memCountInfo").textContent = `${cnt} matches`;
    renderMemResults();
  });

  $("memResetBtn")?.addEventListener("click", () => {
    ctx.getModule?.()?._cemu_web_mem_search_reset?.();
    memHasScan = false;
    if ($("memCountInfo")) $("memCountInfo").textContent = "";
    if ($("memFilterBtn")) $("memFilterBtn").disabled = true;
    renderMemResults();
  });

  $("memAddManual")?.addEventListener("click", () => {
    const rawAddr = (prompt("Wii U virtual address (hex, e.g. 10000000):", "10000000") || "").trim().replace(/^0x/i, "");
    if (!/^[0-9a-f]{1,8}$/i.test(rawAddr)) return;
    memStored.push({ desc: "Manual", addr: rawAddr.toLowerCase().padStart(8, "0"), type: +$("memType").value, val: "0", freeze: false });
    saveStoredMem();
    renderMemStored();
  });

  $("memStoredBody")?.addEventListener("change", (e) => {
    const mod = ctx.getModule?.();
    if (e.target.dataset.mfrz !== undefined) {
      const entry = memStored[+e.target.dataset.mfrz];
      if (!entry) return;
      entry.freeze = e.target.checked;
      syncFreezeToWasm(entry);
      saveStoredMem();
    } else if (e.target.dataset.mdesc !== undefined) {
      const entry = memStored[+e.target.dataset.mdesc];
      if (entry) { entry.desc = e.target.value; saveStoredMem(); }
    } else if (e.target.dataset.mval !== undefined) {
      const entry = memStored[+e.target.dataset.mval];
      if (!entry) return;
      entry.val = e.target.value;
      if (mod?._cemu_web_mem_write_str) {
        const pVal = writeScratchStr(mod, entry.val, 0);
        mod._cemu_web_mem_write_str(parseInt(entry.addr, 16) >>> 0, entry.type | 0, pVal);
        if (entry.freeze) syncFreezeToWasm(entry);
      }
      saveStoredMem();
    }
  });

  $("memStoredBody")?.addEventListener("click", (e) => {
    const del = e.target.closest("[data-mdel]");
    if (!del) return;
    const idx = +del.dataset.mdel;
    const entry = memStored[idx];
    if (entry && entry.freeze) {
      entry.freeze = false;
      syncFreezeToWasm(entry);
    }
    memStored.splice(idx, 1);
    saveStoredMem();
    renderMemStored();
  });

  $("memExportIni")?.addEventListener("click", () => {
    const tid = ctx.getRunningInfo?.()?.titleId || "cemu";
    downloadBlob(new Blob([formatMemIni(memStored)], { type: "text/plain" }), `${tid}_mem.ini`);
  });
  $("memImportIni")?.addEventListener("click", () => $("memIniInput")?.click());
  $("memIniInput")?.addEventListener("change", async (e) => {
    const f = e.target.files?.[0];
    e.target.value = "";
    if (!f) return;
    memStored = parseMemIni(await f.text());
    saveStoredMem();
    for (const entry of memStored) if (entry.freeze) syncFreezeToWasm(entry);
    renderMemStored();
  });

  // =========================================================================
  // 4. EMULATED USB DEVICES (Skylanders / Infinity / Dimensions)
  // =========================================================================
  let usbTab = "skylander";
  let usbCatalogCache = {};
  let pendingUsbLoad = null;

  const USB_TAB_ID = { skylander: 0, infinity: 1, dimensions: 2 };
  const USB_TAB_BIT = { skylander: 1, infinity: 2, dimensions: 4 };
  const USB_TAB_LABEL = {
    skylander: "Emulate Skylanders Portal of Power",
    infinity: "Emulate Disney Infinity Base",
    dimensions: "Emulate LEGO Dimensions Toypad",
  };
  const INFINITY_SLOT_NAMES = [
    "Play Set / Power Disc 1", "Power Disc 2", "Power Disc 3",
    "Player 1 Figure", "Player 1 Power Disc 1", "Player 1 Power Disc 2",
    "Player 2 Figure", "Player 2 Power Disc 1", "Player 2 Power Disc 2",
  ];
  const DIMENSIONS_SLOTS = [
    [1, 0, "Center Pad"],
    [2, 1, "Left Pad — Slot 1"], [2, 2, "Left Pad — Slot 2"], [2, 3, "Left Pad — Slot 3"],
    [3, 4, "Right Pad — Slot 1"], [3, 5, "Right Pad — Slot 2"], [3, 6, "Right Pad — Slot 3"],
  ];

  function populateUsbCatalog() {
    const mod = ctx.getModule?.();
    const sel = $("usbCatalogSelect");
    if (!sel) return;
    const tid = USB_TAB_ID[usbTab];
    if (!usbCatalogCache[usbTab] && mod?._cemu_web_usb_get_catalog_json) {
      usbCatalogCache[usbTab] = callJson(mod, "_cemu_web_usb_get_catalog_json", tid) || [];
    }
    const list = usbCatalogCache[usbTab] || [];
    const flt = ($("usbCatalogFilter")?.value || "").trim().toLowerCase();
    sel.innerHTML = "";
    const filtered = flt ? list.filter((c) => c.name.toLowerCase().includes(flt)) : list;
    for (const c of filtered.slice(0, 250)) {
      const val = usbTab === "skylander" ? `${c.id}:${c.var || 0}` : String(c.id);
      sel.append(new Option(c.name, val));
    }
    if (!sel.options.length) sel.append(new Option(mod ? "(No match)" : "(Start a game to browse catalog)", ""));
  }

  function renderUsbDevices() {
    const mod = ctx.getModule?.();
    $("usbTabs").querySelectorAll("button").forEach((b) => b.classList.toggle("active", b.dataset.usbtab === usbTab));
    const mask = +ctx.settings.usbMask || 0;
    if ($("usbEnableCur")) $("usbEnableCur").checked = (mask & USB_TAB_BIT[usbTab]) !== 0;
    if ($("usbEnableLabel")) $("usbEnableLabel").textContent = USB_TAB_LABEL[usbTab];
    populateUsbCatalog();

    const st = mod ? callJson(mod, "_cemu_web_usb_status_json") : null;
    const box = $("usbSlotsContainer");
    box.innerHTML = "";
    if ($("usbStatusMsg")) {
      $("usbStatusMsg").textContent = mod ? "Connected to live nsyshid USB emulation." : "Enable portals here before launching; figures can be loaded/created while running.";
    }

    if (usbTab === "skylander") {
      const slots = st?.skylanders || Array.from({ length: 16 }, (_, i) => ({ slot: i, active: false, name: "" }));
      for (const s of slots) {
        const card = document.createElement("div");
        card.className = "usb-slot-card" + (s.active ? " occupied" : "");
        card.innerHTML = `<div class="usb-slot-head"><span>Slot ${s.slot + 1}</span><span class="badge">${s.active ? "Loaded" : "Empty"}</span></div>
          <div class="usb-slot-val">${esc(s.name || "—")}</div>
          <div class="btn-row">
            <button type="button" class="win-btn sm" data-usb-create="${s.slot}">Create</button>
            <button type="button" class="win-btn sm" data-usb-load="${s.slot}">Load…</button>
            <button type="button" class="win-btn sm" data-usb-clear="${s.slot}">Clear</button>
          </div>`;
        box.append(card);
      }
    } else if (usbTab === "infinity") {
      const slots = st?.infinity || Array.from({ length: 9 }, (_, i) => ({ slot: i, active: false, name: "" }));
      for (const s of slots) {
        const card = document.createElement("div");
        card.className = "usb-slot-card" + (s.active ? " occupied" : "");
        card.innerHTML = `<div class="usb-slot-head"><span>${esc(INFINITY_SLOT_NAMES[s.slot] || `Slot ${s.slot + 1}`)}</span><span class="badge">${s.active ? "Loaded" : "Empty"}</span></div>
          <div class="usb-slot-val">${esc(s.name || "—")}</div>
          <div class="btn-row">
            <button type="button" class="win-btn sm" data-usb-create="${s.slot}">Create</button>
            <button type="button" class="win-btn sm" data-usb-load="${s.slot}">Load…</button>
            <button type="button" class="win-btn sm" data-usb-clear="${s.slot}">Clear</button>
          </div>`;
        box.append(card);
      }
    } else {
      const activeList = st?.dimensions || [];
      for (const [pad, idx, label] of DIMENSIONS_SLOTS) {
        const cur = activeList.find((d) => d.pad === pad && d.index === idx);
        const card = document.createElement("div");
        card.className = "usb-slot-card" + (cur?.active ? " occupied" : "");
        card.innerHTML = `<div class="usb-slot-head"><span>${esc(label)}</span><span class="badge">${cur?.active ? "Loaded" : "Empty"}</span></div>
          <div class="usb-slot-val">${esc(cur?.name || "—")}</div>
          <div class="btn-row">
            <button type="button" class="win-btn sm" data-usb-create="${pad}:${idx}">Create</button>
            <button type="button" class="win-btn sm" data-usb-load="${pad}:${idx}">Load…</button>
            ${cur?.active ? `<button type="button" class="win-btn sm" data-usb-move="${pad}:${idx}">Move…</button>` : ""}
            <button type="button" class="win-btn sm" data-usb-clear="${pad}:${idx}">Clear</button>
          </div>`;
        box.append(card);
      }
    }
  }

  function openUsbDevices() {
    renderUsbDevices();
    $("usbDevicesDlg")?.showModal();
  }

  $("usbTabs")?.addEventListener("click", (e) => {
    const b = e.target.closest("[data-usbtab]");
    if (!b) return;
    usbTab = b.dataset.usbtab;
    renderUsbDevices();
  });
  $("usbCatalogFilter")?.addEventListener("input", populateUsbCatalog);
  $("usbRefreshBtn")?.addEventListener("click", renderUsbDevices);
  $("usbEnableCur")?.addEventListener("change", (e) => {
    const bit = USB_TAB_BIT[usbTab];
    let mask = +ctx.settings.usbMask || 0;
    mask = e.target.checked ? (mask | bit) : (mask & ~bit);
    ctx.settings.usbMask = mask;
    ctx.saveSettings();
    ctx.getModule?.()?._cemu_web_usb_set_enabled?.((mask & 1) ? 1 : 0, (mask & 2) ? 1 : 0, (mask & 4) ? 1 : 0);
  });

  $("usbSlotsContainer")?.addEventListener("click", async (e) => {
    const mod = ctx.getModule?.();
    if (!mod) { $("usbStatusMsg").textContent = "Launch a game first to place/create figures."; return; }

    const cr = e.target.closest("[data-usb-create]");
    if (cr) {
      const selVal = $("usbCatalogSelect")?.value || "";
      if (!selVal) return;
      const figName = ($("usbCatalogSelect").selectedOptions[0]?.textContent || "figure").replace(/[^a-zA-Z0-9_-]/g, "_").slice(0, 40);
      const wasmPath = `/opfs/cemu/usb_figures/${usbTab}_${figName}_${Date.now()}.bin`;
      const pPath = writeScratchStr(mod, wasmPath, 0);
      if (usbTab === "skylander") {
        const [id, v] = selVal.split(":").map(Number);
        mod._cemu_web_usb_skylander_create(+cr.dataset.usbCreate, pPath, id, v || 0);
      } else if (usbTab === "infinity") {
        mod._cemu_web_usb_infinity_create(+cr.dataset.usbCreate, pPath, Number(selVal) >>> 0);
      } else {
        const [pad, idx] = cr.dataset.usbCreate.split(":").map(Number);
        mod._cemu_web_usb_dimensions_create(pad, idx, pPath, Number(selVal) >>> 0);
      }
      renderUsbDevices();
      return;
    }

    const ld = e.target.closest("[data-usb-load]");
    if (ld) {
      pendingUsbLoad = { tab: usbTab, target: ld.dataset.usbLoad };
      $("usbFigureInput")?.click();
      return;
    }

    const mv = e.target.closest("[data-usb-move]");
    if (mv) {
      const [oldPad, oldIdx] = mv.dataset.usbMove.split(":").map(Number);
      const dst = prompt("Move to target slot (0=Center, 1-3=Left, 4-6=Right):", "0");
      if (dst === null) return;
      const slotDef = DIMENSIONS_SLOTS.find((x) => x[1] === Number(dst));
      if (!slotDef) return;
      mod._cemu_web_usb_dimensions_move(slotDef[0], slotDef[1], oldPad, oldIdx);
      renderUsbDevices();
      return;
    }

    const cl = e.target.closest("[data-usb-clear]");
    if (cl) {
      if (usbTab === "skylander") mod._cemu_web_usb_skylander_clear(+cl.dataset.usbClear);
      else if (usbTab === "infinity") mod._cemu_web_usb_infinity_clear(+cl.dataset.usbClear);
      else {
        const [pad, idx] = cl.dataset.usbClear.split(":").map(Number);
        mod._cemu_web_usb_dimensions_clear(pad, idx);
      }
      renderUsbDevices();
    }
  });

  $("usbFigureInput")?.addEventListener("change", async (e) => {
    const f = e.target.files?.[0];
    e.target.value = "";
    const mod = ctx.getModule?.();
    if (!f || !pendingUsbLoad || !mod) return;
    const { tab, target } = pendingUsbLoad;
    pendingUsbLoad = null;
    const safe = f.name.replace(/[^a-zA-Z0-9._-]/g, "_");
    const rel = `cemu/usb_figures/${safe}`;
    await writeOpfsBytes(rel, new Uint8Array(await f.arrayBuffer()));
    const pPath = writeScratchStr(mod, `/opfs/${rel}`, 0);
    if (tab === "skylander") mod._cemu_web_usb_skylander_load(+target, pPath);
    else if (tab === "infinity") mod._cemu_web_usb_infinity_load(+target, pPath);
    else {
      const [pad, idx] = target.split(":").map(Number);
      mod._cemu_web_usb_dimensions_load(pad, idx, pPath);
    }
    renderUsbDevices();
  });

  // =========================================================================
  // 5. DOWNLOAD MANAGER
  // =========================================================================
  let dlTimer = 0;

  function renderDlMgr() {
    const mod = ctx.getModule?.();
    const tbody = $("dlMgrBody");
    if (!tbody) return;
    if (!mod?._cemu_web_dlmgr_status_json) {
      $("dlMgrStatus").textContent = "Launch emulator first to connect via Cemu DownloadManager";
      tbody.innerHTML = "";
      return;
    }
    const st = callJson(mod, "_cemu_web_dlmgr_status_json");
    if (!st) return;
    $("dlMgrStatus").textContent = st.statusText || "Idle";
    const showTitles = $("dlMgrFltTitles")?.checked;
    const showUpd = $("dlMgrFltUpdates")?.checked;
    const showInst = $("dlMgrFltInstalled")?.checked;
    tbody.innerHTML = "";
    for (const it of st.items || []) {
      if (it.type === "Base" && !showTitles) continue;
      if ((it.type === "Update" || it.type === "DLC") && !showUpd) continue;
      if (it.status === "Installed" && !showInst) continue;
      const pct = it.progressMax > 0 ? `${Math.round((it.progress / it.progressMax) * 100)}%` : "—";
      const tr = document.createElement("tr");
      tr.innerHTML = `<td>${esc(it.name)}</td><td><span class="badge">${esc(it.type)}</span></td>
        <td class="mono">${esc(it.titleId.toUpperCase())}</td><td>v${it.ver}</td>
        <td>${esc(it.status)}${it.error ? " (" + esc(it.error) + ")" : ""}</td>
        <td>${pct}</td>
        <td class="tm-actions">
          <button type="button" class="win-btn sm" data-dldl="${it.tidHi}:${it.tidLo}:${it.ver}">Download</button>
          <button type="button" class="win-btn sm" data-dlps="${it.tidHi}:${it.tidLo}:${it.ver}">Pause</button>
        </td>`;
      tbody.append(tr);
    }
  }

  function openDlMgr() {
    const sel = $("dlMgrAccount");
    if (sel) {
      sel.innerHTML = "";
      for (const a of ctx.getAccounts()) {
        sel.append(new Option(`${a.miiName} (${a.persistentId})`, a.persistentId, false, a.persistentId === ctx.settings.accountId));
      }
    }
    renderDlMgr();
    $("dlMgrDlg")?.showModal();
    clearInterval(dlTimer);
    dlTimer = setInterval(() => { if ($("dlMgrDlg")?.open) renderDlMgr(); }, 700);
  }
  $("dlMgrDlg")?.addEventListener("close", () => { clearInterval(dlTimer); dlTimer = 0; });
  $("dlMgrConnect")?.addEventListener("click", () => {
    const mod = ctx.getModule?.();
    if (!mod?._cemu_web_dlmgr_connect) return;
    const pid = parseInt($("dlMgrAccount")?.value || "80000001", 16) >>> 0;
    mod._cemu_web_dlmgr_connect(pid);
    renderDlMgr();
  });
  ["dlMgrFltTitles", "dlMgrFltUpdates", "dlMgrFltInstalled"].forEach((id) => $(id)?.addEventListener("change", renderDlMgr));
  $("dlMgrBody")?.addEventListener("click", (e) => {
    const mod = ctx.getModule?.();
    if (!mod) return;
    const d = e.target.closest("[data-dldl]");
    if (d) {
      const [hi, lo, ver] = d.dataset.dldl.split(":").map(Number);
      mod._cemu_web_dlmgr_download(hi >>> 0, lo >>> 0, ver | 0);
    }
    const p = e.target.closest("[data-dlps]");
    if (p) {
      const [hi, lo, ver] = p.dataset.dlps.split(":").map(Number);
      mod._cemu_web_dlmgr_pause(hi >>> 0, lo >>> 0, ver | 0);
    }
  });

  // =========================================================================
  // 6. PPC THREADS VIEWER & PROFILER
  // =========================================================================
  let thTimer = 0;
  let selectedThreadAddr = 0;
  let profTimer = 0;
  let profSamples = 0;

  function renderPpcThreads() {
    const mod = ctx.getModule?.();
    const tbody = $("ppcThreadsBody");
    if (!tbody) return;
    if (!mod?._cemu_web_debug_ppc_threads_json) {
      tbody.innerHTML = `<tr><td colspan="13" class="muted" style="text-align:center;padding:16px">Launch a game to inspect live PPC threads.</td></tr>`;
      return;
    }
    const list = callJson(mod, "_cemu_web_debug_ppc_threads_json") || [];
    if ($("ppcThreadsInfo")) $("ppcThreadsInfo").textContent = `${list.length} threads`;
    tbody.innerHTML = "";
    for (const th of list) {
      const addrNum = parseInt(th.addr, 16) >>> 0;
      const tr = document.createElement("tr");
      if (addrNum === selectedThreadAddr) tr.classList.add("selected");
      tr.dataset.thaddr = String(addrNum);
      tr.innerHTML = `<td class="mono">${esc(th.addr)}</td><td class="mono">${esc(th.entry)}</td><td class="mono">${esc(th.stack)}</td>
        <td class="mono">${esc(th.pc)}</td><td class="mono">${esc(th.lr)}</td><td>${esc(th.state)}</td><td>${esc(th.affinity)}</td>
        <td>${th.prio}/${th.basePrio}</td><td class="mono">${esc(th.sliceStart)}</td><td class="mono">${esc(th.sumTime)}</td>
        <td class="mono">${esc(th.stackUsage)}</td><td class="mono">${esc(th.wakeUp)}</td><td>${esc(th.name)}</td>`;
      tr.onclick = () => { selectedThreadAddr = addrNum; renderPpcThreads(); };
      tbody.append(tr);
    }
  }

  function openPpcThreads() {
    renderPpcThreads();
    $("ppcThreadsDlg")?.showModal();
    clearInterval(thTimer);
    thTimer = setInterval(() => {
      if ($("ppcThreadsDlg")?.open && $("ppcThreadsAuto")?.checked) renderPpcThreads();
    }, 500);
  }
  $("ppcThreadsDlg")?.addEventListener("close", () => {
    clearInterval(thTimer); thTimer = 0;
    if (profTimer) { clearInterval(profTimer); profTimer = 0; }
  });
  $("ppcThreadsRefresh")?.addEventListener("click", renderPpcThreads);
  $("ppcThreadsDlg")?.querySelectorAll("[data-thact]").forEach((b) => {
    b.onclick = () => {
      const mod = ctx.getModule?.();
      if (!mod?._cemu_web_debug_ppc_thread_action || !selectedThreadAddr) return;
      mod._cemu_web_debug_ppc_thread_action(selectedThreadAddr >>> 0, +b.dataset.thact);
      renderPpcThreads();
    };
  });

  $("ppcProfileBtn")?.addEventListener("click", () => {
    const mod = ctx.getModule?.();
    if (!mod?._cemu_web_debug_ppc_profile_start) return;
    if (profTimer) {
      clearInterval(profTimer);
      profTimer = 0;
      $("ppcProfileBtn").textContent = "Profile Thread";
      const res = callJson(mod, "_cemu_web_debug_ppc_profile_finish_json");
      const box = $("ppcProfileBox");
      const body = $("ppcProfileBody");
      if (box && body && res) {
        box.hidden = false;
        body.innerHTML = (res.hits || []).map((h) => `<tr><td class="mono">0x${esc(h.addr)}</td><td>${h.count}</td><td>${h.pct}%</td></tr>`).join("");
      }
      return;
    }
    if (!selectedThreadAddr) { alert("Select a PPC thread row first."); return; }
    profSamples = 0;
    mod._cemu_web_debug_ppc_profile_start(selectedThreadAddr >>> 0);
    $("ppcProfileBtn").textContent = "Stop Profiling (0)…";
    profTimer = setInterval(() => {
      profSamples = mod._cemu_web_debug_ppc_profile_sample();
      $("ppcProfileBtn").textContent = `Stop Profiling (${profSamples})…`;
    }, 10);
  });

  // =========================================================================
  // 7. AUDIO DEBUGGER (AX VOICES)
  // =========================================================================
  let audTimer = 0;

  function renderAudioDbg() {
    const mod = ctx.getModule?.();
    const tbody = $("audioDbgBody");
    if (!tbody) return;
    if (!mod?._cemu_web_debug_audio_voices_json) {
      tbody.innerHTML = `<tr><td colspan="18" class="muted" style="text-align:center;padding:16px">Launch a game to inspect AX audio voices.</td></tr>`;
      return;
    }
    const list = callJson(mod, "_cemu_web_debug_audio_voices_json") || [];
    if ($("audioDbgInfo")) $("audioDbgInfo").textContent = `${list.length} active voices`;
    tbody.innerHTML = list.map((v) => `<tr>
      <td>${v.idx}</td><td>${esc(v.state)}</td><td>${v.type}</td><td>${esc(v.fmt)}</td><td>${v.loop}</td>
      <td class="mono">${esc(v.curOff)}</td><td class="mono">${esc(v.loopOff)}</td><td class="mono">${esc(v.endOff)}</td>
      <td class="mono">${esc(v.addr)}</td><td>${esc(v.pitch)}</td><td>${esc(v.srcRatio)}</td><td>${esc(v.vol)}</td>
      <td>${v.tv}</td><td>${v.drc}</td><td>${v.rmt}</td><td>${v.loopCnt}</td><td>${v.itd}</td><td class="mono">${esc(v.mix)}</td>
    </tr>`).join("") || `<tr><td colspan="18" class="muted" style="text-align:center;padding:16px">No active AX voices</td></tr>`;
  }

  function openAudioDbg() {
    renderAudioDbg();
    $("audioDbgDlg")?.showModal();
    clearInterval(audTimer);
    audTimer = setInterval(() => {
      if ($("audioDbgDlg")?.open && $("audioDbgAuto")?.checked) renderAudioDbg();
    }, 150);
  }
  $("audioDbgDlg")?.addEventListener("close", () => { clearInterval(audTimer); audTimer = 0; });
  $("audioDbgRefresh")?.addEventListener("click", renderAudioDbg);

  // =========================================================================
  // 8. TEXTURE CACHE INFO
  // =========================================================================
  function renderTexCache() {
    const mod = ctx.getModule?.();
    const tbody = $("texCacheBody");
    if (!tbody) return;
    if (!mod?._cemu_web_debug_textures_json) {
      tbody.innerHTML = `<tr><td colspan="12" class="muted" style="text-align:center;padding:16px">Launch a game to inspect Latte texture cache.</td></tr>`;
      return;
    }
    const activeOnly = $("texCacheActiveOnly")?.checked ? 1 : 0;
    const showViews = $("texCacheShowViews")?.checked ? 1 : 0;
    const list = callJson(mod, "_cemu_web_debug_textures_json", activeOnly, showViews) || [];
    const flt = ($("texCacheFilter")?.value || "").trim().toLowerCase();
    const filtered = flt ? list.filter((x) => `${x.phys} ${x.fmt} ${x.res} ${x.dim} ${x.type}`.toLowerCase().includes(flt)) : list;
    if ($("texCacheInfo")) $("texCacheInfo").textContent = `${filtered.length} / ${list.length} textures`;
    tbody.innerHTML = filtered.slice(0, 400).map((tx) => `<tr>
      <td class="mono">${esc(tx.isView ? tx.type : tx.phys)}</td><td class="mono">${esc(tx.mipPhys || "")}</td><td>${esc(tx.dim)}</td>
      <td>${esc(tx.ow ? `${tx.res} (${tx.ow})` : tx.res)}</td><td>${esc(tx.mip || "")}</td><td class="mono">${esc(tx.fmt)}</td><td>${tx.isView ? esc(tx.slice || "") : tx.tile}</td>
      <td>${tx.isView ? "" : tx.pitch}</td><td>—</td><td>${tx.depth ? "Yes" : ""}</td><td>${tx.isView ? "" : (tx.views ?? "")}</td><td>${tx.active ? "●" : ""}</td>
    </tr>`).join("") || `<tr><td colspan="12" class="muted" style="text-align:center;padding:16px">No matching textures</td></tr>`;
  }

  function openTexCache() {
    renderTexCache();
    $("texCacheDlg")?.showModal();
  }
  $("texCacheRefresh")?.addEventListener("click", renderTexCache);
  $("texCacheActiveOnly")?.addEventListener("change", renderTexCache);
  $("texCacheShowViews")?.addEventListener("change", renderTexCache);
  $("texCacheFilter")?.addEventListener("input", renderTexCache);

  // =========================================================================
  // 9. PPC DEBUGGER / DISASSEMBLER / LIVE ASSEMBLER / HEX VIEWER
  // =========================================================================
  let dbgAddr = 0x02000000;
  let dbgSubTab = "bps";
  let dbgTimer = 0;

  function renderDbgDisasm() {
    const mod = ctx.getModule?.();
    const el = $("dbgDisasm");
    if (!el) return;
    if (!mod?._cemu_web_debug_ppc_disasm_json) {
      el.innerHTML = `<div class="muted" style="padding:12px">Launch a game to inspect PowerPC disassembly.</div>`;
      return;
    }
    const rows = callJson(mod, "_cemu_web_debug_ppc_disasm_json", dbgAddr >>> 0, 48) || [];
    el.innerHTML = "";
    for (const r of rows) {
      const div = document.createElement("div");
      div.className = "disasm-row" + (r.isPc ? " is-pc" : "") + (r.bp ? " has-bp" : "") + (r.patch ? " has-patch" : "");
      div.innerHTML = `<span class="bp-dot" title="Toggle breakpoint"></span>
        <span>${esc(r.addr)}</span><span class="muted">${esc(r.raw)}</span>
        <span>${esc(r.text)}${r.sym ? ` <span class="muted">; ${esc(r.sym)}</span>` : ""}</span>`;
      div.querySelector(".bp-dot").onclick = (e) => {
        e.stopPropagation();
        mod._cemu_web_debug_ppc_bp_toggle(parseInt(r.addr, 16) >>> 0, 0);
        renderDbgDisasm();
        if (dbgSubTab === "bps") renderDbgSubList();
      };
      div.ondblclick = () => {
        const curText = r.text || "";
        const asm = prompt(`Live PPC Assemble at 0x${r.addr} (leave empty to remove patch):`, curText);
        if (asm === null) return;
        const aNum = parseInt(r.addr, 16) >>> 0;
        if (!asm.trim()) {
          mod._cemu_web_debug_ppc_remove_patch(aNum);
        } else {
          const pAsm = writeScratchStr(mod, asm.trim(), 0);
          const res = callJson(mod, "_cemu_web_debug_ppc_assemble", aNum, pAsm);
          if (res && !res.ok) alert("Assembler error: " + (res.error || "invalid instruction"));
        }
        renderDbgDisasm();
      };
      el.append(div);
    }
  }

  function renderDbgRegs() {
    const mod = ctx.getModule?.();
    const el = $("dbgRegs");
    const badge = $("dbgTrapBadge");
    if (!el || !mod?._cemu_web_debug_ppc_state_json) return;
    const st = callJson(mod, "_cemu_web_debug_ppc_state_json");
    if (!st) return;
    if (badge) {
      badge.className = "status-pill " + (st.trapped ? "warn" : "ok");
      badge.textContent = st.trapped ? `Trapped @ 0x${st.pc}` : "Running";
    }
    if (st.trapped && st.pc) {
      const pcNum = parseInt(st.pc, 16) >>> 0;
      if (pcNum && (pcNum < dbgAddr || pcNum >= dbgAddr + 48 * 4)) {
        dbgAddr = Math.max(0, pcNum - 16) >>> 0;
        $("dbgGoAddr").value = "0x" + dbgAddr.toString(16).padStart(8, "0");
      }
    }
    el.innerHTML = "";
    const sprs = [["PC", st.pc], ["LR", st.lr], ["CTR", st.ctr], ["XER", st.xer], ["CR", st.cr], ["FPSCR", st.fpscr]];
    for (const [k, v] of sprs) {
      const row = document.createElement("div");
      row.className = "reg-row";
      row.innerHTML = `<span class="muted">${k}</span><span>${esc(v || "00000000")}</span>`;
      el.append(row);
    }
    (st.gpr || []).forEach((v, i) => {
      const row = document.createElement("div");
      row.className = "reg-row";
      if (st.trapped) {
        row.innerHTML = `<span class="muted">r${i}</span><input type="text" value="${esc(v)}" data-gpr="${i}">`;
        row.querySelector("input").onchange = (e) => {
          const val = parseInt(e.target.value, 16) >>> 0;
          mod._cemu_web_debug_ppc_set_gpr(i, val);
          renderDbgRegs();
        };
      } else {
        row.innerHTML = `<span class="muted">r${i}</span><span>${esc(v)}</span>`;
      }
      el.append(row);
    });
  }

  function renderDbgHex() {
    const mod = ctx.getModule?.();
    const pre = $("dbgHexPre");
    if (!pre || !mod?._cemu_web_debug_ppc_mem_hex) return;
    const addr = parseInt(($("dbgMemAddr")?.value || "10000000").replace(/^0x/i, ""), 16) >>> 0;
    const res = callJson(mod, "_cemu_web_debug_ppc_mem_hex", addr, 256);
    if (!res) return;
    const lines = [];
    for (let i = 0; i < res.len; i += 16) {
      const a = ((addr + i) >>> 0).toString(16).padStart(8, "0");
      let hexCols = "";
      for (let j = 0; j < 16 && i + j < res.len; j++) {
        hexCols += res.hex.slice((i + j) * 2, (i + j) * 2 + 2) + (j === 7 ? "  " : " ");
      }
      const asc = res.ascii.slice(i, i + 16);
      lines.push(`${a}  ${hexCols.padEnd(50, " ")} |${asc}|`);
    }
    pre.textContent = lines.join("\n");
  }

  function renderDbgSubList() {
    const mod = ctx.getModule?.();
    const host = $("dbgSubList");
    if (!host) return;
    if ($("dbgSymFilter")) $("dbgSymFilter").hidden = dbgSubTab !== "syms";
    if (!mod) { host.innerHTML = ""; return; }

    if (dbgSubTab === "bps") {
      const bps = callJson(mod, "_cemu_web_debug_ppc_bp_list_json") || [];
      host.innerHTML = bps.map((b) => `<div class="path-item"><span class="mono">0x${esc(b.addr)} (${esc(b.kind)})</span>
        <div class="inline-row"><button type="button" class="win-btn sm" data-dbgjmp="${esc(b.addr)}">Go</button>
        <button type="button" class="win-btn sm" data-bpdel="${b.idLo}:${b.idHi}">×</button></div></div>`).join("")
        || `<div class="muted" style="padding:10px">No breakpoints set</div>`;
    } else if (dbgSubTab === "mods") {
      const mods = callJson(mod, "_cemu_web_debug_ppc_modules_json") || [];
      host.innerHTML = mods.map((m) => `<div class="path-item"><span><b>${esc(m.name)}</b> <span class="muted mono">text:${esc(m.textBase)}</span></span>
        <button type="button" class="win-btn sm" data-dbgjmp="${esc(m.textBase)}">Go</button></div>`).join("")
        || `<div class="muted" style="padding:10px">No RPL modules loaded</div>`;
    } else {
      const flt = $("dbgSymFilter")?.value || "";
      const pFlt = writeScratchStr(mod, flt, 0);
      const syms = callJson(mod, "_cemu_web_debug_ppc_symbols_json", pFlt, 120) || [];
      host.innerHTML = syms.map((s) => `<div class="path-item"><span class="mono" style="overflow:hidden;text-overflow:ellipsis">${esc(s.addr)} ${esc(s.name)}</span>
        <button type="button" class="win-btn sm" data-dbgjmp="${esc(s.addr)}">Go</button></div>`).join("")
        || `<div class="muted" style="padding:10px">No symbols found</div>`;
    }
  }

  function refreshPpcDbgAll() {
    renderDbgRegs();
    renderDbgDisasm();
    renderDbgHex();
    renderDbgSubList();
  }

  function openPpcDbg() {
    const mod = ctx.getModule?.();
    if (mod?._cemu_web_debug_ppc_modules_json) {
      const mods = callJson(mod, "_cemu_web_debug_ppc_modules_json") || [];
      if (mods[0]?.textBase) {
        dbgAddr = parseInt(mods[0].textBase, 16) >>> 0;
        $("dbgGoAddr").value = "0x" + dbgAddr.toString(16).padStart(8, "0");
      }
    }
    refreshPpcDbgAll();
    $("ppcDbgDlg")?.showModal();
    clearInterval(dbgTimer);
    dbgTimer = setInterval(() => {
      if ($("ppcDbgDlg")?.open) renderDbgRegs();
    }, 600);
  }
  $("ppcDbgDlg")?.addEventListener("close", () => { clearInterval(dbgTimer); dbgTimer = 0; });
  $("dbgBreak")?.addEventListener("click", () => { ctx.getModule?.()?._cemu_web_debug_ppc_control?.(0); setTimeout(refreshPpcDbgAll, 60); });
  $("dbgRun")?.addEventListener("click", () => { ctx.getModule?.()?._cemu_web_debug_ppc_control?.(1); setTimeout(refreshPpcDbgAll, 60); });
  $("dbgStepInto")?.addEventListener("click", () => { ctx.getModule?.()?._cemu_web_debug_ppc_control?.(2); setTimeout(refreshPpcDbgAll, 60); });
  $("dbgStepOver")?.addEventListener("click", () => { ctx.getModule?.()?._cemu_web_debug_ppc_control?.(3); setTimeout(refreshPpcDbgAll, 60); });
  $("dbgRefreshBtn")?.addEventListener("click", refreshPpcDbgAll);
  $("dbgGoBtn")?.addEventListener("click", () => {
    dbgAddr = (parseInt(($("dbgGoAddr")?.value || "").replace(/^0x/i, ""), 16) >>> 0) & ~3;
    renderDbgDisasm();
  });
  $("dbgPrevPage")?.addEventListener("click", () => { dbgAddr = Math.max(0, dbgAddr - 32 * 4) >>> 0; $("dbgGoAddr").value = "0x" + dbgAddr.toString(16).padStart(8, "0"); renderDbgDisasm(); });
  $("dbgNextPage")?.addEventListener("click", () => { dbgAddr = (dbgAddr + 32 * 4) >>> 0; $("dbgGoAddr").value = "0x" + dbgAddr.toString(16).padStart(8, "0"); renderDbgDisasm(); });
  $("dbgMemRead")?.addEventListener("click", renderDbgHex);
  $("dbgMemWrite")?.addEventListener("click", () => {
    const mod = ctx.getModule?.();
    if (!mod?._cemu_web_debug_ppc_mem_write_hex) return;
    const addr = parseInt(($("dbgMemAddr")?.value || "10000000").replace(/^0x/i, ""), 16) >>> 0;
    const pHex = writeScratchStr(mod, $("dbgMemWriteHex")?.value || "", 0);
    mod._cemu_web_debug_ppc_mem_write_hex(addr, pHex);
    renderDbgHex();
  });
  $("ppcDbgDlg")?.querySelectorAll("[data-dbgsub]").forEach((b) => {
    b.onclick = () => { dbgSubTab = b.dataset.dbgsub; renderDbgSubList(); };
  });
  $("dbgSymFilter")?.addEventListener("input", renderDbgSubList);
  $("dbgSubList")?.addEventListener("click", (e) => {
    const jmp = e.target.closest("[data-dbgjmp]");
    if (jmp) {
      dbgAddr = (parseInt(jmp.dataset.dbgjmp, 16) >>> 0) & ~3;
      $("dbgGoAddr").value = "0x" + dbgAddr.toString(16).padStart(8, "0");
      renderDbgDisasm();
      return;
    }
    const del = e.target.closest("[data-bpdel]");
    if (del) {
      const [lo, hi] = del.dataset.bpdel.split(":").map(Number);
      ctx.getModule?.()?._cemu_web_debug_ppc_bp_delete?.(lo >>> 0, hi >>> 0);
      renderDbgDisasm();
      renderDbgSubList();
    }
  });

  return {
    openGettingStarted,
    openOnlineFiles,
    openMemSearcher,
    openUsbDevices,
    openDlMgr,
    openPpcThreads,
    openAudioDbg,
    openTexCache,
    openPpcDbg,
  };
}
