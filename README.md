# sm64-saturn

Experimental port of Super Mario 64 to the Sega Saturn, built on the
[n64decomp/sm64](https://github.com/n64decomp/sm64) decompilation and
[libyaul](https://github.com/yaul-org/libyaul).

**No Nintendo or Sega copyrighted material is included.** You need your own
Super Mario 64 (USA) ROM to extract assets, and your own Saturn BIOS to run
the result in an emulator.

## Status

- [x] Phase 0 – environment (SH-2 toolchain, Mednafen, asset extraction)
- [ ] Phase 1 – libyaul 3D hello world running in Mednafen
- [ ] Phase 2 – decomp built for PC as a visual reference
- [ ] Phase 3 – game logic (Mario, collision, objects) running headless on SH-2
- [ ] Phase 4 – VDP1/VDP2 renderer, first level
- [ ] Phase 5 – dual SH-2, audio, performance, more levels

## Layout

| Path | What |
|---|---|
| `sm64/` | decomp (submodule) |
| `libyaul/` | Saturn SDK (submodule) |
| `toolchain/build-sh2.sh` | builds a big-endian SH-2 GCC 14 toolchain into `toolchain/sh2` |
| `emu/build-emu.sh` | builds SDL2 + Mednafen (Saturn only) into `emu/local` |
| `yaul.env` | environment to `source` before building |

## Setup (macOS, no admin needed)

```sh
git clone --recursive https://github.com/Berius129/sm64-saturn.git
cd sm64-saturn
toolchain/build-sh2.sh        # expects the source tarballs in toolchain/src
emu/build-emu.sh
cp /path/to/your/rom.z64 sm64/baserom.us.z64
(cd sm64 && make -C tools && python3 extract_assets.py us)
source yaul.env
```

Mednafen expects the Saturn BIOS in `~/.mednafen/firmware/` as
`mpr-17933.bin` (USA/EU) and `sega_101.bin` (JP).

After the toolchain, build libyaul and its host tools:

```sh
source yaul.env
(cd libyaul && gmake install-release)
(cd libyaul/tools && gmake STRIP=true && gmake install STRIP=true)   # macOS strip lacks -s
```
