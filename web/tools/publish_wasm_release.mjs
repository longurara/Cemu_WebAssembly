#!/usr/bin/env node
/**
 * Uploads the 4 compiled runtime artifacts from `build-web/` to the GitHub Release
 * consumed by Netlify (`netlify.toml` -> `web/tools/build_netlify.mjs`).
 *
 * Requires GitHub CLI (`gh`) logged in with push access to the repository.
 *
 * Usage:
 *   node web/tools/publish_wasm_release.mjs
 *   WASM_RELEASE_TAG=wasm-latest node web/tools/publish_wasm_release.mjs
 */

import crypto from "node:crypto";
import fs from "node:fs";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const ROOT = path.resolve(__dirname, "..", "..");
const BUILD_DIR = path.join(ROOT, "build-web");

const REPO = process.env.WASM_RELEASE_REPO || "longurara/Cemu_WebAssembly";
const TAG = process.env.WASM_RELEASE_TAG || "wasm-latest";

const RUNTIME_ASSETS = [
  "cemu_web.js",
  "cemu_web.wasm",
  "naga_shim.wasm",
  "zstd_web.wasm",
];

const SHARED_FONTS = [
  "CafeStd.ttf",
  "CafeCn.ttf",
  "CafeKr.ttf",
  "CafeTw.ttf",
];

function buildDefaultProfilesAsset() {
  const defaultProfilesSrc = path.join(ROOT, "Cemu", "bin", "gameProfiles", "default");
  if (!fs.existsSync(defaultProfilesSrc)) return null;
  const files = {};
  for (const ent of fs.readdirSync(defaultProfilesSrc, { withFileTypes: true })) {
    if (ent.isFile() && ent.name.toLowerCase().endsWith(".ini")) {
      files[ent.name] = fs.readFileSync(path.join(defaultProfilesSrc, ent.name), "utf8");
    }
  }
  const outPath = path.join(BUILD_DIR, "default-game-profiles.json");
  fs.writeFileSync(outPath, JSON.stringify({ version: "cemu-2.6", count: Object.keys(files).length, files }), "utf8");
  return outPath;
}

function run(cmd, args, opts = {}) {
  const res = spawnSync(cmd, args, { stdio: "inherit", ...opts });
  if (res.error) throw res.error;
  return res.status ?? 1;
}

function sha256(filePath) {
  const hash = crypto.createHash("sha256");
  hash.update(fs.readFileSync(filePath));
  return hash.digest("hex");
}

function main() {
  const paths = [];
  const summaryLines = [];

  for (const name of RUNTIME_ASSETS) {
    const p = path.join(BUILD_DIR, name);
    if (!fs.existsSync(p)) {
      throw new Error(`Missing build artifact: ${p}\nBuild first with: ninja -C build-web cemu_web`);
    }
    const size = fs.statSync(p).size;
    const sum = sha256(p);
    paths.push(p);
    summaryLines.push(`- \`${name}\` — ${(size / 1024).toFixed(1)} KiB (\`sha256:${sum.slice(0, 16)}...\`)`);
  }

  const profJson = buildDefaultProfilesAsset();
  if (profJson) {
    const size = fs.statSync(profJson).size;
    paths.push(profJson);
    summaryLines.push(`- \`default-game-profiles.json\` — ${(size / 1024).toFixed(1)} KiB`);
  }
  const fontsDir = path.join(ROOT, "Cemu", "bin", "resources", "sharedFonts");
  for (const fname of SHARED_FONTS) {
    const fp = path.join(fontsDir, fname);
    if (fs.existsSync(fp)) {
      const size = fs.statSync(fp).size;
      paths.push(fp);
      summaryLines.push(`- \`${fname}\` — ${(size / 1024 / 1024).toFixed(2)} MiB`);
    }
  }

  const headRes = spawnSync("git", ["-C", ROOT, "rev-parse", "--short", "HEAD"], { encoding: "utf8" });
  const commit = (headRes.stdout || "").trim() || "unknown";
  const notes = [
    `Prebuilt WebAssembly runtime artifacts for Cemu Web (Netlify deployment).`,
    ``,
    `Source commit: \`${commit}\``,
    ``,
    `### Included Runtime Files`,
    ...summaryLines,
  ].join("\n");

  const viewStatus = spawnSync("gh", ["release", "view", TAG, "-R", REPO], { stdio: "ignore" }).status;
  if (viewStatus !== 0) {
    console.log(`[publish_wasm_release] Creating GitHub Release ${REPO}@${TAG}...`);
    const st = run("gh", [
      "release", "create", TAG,
      ...paths,
      "-R", REPO,
      "--title", "Cemu Web Prebuilt Wasm Runtime",
      "--notes", notes,
    ]);
    if (st !== 0) process.exit(st);
  } else {
    console.log(`[publish_wasm_release] Updating GitHub Release ${REPO}@${TAG}...`);
    const st1 = run("gh", ["release", "upload", TAG, ...paths, "-R", REPO, "--clobber"]);
    if (st1 !== 0) process.exit(st1);
    const st2 = run("gh", ["release", "edit", TAG, "-R", REPO, "--notes", notes]);
    if (st2 !== 0) process.exit(st2);
  }

  console.log(`[publish_wasm_release] Done! Release assets live at:`);
  console.log(`  https://github.com/${REPO}/releases/tag/${TAG}`);
}

main();
