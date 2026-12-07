// Graphic Packs manager (compatible with Cemu GraphicPack2 rules.txt + OPFS /opfs/cemu/graphicPacks/).
// Supports scanning OPFS, importing local folders or .zip archives, downloading community packs,
// per-pack enable/disable, preset categories, and exporting CEMU_WEB_GFX_PACKS env var on boot.
import { getOpfsDir, writeOpfsBytes, removeOpfsEntry, unzipEntries } from "./opfs_tools.js";

const STATE_KEY = "cemu.gfxpacks.state";
const PACKS_DIR = "cemu/graphicPacks";

export function loadPackState() {
  try { return JSON.parse(localStorage.getItem(STATE_KEY) || "{}"); } catch { return {}; }
}

export function savePackState(state) {
  localStorage.setItem(STATE_KEY, JSON.stringify(state));
}

// Parse Cemu graphic pack rules.txt (Definition + Preset sections)
export function parseRulesTxt(text, relRulesPath) {
  const pack = {
    relPath: relRulesPath, // relative to /opfs/cemu/ e.g. "graphicPacks/BotW_FPS++/rules.txt"
    titleIds: [],
    universal: false,
    name: "",
    virtualPath: "",
    description: "",
    version: 0,
    defaultEnabled: false,
    presets: [], // [{ category, name, isDefault }]
    categories: [], // ordered unique category names
  };
  let section = "";
  let curPreset = null;

  for (const raw of text.split(/\r?\n/)) {
    const line = raw.trim();
    if (!line || line.startsWith("#") || line.startsWith(";")) continue;
    const sm = line.match(/^\[([^\]]+)\]$/);
    if (sm) {
      section = sm[1].trim().toLowerCase();
      if (section === "preset") {
        curPreset = { category: "", name: "", isDefault: false };
        pack.presets.push(curPreset);
      } else {
        curPreset = null;
      }
      continue;
    }
    const eq = line.indexOf("=");
    if (eq < 0) continue;
    const key = line.slice(0, eq).trim().toLowerCase();
    const val = line.slice(eq + 1).trim();

    if (section === "definition") {
      if (key === "titleids") {
        if (val === "*") pack.universal = true;
        else {
          pack.titleIds = val.split(",").map((s) => s.trim().toLowerCase().replace(/^0x/, "").padStart(16, "0")).filter((s) => /^[0-9a-f]{16}$/.test(s));
        }
      } else if (key === "name") pack.name = val;
      else if (key === "path") pack.virtualPath = val;
      else if (key === "description") pack.description = val;
      else if (key === "version") pack.version = parseInt(val, 10) || 0;
      else if (key === "default") pack.defaultEnabled = val === "1" || val.toLowerCase() === "true";
    } else if (section === "preset" && curPreset) {
      if (key === "name") curPreset.name = val;
      else if (key === "category") curPreset.category = val;
      else if (key === "default") curPreset.isDefault = val === "1" || val.toLowerCase() === "true";
    }
  }

  pack.presets = pack.presets.filter((p) => p.name);
  const catOrder = [];
  for (const p of pack.presets) {
    if (!catOrder.includes(p.category)) catOrder.push(p.category);
  }
  pack.categories = catOrder;
  if (!pack.virtualPath) pack.virtualPath = pack.name || relRulesPath.replace(/^graphicPacks\//, "").replace(/\/rules\.txt$/i, "");
  if (!pack.name) pack.name = pack.virtualPath.split("/").pop();
  return pack;
}

async function scanDir(dirHandle, relPrefix, out) {
  let hasRules = false;
  for await (const [name, handle] of dirHandle.entries()) {
    if (handle.kind === "file" && name.toLowerCase() === "rules.txt") {
      hasRules = true;
      const text = await (await handle.getFile()).text();
      out.push(parseRulesTxt(text, `graphicPacks/${relPrefix ? relPrefix + "/" : ""}${name}`));
      break;
    }
  }
  if (hasRules) return; // matches Cemu GraphicPack2::LoadAll() (don't recurse inside a pack)
  for await (const [name, handle] of dirHandle.entries()) {
    if (handle.kind === "directory") {
      await scanDir(handle, relPrefix ? `${relPrefix}/${name}` : name, out);
    }
  }
}

export async function scanGraphicPacks() {
  const packs = [];
  try {
    const dir = await getOpfsDir(PACKS_DIR, false);
    await scanDir(dir, "", packs);
  } catch {}
  const state = loadPackState();
  for (const p of packs) {
    const st = state[p.relPath];
    p.enabled = st ? !!st.enabled : p.defaultEnabled;
    p.activePresets = {};
    for (const cat of p.categories) {
      const catPresets = p.presets.filter((pr) => pr.category === cat);
      const saved = st?.presets?.[cat];
      if (saved && catPresets.some((pr) => pr.name === saved)) p.activePresets[cat] = saved;
      else {
        const def = catPresets.find((pr) => pr.isDefault) || catPresets[0];
        if (def) p.activePresets[cat] = def.name;
      }
    }
  }
  packs.sort((a, b) => a.virtualPath.localeCompare(b.virtualPath));
  return packs;
}

