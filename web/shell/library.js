// Game library: titles imported into the origin private file system (OPFS) and titles served over
// HTTP (dev server /rom). A title is a folder with code/ content/ meta/.

async function opfsRoot() {
  return navigator.storage.getDirectory();
}

async function getDir(parent, name, create = true) {
  return parent.getDirectoryHandle(name, { create });
}

async function opfsReadFile(dirHandle, relPath) {
  try {
    const parts = relPath.split("/");
    let d = dirHandle;
    for (const p of parts.slice(0, -1)) d = await d.getDirectoryHandle(p);
    const f = await (await d.getFileHandle(parts[parts.length - 1])).getFile();
    return await f.arrayBuffer();
  } catch {
    return null;
  }
}

async function listOpfsTitles() {
  const out = [];
  let games;
  try {
    games = await getDir(await opfsRoot(), "games", false);
  } catch {
    return out;
  }
  for await (const [groupName, group] of games.entries()) {
    if (group.kind !== "directory") continue;
    for await (const [titleName, title] of group.entries()) {
      if (title.kind !== "directory") continue;
      out.push({
        folder: titleName,
        source: "opfs",
        launchPath: `/opfs/games/${groupName}/${titleName}`,
        gameUrl: null,
        read: (rel) => opfsReadFile(title, rel),
        remove: async () => {
          await group.removeEntry(titleName, { recursive: true });
          // drop the group folder once it is empty
          for await (const _ of group.keys()) return;
          await games.removeEntry(groupName, { recursive: true });
        },
      });
    }
  }
  return out;
}

export async function httpListing(baseUrl) {
  try {
    const r = await fetch(baseUrl + "/?list");
    if (!r.ok) return null;
    const j = await r.json();
    return j.files && j.files.length ? j : null;
  } catch {
    return null;
  }
}

const encPath = (p) => p.split("/").map(encodeURIComponent).join("/");

async function listHttpTitles(baseUrl) {
  const j = await httpListing(baseUrl);
  if (!j) return [];
  const folders = new Set();
  for (const f of j.files) {
    const m =
      f.path.match(/^([^/]+)\/meta\/meta\.xml$/i) ||
      f.path.match(/^((?:[^/]+\/)?mlc01\/sys\/title\/00050010\/10040[012]00)\/meta\/meta\.xml$/i);
    if (m) folders.add(m[1]);
  }
  return [...folders].map((folder) => ({
    folder,
    source: "http",
    launchPath: `/game/${folder}`,
    gameUrl: baseUrl,
    read: async (rel) => {
      try {
        const r = await fetch(`${baseUrl}/${encPath(folder + "/" + rel)}`);
        return r.ok ? await r.arrayBuffer() : null;
      } catch {
        return null;
      }
    },
    remove: null,
  }));
}

// ---------- metadata ----------

function parseXml(buf, hexVersion = false) {
  if (!buf) return null;
  const doc = new DOMParser().parseFromString(new TextDecoder().decode(buf), "application/xml");
  const get = (tag) => (doc.getElementsByTagName(tag)[0]?.textContent || "").trim();
  return {
    titleId: get("title_id").toLowerCase(),
    version: parseInt(get("title_version"), hexVersion ? 16 : 10) || 0, // app.xml stores it as hexBinary
    name: (get("longname_en") || get("shortname_en") || "").replace(/\s*\n\s*/g, " "),
    region: parseInt(get("region"), 16) || 0,
    productCode: get("product_code"),
    publisher: get("publisher_en"),
  };
}

export function regionName(r) {
  const names = [];
  if (r & 1) names.push("JPN");
  if (r & 2) names.push("USA");
  if (r & 4) names.push("EUR");
  if (names.length === 3 || r === 0xffffffff) return "Toàn cầu";
  return names.join("/") || "—";
}

