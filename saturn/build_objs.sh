#!/bin/bash
# Compiles decomp game logic + the data the file and act selectors, Castle Grounds, the castle, Bob-omb Battlefield and Whomp's Fortress need into SH-2 objects (saturn/obj/).
# Run saturn/gen_assets.sh first.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC="$ROOT/toolchain/sh2/bin/sh-elf-gcc"
OUT="$ROOT/saturn/obj"
cd "$ROOT/sm64"

# -fsingle-precision-constant: a literal like 0.5 is a float, not a double that drags the whole
# expression into double precision; soft-float doubles took a tenth of the master SH-2 in play
CFLAGS=(-c -Os -m2 -fsigned-char -fno-strict-aliasing -std=gnu90 -nostdinc -fno-builtin -w -ffunction-sections -fdata-sections
  -fsingle-precision-constant
  -DTARGET_N64 -D_LANGUAGE_C -DVERSION_US=1 -DF3D_OLD=1 -DNON_MATCHING=1 -DAVOID_UB=1 -D_FINALROM=1
  -DNO_SEGMENTED_MEMORY
  -I../saturn/src -Iinclude -Ibuild/us -Ibuild/us/include -Isrc -I. -Iinclude/libc)

# profiler.c is replaced by saturn/src/sm64_profile.c, rendering_graph_node.c by sm64_geo.c,
# shadow.c by sm64_shadow.c
LOGIC=$(find src/engine src/game src/goddard -name '*.c' ! -name '*.inc.c' ! -name profiler.c ! -name rendering_graph_node.c ! -name shadow.c ! -name object_collision.c ! -name surface_collision.c | sort)
# libultra pieces that are plain C
ULTRA="lib/src/guMtxF2L.c lib/src/guNormalize.c lib/src/guOrthoF.c lib/src/guPerspectiveF.c
  lib/src/guRotateF.c lib/src/guScaleF.c lib/src/guTranslateF.c"
# sinf and cosf: saturn/src/sm64_trig.c
# Saturn layer files built against the decomp headers
SATURN=$(ls ../saturn/src/sm64_*.c)
DATA="data/behavior_data.c levels/scripts.c
  levels/castle_grounds/leveldata.c levels/castle_grounds/script.c levels/castle_grounds/geo.c
  levels/castle_inside/leveldata.c levels/castle_inside/script.c levels/castle_inside/geo.c
  levels/menu/leveldata.c levels/menu/geo.c src/menu/file_select.c src/menu/star_select.c
  levels/intro/leveldata.c levels/intro/geo.c levels/intro/script.c src/menu/title_screen.c src/menu/intro_geo.c
  bin/title_screen_bg.c bin/debug_level_select.c
  levels/bob/leveldata.c levels/bob/script.c levels/bob/geo.c bin/generic.c
  levels/wf/leveldata.c levels/wf/script.c levels/wf/geo.c bin/grass.c build/us/bin/cloud_floor_skybox.c
  actors/group1.c actors/group1_geo.c
  actors/group3.c actors/group3_geo.c build/us/actors/group14.c actors/group14_geo.c
  build/us/actors/common0.c actors/common0_geo.c actors/common1.c actors/common1_geo.c
  actors/group0.c actors/group0_geo.c actors/group10.c actors/group10_geo.c actors/group15.c actors/group15_geo.c
  bin/segment2.c bin/outside.c bin/inside.c build/us/bin/water_skybox.c
  build/us/assets/mario_anim_data.c build/us/assets/demo_data.c"

mkdir -p "$OUT"
# Simplified models (saturn/lowpoly.py): group14 (Koopa) and common0 (Goombas) with them,
# generated from the decomp's
for f in build/us/actors/group14.c build/us/actors/common0.c; do
    for dep in ../saturn/lowpoly.py actors/koopa/model.inc.c actors/goomba/model.inc.c; do
        [ "$f" -nt "$dep" ] || { python3 ../saturn/lowpoly.py; break 2; }
    done
done
# INSTR=1 (bench.sh) times the renderer and the game loop in detail (the profile's breakdown
# rows); without it those timers stay out of the hot loops. Switching rebuilds what uses it.
INSTR="${INSTR:-0}"
CFLAGS+=(-DSAT_INSTR="$INSTR")
if [ "$(cat "$OUT/.instr" 2>/dev/null)" != "$INSTR" ]; then
    for f in $(grep -l SAT_INSTR ../saturn/src/sm64_*.c); do
        rm -f "$OUT/src_$(basename "${f%.c}").o"
    done
    echo "$INSTR" > "$OUT/.instr"
fi
fail=0
for f in $LOGIC $ULTRA $SATURN $DATA; do
    g="${f#build/us/}"; g="${g#build/us-notex/}"; g="${g#../saturn/}"
    o="$OUT/$(echo "$g" | tr / _ | sed 's/\.c$/.o/')"
    # sm64_gfx.c includes gfx_native.inc
    if [ "$o" -nt "$f" ] && { [[ "$f" != */sm64_gfx.c ]] || [ "$o" -nt ../saturn/src/gfx_native.inc ]; }; then
        continue
    fi
    extra=()
    # Hot Saturn-side code: optimize for speed (the rest stays -Os to fit in HWRAM)
    case "$f" in */sm64_gfx.c) extra=(-O2 -g);; */sm64_softfloat.c|*/sm64_mtx.c|*/sm64_geo.c) extra=(-O2);; esac
    "$CC" "${CFLAGS[@]}" ${extra[@]+"${extra[@]}"} "$f" -o "$o" 2>> "$OUT/errors.log" \
        || { echo "FAIL $f"; rm -f "$o"; fail=$((fail+1)); }
done
echo "failures: $fail"
if [ $fail -gt 0 ]; then
    # Never leave a stale archive behind: the Saturn side would link old objects
    rm -f "$OUT/libsm64.a"
    grep -m5 error "$OUT/errors.log"
    exit 1
fi

rm -f "$OUT/libsm64.a"
"$ROOT/toolchain/sh2/bin/sh-elf-ar" rcs "$OUT/libsm64.a" "$OUT"/*.o
