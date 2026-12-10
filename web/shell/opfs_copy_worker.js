// Copies a File into OPFS with a FileSystemSyncAccessHandle, in bounded-size chunks.
// Used instead of main-thread createWritable(): Safari's createWritable implementation
// is missing or buffers large writes in memory and kills the tab on multi-GB game files.
// Message in:  { id, file, path: ["games", "wua", "Game.wua"] }
// Messages out: { id, type: "progress", bytes } | { id, type: "done" } | { id, type: "error", message, unsupported }
const CHUNK = 8 * 1024 * 1024;

self.onmessage = async (e) => {
  const { id, file, path } = e.data;
  let dir = null;
  let name = null;
  let handle = null;
  try {
    dir = await navigator.storage.getDirectory();
    for (const p of path.slice(0, -1)) dir = await dir.getDirectoryHandle(p, { create: true });
    name = path[path.length - 1];
    const fh = await dir.getFileHandle(name, { create: true });
    if (typeof fh.createSyncAccessHandle !== "function") {
      self.postMessage({ id, type: "error", message: "createSyncAccessHandle unsupported", unsupported: true });
      return;
    }
    handle = await fh.createSyncAccessHandle();
    handle.truncate(0);
    let offset = 0;
    let pending = 0;
    while (offset < file.size) {
      const end = Math.min(file.size, offset + CHUNK);
      const buf = new Uint8Array(await file.slice(offset, end).arrayBuffer());
      let written = 0;
      while (written < buf.byteLength) {
        const n = handle.write(written ? buf.subarray(written) : buf, { at: offset + written });
        if (!n) throw new Error("OPFS write returned 0 bytes (storage full?)");
        written += n;
      }
      offset = end;
      pending += buf.byteLength;
      if (pending >= 32 * 1024 * 1024 || offset === file.size) {
        self.postMessage({ id, type: "progress", bytes: pending });
        pending = 0;
      }
    }
    handle.flush();
    handle.close();
    handle = null;
    self.postMessage({ id, type: "done" });
  } catch (err) {
    try {
      handle?.close();
    } catch {}
    try {
      if (dir && name) await dir.removeEntry(name);
    } catch {}
    self.postMessage({ id, type: "error", message: String(err?.message || err) });
  }
};
