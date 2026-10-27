#!/bin/bash
# Phase 3 probe: syntax-check decomp sources with the SH-2 compiler and summarize failures.
# Usage: saturn/probe.sh [dir...]   (default: src/engine src/game)
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC="$ROOT/toolchain/sh2/bin/sh-elf-gcc"
OUT="$ROOT/saturn/probe-out"; rm -rf "$OUT"; mkdir -p "$OUT"
cd "$ROOT/sm64"
DIRS=("$@"); [ ${#DIRS[@]} -eq 0 ] && DIRS=(src/engine src/game)
FLAGS=(-fsyntax-only -m2 -fsigned-char -std=gnu90 -nostdinc -fno-builtin -w
  -DTARGET_N64 -D_LANGUAGE_C -DVERSION_US=1 -DF3D_OLD=1 -DNON_MATCHING=1 -DAVOID_UB=1 -D_FINALROM=1
  -Iinclude -Ibuild/us -Ibuild/us/include -Isrc -I. -Iinclude/libc)
ok=0; fail=0
for f in $(find "${DIRS[@]}" -name '*.c' ! -name '*.inc.c' | sort); do
  err="$OUT/$(echo "$f" | tr / _).err"
  if "$CC" "${FLAGS[@]}" "$f" 2> "$err"; then ok=$((ok+1)); rm "$err"; else fail=$((fail+1)); fi
done
echo "OK: $ok  FAIL: $fail"
echo "-- missing headers --"
cat "$OUT"/*.err 2>/dev/null | grep -o "fatal error: [^:]*" | sort | uniq -c | sort -rn | head -20
echo "-- other first errors --"
for e in "$OUT"/*.err; do grep -m1 "error:" "$e"; done 2>/dev/null | grep -v "fatal error" | sed 's/^[^ ]* //' | sort | uniq -c | sort -rn | head -15
