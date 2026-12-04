// Translate dumped Cemu GLSL shaders to WGSL with the naga shim and report failures by error message.
import fs from "node:fs";
import path from "node:path";
const [wasmPath, dir, outDir] = process.argv.slice(2);
const { instance } = await WebAssembly.instantiate(fs.readFileSync(wasmPath), {});
const e = instance.exports;
const enc = new TextEncoder(), dec = new TextDecoder();
function translate(src, stage) {
  const b = enc.encode(src);
  const p = e.shim_alloc(b.length);
  new Uint8Array(e.memory.buffer, p, b.length).set(b);
  const rc = e.shim_translate(p, b.length, stage);
  e.shim_free(p, b.length);
  const out = dec.decode(new Uint8Array(e.memory.buffer, e.shim_result_ptr(), e.shim_result_len()));
  return { ok: rc === 0, out };
}
const files = fs.readdirSync(dir).filter((f) => f.endsWith(".glsl"));
let ok = 0;
const errs = new Map();
if (outDir) fs.mkdirSync(outDir, { recursive: true });
for (const f of files) {
  const stage = f.includes(".vs.") ? 0 : f.includes(".ps.") ? 1 : 2;
  const src = fs.readFileSync(path.join(dir, f), "utf8");
  let r;
  try { r = translate(src, stage); } catch (ex) { r = { ok: false, out: "trap: " + ex.message }; }
  if (r.ok) { ok++; if (outDir) fs.writeFileSync(path.join(outDir, f.replace(".glsl", ".wgsl")), r.out); }
  else {
    const key = r.out.split("\n").find((l) => l.trim()) || "?";
    const k = key.replace(/[0-9a-f]{8,}/g, "#").slice(0, 160);
    if (!errs.has(k)) errs.set(k, { n: 0, file: f, full: r.out.slice(0, 600) });
    errs.get(k).n++;
  }
}
console.log(`ok ${ok}/${files.length}`);
for (const [k, v] of [...errs].sort((a, b) => b[1].n - a[1].n).slice(0, 15)) console.log(`\n[${v.n}] ${k}\n  e.g. ${v.file}\n${v.full}`);
