#!/usr/bin/env python3
"""Renders SM64's sound effects for the SCSP (saturn/audio/build_sfx.py; after build_music.sh,
which builds the renderer and the sound data).

Every sound the sound player sequence knows is rendered by render.c (the game's audio engine,
play_sound() at the listener), then packed for the Saturn's 512 KB of sound RAM as 8-bit PCM:

  saturn/cd/SFX.BIN          the samples, loaded into sound RAM at boot (sat_audio.c)
  saturn/src/sat_sfx_table.h which sample each (bank, sound id) plays, at what rate, looped or not

The sound RAM does not hold everything at full quality: rates come down until it fits, and the
banks the game can do without go first if even that is not enough.
"""
import os
import re
import struct
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sfx_usage  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SM64 = os.path.join(ROOT, "sm64")
DATA = os.path.join(SM64, "build", "host-sound")
WORK = os.path.join(DATA, "sfx")
RENDER = os.path.join(DATA, "render")

SOUND_RAM = 512 * 1024
PINNED = 384 * 1024             # sound RAM for sounds kept there (sat_audio.c: the cache starts after)
CACHE = SOUND_RAM - PINNED - 16 * 1024
# Cart RAM for the rest: what is left between the native meshes (gfx_native.inc) and the
# surface cache, SAT_SFX_CART_MAX in sat_bridge.h
CART_STORE = 360 * 1024
SOUND_DISCRETE = 0x80
# Sounds per bank in the sound player's channel tables (sound/sequences/00_sound_player.s).
# Banks 0-2 are played with variants added to the id (terrain types, Mario's random voices),
# so every id there is rendered; the others only as sounds.h names them.
BANK_IDS = {0: 109, 1: 56, 2: 40}
# What goes first when the sound RAM is short: the farthest from Mario
BANK_ORDER = [7, 0, 2, 3, 1, 5, 9, 8, 6, 4]
RATES = [16000, 14000, 12000, 11025, 10000, 9000, 8000]
LOOP_HOLD = 1.0  # seconds a continuous sound is rendered for (then looped)
MAX_SECONDS = 4.0


RATE = 11025
# The title screen's own sounds (and how long each may be)
TITLE_SOUNDS = {"SOUND_MENU_COIN_ITS_A_ME_MARIO": 3.0, "SOUND_MARIO_HELLO": 1.5, "SOUND_MARIO_PRESS_START_TO_PLAY": 2.0,
                "SOUND_MARIO_GAME_OVER": 2.0, "SOUND_MENU_HAND_APPEAR": 0.6, "SOUND_MENU_HAND_DISAPPEAR": 0.6,
                "SOUND_MENU_UNK0C": 0.6, "SOUND_MENU_PINCH_MARIO_FACE": 0.8, "SOUND_MENU_LET_GO_MARIO_FACE": 0.8}
