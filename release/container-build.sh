#!/usr/bin/env bash
# Runs inside the builder image: the user's ROM in /in/$ROM -> the disc image in /out.
# Everything made from the ROM stays in the container, which is removed afterwards (--rm).
set -euo pipefail
cd /opt/sm64-saturn
step() { printf '\n== %s\n' "$*"; }

step "Checking the ROM"
python3 release/rom_tool.py "/in/${ROM:?}" sm64/baserom.us.z64 \
    9bef1128717f958171a4afac3ed78ee2bb4e86ce "Super Mario 64 (USA)"

step "Extracting the game's assets from your ROM"
(cd sm64 && python3 extract_assets.py us) > /tmp/extract.log 2>&1 || { tail -30 /tmp/extract.log; exit 1; }

set +u; source yaul.env; set -u
export MAKE_ISO_XORRISOFS="$(command -v xorrisofs)"

step "Converting textures, text and levels"
saturn/gen_assets.sh

step "Rendering the music to CD audio"
saturn/audio/build_music.sh

# Before build_objs.sh: it writes saturn/src/sm64_title_sfx.c, which build_objs.sh compiles
step "Packing the sound effects"
python3 saturn/audio/build_sfx.py

step "Compiling the game"
saturn/build_objs.sh

step "Making the disc image"
(cd saturn && make)
cp -L saturn/disc/* /out/
cat > /out/README.txt <<'TXT'
SM64 Saturn, built from your own ROM.

Run it in Mednafen (https://mednafen.github.io/) with the 4 MB RAM cartridge and your own
Saturn BIOS (in Mednafen's firmware folder):

  mednafen -ss.cart extram4 sm64sat.cue

Playable: Castle Grounds, the castle's inside, Bob-omb Battlefield and Whomp's Fortress.
This disc image is made from your ROM: don't share it.
TXT
step "Done: sm64sat.cue, sm64sat.iso and $(ls /out/track*.bin | wc -l) music tracks"
