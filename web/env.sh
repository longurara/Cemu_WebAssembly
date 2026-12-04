# source this: sets up Emscripten in PATH (emsdk expected at <repo>/emsdk, override with EMSDK=...)
if [ -z "$EMSDK" ]; then
	EMSDK="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/emsdk"
fi
export EMSDK
NODE_DIR=$(ls -d "$EMSDK"/node/*/ 2>/dev/null | head -1)
export PATH="$EMSDK/upstream/emscripten:$EMSDK/upstream/bin:${NODE_DIR%/}:$PATH"
export EM_CONFIG="$EMSDK/.emscripten"
