#!/bin/bash
# Unattended benchmark: builds with BENCH=<frame> (+ AUTOPLAY=1), runs Mednafen unthrottled
# until the game freezes at that frame, and prints the profile log the game left in the
# backup RAM (see _blog_dump() in sat_main.c).
#
#   saturn/bench.sh <frame> [PCPROF=1] [WARP=<frame>] [other make variables...]
#
# PCPROF=1 builds twice: the first build's symbols fill the function table of the second.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FRAME="${1:?frame}"; shift
VARS=(BENCH="$FRAME" AUTOPLAY=1 "$@")
TIMEOUT="${BENCH_TIMEOUT:-900}"
source "$ROOT/yaul.env"
cd "$ROOT/saturn"

build() {
    # The SAT_* switches only reach sat_main.c: rebuild it with the new ones
    touch src/sat_main.c
    gmake "${VARS[@]}" > build/bench-make.log 2>&1 || { tail -20 build/bench-make.log; exit 1; }
}

mkdir -p build
# Decomp + Saturn layer objects (incremental), timed in detail unless INSTR=0 is given
INSTR=1
for v in "${VARS[@]}"; do [[ "$v" == INSTR=* ]] && INSTR="${v#INSTR=}"; done
VARS+=(INSTR="$INSTR")
INSTR="$INSTR" ./build_objs.sh > build/bench-objs.log 2>&1 || { tail -20 build/bench-objs.log; exit 1; }
echo 0 > build/pcprof_symtab.h # empty table for the first build
echo 0, 0 > build/pcprof_fine.h
build
if [[ " ${VARS[*]} " == *" PCPROF=1 "* ]]; then
    # Function starts, sorted, as the C initializer of _pc_symtab (sat_main.c)
    sh-elf-readelf -sW build/sm64sat.elf | python3 -I -c '
import sys
MAX = 4096
syms = {}
for line in sys.stdin:
    p = line.split()
    # Num: Value Size Type Bind Vis Ndx Name
    if len(p) >= 8 and p[3] == "FUNC":
        a = int(p[1], 16)
        syms.setdefault(a, p[7].lstrip("_"))
syms = sorted(syms.items())[:MAX]
words = [0x53594D54, len(syms)] + [a for a, _ in syms]
for _, n in syms:
    b = n.encode()[:23].ljust(24, b"\0")
    words += [int.from_bytes(b[i:i + 4], "big") for i in range(0, 24, 4)]
print(",".join("0x%X" % w for w in words))
' > build/pcprof_symtab.h
    if [ -n "${PCFINE:-}" ]; then
        sh-elf-readelf -sW build/sm64sat.elf | python3 -I -c '
import sys
for line in sys.stdin:
    p = line.split()
    if len(p) >= 8 and p[3] == "FUNC" and p[7] == "_" + sys.argv[1]:
        a = int(p[1], 16)
        print("0x%X, 0x%X" % (a, a + int(p[2])))
        sys.stdout.flush()
        sys.stdin.read()  # all of it: exiting early would break the pipe (pipefail)
' "$PCFINE" > build/pcprof_fine.h
        cat build/pcprof_fine.h
    fi
    build
fi

SAV="$HOME/.mednafen/sav"
mkdir -p "$SAV"
STAMP="$(mktemp)"
# A bench Mednafen left over from an interrupted run would lock the base directory
pkill -f 'mednafen -sound 0 -nothrottle' 2>/dev/null && sleep 1 || true
mednafen -sound 0 -nothrottle 1 -ss.cart extram4 disc/sm64sat.cue > "$ROOT/emu/last-run.log" 2>&1 &
PID=$!
trap 'kill $PID 2>/dev/null || true; rm -f "$STAMP"' EXIT

start=$SECONDS
while true; do
    for f in "$SAV"/sm64sat.*.bkr; do
        [ -f "$f" ] && [ "$f" -nt "$STAMP" ] || continue
        if python3 -I - "$f" <<'EOF'
import sys
d = open(sys.argv[1], "rb").read()[0x2000:]
if not d.startswith(b"SATLOG1\n"):
    sys.exit(1)
print(d[8:d.index(b"\0", 8)].decode("latin-1"), end="")
# Thumbnail (sat_main.c _thumb_dump) to PNG, no libraries: VDP1 transparent shows as the
# backdrop blue
import struct, zlib
t = open(sys.argv[1], "rb").read()[0x4800:0x4800 + 9600]
rows = b""
for y in range(60):
    rows += b"\0"
    for x in range(80):
        c = (t[(y * 80 + x) * 2] << 8) | t[(y * 80 + x) * 2 + 1]
        if c == 0:
            rows += bytes((8, 16, 24))
        else:
            rows += bytes((((c >> 0) & 31) << 3, ((c >> 5) & 31) << 3, ((c >> 10) & 31) << 3))
def chunk(k, data):
    return struct.pack(">I", len(data)) + k + data + struct.pack(">I", zlib.crc32(k + data) & 0xFFFFFFFF)
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 80, 60, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")
open("build/bench.png", "wb").write(png)
EOF
        then
            echo "($((SECONDS - start)) s)"
            exit 0
        fi
    done
    if ! kill -0 $PID 2>/dev/null; then
        echo "mednafen salio antes de tiempo"; tail -5 "$ROOT/emu/last-run.log"; exit 1
    fi
    # Stopped by an exception: no need to wait for the timeout
    for f in "$SAV"/sm64sat.*.bkr; do
        [ -f "$f" ] && [ "$f" -nt "$STAMP" ] || continue
        if python3 -I -c 'import sys; d=open(sys.argv[1],"rb").read()[0x1000:0x1100]; sys.exit(0 if d.startswith(b"EXCEPCION") else 1)' "$f"; then
            python3 -I -c 'import sys; d=open(sys.argv[1],"rb").read()[0x1000:0x1100]; print(d.split(b"\0")[0].decode("latin-1"))' "$f"
            exit 1
        fi
    done
    if (( SECONDS - start > TIMEOUT )); then
        echo "tiempo agotado"
        for f in "$SAV"/sm64sat.*.bkr; do
            python3 -I -c 'import sys; d=open(sys.argv[1],"rb").read()[0x1000:0x1100]; print("progreso:", d.split(b"\0")[0].decode("latin-1"))' "$f"
        done
        exit 1
    fi
    sleep 2
done
