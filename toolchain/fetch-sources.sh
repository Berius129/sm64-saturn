#!/usr/bin/env bash
# Downloads the GNU sources toolchain/build-sh2.sh expects in toolchain/src.
set -euo pipefail
SRC="$(cd "$(dirname "$0")" && pwd)/src"
mkdir -p "$SRC" && cd "$SRC"
M="${GNU_MIRROR:-https://ftpmirror.gnu.org/gnu}"
for u in "$M/binutils/binutils-2.43.tar.xz" "$M/gcc/gcc-14.2.0/gcc-14.2.0.tar.xz" \
         "$M/gmp/gmp-6.3.0.tar.xz" "$M/mpfr/mpfr-4.2.1.tar.xz" "$M/mpc/mpc-1.3.1.tar.gz"; do
    f="${u##*/}"
    [ -f "$f" ] || curl -fL --retry 3 -o "$f" "$u"
done
ls -1 "$SRC"