LOW_RATE = 8000  # tiers past 2
# Terrain variants (id + SOUND_TERRAIN_*) for ground the ported levels do not have: snow, ice,
# sand. Mario's terrain sounds are groups of 8 ids from 0 in banks 0 and 1.
ABSENT_TERRAIN = (5, 6, 7)
# What Castle Grounds, the castle and Bob-omb Battlefield need besides Mario (sounds.h names
# without SOUND_; a name ending in _ takes every name that starts with it)
NEEDED = """
PEACH_DEAR_MARIO
GENERAL_COIN GENERAL_COIN_WATER GENERAL_COIN_SPURT GENERAL_COIN_DROP GENERAL_RED_COIN GENERAL_COLLECT_1UP
GENERAL_STAR_APPEARS GENERAL2_STAR_APPEARS GENERAL_SHORT_STAR GENERAL2_1UP_APPEAR
GENERAL_OPEN_WOOD_DOOR GENERAL_CLOSE_WOOD_DOOR GENERAL_OPEN_IRON_DOOR GENERAL_CLOSE_IRON_DOOR GENERAL_STAR_DOOR_OPEN
GENERAL_STAR_DOOR_CLOSE GENERAL_DOOR_TURN_KEY GENERAL_DOOR_INSERT_KEY GENERAL_SWITCH_DOOR_OPEN GENERAL_CASTLE_TRAP_OPEN
GENERAL_CANNON_UP GENERAL_BREAK_BOX GENERAL_BOX_LANDING_ GENERAL_WALL_EXPLOSION GENERAL_EXPLOSION6 GENERAL_EXPLOSION7
GENERAL_BOING1 GENERAL_BOING2 GENERAL_BOING3 GENERAL_BIRDS_FLY_AWAY GENERAL_CHAIN_CHOMP1 GENERAL_CHAIN_CHOMP2
GENERAL_POUND_WOOD_POST GENERAL_POUND_ROCK GENERAL_QUIET_POUND1 GENERAL_QUIET_POUND2 GENERAL_BIG_POUND
GENERAL_LOUD_POUND GENERAL_LOUD_POUND2 GENERAL_SHORT_POUND1 GENERAL_SHORT_POUND2 GENERAL_HEART_SPIN
GENERAL_ACTIVATE_CAP_SWITCH GENERAL_PAINTING_EJECT GENERAL_VANISH_SFX GENERAL_METAL_POUND GENERAL_SPLATTERING
GENERAL_SWISH_WATER GENERAL_BUBBLES GENERAL_SOFT_LANDING GENERAL_FLAME_OUT GENERAL_CAGE_OPEN GENERAL_PLATFORM
OBJ_BOBOMB_WALK OBJ_BOBOMB_BUDDY_TALK OBJ_GOOMBA_WALK OBJ_STOMPED OBJ_KOOPA_WALK OBJ_KOOPA_THE_QUICK_WALK
OBJ_KOOPA_TALK OBJ_KOOPA_DAMAGE OBJ_KING_BOBOMB OBJ_KING_BOBOMB_TALK OBJ_KING_BOBOMB_JUMP OBJ_WATER_BOMB_BOUNCING
OBJ_PIRANHA_PLANT_APPEAR OBJ_PIRANHA_PLANT_SHRINK OBJ_CANNON1 OBJ_CANNON2 OBJ_CANNON3 OBJ_CANNON4 OBJ_POUNDING_CANNON
OBJ_BIRD_CHIRP3 OBJ_DYING_ENEMY1 OBJ_DYING_ENEMY2 OBJ_DEFAULT_DEATH OBJ_ENEMY_DEATH_HIGH OBJ_ENEMY_DEATH_LOW
OBJ_ENEMY_DEFEAT_SHRINK OBJ_SOMETHING_LANDING OBJ_DIVING_IN_WATER OBJ_DIVING_INTO_WATER OBJ_WALKING_WATER
OBJ_POUNDING1 OBJ_POUNDING_LOUD
OBJ2_PIRANHA_PLANT_BITE OBJ2_PIRANHA_PLANT_DYING OBJ2_KING_BOBOMB_DAMAGE OBJ2_BIRD_CHIRP1 OBJ2_BOSS_DIALOG_GRUNT
AIR_BOBOMB_LIT_FUSE AIR_LAKITU_FLY_ AIR_CASTLE_OUTDOORS_AMBIENT
GENERAL2_BOBOMB_EXPLOSION GENERAL2_PURPLE_SWITCH GENERAL2_BIRD_CHIRP2 GENERAL2_SWITCH_TICK_FAST GENERAL2_SWITCH_TICK_SLOW
GENERAL2_RIGHT_ANSWER
ENV_WATERFALL1 ENV_WATERFALL2 ENV_WATER ENV_STAR ENV_SLIDING
MOVING_TERRAIN_SLIDE MOVING_SLIDE_DOWN_POLE MOVING_SLIDE_DOWN_TREE MOVING_AIM_CANNON MOVING_FLYING
MOVING_ALMOST_DROWNING MOVING_TERRAIN_RIDING_SHELL MOVING_SHOCKED
""".split()


