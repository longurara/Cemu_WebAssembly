#!/usr/bin/env node
/**
 * Cemu Web Node.js server + WebSocket TCP/UDP/DNS bridge.
 *
 * Serves web/shell at /, build-web at /build/, and optional --rom-dir at /rom/
 * with COOP/COEP/CORP headers required for SharedArrayBuffer (Wasm threads),
 * HTTP Range requests, and /rom/?list (files + empty leaf directories).
 *
 * Also exposes a zero-dependency RFC 6455 WebSocket bridge at /ws-net so the
 * browser Wasm build can make real DNS, TCP (HTTP/HTTPS/TLS), and UDP requests.
 */

import crypto from "node:crypto";
import dgram from "node:dgram";
import dns from "node:dns";
import fs from "node:fs";
import http from "node:http";
import net from "node:net";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const SHELL_DIR = path.resolve(__dirname, "shell");
const BUILD_DIR = path.resolve(__dirname, "..", "build-web");
const CEMU_BIN_DIR = path.resolve(__dirname, "..", "Cemu", "bin");
const DEFAULT_PROFILES_DIR = path.join(CEMU_BIN_DIR, "gameProfiles", "default");
const SHARED_FONTS_DIR = path.join(CEMU_BIN_DIR, "resources", "sharedFonts");

// ---------- CLI args ----------

function parseArgs(argv) {
  const opts = {
    port: Number(process.env.PORT || 8080),
    host: "127.0.0.1",
    romDir: null,
    enableNet: true,
    netLog: false,
  };
  for (let i = 2; i < argv.length; i++) {
    const a = argv[i];
    if (a === "--port" && i + 1 < argv.length) opts.port = Number(argv[++i]);
    else if (a === "--host" && i + 1 < argv.length) opts.host = argv[++i];
    else if (a === "--rom-dir" && i + 1 < argv.length) opts.romDir = path.resolve(argv[++i]);
    else if (a === "--no-net") opts.enableNet = false;
    else if (a === "--net-log") opts.netLog = true;
    else if (a === "-h" || a === "--help") {
      console.log(
        "Usage: node web/serve.mjs [--port 8080] [--host 127.0.0.1] [--rom-dir <path>] [--no-net] [--net-log]"
      );
      process.exit(0);
    }
  }
  return opts;
}

const OPTS = parseArgs(process.argv);

// ---------- HTTP static + Range + /rom/?list ----------

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".htm": "text/html; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
  ".mjs": "text/javascript; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".wasm": "application/wasm",
  ".json": "application/json; charset=utf-8",
  ".svg": "image/svg+xml",
  ".png": "image/png",
  ".jpg": "image/jpeg",
  ".jpeg": "image/jpeg",
  ".ico": "image/x-icon",
  ".xml": "application/xml; charset=utf-8",
  ".txt": "text/plain; charset=utf-8",
  ".ini": "text/plain; charset=utf-8",
  ".ttf": "font/ttf",
  ".zip": "application/zip",
};

function commonHeaders(extra = {}) {
  return {
    "Cross-Origin-Opener-Policy": "same-origin",
    "Cross-Origin-Embedder-Policy": "require-corp",
    "Cross-Origin-Resource-Policy": "same-origin",
    "Cache-Control": "no-store",
    ...extra,
  };
}

function safeResolve(baseDir, relUrlPath) {
  const parts = relUrlPath
    .split("/")
    .filter((p) => p !== "" && p !== "." && p !== "..");
  const resolved = path.resolve(baseDir, ...parts);
  if (resolved !== baseDir && !resolved.startsWith(baseDir + path.sep)) {
    return null;
  }
  return resolved;
}

function translateUrlPath(rawPathname) {
  let pathname;
  try {
    pathname = decodeURIComponent(rawPathname);
  } catch {
    return null;
  }
  if (pathname.startsWith("/build/")) {
    return safeResolve(BUILD_DIR, pathname.slice("/build/".length));
  }
  if (pathname.startsWith("/assets/sharedFonts/")) {
    return safeResolve(SHARED_FONTS_DIR, pathname.slice("/assets/sharedFonts/".length));
  }
  if (pathname.startsWith("/rom/") && OPTS.romDir) {
    return safeResolve(OPTS.romDir, pathname.slice("/rom/".length));
  }
  const rel = pathname === "/" ? "index.html" : pathname.replace(/^\/+/, "");
  return safeResolve(SHELL_DIR, rel);
}

