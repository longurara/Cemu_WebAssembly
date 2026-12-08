// Graphic Packs manager (compatible with Cemu GraphicPack2 rules.txt + OPFS /opfs/cemu/graphicPacks/).
// Supports scanning OPFS, [Default]/$variable + condition expression evaluation for dynamic preset visibility,
// requiresRestart/hasShaders/compatibility checks, importing local folders/.zip/custom URLs,
// downloading community packs, and exporting CEMU_WEB_GFX_PACKS env var on boot.
import { getOpfsDir, writeOpfsBytes, removeOpfsEntry, unzipEntries } from "./opfs_tools.js";

const STATE_KEY = "cemu.gfxpacks.state";
const PACKS_DIR = "cemu/graphicPacks";

export function loadPackState() {
  try { return JSON.parse(localStorage.getItem(STATE_KEY) || "{}"); } catch { return {}; }
}

export function savePackState(state) {
  localStorage.setItem(STATE_KEY, JSON.stringify(state));
}

function parseVarValue(raw) {
  const s = raw.trim().replace(/^['"]|['"]$/g, "");
  if (/^-?(0x[0-9a-f]+|\d+(\.\d+)?)$/i.test(s)) return Number(s);
  if (s.toLowerCase() === "true") return 1;
  if (s.toLowerCase() === "false") return 0;
  return s;
}

// Safe recursive-descent evaluator for Cemu rules.txt `condition = ...` expressions
// Supports: $var, numbers, ==, !=, <, <=, >, >=, &&, ||, !, +, -, *, /, ()
export function evaluateCondition(expr, vars) {
  if (!expr || !expr.trim()) return true;
  const tokens = [];
  const re = /\s*(==|!=|<=|>=|&&|\|\||[()!<>+\-*/]|\$[a-zA-Z_0-9]+|0x[0-9a-fA-F]+|\d+(?:\.\d+)?|[a-zA-Z_]\w*)/g;
  let m;
  while ((m = re.exec(expr))) tokens.push(m[1]);
  let pos = 0;
  const peek = () => tokens[pos];
  const next = () => tokens[pos++];

  function parseOr() {
    let v = parseAnd();
    while (peek() === "||") { next(); const r = parseAnd(); v = (v || r) ? 1 : 0; }
    return v;
  }
  function parseAnd() {
    let v = parseEq();
    while (peek() === "&&") { next(); const r = parseEq(); v = (v && r) ? 1 : 0; }
    return v;
  }
  function parseEq() {
    let v = parseRel();
    while (peek() === "==" || peek() === "!=") {
      const op = next();
      const r = parseRel();
      v = (op === "==" ? (v == r) : (v != r)) ? 1 : 0;
    }
    return v;
  }
  function parseRel() {
    let v = parseAdd();
    while (["<", "<=", ">", ">="].includes(peek())) {
      const op = next();
      const r = parseAdd();
      if (op === "<") v = v < r ? 1 : 0;
      else if (op === "<=") v = v <= r ? 1 : 0;
      else if (op === ">") v = v > r ? 1 : 0;
      else v = v >= r ? 1 : 0;
    }
    return v;
  }
  function parseAdd() {
    let v = parseMul();
    while (peek() === "+" || peek() === "-") {
      const op = next();
      const r = parseMul();
      v = op === "+" ? (+v + +r) : (+v - +r);
    }
    return v;
  }
  function parseMul() {
    let v = parseUnary();
    while (peek() === "*" || peek() === "/") {
      const op = next();
      const r = parseUnary();
      v = op === "*" ? (+v * +r) : (+r !== 0 ? +v / +r : 0);
    }
    return v;
  }
  function parseUnary() {
    if (peek() === "!") { next(); return parseUnary() ? 0 : 1; }
    if (peek() === "-") { next(); return -Number(parseUnary()); }
    if (peek() === "(") {
      next();
      const v = parseOr();
      if (peek() === ")") next();
      return v;
    }
    const tok = next();
    if (tok === undefined) return 0;
    if (tok.startsWith("$")) return vars[tok] ?? 0;
    if (/^(0x[0-9a-f]+|\d+(\.\d+)?)$/i.test(tok)) return Number(tok);
    if (tok.toLowerCase() === "true") return 1;
    if (tok.toLowerCase() === "false") return 0;
    return tok;
  }

  try {
    return !!parseOr();
  } catch {
    return true;
  }
}

export function resolvePackVariables(pack) {
  const vars = { ...(pack.defaultVars || {}) };
  // Pass 1: active presets apply their variables
  for (const cat of pack.categories) {
    const activeName = pack.activePresets?.[cat];
    const pr = pack.presets.find((p) => p.category === cat && p.name === activeName);
    if (pr && pr.vars) Object.assign(vars, pr.vars);
  }
  return vars;
}

export function updatePackPresetVisibility(pack) {
  const vars = resolvePackVariables(pack);
  for (const pr of pack.presets) {
    pr.visible = pr.condition ? evaluateCondition(pr.condition, vars) : true;
  }
  // Ensure each category with visible presets selects a visible one
  for (const cat of pack.categories) {
    const vis = pack.presets.filter((p) => p.category === cat && p.visible);
    if (!vis.length) continue;
    const cur = pack.activePresets?.[cat];
    if (!cur || !vis.some((p) => p.name === cur)) {
      const def = vis.find((p) => p.isDefault) || vis[0];
      if (def) pack.activePresets[cat] = def.name;
    }
  }
}

// Parse Cemu graphic pack rules.txt (Definition + Default + Preset + TextureRedefine sections)
export function parseRulesTxt(text, relRulesPath, { hasShaders = false } = {}) {
  const pack = {
    relPath: relRulesPath, // relative to /opfs/cemu/ e.g. "graphicPacks/BotW_FPS++/rules.txt"
    titleIds: [],
    universal: false,
    name: "",
    virtualPath: "",
    description: "",
    version: 0,
    defaultEnabled: false,
    defaultVars: {},
    presets: [], // [{ category, name, isDefault, condition, vars, visible }]
    categories: [], // ordered unique category names
    hasTextureRules: false,
    hasControlRules: false,
    hasShaders,
    requiresRestart: false,
    compatible: true,
    compatReason: "",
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
        curPreset = { category: "", name: "", isDefault: false, condition: "", vars: {}, visible: true };
        pack.presets.push(curPreset);
      } else {
        curPreset = null;
        if (section === "textureredefine") pack.hasTextureRules = true;
        else if (section === "control") pack.hasControlRules = true;
        else if (section === "outputshader") pack.hasShaders = true;
      }
      continue;
    }
    const eq = line.indexOf("=");
    if (eq < 0) continue;
    const rawKey = line.slice(0, eq).trim();
    const key = rawKey.toLowerCase();
    const val = line.slice(eq + 1).trim();

    if (section === "definition") {
      if (key === "titleids") {
        if (val === "*") pack.universal = true;
        else {
          pack.titleIds = val.split(",").map((s) => s.trim().toLowerCase().replace(/^0x/, "").padStart(16, "0")).filter((s) => /^[0-9a-f]{16}$/.test(s));
        }
      } else if (key === "name") pack.name = val;
      else if (key === "path") pack.virtualPath = val;
      else if (key === "description") pack.description = val.replace(/\|/g, "\n");
      else if (key === "version") pack.version = parseInt(val, 10) || 0;
      else if (key === "default") pack.defaultEnabled = val === "1" || val.toLowerCase() === "true";
      else if (key === "rendererfilter" && val.toLowerCase() === "opengl") {
        pack.compatible = false;
        pack.compatReason = "OpenGL-only pack (incompatible with WebGPU/Vulkan)";
      }
    } else if (section === "default") {
      if (rawKey.startsWith("$")) pack.defaultVars[rawKey] = parseVarValue(val);
    } else if (section === "preset" && curPreset) {
      if (key === "name") curPreset.name = val;
      else if (key === "category") curPreset.category = val;
      else if (key === "default") curPreset.isDefault = val === "1" || val.toLowerCase() === "true";
      else if (key === "condition") curPreset.condition = val;
      else if (rawKey.startsWith("$")) curPreset.vars[rawKey] = parseVarValue(val);
    }
  }

  pack.requiresRestart = pack.hasTextureRules;
  if (pack.version > 0 && (pack.version < 3 || pack.version > 7)) {
    pack.compatible = false;
    pack.compatReason = `Unsupported graphic pack version v${pack.version} (supported: v3–v7)`;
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
  let rulesHandle = null;
  let rulesName = "";
  let hasShaders = false;
  for await (const [name, handle] of dirHandle.entries()) {
    if (handle.kind === "file") {
      const low = name.toLowerCase();
      if (low === "rules.txt") { rulesHandle = handle; rulesName = name; }
      else if (low.endsWith(".glsl") || low.endsWith(".txt") && low !== "rules.txt" && /shader|source/i.test(low)) hasShaders = true;
    }
  }
  if (rulesHandle) {
    const text = await (await rulesHandle.getFile()).text();
    out.push(parseRulesTxt(text, `graphicPacks/${relPrefix ? relPrefix + "/" : ""}${rulesName}`, { hasShaders }));
    return; // matches Cemu GraphicPack2::LoadAll()
  }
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
    updatePackPresetVisibility(p);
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
  pack.activePresets[category] = presetName;
  updatePackPresetVisibility(pack);
  entry.presets = { ...pack.activePresets };
  state[pack.relPath] = entry;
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

export async function downloadGraphicPackFromUrl(url, onProgress) {
  const cleanUrl = (url || "").trim();
  if (!/^https?:\/\//i.test(cleanUrl)) throw new Error("URL must start with http:// or https://");
  onProgress?.(0, 1, cleanUrl);
  const resp = await fetch(cleanUrl);
  if (!resp.ok) throw new Error(`HTTP ${resp.status}`);
  const buf = await resp.arrayBuffer();
  if (buf.byteLength < 64) throw new Error("Empty or invalid ZIP response");
  return importGraphicPackZip(buf, (done, total) => onProgress?.(done, total, cleanUrl));
}

export async function downloadCommunityGraphicPacks(onProgress) {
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
    if (!p.enabled || !p.compatible) continue;
    const parts = [p.relPath];
    for (const [cat, val] of Object.entries(p.activePresets || {})) {
      parts.push(`${cat}=${val}`);
    }
    lines.push(parts.join("\t"));
  }
  return lines.join("\n");
}