# Mario's sounds for what these levels do not have
NOT_HERE = ("ACTION_METAL_", "SHRINK_INTO_BBH", "FLYING_FAST", "QUICKSAND", "CLAP_HANDS_COLD", "HANGING_STEP",
            "ACTION_TELEPORT", "MARIO_COUGHING", "MARIO_ON_FIRE", "PANTING_COLD", "MOVING_LAVA", "RIDING_SHELL_LAVA",
            # the title screen and game over (not ported), Yoshi, sounds nothing plays
            "MARIO_HELLO", "PRESS_START_TO_PLAY", "MARIO_GAME_OVER", "TWIRL_BOUNCE", "SNORING3", "MARIO_FACE",
            "HAND_APPEAR", "HAND_DISAPPEAR", "CAMERA_UNUSED", "YOSHI", "ENTER_HOLE", "MENU_UNK0C",
            "MARIO_CASTLE_WARP2", "PANTING+")


def needed(name):
    base = name.split("+")[0][len("SOUND_"):]
    return base in NEEDED or any(n.endswith("_") and base.startswith(n) for n in NEEDED)


def tier(key, name):
    """0 first; 9 never (levels not ported yet, the ending)."""
    bank, sid = key
    if name == "SOUND_PEACH_DEAR_MARIO":
        return 2  # the intro's letter
    if "PEACH" in name or "BOWSER" in name or "PYRAMID" in name or "EYEROK" in name or "THANK_YOU" in name \
            or "CREDITS" in name or "VOLCANO" in name or "QUICKSAND" in name or "MOVINGSAND" in name \
            or "LAVA" in name or "ITS_A_ME" in name:
        return 9
    if bank in (0, 1) and (sid < 0x38 or 0x60 <= sid < 0x68) and (sid & 7) in ABSENT_TERRAIN:
        return 9
    if any(w in name for w in NOT_HERE):
        return 9
    if bank in (7, 0):
        return 0
    if bank == 2:
        return 1
    if needed(name):
        return 2
    if bank in (1, 3):
        return 3
    return 5


# Long ones that must stay whole: their length (s) and a rate that keeps them under the 65535
# samples an SCSP voice plays
WHOLE = {"SOUND_PEACH_DEAR_MARIO": (7.2, 9000)}


def rate_of(key, name):
    if name in WHOLE:
        return WHOLE[name][1]
    # Voices and the menus keep their highs; footsteps, hits and objects do well enough at 8 kHz
    return RATE if key[0] in (2, 7) else LOW_RATE


def cap(key, name, continuous):
    """Seconds a sound may last in sound RAM: a continuous one loops what is kept."""
    if name in WHOLE:
        return WHOLE[name][0]
    if continuous:
        return 0.5
    if key[0] in (2, 7):
        return 1.0
    return 0.7 if tier(key, name) <= 2 else 0.5


def sounds():
    text = open(os.path.join(SM64, "include", "sounds.h")).read()
    named = {}
    for m in re.finditer(r"#define\s+(SOUND_\w+)\s+/\*.*?\*/\s+SOUND_ARG_LOAD\((\w+),\s*(\w+),\s*(\w+),\s*([^)]*)\)", text):
        name, bank, sid, prio, flags = m.groups()
        bank = {"SOUND_BANK_ACTION": 0, "SOUND_BANK_MOVING": 1, "SOUND_BANK_VOICE": 2, "SOUND_BANK_GENERAL": 3,
                "SOUND_BANK_ENV": 4, "SOUND_BANK_OBJ": 5, "SOUND_BANK_AIR": 6, "SOUND_BANK_MENU": 7,
                "SOUND_BANK_GENERAL2": 8, "SOUND_BANK_OBJ2": 9}[bank]
        f = 0
        for flag in re.findall(r"SOUND_\w+", flags):
            f |= {"SOUND_NO_VOLUME_LOSS": 0x1000000, "SOUND_VIBRATO": 0x2000000, "SOUND_NO_PRIORITY_LOSS": 0x4000000,
                  "SOUND_CONSTANT_FREQUENCY": 0x8000000, "SOUND_LOWER_BACKGROUND_MUSIC": 0x10,
                  "SOUND_NO_ECHO": 0x20, "SOUND_DISCRETE": 0x80}[flag]
        named[(bank, int(sid, 0))] = (name, int(prio, 0), f)
    out = dict(named)
    for bank, count in BANK_IDS.items():
        prev = None
        for sid in range(count):
            if (bank, sid) in named:
                prev = named[(bank, sid)]
            elif prev is not None:
                out[(bank, sid)] = (prev[0] + "+%d" % sid, prev[1], prev[2])
    return out