function sendRomListing(res) {
  const files = [];
  const dirs = [];
  if (OPTS.romDir && fs.existsSync(OPTS.romDir)) {
    const walk = (dir) => {
      let entries;
      try {
        entries = fs.readdirSync(dir, { withFileTypes: true });
      } catch {
        return;
      }
      if (entries.length === 0 && dir !== OPTS.romDir) {
        dirs.push(path.relative(OPTS.romDir, dir).split(path.sep).join("/"));
        return;
      }
      let hasChild = false;
      for (const ent of entries) {
        const full = path.join(dir, ent.name);
        if (ent.isDirectory()) {
          hasChild = true;
          walk(full);
        } else if (ent.isFile()) {
          hasChild = true;
          try {
            const st = fs.statSync(full);
            files.push({
              path: path.relative(OPTS.romDir, full).split(path.sep).join("/"),
              size: st.size,
            });
          } catch {
            // skip unreadable files
          }
        }
      }
      if (!hasChild && dir !== OPTS.romDir) {
        dirs.push(path.relative(OPTS.romDir, dir).split(path.sep).join("/"));
      }
    };
    walk(OPTS.romDir);
  }
  const body = Buffer.from(
    JSON.stringify({
      name: OPTS.romDir ? path.basename(OPTS.romDir) : "",
      files,
      dirs,
    }),
    "utf8"
  );
  res.writeHead(
    200,
    commonHeaders({
      "Content-Type": "application/json; charset=utf-8",
      "Content-Length": body.length,
    })
  );
  res.end(body);
}

let cachedCommunityPacks = null;
let cachedCommunityPacksAt = 0;

async function fetchCommunityGraphicPacks() {
  if (cachedCommunityPacks && Date.now() - cachedCommunityPacksAt < 3600_000) {
    return cachedCommunityPacks;
  }
  const relRes = await fetch("https://api.github.com/repos/cemu-project/cemu_graphic_packs/releases/latest", {
    headers: { Accept: "application/vnd.github+json", "User-Agent": "cemu-web-dev-server" },
  });
  if (!relRes.ok) throw new Error(`GitHub API HTTP ${relRes.status}`);
  const rel = await relRes.json();
  const asset = (rel.assets || []).find((a) => /\.zip$/i.test(a.name));
  if (!asset?.browser_download_url) throw new Error("No ZIP asset in release");
  const zipRes = await fetch(asset.browser_download_url, {
    redirect: "follow",
    headers: { "User-Agent": "cemu-web-dev-server" },
  });
  if (!zipRes.ok) throw new Error(`Download HTTP ${zipRes.status}`);
  const buf = Buffer.from(await zipRes.arrayBuffer());
  cachedCommunityPacks = {
    meta: { tag: rel.tag_name || "", name: asset.name, size: buf.length, url: "/api/graphic-packs-latest.zip" },
    buf,
  };
  cachedCommunityPacksAt = Date.now();
  return cachedCommunityPacks;
}

let cachedDefaultProfilesBuf = null;
function getDefaultGameProfilesBuf() {
  if (cachedDefaultProfilesBuf) return cachedDefaultProfilesBuf;
  const files = {};
  try {
    if (fs.existsSync(DEFAULT_PROFILES_DIR)) {
      for (const ent of fs.readdirSync(DEFAULT_PROFILES_DIR, { withFileTypes: true })) {
        if (ent.isFile() && ent.name.toLowerCase().endsWith(".ini")) {
          files[ent.name] = fs.readFileSync(path.join(DEFAULT_PROFILES_DIR, ent.name), "utf8");
        }
      }
    }
  } catch {}
  cachedDefaultProfilesBuf = Buffer.from(
    JSON.stringify({ version: "cemu-2.6", count: Object.keys(files).length, files }),
    "utf8"
  );
  return cachedDefaultProfilesBuf;
}