// meta/iconTex.tga: uncompressed 24/32 bpp, usually 128x128 with bottom-left origin
function decodeTga(buf) {
  if (!buf || buf.byteLength < 18) return null;
  const b = new Uint8Array(buf);
  const idLen = b[0], type = b[2];
  const w = b[12] | (b[13] << 8), h = b[14] | (b[15] << 8), bpp = b[16], desc = b[17];
  if (type !== 2 || (bpp !== 32 && bpp !== 24) || !w || !h) return null;
  const px = bpp / 8, start = 18 + idLen;
  if (b.length < start + w * h * px) return null;
  const topDown = (desc & 0x20) !== 0;
  const canvas = document.createElement("canvas");
  canvas.width = w;
  canvas.height = h;
  const ctx = canvas.getContext("2d");
  const img = ctx.createImageData(w, h);
  for (let y = 0; y < h; y++) {
    const srcRow = topDown ? y : h - 1 - y;
    for (let x = 0; x < w; x++) {
      const s = start + (srcRow * w + x) * px, d = (y * w + x) * 4;
      img.data[d] = b[s + 2];
      img.data[d + 1] = b[s + 1];
      img.data[d + 2] = b[s];
      img.data[d + 3] = px === 4 ? b[s + 3] : 255;
    }
  }
  ctx.putImageData(img, 0, 0);
  return canvas.toDataURL();
}

// Groups base game + update + DLC by the low half of the title id.
// meta.xml of updates/DLC carries the base title id; code/app.xml has the real one (DLC has no code/).
export async function buildLibrary({ httpBase = "/rom", includeHttp = true } = {}) {
  const entries = await listOpfsTitles();
  if (includeHttp) entries.push(...(await listHttpTitles(httpBase)));
  const metas = await Promise.all(
    entries.map(async (e) => {
      const [meta, app] = await Promise.all([e.read("meta/meta.xml").then(parseXml), e.read("code/app.xml").then((b) => parseXml(b, true))]);
      let kind = app && app.titleId.length === 16 ? app.titleId.slice(0, 8) : null;
      if (/\[update\]/i.test(e.folder)) kind = "0005000e";
      else if (/\[dlc\]/i.test(e.folder) || (!app && meta)) kind = kind || "0005000c";
      if (meta && app && app.version) meta.version = app.version;
      return { e, meta, kind };
    })
  );
  const games = new Map();
  for (const { e, meta, kind } of metas) {
    if (!meta || meta.titleId.length !== 16) continue;
    const high = kind || meta.titleId.slice(0, 8), low = meta.titleId.slice(8);
    const key = `${e.source}:${low}`;
    const g = games.get(key) || { key, source: e.source, base: null, update: null, dlc: null };
    if (high === "0005000e") g.update = { e, meta };
    else if (high === "0005000c") g.dlc = { e, meta };
    else if (!g.base) g.base = { e, meta };
    games.set(key, g);
  }
  const list = [...games.values()].filter((g) => g.base);
  await Promise.all(list.map(async (g) => (g.icon = decodeTga(await g.base.e.read("meta/iconTex.tga")))));
  for (const g of list) {
    g.titleId = g.base.meta.titleId;
    g.metaName = g.base.meta.name;
    g.version = g.update ? g.update.meta.version : g.base.meta.version;
  }
  return list;
}

// ---------- import into OPFS ----------

async function fileExistsWithSize(dir, name, size) {
  try {
    const f = await (await dir.getFileHandle(name)).getFile();
    return f.size === size;
  } catch {
    return false;
  }
}

export async function collectPicked(dirHandle, prefix = "", out = []) {
  for await (const [name, h] of dirHandle.entries()) {
    if (h.kind === "directory") await collectPicked(h, prefix + name + "/", out);
    else {
      const f = await h.getFile();
      out.push({ path: prefix + name, size: f.size, open: async () => f.stream() });
    }
  }
  return out;
}

// copies files into /games/<groupName>/, skipping files already there with the same size
export async function importFiles(groupName, files, onProgress) {
  const group = await getDir(await getDir(await opfsRoot(), "games"), groupName);
  const total = files.reduce((a, f) => a + f.size, 0);
  let done = 0;
  const t0 = performance.now();
  for (const f of files) {
    const parts = f.path.split("/");
    let dir = group;
    for (const p of parts.slice(0, -1)) dir = await getDir(dir, p);
    const name = parts[parts.length - 1];
    if (!(await fileExistsWithSize(dir, name, f.size))) {
      const w = await (await dir.getFileHandle(name, { create: true })).createWritable();
      await (await f.open()).pipeTo(w);
    }
    done += f.size;
    onProgress(done, total, done / 1e6 / ((performance.now() - t0) / 1000), f.path);
  }
  return total;
}