def render(key, info):
    bank, sid = key
    name, prio, flags = info
    bits = (bank << 28) | (sid << 16) | (prio << 8) | flags | 1
    raw = os.path.join(WORK, "%d_%02x.raw" % (bank, sid))
    r = subprocess.run([RENDER, DATA, "sfx", hex(bits), raw, str(LOOP_HOLD)], capture_output=True, text=True)
    m = re.search(r"rate (\d+) samples (\d+)", r.stdout)
    return key, int(m.group(1)), raw, not (flags & SOUND_DISCRETE)


def resample(src, rate_in, rate_out, seconds):
    n_out = int(len(src) * rate_out / rate_in)
    n_out = min(n_out, int(seconds * rate_out))
    out = bytearray(n_out)
    step = rate_in / rate_out
    for i in range(n_out):
        # Box filter over the input span: enough against aliasing for this
        a = int(i * step)
        b = max(a + 1, int((i + 1) * step))
        seg = src[a:b]
        v = sum(seg) / len(seg) if seg else 0
        # Last 30 ms of a cut-off sound fade out
        tail = n_out - i
        if n_out < len(src) * rate_out / rate_in and tail < rate_out * 0.03:
            v *= tail / (rate_out * 0.03)
        out[i] = int(max(-128, min(127, round(v / 256)))) & 0xFF
    return bytes(out)


# IMA ADPCM, 4 bits a sample: the cart store holds twice as much. sat_audio.c decodes a sound
# into sound RAM the first time it plays (each sound starts afresh: predictor 0, index 0).
IMA_STEP = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88,
            97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
            724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660,
            4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
            18500, 20350, 22385, 24623, 27086, 29794, 32767]
IMA_INDEX = [-1, -1, -1, -1, 2, 4, 6, 8]


def ima_encode(pcm8):
    """8-bit signed samples (bytes) to IMA nibbles, high nibble first; as decoded, then 8-bit"""
    pred, index, out, nib = 0, 0, bytearray(), []
    for b in pcm8:
        x = (b - 256 if b >= 128 else b) << 8
        step = IMA_STEP[index]
        diff = x - pred
        code = 0
        if diff < 0:
            code = 8
            diff = -diff
        delta = step >> 3
        if diff >= step:
            code |= 4
            diff -= step
            delta += step
        if diff >= step >> 1:
            code |= 2
            diff -= step >> 1
            delta += step >> 1
        if diff >= step >> 2:
            code |= 1
            delta += step >> 2
        pred = max(-32768, min(32767, pred - delta if code & 8 else pred + delta))
        index = max(0, min(88, index + IMA_INDEX[code & 7]))
        nib.append(code)
    if len(nib) & 1:
        nib.append(0)
    for i in range(0, len(nib), 2):
        out.append((nib[i] << 4) | nib[i + 1])
    return bytes(out)


def loop_clip(src, rate_in, rate_out, seconds):
    """A continuous sound loops what is kept: a stretch from past its attack, whose end blends into
    the samples just before its start, so that the loop point has no seam (it pulsed twice a
    second with the sound's start and end as they came)."""
    fade = int(0.05 * rate_in)
    want = int(seconds * rate_in)
    start = min(int(0.2 * rate_in), max(0, len(src) - want - fade))
    start = max(start, fade)
    body = list(src[start:start + want])
    pre = src[start - fade:start]
    if len(body) > fade and len(pre) == fade:
        for i in range(fade):
            t = (i + 1) / fade
            body[len(body) - fade + i] = int(body[len(body) - fade + i] * (1 - t) + pre[i] * t)
    return resample(body, rate_in, rate_out, seconds)[:0xFFFE]