function handleHttp(req, res) {
  if (req.method !== "GET" && req.method !== "HEAD") {
    res.writeHead(405, commonHeaders());
    res.end();
    return;
  }

  let u;
  try {
    u = new URL(req.url || "/", `http://${req.headers.host || "localhost"}`);
  } catch {
    res.writeHead(400, commonHeaders());
    res.end();
    return;
  }

  if (u.pathname === "/rom/" && u.search === "?list") {
    return sendRomListing(res);
  }
  if (u.pathname === "/assets/default-game-profiles.json") {
    const body = getDefaultGameProfilesBuf();
    res.writeHead(200, commonHeaders({ "Content-Type": "application/json; charset=utf-8", "Content-Length": body.length }));
    res.end(req.method === "HEAD" ? undefined : body);
    return;
  }
  if (u.pathname === "/api/graphic-packs-latest.json" || u.pathname === "/api/graphic-packs-latest.zip") {
    const wantZip = u.pathname.endsWith(".zip");
    fetchCommunityGraphicPacks()
      .then(({ meta, buf }) => {
        if (wantZip) {
          res.writeHead(200, commonHeaders({ "Content-Type": "application/zip", "Content-Length": buf.length }));
          res.end(req.method === "HEAD" ? undefined : buf);
        } else {
          const body = Buffer.from(JSON.stringify(meta), "utf8");
          res.writeHead(200, commonHeaders({ "Content-Type": "application/json; charset=utf-8", "Content-Length": body.length }));
          res.end(req.method === "HEAD" ? undefined : body);
        }
      })
      .catch((err) => {
        res.writeHead(502, commonHeaders({ "Content-Type": "text/plain; charset=utf-8" }));
        res.end(`Failed to fetch community graphic packs: ${err.message}`);
      });
    return;
  }

  let filePath = translateUrlPath(u.pathname);
  if (!filePath) {
    res.writeHead(404, commonHeaders());
    res.end("Not found");
    return;
  }

  let stat;
  try {
    stat = fs.statSync(filePath);
    if (stat.isDirectory()) {
      filePath = path.join(filePath, "index.html");
      stat = fs.statSync(filePath);
    }
  } catch {
    res.writeHead(404, commonHeaders());
    res.end("Not found");
    return;
  }

  const size = stat.size;
  const ext = path.extname(filePath).toLowerCase();
  const contentType = MIME[ext] || "application/octet-stream";

  const rangeHeader = req.headers.range;
  if (rangeHeader && rangeHeader.startsWith("bytes=")) {
    const spec = rangeHeader.slice("bytes=".length).split(",")[0].trim();
    const [a, b] = spec.split("-");
    let start, end;
    if (a === "" && b !== "") {
      const suffix = Number(b);
      start = Math.max(0, size - suffix);
      end = size - 1;
    } else {
      start = a ? Number(a) : 0;
      end = b ? Number(b) : size - 1;
    }
    if (
      !Number.isFinite(start) ||
      !Number.isFinite(end) ||
      start < 0 ||
      start >= size ||
      end < start
    ) {
      res.writeHead(
        416,
        commonHeaders({ "Content-Range": `bytes */${size}` })
      );
      res.end();
      return;
    }
    if (end >= size) end = size - 1;
    const len = end - start + 1;
    res.writeHead(
      206,
      commonHeaders({
        "Content-Type": "application/octet-stream",
        "Accept-Ranges": "bytes",
        "Content-Range": `bytes ${start}-${end}/${size}`,
        "Content-Length": len,
      })
    );
    if (req.method === "HEAD") {
      res.end();
      return;
    }
    const stream = fs.createReadStream(filePath, { start, end });
    stream.on("error", () => {
      if (!res.headersSent) res.writeHead(500, commonHeaders());
      res.destroy();
    });
    stream.pipe(res);
    return;
  }

  res.writeHead(
    200,
    commonHeaders({
      "Content-Type": contentType,
      "Accept-Ranges": "bytes",
      "Content-Length": size,
    })
  );
  if (req.method === "HEAD") {
    res.end();
    return;
  }
  const stream = fs.createReadStream(filePath);
  stream.on("error", () => {
    if (!res.headersSent) res.writeHead(500, commonHeaders());
    res.destroy();
  });
  stream.pipe(res);
}

