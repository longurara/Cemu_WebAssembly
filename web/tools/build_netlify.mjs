#!/usr/bin/env node
/**
 * Assembles the static `dist/` directory for Netlify (or any static host with COOP/COEP).
 *
 * - Copies production frontend files from `web/shell/` into `dist/`.
 * - Populates `dist/build/` with the 4 compiled runtime artifacts:
 *     cemu_web.js, cemu_web.wasm, naga_shim.wasm, zstd_web.wasm
 *   either from a GitHub Release (default, used by Netlify CI) or from local `build-web/`
 *   when invoked with `--local` / `USE_LOCAL_BUILD=1`.
 * - Writes `dist/_headers` as a backup so manual drag-and-drop / CLI deploys keep COOP/COEP.
 */

import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const ROOT = path.resolve(__dirname, "..", "..");
const SHELL_DIR = path.join(ROOT, "web", "shell");
const LOCAL_BUILD_DIR = path.join(ROOT, "build-web");
const DIST_DIR = path.join(ROOT, "dist");
const DIST_BUILD_DIR = path.join(DIST_DIR, "build");

const REPO = process.env.WASM_RELEASE_REPO || "longurara/Cemu_WebAssembly";
const TAG = process.env.WASM_RELEASE_TAG || "wasm-latest";
const USE_LOCAL = process.argv.includes("--local") || process.env.USE_LOCAL_BUILD === "1";

const RUNTIME_ASSETS = [
  "cemu_web.js",
  "cemu_web.wasm",
  "naga_shim.wasm",
  "zstd_web.wasm",
];

const EXCLUDED_SHELL_FILES = new Set([
  "gpu_proto.js",
  "gpu_proto.wasm",
  "proto.html",
]);

function copyShellFiles(srcDir, dstDir) {
  fs.mkdirSync(dstDir, { recursive: true });
  for (const entry of fs.readdirSync(srcDir, { withFileTypes: true })) {
    if (EXCLUDED_SHELL_FILES.has(entry.name)) continue;
    if (entry.name.endsWith(".log") || entry.name.endsWith(".map")) continue;
    const src = path.join(srcDir, entry.name);
    const dst = path.join(dstDir, entry.name);
    if (entry.isDirectory()) {
      copyShellFiles(src, dst);
    } else if (entry.isFile()) {
      fs.copyFileSync(src, dst);
    }
  }
}

async function downloadFile(url, dstPath, extraHeaders = {}) {
  const res = await fetch(url, {
    redirect: "follow",
    headers: {
      "User-Agent": "cemu-web-netlify-builder",
      ...extraHeaders,
    },
  });
  if (!res.ok) {
    throw new Error(`HTTP ${res.status} ${res.statusText} for ${url}`);
  }
  const buf = Buffer.from(await res.arrayBuffer());
  if (buf.length === 0) {
    throw new Error(`Downloaded 0 bytes from ${url}`);
  }
  fs.writeFileSync(dstPath, buf);
  return buf.length;
}

async function downloadFromGitHubRelease(assetName, dstPath) {
  const token = process.env.GITHUB_TOKEN || process.env.GH_TOKEN || "";
  if (token) {
    // Works for both private and public repositories via GitHub Releases API
    const apiHeaders = {
      Authorization: `Bearer ${token}`,
      Accept: "application/vnd.github+json",
      "User-Agent": "cemu-web-netlify-builder",
    };
    const relUrl = `https://api.github.com/repos/${REPO}/releases/tags/${encodeURIComponent(TAG)}`;
    const relRes = await fetch(relUrl, { headers: apiHeaders });
    if (!relRes.ok) {
      throw new Error(`GitHub Release API HTTP ${relRes.status} for ${relUrl}`);
    }
    const rel = await relRes.json();
    const asset = (rel.assets || []).find((a) => a.name === assetName);
    if (!asset) {
      throw new Error(`Asset '${assetName}' not found in release ${REPO}@${TAG}`);
    }
    return downloadFile(asset.url, dstPath, {
      Authorization: `Bearer ${token}`,
      Accept: "application/octet-stream",
    });
  }

  const directUrl = `https://github.com/${REPO}/releases/download/${encodeURIComponent(TAG)}/${encodeURIComponent(assetName)}`;
  return downloadFile(directUrl, dstPath);
}