def main():
    os.makedirs(WORK, exist_ok=True)
    table = sounds()
    with ThreadPoolExecutor(os.cpu_count()) as ex:
        results = list(ex.map(lambda kv: render(*kv), sorted(table.items())))
    clips = {}
    for key, rate, raw, cont in results:
        data = open(raw, "rb").read()
        src = struct.unpack("<%dh" % (len(data) // 2), data)
        if len(src) == 0:
            continue
        clips[key] = (rate, src, cont)
    total32 = sum(len(c[1]) for c in clips.values())
    print("%d sounds, %d audible, %.1f s in all" % (len(table), len(clips), total32 / 32000.0), file=sys.stderr)

    # Sound RAM for good: Mario and the menus, by tier, as long as it lasts
    def rank(k):
        name = table[k][0]
        base = name.split("+")[0][len("SOUND_"):]
        return (tier(k, name), NEEDED.index(base) if base in NEEDED else len(NEEDED), k)

    def size(k):
        name = table[k][0]
        r = rate_of(k, name)
        n = min(len(clips[k][1]) * r // clips[k][0], int(cap(k, name, clips[k][2]) * r))
        return (n + 1) & ~1

    order = sorted(clips, key=rank)
    pinned, psize = [], 0
    for key in order:
        if tier(key, table[key][0]) <= 1 and psize + size(key) <= PINNED:
            pinned.append(key)
            psize += size(key)
    pinned_set = set(pinned)

    # One pack per level for the cart, loaded from the CD as the level starts (sat_audio.c):
    # what did not fit in sound RAM of Mario's and the menus', the level's objects' sounds, then
    # what the rest of the game may play anywhere (sfx_usage.py). Pack 0 is for levels with none.
    folders = re.findall(r"levels/(\w+)/script\.c", open(os.path.join(ROOT, "saturn", "build_objs.sh")).read())
    common, per_level = sfx_usage.usage(SM64, folders)
    base_of = lambda k: table[k][0].split("+")[0]
    absent = lambda k: k[0] in (0, 1) and (k[1] < 0x38 or 0x60 <= k[1] < 0x68) and (k[1] & 7) in ABSENT_TERRAIN

    def pack_for(level_sounds):
        first = [k for k in order if k not in pinned_set and tier(k, table[k][0]) <= 1]
        mine = [k for k in order if k not in pinned_set and base_of(k) in level_sounds and not absent(k)]
        rest = [k for k in order if k not in pinned_set and base_of(k) in common and tier(k, table[k][0]) < 9]
        keys, total, seen = [], 0, set()
        for k in first + mine + rest:
            n = size(k)
            if k in seen or n > CACHE or total + n // 2 + 4 > CART_STORE:
                continue
            seen.add(k)
            keys.append(k)
            total += n // 2 + 4
        left = [table[k][0] for k in mine + rest if k not in seen]
        return keys, sorted(set(left))

    packs = {0: pack_for(set())}
    for level, sounds_here in sorted(per_level.items()):
        packs[level] = pack_for(sounds_here)

    def pack(keys, adpcm):
        blob, at = bytearray(), {}
        for key in keys:
            src_rate, src, cont = clips[key]
            rate = rate_of(key, table[key][0])
            if cont:
                pcm = loop_clip(src, src_rate, rate, cap(key, table[key][0], cont))
            else:
                pcm = resample(src, src_rate, rate, cap(key, table[key][0], cont))[:0xFFFE]
            pcm = pcm[:len(pcm) & ~1]
            at[key] = (len(blob), len(pcm), cont)
            blob += ima_encode(pcm) if adpcm else pcm
            if len(blob) & 3:
                blob += b"\0" * (4 - (len(blob) & 3))
        return blob, at

    cd = os.path.join(ROOT, "saturn", "cd")
    os.makedirs(cd, exist_ok=True)
    for old in os.listdir(cd):
        if re.match(r"SFX\w*\.BIN$", old):
            os.remove(os.path.join(cd, old))
    pblob, pat = pack(pinned, False)
    open(os.path.join(cd, "SFXP.BIN"), "wb").write(pblob)
    print("sound RAM: %d sounds, %d KB" % (len(pinned), len(pblob) // 1024), file=sys.stderr)

    def entries(f, var, keys, at, storage="static "):
        f.write("%sconst struct SatSfx %s[] = {\n" % (storage, var))
        for key in sorted(keys):
            off, n, cont = at[key]
            f.write("    { 0x%05X, %5d, %d, 0x%02X, %d, %5d }, // %s\n" % (
                off, n, key[0], key[1], 1 if cont else 0, rate_of(key, table[key][0]), table[key][0]))
        f.write("};\n")

    # The title screen's: in its overlay (sm64sat.x .title), copied into sound RAM's cache while
    # the title runs (sat_audio.c sat_sfx_title())
    title_keys = sorted(k for k in clips if table[k][0] in TITLE_SOUNDS)
    tblob, tat = bytearray(), {}
    for key in title_keys:
        src_rate, src, cont = clips[key]
        pcm = resample(src, src_rate, RATE, TITLE_SOUNDS[table[key][0]])[:0xFFFE]
        pcm = pcm[:len(pcm) & ~1]
        tat[key] = (len(tblob), len(pcm), cont)
        tblob += pcm
        if len(tblob) & 3:
            tblob += b"\0" * (4 - (len(tblob) & 3))
    with open(os.path.join(ROOT, "saturn", "src", "sm64_title_sfx.c"), "w") as f:
        f.write("// GENERATED by saturn/audio/build_sfx.py -- do not edit.\n")
        f.write("// The title screen's sound effects (8-bit PCM): the samples in the title's overlay\n")
        f.write("// (.title_data, sm64sat.x), the table resident.\n")
        f.write("#include \"sat_sfx_table.h\"\n")
        f.write("const unsigned char sat_title_sfx_pcm[%d] __attribute__((section(\".title_data\"), aligned(4))) = {\n" % len(tblob))
        for i in range(0, len(tblob), 24):
            f.write("    " + ", ".join(str(b) for b in tblob[i:i + 24]) + ",\n")
        f.write("};\n")
        f.write("const unsigned int sat_title_sfx_bytes = %d;\n" % len(tblob))
        entries(f, "sat_title_sfx", title_keys, tat, "")
        f.write("const struct SatSfxPack sat_title_pack = { -3, %d, sat_title_sfx };\n" % len(title_keys))
    print("title: %d sounds, %d KB" % (len(title_keys), len(tblob) // 1024), file=sys.stderr)

    with open(os.path.join(ROOT, "saturn", "src", "sat_sfx_table.h"), "w") as f:
        f.write("// GENERATED by saturn/audio/build_sfx.py -- do not edit.\n")
        f.write("// Sound effects as 8-bit PCM: in sound RAM from 0 for good (cd/SFXP.BIN), or in the\n")
        f.write("// level's pack (cd/SFX_nn.BIN, IMA ADPCM, in the cart), decoded into sound RAM when played.\n")
        f.write("#define SAT_SFX_PINNED_BYTES %d\n" % len(pblob))
        f.write("struct SatSfx {\n    unsigned int offset;   // in sound RAM, or in the pack\n"
                "    unsigned short length; // samples\n    unsigned char bank, id;\n"
                "    unsigned char loop;    // continuous: loops while asked for\n"
                "    unsigned short rate;   // Hz\n};\n")
        f.write("struct SatSfxPack {\n    short level; // LEVEL_*, 0: any other\n    unsigned short count;\n"
                "    const struct SatSfx *sfx;\n};\n")
        entries(f, "sat_sfx_pinned", pinned, pat)
        f.write("#define SAT_SFX_PINNED_COUNT %d\n" % len(pinned))
        most = 0
        for level, (keys, left) in packs.items():
            blob, at = pack(keys, True)
            open(os.path.join(cd, "SFX_%02d.BIN" % level), "wb").write(blob)
            entries(f, "sat_sfx_pack_%d" % level, keys, at)
            most = max(most, len(keys))
            print("pack %2d: %d sounds, %d KB; left out %d: %s" % (level, len(keys), len(blob) // 1024, len(left),
                                                                  " ".join(left)), file=sys.stderr)
        f.write("static const struct SatSfxPack sat_sfx_packs[] = {\n")
        for level, (keys, _) in packs.items():
            f.write("    { %d, %d, sat_sfx_pack_%d },\n" % (level, len(keys), level))
        f.write("};\n#define SAT_SFX_PACKS %d\n#define SAT_SFX_PACK_MOST %d\n" % (len(packs), most))


if __name__ == "__main__":
    main()