// ---------- Zero-dependency RFC 6455 WebSocket implementation ----------

const WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

class WsConnection {
  constructor(socket, head) {
    this.socket = socket;
    this.closed = false;
    this.buf = Buffer.alloc(0);
    this.fragOpcode = 0;
    this.fragChunks = [];
    this.onMessage = null;
    this.onClose = null;

    socket.setNoDelay(true);
    socket.on("data", (chunk) => this._onData(chunk));
    socket.on("close", () => this._closeInternal());
    socket.on("error", () => this._closeInternal());

    if (head && head.length > 0) {
      this._onData(head);
    }
  }

  _closeInternal() {
    if (this.closed) return;
    this.closed = true;
    if (this.onClose) this.onClose();
  }

  sendFrame(opcode, payload) {
    if (this.closed || this.socket.destroyed) return;
    const len = payload.length;
    let header;
    if (len < 126) {
      header = Buffer.allocUnsafe(2);
      header[0] = 0x80 | opcode;
      header[1] = len;
    } else if (len < 65536) {
      header = Buffer.allocUnsafe(4);
      header[0] = 0x80 | opcode;
      header[1] = 126;
      header.writeUInt16BE(len, 2);
    } else {
      header = Buffer.allocUnsafe(10);
      header[0] = 0x80 | opcode;
      header[1] = 127;
      header.writeBigUInt64BE(BigInt(len), 2);
    }
    try {
      this.socket.write(header);
      if (len > 0) this.socket.write(payload);
    } catch {
      this._closeInternal();
    }
  }

  sendBinary(payload) {
    this.sendFrame(0x2, payload);
  }

  close(code = 1000) {
    if (this.closed) return;
    const p = Buffer.allocUnsafe(2);
    p.writeUInt16BE(code, 0);
    this.sendFrame(0x8, p);
    try {
      this.socket.end();
    } catch {}
    this._closeInternal();
  }

  _onData(chunk) {
    this.buf = this.buf.length ? Buffer.concat([this.buf, chunk]) : chunk;
    while (this.buf.length >= 2) {
      const b0 = this.buf[0];
      const b1 = this.buf[1];
      const fin = (b0 & 0x80) !== 0;
      const opcode = b0 & 0x0f;
      const masked = (b1 & 0x80) !== 0;
      let payloadLen = b1 & 0x7f;
      let offset = 2;

      if (payloadLen === 126) {
        if (this.buf.length < offset + 2) return;
        payloadLen = this.buf.readUInt16BE(offset);
        offset += 2;
      } else if (payloadLen === 127) {
        if (this.buf.length < offset + 8) return;
        const big = this.buf.readBigUInt64BE(offset);
        if (big > 64n * 1024n * 1024n) {
          this.close(1009);
          return;
        }
        payloadLen = Number(big);
        offset += 8;
      }

      const maskLen = masked ? 4 : 0;
      if (this.buf.length < offset + maskLen + payloadLen) return;

      let payload;
      if (masked) {
        const mask = this.buf.subarray(offset, offset + 4);
        offset += 4;
        payload = Buffer.allocUnsafe(payloadLen);
        for (let i = 0; i < payloadLen; i++) {
          payload[i] = this.buf[offset + i] ^ mask[i & 3];
        }
      } else {
        payload = Buffer.from(this.buf.subarray(offset, offset + payloadLen));
      }
      this.buf = this.buf.subarray(offset + payloadLen);

      if (opcode === 0x8) {
        // Close
        this.close(1000);
        return;
      }
      if (opcode === 0x9) {
        // Ping -> Pong
        this.sendFrame(0xA, payload);
        continue;
      }
      if (opcode === 0xA) {
        // Pong
        continue;
      }

      if (opcode !== 0x0) {
        if (fin) {
          if (this.onMessage) this.onMessage(payload, opcode);
        } else {
          this.fragOpcode = opcode;
          this.fragChunks = [payload];
        }
      } else if (this.fragChunks.length > 0) {
        this.fragChunks.push(payload);
        if (fin) {
          const full = Buffer.concat(this.fragChunks);
          const op = this.fragOpcode;
          this.fragChunks = [];
          this.fragOpcode = 0;
          if (this.onMessage) this.onMessage(full, op);
        }
      }
    }
  }
}

