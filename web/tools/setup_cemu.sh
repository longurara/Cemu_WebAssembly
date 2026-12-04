#!/usr/bin/env bash
# Clone Cemu at the commit this port is based on and apply the web patch.
set -e
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
COMMIT=a2c58d6c5950b9aab2c6593baa23bab1ceb90aa9
if [ ! -d "$ROOT/Cemu/.git" ]; then
	git clone https://github.com/cemu-project/Cemu.git "$ROOT/Cemu"
fi
cd "$ROOT/Cemu"
git checkout "$COMMIT"
git submodule update --init dependencies/ZArchive dependencies/imgui
git apply --whitespace=nowarn "$ROOT/patches/cemu-web.patch"
echo "Cemu ready at $ROOT/Cemu (patched)"
