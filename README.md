# sm64-saturn

Experimental port of Super Mario 64 to the Sega Saturn, built on the
[n64decomp/sm64](https://github.com/n64decomp/sm64) decompilation and
[libyaul](https://github.com/yaul-org/libyaul).

**No Nintendo or Sega copyrighted material is included.** You need your own
Super Mario 64 (USA) ROM to extract assets (and to render the music and sound
effects), and your own Saturn BIOS to run the result in an emulator. Generated
assets (`cd/*.BIN`, `audio-tracks/`, `disc/`, `src/sm64_title_sfx.c`) are kept out of git.

## Status

Playable in Mednafen with the 4 MB RAM cartridge:

- **Levels:** Castle Grounds, the castle's inside, Bob-omb Battlefield and Whomp's Fortress
  (all acts).
- **Title screen:** the logo intro and Goddard's interactive Mario head, then PRESS START. The
  title is an overlay read from the CD into the cart (`TITLE.BIN`) while it runs.
- **Menus:** file select and act (star) select from the original game.
- **Saves:** kept in the Saturn's internal backup RAM (BIOS backup library), file `SM64_SATURN`.
- **Music:** all 34 sequences, rendered by the game's own audio engine and played as CD audio
  tracks with their loop points. The level music queue, jingles and secondary music follow
  the original.
- **Sound effects:** rendered the same way and played on SCSP voices, with distance volume and
  pan. Mario's and the menus' stay in sound RAM; each level's others come in a pack read from
  the CD as the level starts.
- **Frame rate:** 30 fps in the castle, Bob-omb Battlefield and Whomp's Fortress, a little less
  in Castle Grounds (see below), with compromises:
  - Level of detail, and flat-shaded far geometry.
  - Objects beyond 1500 units of Mario and the camera run every other frame, and every fourth
    beyond 3000.
  - Objects are drawn up to 2000 units from Mario (4000 in the original).
  - Only Mario has a shadow, worked out every other frame.
  - Characters' eyes, cap emblem and buttons are flat colors where a triangle of them is at most
    4 pixels across on screen.
  - Koopa's and the Goombas' heads: triangles that only show one color of their texture are lit
    flat-color triangles (`saturn/lowpoly.py`, run at build time; `LOWPOLY=0` builds the original).

Phases:

- [x] Phase 0 – environment (SH-2 toolchain, Mednafen, asset extraction)
- [x] Phase 1 – libyaul 3D hello world running in Mednafen
- [~] Phase 2 – skipped (PC build not needed; use an N64 emulator for reference)
- [x] Phase 3 – game logic (Mario, collision, objects) running on SH-2
- [x] Phase 4 – VDP1/VDP2 renderer, first levels
- [~] Phase 5 – dual SH-2, audio, performance, more levels (in progress)

## How it works

| Part | Where |
|---|---|
| Game logic | the decomp, unchanged, on the master SH-2 (`saturn/build_objs.sh`) |
| Display lists | interpreted on the slave SH-2 into VDP1 polygons and sprites (`saturn/src/sm64_gfx.c`); static geometry compiled into native meshes (`gfx_native.inc`), part of which the master draws when it would otherwise wait for the slave |
| Graph and matrices | fixed point (`sm64_geo.c`, `sm64_mtx.c`); fast soft-float (`sm64_softfloat.c`) |
| Collision | per-cell surface cache in the cart (`sm64_surface_collision.c`) |
| Title screen | `sm64_title.c` (Goddard's heap, fixed-point maths), `sm64sat.x` (`.title` overlay) |
| Menus, saves | `sm64_menu.c`, `sm64_entry.c`, `sm64_ultra.c` (EEPROM → backup RAM) |
| Music | `saturn/audio/build_music.sh` + `render.c` (host renderer), `sat_audio.c`, `sm64_audio.c` |
| Sound effects | `saturn/audio/build_sfx.py` + `sfx_usage.py` (which sounds each level needs), `sat_audio.c` |

Memory: HWRAM holds code and hot data, LWRAM the game's main pool, the 4 MB cart the shared
data (`CART.BIN`: Mario, common objects, animations), one level bank, native meshes, the surface
cache and the level's sound pack. Sound RAM (512 KB) holds the resident sound effects and a
cache for the level's.

Level banks: each level's own data (geometry, textures, skybox, the actors only it uses) is
linked at the same cart address (`sm64sat.x`, `.bank_*`) and read from the CD as the level
starts (`BCASTLE.BIN` for the grounds and the castle's inside, `BBOB.BIN`, `BWF.BIN`;
`sat_level_bank()` in `sat_main.c`). A new level costs CD space, not cart RAM. To add one, give
it a `.bank_*` section, a rule in the `Makefile` and an entry in `_banks[]`.

## Layout

| Path | What |
|---|---|
| `sm64/` | decomp (submodule) |
| `libyaul/` | Saturn SDK (submodule) |
| `saturn/` | the port: sources in `src/`, build scripts, `bench.sh` |
| `saturn/lowpoly.py` | simplified character display lists, generated from the decomp's at build time |
| `saturn/audio/` | music and sound effect renderer and packers (run on the build machine) |
| `toolchain/build-sh2.sh` | builds a big-endian SH-2 GCC 14 toolchain into `toolchain/sh2` |
| `emu/build-emu.sh` | builds SDL2 + Mednafen (Saturn only) into `emu/local` |
| `yaul.env` | environment to `source` (from bash) before building |

## Quick start: build the disc from your ROM

No toolchain needed. Download `SM64-Saturn-Builder-<version>.zip` from
[Releases](https://github.com/Berius129/sm64-saturn/releases), install and start
[Docker Desktop](https://www.docker.com/products/docker-desktop/), then drop your Super Mario 64
(USA) ROM (`.z64`, `.v64` or `.n64`) on:

| System | Drop the ROM on |
|---|---|
| macOS | `Build SM64 Disc.app` (the first time: right-click > Open, it isn't signed) |
| Windows | `build-disc.bat` |
| Linux | `build-disc.sh`, or run `./build-disc.sh /path/to/sm64.z64` |

The first run downloads the builder image (about 800 MB, from
`ghcr.io/berius129/sm64-saturn-builder`); the build takes a few minutes, music included. The disc appears in a `SM64-Saturn` folder next to the ROM; run `sm64sat.cue` as
shown in [Run](#run). The image holds the toolchain and this source only. Your ROM is checked
(SHA1) and never leaves your computer; the disc is made from it, so don't share the disc.

## Setup (build from source; macOS, no admin needed)

```sh
git clone --recursive https://github.com/Berius129/sm64-saturn.git
cd sm64-saturn
toolchain/build-sh2.sh        # expects the source tarballs in toolchain/src
emu/build-emu.sh
cp /path/to/your/rom.z64 sm64/baserom.us.z64
(cd sm64 && make -C tools && python3 extract_assets.py us)
```

Mednafen expects the Saturn BIOS in `~/.mednafen/firmware/` as
`mpr-17933.bin` (USA/EU) and `sega_101.bin` (JP).

After the toolchain, build libyaul (with the local patch) and its host tools:

```sh
source yaul.env               # from bash: it uses BASH_SOURCE
git -C libyaul apply ../saturn/patches/libyaul-exception-stackdump.patch
(cd libyaul && gmake install-release)
(cd libyaul/tools && gmake STRIP=true && gmake install STRIP=true)   # macOS strip lacks -s
```

The patch makes the exception screen show a breadcrumb and a stack dump.

## Build

```sh
source yaul.env
saturn/gen_assets.sh                # decomp assets (textures, text, level headers)
saturn/audio/build_music.sh         # music: saturn/audio-tracks/ (~290 MB of CD audio)
python3 saturn/audio/build_sfx.py   # sound effects: saturn/cd/SFXP.BIN, SFX_nn.BIN, src/sm64_title_sfx.c
saturn/build_objs.sh                # decomp + port sources into saturn/obj/libsm64.a
(cd saturn && gmake)                # saturn/sm64sat.iso and saturn/disc/sm64sat.cue
```

Run the audio steps before `build_objs.sh` on a fresh tree: it compiles the
`src/sm64_title_sfx.c` that `build_sfx.py` writes. They only need to run once, or when levels are added (`build_sfx.py` reads
`build_objs.sh` to know which levels are ported). After changing `saturn/undefined.txt`,
regenerate the stubs with `python3 saturn/gen_stubs.py`.

## Run

```sh
mednafen -sound 1 -ss.cart extram4 saturn/disc/sm64sat.cue
```

Use `saturn/disc/sm64sat.cue`: it lists the image and the music tracks side by side, as
Mednafen requires (it refuses paths with a slash in a cue sheet). Mednafen saves command-line
settings, and `bench.sh` runs it with `-sound 0`: pass `-sound 1` to hear the game again.

Saturn pad to N64 buttons: B and C are A (jump), A is B (punch), X/Y/Z are C-left/up/right,
L is Z (crouch), R is R, Start is Start; the D-pad (or the 3D pad's stick) moves. With
Mednafen's default keyboard mapping that is W/A/S/D to move, X or C to jump, Z to punch and
Enter for Start. Remap in `~/.mednafen/mednafen.cfg` if needed.

## Performance

Frame time in Mednafen, in ms. Frames are capped at 30 fps (33.3 ms); each SH-2's time is its
own work, and the slower one sets the frame. The scenes are `saturn/bench.sh`'s, built with
`INSTR=0`:

| Scene (`bench.sh` arguments) | Frame | Master SH-2 | Slave SH-2 |
|---|---|---|---|
| Castle Grounds (`2400`) | 35.5 | 32.1 | 33.4 |
| Castle inside (`2400 WARP=1900`) | 33.3 | 22.9 | 30.7 |
| Bob-omb Battlefield (`2400 WARP=1900 LEVELWARP=9`) | 33.3 | 29.9 | 26.4 |
| Whomp's Fortress (`2400 WARP=1900 LEVELWARP=24`) | 33.3 | 31.3 | 32.7 |

Measured earlier, outside the bench scenes: the intro's close-up of Peach takes about 75 ms a
frame, and the title screen with Mario's head about 133 ms.

`saturn/bench.sh <frame> [WARP=<frame>] [LEVELWARP=<level>] [PCPROF=1] [INSTR=0|2]` builds an
unattended version (no menus, no audio), runs it to that frame and prints a profile per
subsystem. The detailed timers (`INSTR=1`, the default there) cost the slave about 3 ms, so
normal builds leave them out: `INSTR=0` measures the game as it ships, `INSTR=2` adds the time
per object behavior. The log's `hash polys` line sums up what the bench frame draws: two
`INSTR=0` builds that draw the same give the same hash (`conjunto`: the same polygons in any
order, as when the master takes another share of the native meshes) (`build/bench.png`, a thumbnail of the
screen, can show the frame before, depending on timing).

`ACT=<n>` enters that act of the warped-to level. `TOUR=1`, in Bob-omb Battlefield, puts Mario at
each of the 36 points of Koopa the Quick's race in turn and logs a line per point (frames by
length, each SH-2's time): `saturn/bench.sh 5300 WARP=1900 LEVELWARP=9 ACT=2 TOUR=1 INSTR=0`.
`RACE=1` (with `TOUR=1`, to frame 5600) runs the race itself, as if Mario had accepted, with
Mario 16 frames behind Koopa; `RACE=3` also hides Koopa, `RACE=5` the race timer.

## Limitations

- **Sound effects:**
  - 8–11 kHz, cut to about a second.
  - The pitch does not follow distance or speed.
  - A few rare ones are left out (some of Mario's slides).
- **Music:**
  - After a jingle, the level music starts again from its beginning.
  - Entering a level stops the music for about a second while its sound pack loads.
- **Title screen:** about 7 fps. Goddard's head is ~3100 vertices a frame for the slave, and
  its skin simulation (soft float) takes most of the master's frame.
- **Level banks:** the biggest is the castle's (~670 KB); entering a course or coming back to
  the castle reads its bank from the CD (about a second more of black screen).
- **Untested:** the game on real hardware.

## AI use

This project is developed with AI assistance ([Claude Code](https://claude.com/claude-code)).