// ---------- Multiplexed TCP / UDP / DNS Bridge over WebSocket ----------
// Matches protocol constants in web/src/platform/WebNet.cpp

const MSG_DNS_REQ = 0x01;
const MSG_TCP_OPEN = 0x02;
const MSG_UDP_OPEN = 0x03;
const MSG_TCP_SEND = 0x04;
const MSG_UDP_SEND = 0x05;
const MSG_SOCK_CLOSE = 0x06;
const MSG_SOCK_SHUTDOWN = 0x07;
const MSG_TCP_LISTEN = 0x08;
const MSG_SOCK_OPT = 0x09;

const MSG_DNS_RESP = 0x81;
const MSG_OPEN_RESP = 0x82;
const MSG_TCP_DATA = 0x84;
const MSG_UDP_DATA = 0x85;
const MSG_SOCK_EOF = 0x86;
const MSG_TCP_ACCEPT = 0x88;

// Linux/Emscripten musl errno constants
const ERRNO_MAP = {
  EACCES: 13,
  EADDRINUSE: 98,
  EADDRNOTAVAIL: 99,
  ECONNABORTED: 103,
  ECONNREFUSED: 111,
  ECONNRESET: 104,
  EHOSTUNREACH: 113,
  EINVAL: 22,
  ENETUNREACH: 101,
  ENOTFOUND: 113,
  EPIPE: 32,
  ETIMEDOUT: 110,
};

function mapErrno(err) {
  if (!err) return 0;
  return ERRNO_MAP[err.code] || 104; // fallback ECONNRESET
}

function ipBytesToStr(buf, off) {
  return `${buf[off]}.${buf[off + 1]}.${buf[off + 2]}.${buf[off + 3]}`;
}

function writeIpv4(buf, off, ipStr) {
  if (typeof ipStr === "string") {
    const clean = ipStr.startsWith("::ffff:") ? ipStr.slice(7) : ipStr;
    const parts = clean.split(".");
    if (parts.length === 4) {
      for (let i = 0; i < 4; i++) buf[off + i] = Number(parts[i]) & 0xff;
      return;
    }
  }
  buf[off] = 0;
  buf[off + 1] = 0;
  buf[off + 2] = 0;
  buf[off + 3] = 0;
}

