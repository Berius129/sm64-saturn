#!/bin/bash
# Builds SDL2 + Mednafen into emu/local (user space, no admin needed).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"; SRC="$ROOT/src"; PREFIX="$ROOT/local"
JOBS=$(sysctl -n hw.ncpu)
export PATH="$PREFIX/bin:$PATH" PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig"
cd "$SRC"; for f in *.tar.*; do d="${f%.tar.*}"; [ -d "$d" ] || tar xf "$f"; done
echo "== SDL2"; cd "$SRC/SDL2-2.30.9" && ./configure --prefix="$PREFIX" --disable-static && make -j$JOBS && make install
echo "== mednafen"; cd "$SRC/mednafen" && ./configure --prefix="$PREFIX" --with-sdl-prefix="$PREFIX" --enable-ss --disable-alsa --disable-jack --without-libflac \
  --disable-apple2 --disable-gb --disable-gba --disable-lynx --disable-md --disable-nes --disable-ngp --disable-pce --disable-pce-fast \
  --disable-pcfx --disable-psx --disable-sms --disable-snes --disable-snes-faust --disable-vb --disable-wswan
make -j$JOBS && make install
echo "== DONE"; ls -la "$PREFIX/bin/mednafen"
