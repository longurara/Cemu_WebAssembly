#!/usr/bin/env python3
"""Dev server for Cemu Web.

Serves web/shell at / and the build output at /build/ with the COOP/COEP headers needed for
SharedArrayBuffer (wasm threads).

Optional (development only): --rom-dir exposes a local folder read-only at /rom/ so the page can
import a game without the folder picker. Listing: GET /rom/?list -> JSON [{path,size}].
Binds to 127.0.0.1 only.
"""
import argparse
import json
import os
import posixpath
import urllib.parse
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

ROOT = os.path.dirname(os.path.abspath(__file__))
SHELL_DIR = os.path.join(ROOT, "shell")
BUILD_DIR = os.path.join(os.path.dirname(ROOT), "build-web")
ROM_DIR = None


class Handler(SimpleHTTPRequestHandler):
    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def translate_path(self, path):
        path = urllib.parse.urlsplit(path).path
        path = urllib.parse.unquote(path)
        if path.startswith("/build/"):
            base, rel = BUILD_DIR, path[len("/build/"):]
        elif path.startswith("/rom/") and ROM_DIR:
            base, rel = ROM_DIR, path[len("/rom/"):]
        else:
            base, rel = SHELL_DIR, path.lstrip("/")
        parts = [p for p in posixpath.normpath(rel).split("/") if p not in ("", ".", "..")]
        return os.path.join(base, *parts)

    def do_GET(self):
        u = urllib.parse.urlsplit(self.path)
        if u.path == "/rom/" and u.query == "list":
            return self.send_rom_listing()
        rng = self.headers.get("Range")
        if rng and rng.startswith("bytes="):
            return self.send_range(rng)
        return super().do_GET()

    def send_range(self, rng):
        path = self.translate_path(self.path)
        if not os.path.isfile(path):
            return self.send_error(404)
        size = os.path.getsize(path)
        a, _, b = rng[len("bytes="):].partition("-")
        start = int(a) if a else 0
        end = min(int(b), size - 1) if b else size - 1
        if start >= size or start > end:
            self.send_response(416)
            self.send_header("Content-Range", f"bytes */{size}")
            self.end_headers()
            return
        length = end - start + 1
        self.send_response(206)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
        self.send_header("Content-Length", str(length))
        self.end_headers()
        with open(path, "rb") as f:
            f.seek(start)
            remaining = length
            while remaining > 0:
                chunk = f.read(min(remaining, 1 << 20))
                if not chunk:
                    break
                self.wfile.write(chunk)
                remaining -= len(chunk)

    def send_rom_listing(self):
        out = []
        dirs = []
        if ROM_DIR:
            for dirpath, subdirs, files in os.walk(ROM_DIR):
                if not subdirs and not files and dirpath != ROM_DIR:
                    dirs.append(os.path.relpath(dirpath, ROM_DIR).replace(os.sep, "/"))
                for f in files:
                    full = os.path.join(dirpath, f)
                    rel = os.path.relpath(full, ROM_DIR).replace(os.sep, "/")
                    out.append({"path": rel, "size": os.path.getsize(full)})
        body = json.dumps({"name": os.path.basename(ROM_DIR or ""), "files": out, "dirs": dirs}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def main():
    global ROM_DIR
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--rom-dir", default=None)
    a = ap.parse_args()
    ROM_DIR = os.path.abspath(a.rom_dir) if a.rom_dir else None
    Handler.extensions_map.update({".wasm": "application/wasm", ".js": "text/javascript"})
    srv = ThreadingHTTPServer(("127.0.0.1", a.port), Handler)
    print(f"Cemu Web dev server on http://localhost:{a.port}/  rom-dir={ROM_DIR}")
    srv.serve_forever()


if __name__ == "__main__":
    main()