function attachNetBridge(ws) {
  const entries = new Map(); // sockId -> { kind: 'tcp'|'udp'|'listen', handle, opened, eofSent }
  let nextAcceptedId = 0x80000001;

  const logNet = (...args) => {
    if (OPTS.netLog) console.log("[ws-net]", ...args);
  };

  const sendOpenResp = (sockId, errCode, localIp, localPort) => {
    const out = Buffer.allocUnsafe(15);
    out[0] = MSG_OPEN_RESP;
    out.writeUInt32LE(sockId >>> 0, 1);
    out.writeInt32LE(errCode | 0, 5);
    writeIpv4(out, 9, localIp);
    out.writeUInt16LE(localPort & 0xffff, 13);
    ws.sendBinary(out);
  };

  const sendEof = (sockId, errCode) => {
    const ent = entries.get(sockId);
    if (ent) {
      if (ent.eofSent) return;
      ent.eofSent = true;
    }
    const out = Buffer.allocUnsafe(9);
    out[0] = MSG_SOCK_EOF;
    out.writeUInt32LE(sockId >>> 0, 1);
    out.writeInt32LE(errCode | 0, 5);
    ws.sendBinary(out);
  };

  const sendTcpData = (sockId, chunk) => {
    const MAX_CHUNK = 60 * 1024;
    for (let off = 0; off < chunk.length; off += MAX_CHUNK) {
      const slice = chunk.subarray(off, Math.min(chunk.length, off + MAX_CHUNK));
      const out = Buffer.allocUnsafe(5 + slice.length);
      out[0] = MSG_TCP_DATA;
      out.writeUInt32LE(sockId >>> 0, 1);
      slice.copy(out, 5);
      ws.sendBinary(out);
    }
  };

  const closeEntry = (sockId) => {
    const ent = entries.get(sockId);
    if (!ent) return;
    entries.delete(sockId);
    try {
      if (ent.kind === "tcp") ent.handle.destroy();
      else if (ent.kind === "udp") ent.handle.close();
      else if (ent.kind === "listen") ent.handle.close();
    } catch {}
  };

  ws.onClose = () => {
    logNet(`client disconnected, closing ${entries.size} socket(s)`);
    for (const sockId of [...entries.keys()]) {
      closeEntry(sockId);
    }
  };

  ws.onMessage = (msg) => {
    if (!msg || msg.length < 1) return;
    const type = msg[0];

    switch (type) {
      case MSG_DNS_REQ: {
        if (msg.length < 7) return;
        const reqId = msg.readUInt32LE(1);
        const hostLen = msg.readUInt16LE(5);
        if (msg.length < 7 + hostLen) return;
        const host = msg.subarray(7, 7 + hostLen).toString("utf8");
        logNet(`DNS ${host} (req=${reqId})`);
        dns.lookup(host, { family: 4, all: true }, (err, addrs) => {
          if (ws.closed) return;
          if (err || !addrs || addrs.length === 0) {
            logNet(`DNS ${host} -> FAIL (${err ? err.code : "empty"})`);
            const out = Buffer.allocUnsafe(11);
            out[0] = MSG_DNS_RESP;
            out.writeUInt32LE(reqId >>> 0, 1);
            out.writeInt32LE(mapErrno(err || { code: "ENOTFOUND" }), 5);
            out.writeUInt16LE(0, 9);
            ws.sendBinary(out);
            return;
          }
          const ips = addrs.slice(0, 16);
          logNet(`DNS ${host} -> ${ips.map((a) => a.address).join(", ")}`);
          const out = Buffer.allocUnsafe(11 + ips.length * 4);
          out[0] = MSG_DNS_RESP;
          out.writeUInt32LE(reqId >>> 0, 1);
          out.writeInt32LE(0, 5);
          out.writeUInt16LE(ips.length, 9);
          for (let i = 0; i < ips.length; i++) {
            writeIpv4(out, 11 + i * 4, ips[i].address);
          }
          ws.sendBinary(out);
        });
        break;
      }

      case MSG_TCP_OPEN: {
        if (msg.length < 11) return;
        const sockId = msg.readUInt32LE(1);
        const ipStr = ipBytesToStr(msg, 5);
        const port = msg.readUInt16LE(9);
        closeEntry(sockId);
        logNet(`TCP_OPEN #${sockId} -> ${ipStr}:${port}`);

        const sock = net.createConnection({ host: ipStr, port });
        const ent = { kind: "tcp", handle: sock, opened: false, eofSent: false };
        entries.set(sockId, ent);

        sock.on("connect", () => {
          if (entries.get(sockId) !== ent) return;
          ent.opened = true;
          sock.setNoDelay(true);
          logNet(`TCP_OPEN #${sockId} connected (${sock.localAddress}:${sock.localPort})`);
          sendOpenResp(sockId, 0, sock.localAddress || "0.0.0.0", sock.localPort || 0);
        });

        sock.on("data", (chunk) => {
          if (entries.get(sockId) !== ent) return;
          sendTcpData(sockId, chunk);
        });

        sock.on("end", () => {
          if (entries.get(sockId) !== ent) return;
          sendEof(sockId, 0);
        });

        sock.on("error", (err) => {
          if (entries.get(sockId) !== ent) return;
          const code = mapErrno(err);
          logNet(`TCP #${sockId} error ${err.code || err.message} (errno=${code})`);
          if (!ent.opened) {
            ent.opened = true;
            entries.delete(sockId);
            sendOpenResp(sockId, code, "0.0.0.0", 0);
          } else {
            sendEof(sockId, code);
          }
        });

        sock.on("close", () => {
          if (entries.get(sockId) !== ent) return;
          if (!ent.opened) {
            ent.opened = true;
            entries.delete(sockId);
            sendOpenResp(sockId, 104, "0.0.0.0", 0);
          } else {
            sendEof(sockId, 0);
          }
        });
        break;
      }

      case MSG_UDP_OPEN: {
        if (msg.length < 11) return;
        const sockId = msg.readUInt32LE(1);
        const ipStr = ipBytesToStr(msg, 5);
        const bindPort = msg.readUInt16LE(9);
        closeEntry(sockId);
        logNet(`UDP_OPEN #${sockId} bind ${ipStr}:${bindPort}`);

        const sock = dgram.createSocket("udp4");
        const ent = { kind: "udp", handle: sock, opened: false, eofSent: false };
        entries.set(sockId, ent);

        sock.on("listening", () => {
          if (entries.get(sockId) !== ent) return;
          ent.opened = true;
          const a = sock.address();
          logNet(`UDP_OPEN #${sockId} listening on ${a.address}:${a.port}`);
          sendOpenResp(sockId, 0, a.address, a.port);
        });

        sock.on("message", (dmsg, rinfo) => {
          if (entries.get(sockId) !== ent) return;
          const out = Buffer.allocUnsafe(11 + dmsg.length);
          out[0] = MSG_UDP_DATA;
          out.writeUInt32LE(sockId >>> 0, 1);
          writeIpv4(out, 5, rinfo.address);
          out.writeUInt16LE(rinfo.port & 0xffff, 9);
          dmsg.copy(out, 11);
          ws.sendBinary(out);
        });

        sock.on("error", (err) => {
          if (entries.get(sockId) !== ent) return;
          const code = mapErrno(err);
          logNet(`UDP #${sockId} error ${err.code || err.message}`);
          if (!ent.opened) {
            ent.opened = true;
            entries.delete(sockId);
            try { sock.close(); } catch {}
            sendOpenResp(sockId, code, "0.0.0.0", 0);
          } else {
            sendEof(sockId, code);
          }
        });

        try {
          if (ipStr === "0.0.0.0") sock.bind(bindPort);
          else sock.bind(bindPort, ipStr);
        } catch (err) {
          entries.delete(sockId);
          sendOpenResp(sockId, mapErrno(err), "0.0.0.0", 0);
        }
        break;
      }

      case MSG_TCP_SEND: {
        if (msg.length < 5) return;
        const sockId = msg.readUInt32LE(1);
        const ent = entries.get(sockId);
        if (!ent || ent.kind !== "tcp" || ent.handle.destroyed) return;
        const payload = msg.subarray(5);
        if (payload.length > 0) {
          try {
            ent.handle.write(payload);
          } catch {}
        }
        break;
      }

      case MSG_UDP_SEND: {
        if (msg.length < 11) return;
        const sockId = msg.readUInt32LE(1);
        const ent = entries.get(sockId);
        if (!ent || ent.kind !== "udp") return;
        const ipStr = ipBytesToStr(msg, 5);
        const port = msg.readUInt16LE(9);
        const payload = msg.subarray(11);
        try {
          ent.handle.send(payload, port, ipStr);
        } catch {}
        break;
      }

      case MSG_SOCK_CLOSE: {
        if (msg.length < 5) return;
        const sockId = msg.readUInt32LE(1);
        logNet(`CLOSE #${sockId}`);
        closeEntry(sockId);
        break;
      }

      case MSG_SOCK_SHUTDOWN: {
        if (msg.length < 6) return;
        const sockId = msg.readUInt32LE(1);
        const how = msg[5];
        const ent = entries.get(sockId);
        if (ent && ent.kind === "tcp" && (how === 1 || how === 2)) {
          try { ent.handle.end(); } catch {}
        }
        break;
      }

      case MSG_TCP_LISTEN: {
        if (msg.length < 13) return;
        const sockId = msg.readUInt32LE(1);
        const ipStr = ipBytesToStr(msg, 5);
        const port = msg.readUInt16LE(9);
        const backlog = msg.readUInt16LE(11) || 16;
        closeEntry(sockId);
        logNet(`TCP_LISTEN #${sockId} ${ipStr}:${port}`);

        const srv = net.createServer((clientSock) => {
          const newId = nextAcceptedId++;
          if (nextAcceptedId > 0xfffffffe) nextAcceptedId = 0x80000001;
          const cent = { kind: "tcp", handle: clientSock, opened: true, eofSent: false };
          entries.set(newId, cent);
          clientSock.setNoDelay(true);

          const out = Buffer.allocUnsafe(15);
          out[0] = MSG_TCP_ACCEPT;
          out.writeUInt32LE(sockId >>> 0, 1);
          out.writeUInt32LE(newId >>> 0, 5);
          writeIpv4(out, 9, clientSock.remoteAddress || "127.0.0.1");
          out.writeUInt16LE((clientSock.remotePort || 0) & 0xffff, 13);
          ws.sendBinary(out);

          clientSock.on("data", (chunk) => {
            if (entries.get(newId) !== cent) return;
            sendTcpData(newId, chunk);
          });
          clientSock.on("end", () => {
            if (entries.get(newId) !== cent) return;
            sendEof(newId, 0);
          });
          clientSock.on("error", (err) => {
            if (entries.get(newId) !== cent) return;
            sendEof(newId, mapErrno(err));
          });
          clientSock.on("close", () => {
            if (entries.get(newId) !== cent) return;
            sendEof(newId, 0);
          });
        });

        const ent = { kind: "listen", handle: srv, opened: false, eofSent: false };
        entries.set(sockId, ent);

        srv.on("listening", () => {
          if (entries.get(sockId) !== ent) return;
          ent.opened = true;
          const a = srv.address();
          sendOpenResp(sockId, 0, a.address, a.port);
        });
        srv.on("error", (err) => {
          if (entries.get(sockId) !== ent) return;
          const code = mapErrno(err);
          if (!ent.opened) {
            ent.opened = true;
            entries.delete(sockId);
            sendOpenResp(sockId, code, "0.0.0.0", 0);
          } else {
            sendEof(sockId, code);
          }
        });
        srv.listen({ host: ipStr === "0.0.0.0" ? "0.0.0.0" : ipStr, port, backlog });
        break;
      }

      case MSG_SOCK_OPT: {
        if (msg.length < 10) return;
        const sockId = msg.readUInt32LE(1);
        const opt = msg[5];
        const val = msg.readUInt32LE(6);
        const ent = entries.get(sockId);
        if (ent && ent.kind === "tcp" && !ent.handle.destroyed) {
          try {
            if (opt === 1) ent.handle.setNoDelay(val !== 0);
            else if (opt === 2) ent.handle.setKeepAlive(val !== 0);
          } catch {}
        }
        break;
      }
    }
  };
}

