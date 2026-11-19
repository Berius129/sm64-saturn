#!/bin/bash
# Generates the decomp's build/us/* asset sources without its Makefile (which demands a MIPS toolchain).
# Mirrors the Makefile rules: PNG -> .inc.c (u8 arrays), text headers, level headers.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CPP="$ROOT/toolchain/sh2/bin/sh-elf-cpp"
cd "$ROOT/sm64"
B=build/us
DEFS=(-DVERSION_US=1 -DF3D_OLD=1 -DNON_MATCHING=1 -DAVOID_UB=1 -D_FINALROM=1 -DNO_SEGMENTED_MEMORY)

echo "== textures"
n=0
while IFS= read -r png; do
    out="$B/${png%.png}.inc.c"
    [ "$out" -nt "$png" ] && continue
    mkdir -p "$(dirname "$out")"
    fmt="${png%.png}"; fmt="${fmt##*.}"
    tools/sm64tools/n64graphics -s u8 -i "$out" -g "$png" -f "$fmt" >/dev/null
    n=$((n+1))
done < <(find actors levels textures bin -name '*.png' | grep -E '\.(rgba16|rgba32|ia1|ia4|ia8|ia16|i4|i8)\.png$')
echo "   $n converted"

echo "== skyboxes"
mkdir -p $B/bin
for png in textures/skyboxes/*.png; do
    out="$B/bin/$(basename "${png%.png}")_skybox.c"
    [ "$out" -nt "$png" ] || tools/skyconv --type sky --split "$png" $B/bin
done

echo "== text"
mkdir -p "$B/include" "$B/text/us"
"$CPP" -P -Wno-trigraphs "${DEFS[@]}" -DBUILD_DIR=$B -Iinclude -I. -o $B/charmap.txt charmap.txt
tools/textconv charmap_menu.txt include/text_menu_strings.h.in $B/include/text_menu_strings.h
tools/textconv $B/charmap.txt include/text_strings.h.in $B/include/text_strings.h
"$CPP" -P -Wno-trigraphs "${DEFS[@]}" -DCHARMAP_DEBUG -DBUILD_DIR=$B -Iinclude -I. -o $B/charmap.debug.txt charmap.txt
"$CPP" -P -Wno-trigraphs "${DEFS[@]}" -Iinclude -I. text/debug_text.inc.c | tools/textconv $B/charmap.debug.txt - $B/text/debug_text.raw.inc.c
for t in define_courses define_text; do
    "$CPP" -P -Wno-trigraphs "${DEFS[@]}" -Iinclude -I. -Itext/us text/$t.inc.c | tools/textconv $B/charmap.txt - $B/text/us/$t.inc.c
done

echo "== level headers"
"$CPP" -P -Wno-trigraphs "${DEFS[@]}" -Iinclude -I. -I$B levels/level_headers.h.in | sed -E 's|(.+)|#include "\1"|' > $B/include/level_headers.h

echo "== mario animations, demo data"
mkdir -p $B/assets
python3 tools/mario_anims_converter.py > $B/assets/mario_anim_data.c
python3 tools/demo_data_converter.py assets/demo_data.json -Iinclude -I$B -I$B/include -Isrc -I. "${DEFS[@]}" > $B/assets/demo_data.c

echo "== no-texture variants (logic-only builds: textures shrink to one byte)"
N=build/us-notex
find $B -name '*.inc.c' | grep -E '\.(rgba16|rgba32|ia1|ia4|ia8|ia16|i4|i8)\.inc\.c$' | while IFS= read -r f; do
    out="$N/${f#$B/}"
    [ -f "$out" ] && continue
    mkdir -p "$(dirname "$out")"
    echo "0," > "$out"
done
mkdir -p $N/bin
for f in $B/bin/*_skybox.c; do
    python3 -I -c 'import re,sys; s=open(sys.argv[1]).read(); open(sys.argv[2],"w").write(re.sub(r"(Texture \w+\[\] = \{)[^}]*\}", r"\1 0 }", s))' "$f" "$N/bin/$(basename "$f")"
done

echo "== DONE"
