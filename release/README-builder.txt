SM64 Saturn: disc builder
=========================

Builds the Saturn disc image of the port from your own Super Mario 64 (USA) ROM
(.z64, .v64 or .n64). No game data comes with this package: everything is made from your ROM,
on your computer.

1. Install Docker Desktop and start it: https://www.docker.com/products/docker-desktop/
   (on Linux, Docker Engine is enough).
2. Drop your ROM on:
     macOS    Build SM64 Disc.app
              (the first time, right-click the app > Open, because it isn't signed)
     Windows  build-disc.bat
     Linux    build-disc.sh   (or run: ./build-disc.sh /path/to/sm64.z64)
3. Wait. The first time, Docker downloads the builder (about 800 MB); building takes a
   few minutes (it also renders the music). The disc appears in a "SM64-Saturn" folder next to
   your ROM: sm64sat.cue, sm64sat.iso and the music tracks.
4. Run it in Mednafen (https://mednafen.github.io/) with the 4 MB RAM cartridge and your own
   Saturn BIOS in Mednafen's firmware folder:
     mednafen -ss.cart extram4 sm64sat.cue

Playable: Castle Grounds, the castle's inside, Bob-omb Battlefield and Whomp's Fortress.
Not tested on real Saturn hardware yet.
The disc image is made from your ROM: don't share it.

Source code: https://github.com/Berius129/sm64-saturn
