#!/bin/bash
# Builds a big-endian SH-2 bare-metal toolchain (binutils + gcc C + newlib) for Sega Saturn.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
SRC="$ROOT/src"; BLD="$ROOT/build"; PREFIX="$ROOT/sh2"
TARGET=sh-elf
JOBS=$(sysctl -n hw.ncpu)
export PATH="$PREFIX/bin:$PATH" MAKEINFO=true
mkdir -p "$BLD" "$PREFIX"
cd "$SRC"
for f in *.tar.*; do d="${f%.tar.*}"; [ -d "$d" ] || tar xf "$f"; done
cd gcc-14.2.0
for l in gmp-6.3.0:gmp mpfr-4.2.1:mpfr mpc-1.3.1:mpc; do [ -e "${l#*:}" ] || ln -s "../${l%%:*}" "${l#*:}"; done
COMMON=(--target=$TARGET --prefix="$PREFIX" --with-endian=big --with-cpu=m2 --disable-multilib --disable-nls --disable-werror)

echo "== binutils"; mkdir -p "$BLD/binutils" && cd "$BLD/binutils"
"$SRC/binutils-2.43/configure" "${COMMON[@]}" --disable-gdb --disable-sim
make -j$JOBS && make install

echo "== gcc stage1"; mkdir -p "$BLD/gcc" && cd "$BLD/gcc"
"$SRC/gcc-14.2.0/configure" "${COMMON[@]}" --enable-languages=c,c++ --with-newlib --without-headers \
  --disable-libssp --disable-libquadmath --disable-shared --disable-threads --disable-libstdcxx
make -j$JOBS all-gcc all-target-libgcc && make install-gcc install-target-libgcc

echo "== newlib"; mkdir -p "$BLD/newlib" && cd "$BLD/newlib"
"$SRC/newlib-4.4.0.20231231/configure" "${COMMON[@]}" --disable-newlib-supplied-syscalls --enable-newlib-nano-malloc
make -j$JOBS && make install

echo "== DONE"; "$PREFIX/bin/$TARGET-gcc" --version | head -1