export function setPackEnabled(pack, enabled) {
  const state = loadPackState();
  const entry = state[pack.relPath] || { enabled: false, presets: { ...pack.activePresets } };
  entry.enabled = !!enabled;
  state[pack.relPath] = entry;
  pack.enabled = entry.enabled;
  savePackState(state);
}

export function setPackPreset(pack, category, presetName) {
  const state = loadPackState();
  const entry = state[pack.relPath] || { enabled: pack.enabled, presets: { ...pack.activePresets } };
  entry.presets = { ...(entry.presets || {}), [category]: presetName };
  state[pack.relPath] = entry;
  pack.activePresets[category] = presetName;
  savePackState(state);
}

export async function importGraphicPackZip(arrayBuffer, onProgress) {
  const entries = await unzipEntries(arrayBuffer);
  let count = 0;
  for (let i = 0; i < entries.length; i++) {
    const e = entries[i];
    const clean = e.path.replace(/^\/+/, "");
    if (!clean) continue;
    await writeOpfsBytes(`${PACKS_DIR}/${clean}`, e.bytes);
    count++;
    if (onProgress && (i % 25 === 0 || i === entries.length - 1)) onProgress(i + 1, entries.length);
  }
  return count;
}

export async function importGraphicPackFiles(files, onProgress) {
  let count = 0;
  for (let i = 0; i < files.length; i++) {
    const f = files[i];
    const rel = (f.webkitRelativePath || f.name).replace(/^\/+/, "");
    if (!rel) continue;
    await writeOpfsBytes(`${PACKS_DIR}/${rel}`, new Uint8Array(await f.arrayBuffer()));
    count++;
    if (onProgress && (i % 15 === 0 || i === files.length - 1)) onProgress(i + 1, files.length);
  }
  return count;
}

export async function downloadCommunityGraphicPacks(onProgress) {
  // 1. Prefer same-origin bundled/proxied ZIP (zero CORS issues on Cloudflare Workers, Netlify, and local serve.mjs)
  const sameOriginSources = [
    { meta: "/graphicPacks-community.json", zip: "/graphicPacks-community.zip", label: "graphicPacks-community.zip" },
    { meta: "/api/graphic-packs-latest.json", zip: "/api/graphic-packs-latest.zip", label: "cemu_graphic_packs.zip" },
  ];
  for (const src of sameOriginSources) {
    try {
      let label = src.label;
      let zipUrl = src.zip;
      const metaRes = await fetch(src.meta, { cache: "no-cache" });
      if (metaRes.ok) {
        const ct = metaRes.headers.get("content-type") || "";
        if (ct.includes("application/json")) {
          const meta = await metaRes.json();
          if (meta?.name) label = meta.name;
          if (meta?.url) zipUrl = meta.url;
        }
      }
      onProgress?.(0, 1, label);
      const zipRes = await fetch(zipUrl);
      if (zipRes.ok) {
        const ct = (zipRes.headers.get("content-type") || "").toLowerCase();
        if (!ct.includes("text/html")) {
          const buf = await zipRes.arrayBuffer();
          if (buf.byteLength > 1024) {
            return importGraphicPackZip(buf, (done, total) => onProgress?.(done, total, label));
          }
        }
      }
    } catch {}
  }

  // 2. Fallback: GitHub Releases API (may be blocked by GitHub CORS on browser fetch; users can also import the ZIP manually)
  const relResp = await fetch("https://api.github.com/repos/cemu-project/cemu_graphic_packs/releases/latest");
  if (!relResp.ok) throw new Error(`HTTP ${relResp.status}`);
  const rel = await relResp.json();
  const asset = (rel.assets || []).find((a) => /\.zip$/i.test(a.name));
  if (!asset?.browser_download_url) throw new Error("No ZIP asset in release");
  onProgress?.(0, 1, asset.name);
  const zipResp = await fetch(asset.browser_download_url);
  if (!zipResp.ok) throw new Error(`Download failed (${zipResp.status})`);
  const buf = await zipResp.arrayBuffer();
  return importGraphicPackZip(buf, (done, total) => onProgress?.(done, total, asset.name));
}

export async function clearAllGraphicPacks() {
  await removeOpfsEntry(PACKS_DIR);
  savePackState({});
}

// Build CEMU_WEB_GFX_PACKS env string consumed by main_web.cpp WebApplyEnvConfig()
export async function buildGfxPacksEnv() {
  const packs = await scanGraphicPacks();
  const lines = [];
  for (const p of packs) {
    if (!p.enabled) continue;
    const parts = [p.relPath];
    for (const [cat, val] of Object.entries(p.activePresets || {})) {
      parts.push(`${cat}=${val}`);
    }
    lines.push(parts.join("\t"));
  }
  return lines.join("\n");
}