async function main() {
  fs.rmSync(DIST_DIR, { recursive: true, force: true });
  fs.mkdirSync(DIST_BUILD_DIR, { recursive: true });

  console.log(`[build_netlify] Copying web/shell -> dist/`);
  copyShellFiles(SHELL_DIR, DIST_DIR);

  // Bundle Cemu's 236 official default gameProfiles + 4 sharedFonts (from local Cemu/ or GitHub Release on CI)
  const DIST_ASSETS_DIR = path.join(DIST_DIR, "assets");
  fs.mkdirSync(DIST_ASSETS_DIR, { recursive: true });
  const defaultProfilesSrc = path.join(ROOT, "Cemu", "bin", "gameProfiles", "default");
  const outJson = path.join(DIST_ASSETS_DIR, "default-game-profiles.json");
  if (fs.existsSync(defaultProfilesSrc)) {
    const files = {};
    for (const ent of fs.readdirSync(defaultProfilesSrc, { withFileTypes: true })) {
      if (ent.isFile() && ent.name.toLowerCase().endsWith(".ini")) {
        files[ent.name] = fs.readFileSync(path.join(defaultProfilesSrc, ent.name), "utf8");
      }
    }
    const payload = JSON.stringify({ version: "cemu-2.6", count: Object.keys(files).length, files });
    fs.writeFileSync(outJson, payload, "utf8");
    console.log(`  + assets/default-game-profiles.json (${Object.keys(files).length} profiles, ${(payload.length / 1024).toFixed(1)} KiB)`);
  } else if (!USE_LOCAL) {
    try {
      const sz = await downloadFromGitHubRelease("default-game-profiles.json", outJson);
      console.log(`  + assets/default-game-profiles.json from release (${(sz / 1024).toFixed(1)} KiB)`);
    } catch (err) {
      console.warn(`[build_netlify] WARN: skipped default-game-profiles.json (${err.message})`);
    }
  }
  const sharedFontsSrc = path.join(ROOT, "Cemu", "bin", "resources", "sharedFonts");
  const fontsDst = path.join(DIST_ASSETS_DIR, "sharedFonts");
  fs.mkdirSync(fontsDst, { recursive: true });
  const FONT_FILES = ["CafeStd.ttf", "CafeCn.ttf", "CafeKr.ttf", "CafeTw.ttf"];
  if (fs.existsSync(sharedFontsSrc)) {
    for (const ent of fs.readdirSync(sharedFontsSrc, { withFileTypes: true })) {
      if (ent.isFile() && ent.name.toLowerCase().endsWith(".ttf")) {
        const src = path.join(sharedFontsSrc, ent.name);
        const dst = path.join(fontsDst, ent.name);
        fs.copyFileSync(src, dst);
        const sz = fs.statSync(dst).size;
        console.log(`  + assets/sharedFonts/${ent.name} (${(sz / 1024 / 1024).toFixed(2)} MiB)`);
      }
    }
  } else if (!USE_LOCAL) {
    await Promise.all(
      FONT_FILES.map(async (fname) => {
        try {
          const sz = await downloadFromGitHubRelease(fname, path.join(fontsDst, fname));
          console.log(`  + assets/sharedFonts/${fname} from release (${(sz / 1024 / 1024).toFixed(2)} MiB)`);
        } catch (err) {
          console.warn(`[build_netlify] WARN: skipped ${fname} (${err.message})`);
        }
      })
    );
  }

  if (USE_LOCAL) {
    console.log(`[build_netlify] Copying runtime assets from local build-web/`);
    for (const name of RUNTIME_ASSETS) {
      const src = path.join(LOCAL_BUILD_DIR, name);
      if (!fs.existsSync(src)) {
        throw new Error(`Missing local build artifact: ${src}`);
      }
      const dst = path.join(DIST_BUILD_DIR, name);
      fs.copyFileSync(src, dst);
      const size = fs.statSync(dst).size;
      console.log(`  + build/${name} (${(size / 1024).toFixed(1)} KiB)`);
    }
  } else {
    console.log(`[build_netlify] Downloading runtime assets from GitHub Release ${REPO}@${TAG}`);
    await Promise.all(
      RUNTIME_ASSETS.map(async (name) => {
        const dst = path.join(DIST_BUILD_DIR, name);
        const size = await downloadFromGitHubRelease(name, dst);
        console.log(`  + build/${name} (${(size / 1024).toFixed(1)} KiB)`);
      })
    );
  }

  try {
    console.log(`[build_netlify] Fetching latest community graphic packs...`);
    const gpHeaders = {
      Accept: "application/vnd.github+json",
      "User-Agent": "cemu-web-netlify-builder",
    };
    const token = process.env.GITHUB_TOKEN || process.env.GH_TOKEN || "";
    if (token) gpHeaders.Authorization = `Bearer ${token}`;
    const relRes = await fetch("https://api.github.com/repos/cemu-project/cemu_graphic_packs/releases/latest", { headers: gpHeaders });
    if (!relRes.ok) throw new Error(`HTTP ${relRes.status}`);
    const rel = await relRes.json();
    const asset = (rel.assets || []).find((a) => /\.zip$/i.test(a.name));
    if (!asset?.browser_download_url) throw new Error("No ZIP asset in release");
    const zipDst = path.join(DIST_DIR, "graphicPacks-community.zip");
    const size = await downloadFile(asset.browser_download_url, zipDst);
    const meta = {
      tag: rel.tag_name || "",
      name: asset.name,
      size,
      url: "/graphicPacks-community.zip",
    };
    fs.writeFileSync(path.join(DIST_DIR, "graphicPacks-community.json"), JSON.stringify(meta), "utf8");
    console.log(`  + graphicPacks-community.zip (${asset.name}, ${(size / 1024).toFixed(1)} KiB)`);
  } catch (err) {
    console.warn(`[build_netlify] WARN: skipped bundling community graphic packs (${err.message})`);
  }

  const headersContent = `/*
  Cross-Origin-Opener-Policy: same-origin
  Cross-Origin-Embedder-Policy: require-corp
  Cross-Origin-Resource-Policy: same-origin
  X-Content-Type-Options: nosniff

/sw.js
  Cache-Control: no-cache

/graphicPacks-community.zip
  Content-Type: application/zip
  Cache-Control: public, max-age=3600

/build/*
  Cache-Control: public, max-age=0, must-revalidate

/build/*.wasm
  Content-Type: application/wasm
  Cache-Control: public, max-age=0, must-revalidate

/assets/*
  Cache-Control: public, max-age=86400
`;
  fs.writeFileSync(path.join(DIST_DIR, "_headers"), headersContent, "utf8");

  console.log(`[build_netlify] Done! Ready to publish dist/`);
}

main().catch((err) => {
  console.error(`[build_netlify] ERROR: ${err.message}`);
  process.exit(1);
});