// ---------- Server startup ----------

const server = http.createServer(handleHttp);

server.on("upgrade", (req, socket, head) => {
  let pathname = "/";
  try {
    pathname = new URL(req.url || "/", "http://localhost").pathname;
  } catch {}

  if (!OPTS.enableNet || pathname !== "/ws-net") {
    socket.write("HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\n");
    socket.destroy();
    return;
  }

  const key = req.headers["sec-websocket-key"];
  if (!key) {
    socket.write("HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n");
    socket.destroy();
    return;
  }

  const accept = crypto
    .createHash("sha1")
    .update(key + WS_GUID)
    .digest("base64");

  socket.write(
    "HTTP/1.1 101 Switching Protocols\r\n" +
      "Upgrade: websocket\r\n" +
      "Connection: Upgrade\r\n" +
      `Sec-WebSocket-Accept: ${accept}\r\n` +
      "\r\n"
  );

  const ws = new WsConnection(socket, head);
  attachNetBridge(ws);
});

server.listen(OPTS.port, OPTS.host, () => {
  console.log(
    `Cemu Web Node.js server on http://${OPTS.host === "0.0.0.0" ? "localhost" : OPTS.host}:${OPTS.port}/  rom-dir=${OPTS.romDir || "none"}  ws-net=${OPTS.enableNet ? "on" : "off"}`
  );
});
