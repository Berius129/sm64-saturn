#!/bin/bash
# Builds a big-endian SH-2 bare-metal toolchain (binutils + gcc C/C++ + newlib) for Sega Saturn.
# Expects the source tarballs in toolchain/src. Re-running resumes: configured build dirs are reused.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
SRC="$ROOT/src"; BLD="$ROOT/build"; PREFIX="$ROOT/sh2"
TARGET=sh-elf
JOBS=$(sysctl -n hw.ncpu)
export PATH="$PREFIX/bin:$PATH"
# No makeinfo on stock macOS; skip building the docs
MK=(make -j"$JOBS" MAKEINFO=true)
mkdir -p "$BLD" "$PREFIX"
cd "$SRC"
for f in *.tar.*; do d="${f%.tar.*}"; [ -d "$d" ] || tar xf "$f"; done
cd gcc-14.2.0
for l in gmp-6.3.0:gmp mpfr-4.2.1:mpfr mpc-1.3.1:mpc; do [ -e "${l#*:}" ] || ln -s "../${l%%:*}" "${l#*:}"; done
COMMON=(--target=$TARGET --prefix="$PREFIX" --with-endian=big --with-cpu=m2 --disable-multilib --disable-nls --disable-werror)

# $1 -> build dir name, rest -> configure command
configure_once() {
    local dir="$BLD/$1"; shift
    mkdir -p "$dir"; cd "$dir"
    [ -f Makefile ] || MAKEINFO=true "$@"
}

echo "== binutils"
configure_once binutils "$SRC/binutils-2.43/configure" "${COMMON[@]}" --disable-gdb --disable-sim
"${MK[@]}"
"${MK[@]}" install

echo "== gcc stage1"
configure_once gcc "$SRC/gcc-14.2.0/configure" "${COMMON[@]}" --enable-languages=c,c++ --with-newlib --without-headers \
  --disable-libssp --disable-libquadmath --disable-shared --disable-threads --disable-libstdcxx
rm -rf "$BLD/gcc/$TARGET/libgcc"   # stale failed configure from a run without binutils
"${MK[@]}" all-gcc all-target-libgcc
"${MK[@]}" install-gcc install-target-libgcc

echo "== newlib"
rm -rf "$BLD/newlib"
configure_once newlib "$SRC/newlib-4.4.0.20231231/configure" "${COMMON[@]}" --disable-newlib-supplied-syscalls --enable-newlib-nano-malloc
"${MK[@]}"
"${MK[@]}" install

echo "== DONE"; "$PREFIX/bin/$TARGET-gcc" --version | head -1
