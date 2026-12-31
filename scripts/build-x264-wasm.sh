#!/bin/sh
# Builds patched x264 (third_party/x264-drh-mode.patch) as a WebAssembly static library
# (.tools/x264-drh-wasm/libx264.a) for the GamePad 640x480 camera H.264 encoder.
set -e
cd "$(dirname "$0")/.."

X=".tools/x264-drh-wasm"
if [ -f "$X/libx264.a" ] && [ -f "$X/x264.h" ]; then
  echo "[build:x264-wasm] $X/libx264.a already built"
  exit 0
fi

# Activate local portable emsdk if present
if [ -d ".tools/emsdk" ]; then
  export EMSDK="$PWD/.tools/emsdk"
  export PATH="$EMSDK/upstream/emscripten:$EMSDK/upstream/bin:$EMSDK/node/24.19.0_64bit/bin:$PWD/.tools/node/bin:$PWD/.tools/python/bin:$PATH"
  if [ -x "$EMSDK/python/3.13.3_64bit/bin/python3" ]; then
    export EMSDK_PYTHON="$EMSDK/python/3.13.3_64bit/bin/python3"
  fi
fi

mkdir -p "$X"
if [ ! -f "$X/configure" ]; then
  git -C "$X" init -q 2>/dev/null || true
  git -C "$X" fetch -q --depth 1 https://code.videolan.org/videolan/x264.git b35605ace3ddf7c1a5d67a2eb553f034aef41d55
  git -C "$X" checkout -q FETCH_HEAD
  git -C "$X" apply --ignore-whitespace "$PWD/third_party/x264-drh-mode.patch"
fi

JOBS="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 8)"
(
  cd "$X"
  emconfigure ./configure \
    --host=i686-gnu \
    --enable-static \
    --disable-cli \
    --disable-asm \
    --disable-opencl \
    --disable-thread \
    --disable-interlaced \
    --bit-depth=8 \
    --extra-cflags="-O3 -msimd128 -pthread"
  emmake make -j"$JOBS" libx264.a
)
ls -lh "$X/libx264.a"
