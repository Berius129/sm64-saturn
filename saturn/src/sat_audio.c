// Music as CD audio. saturn/audio/build_music.sh renders every sequence with the game's own
// audio engine into a track of its own (track n + 1 is sequence n); here the CD block plays
// them and the SCSP mixes the CD's sound in. sm64_audio.c decides what plays.
//
// A looping song is its intro and one pass of its loop: it plays once from the start, then the
// loop's sectors on repeat (sat_music_loops.h, from the renderer). Nothing but the start of the
// game reads from the disc, so the drive is free for this.
#include <yaul.h>

#include <stdint.h>
#include <string.h>

#include "sat_bridge.h"
#include "sat_music_loops.h"

// libyaul's own (cd-block-internal.h)
struct cd_block_regs {
    uint16_t dtr, hirq, hirq_mask, cr1, cr2, cr3, cr4;
};

#define CD_HIRQ (*(volatile uint16_t *) CD_BLOCK(0x0008UL))
#define CD_DTR (*(volatile uint16_t *) CD_BLOCK(0x0000UL))
#define HIRQ_PEND 0x0010 // CD playback completed

// SCSP: slot registers 0x20 bytes apart; 0x16 holds DISDL, DIPAN, EFSDL (bits 7-5), EFPAN (4-0).
// The effect levels of slots 16 and 17 are those of EXTS0 and EXTS1, the CD's left and right.
#define SCSP_REG(o) (*(volatile uint16_t *) (0x25B00000UL + (o)))
#define SCSP_MVOL 0x400
#define SCSP_EXTS_L (16 * 0x20 + 0x16)
#define SCSP_EXTS_R (17 * 0x20 + 0x16)
#define PAN_LEFT 0x1F  // right side silent
#define PAN_RIGHT 0x0F // left side silent

#define PLAY_ONCE 0x00
#define PLAY_FOREVER 0x0F // play mode: repeat count, 15 = without end

static uint32_t _track_fad[100]; // INDEX 01 of each track (0 when absent)
static uint32_t _leadout_fad;
static bool _ready;

static int _seq = -1;     // what is playing
static bool _intro;       // playing once, the loop to follow
static bool _once;        // a jingle: playing once, then sat_music_update() reports its end
static int32_t _level;    // EXTS send level, 8.8 fixed (0 .. 7 << 8)
static int32_t _target, _step;

static void _toc_read(void) {
    uint16_t words = 0;
    uint16_t w[204];
    uint32_t i;

    if (cd_block_cmd_toc_get(NULL, &words) != 0) {
        return;
    }
    for (i = 0; i < words && i < 204; i++) {
        w[i] = CD_DTR;
    }
    cd_block_cmd_data_transfer_end();
    // 102 entries of control/address (8 bits) and FAD (24): tracks 1-99, then the first
    // track, the last track and the lead-out
    for (i = 0; i < 99; i++) {
        const uint32_t e = ((uint32_t) w[i * 2] << 16) | w[i * 2 + 1];

        _track_fad[i + 1] = e == 0xFFFFFFFF ? 0 : e & 0xFFFFFF;
    }
    _leadout_fad = (((uint32_t) w[101 * 2] << 16) | w[101 * 2 + 1]) & 0xFFFFFF;
}

static void _send_level(int32_t level8) {
    const uint16_t sdl = (uint16_t) ((level8 + 128) >> 8) & 7;

    SCSP_REG(SCSP_EXTS_L) = (sdl << 5) | PAN_LEFT;
    SCSP_REG(SCSP_EXTS_R) = (sdl << 5) | PAN_RIGHT;
}

void sat_music_init(void) {
    SCSP_REG(SCSP_MVOL) = 0x000F; // master volume up (4 Mbit sound RAM, 16-bit DAC)
    _level = _target = 7 << 8;
    _send_level(_level);
    // CD sectors to nowhere: audio needs no buffering, and a connected filter would fill up
    cd_block_cmd_cd_dev_connection_set(0xFF);
    _toc_read();
    _ready = _track_fad[2] != 0;
}

// The track's sectors, pregap of the next one left out
static uint32_t _track_end(int track) {
    return track + 1 < 100 && _track_fad[track + 1] != 0 ? _track_fad[track + 1] - 150 : _leadout_fad;
}

// A command the CD block was too busy for (still seeking for the one before: a level change
// stops one track and starts the next within frames) is sent again by sat_music_update()
static struct {
    bool on, stop;
    uint32_t fad, end;
    int mode;
} _pending;

// When the play command went out, and how long the drive takes over the range
static uint32_t _start_vbl, _length_vbl;

static bool _send(void) {
    int r;

    if (_pending.stop) {
        r = cd_block_cmd_disk_seek(0xFFFFFF); // pause where it is
    } else {
        CD_HIRQ = (uint16_t) ~HIRQ_PEND; // HIRQ: writing 0 clears a flag
        r = cd_block_cmd_disk_play(_pending.mode, _pending.fad, _pending.end - _pending.fad);
    }
    _pending.on = r != 0;
    if (!_pending.on && !_pending.stop) {
        _start_vbl = sat_vblank_count();
        _length_vbl = (_pending.end - _pending.fad) * 60 / 75; // 75 sectors a second
    }
    return !_pending.on;
}

static void _play(uint32_t fad, uint32_t end, int mode) {
    if (end <= fad) {
        return;
    }
    _pending.stop = false;
    _pending.fad = fad;
    _pending.end = end;
    _pending.mode = mode;
    _send();
}

void sat_music_play(int seq, int loop) {
    const int track = seq + 1;
    const int start = seq >= 0 && seq < SAT_MUSIC_SEQS ? sat_music_loop[seq] : -1;

    if (!_ready || track < 2 || track >= 100 || _track_fad[track] == 0) {
        return;
    }
    _seq = seq;
    // Without a loop of its own it plays once whatever was asked, and its end is reported
    _once = !loop || start < 0;
    _target = 7 << 8;
    _level = _target;
    _send_level(_level);
    if (loop && start >= 0 && start <= 8) {
        // The loop starts right away: the whole of it on repeat
        _intro = false;
        _play(_track_fad[track] + start, _track_end(track), PLAY_FOREVER);
    } else {
        // Once through; the loop (if any) when it is over
        _intro = loop && start >= 0;
        _play(_track_fad[track], _track_end(track), PLAY_ONCE);
    }
}

// After a read from the disc (sat_sfx_level()): the drive stopped playing, and reading
// connected it to a filter again. The track starts over.
void sat_music_resume(void) {
    const int seq = _seq;

    cd_block_cmd_cd_dev_connection_set(0xFF);
    _pending.on = false;
    if (seq >= 0) {
        _seq = -1;
        sat_music_play(seq, !_once);
    }
}

void sat_music_stop(void) {
    if (_seq >= 0 || _pending.on) {
        _pending.stop = true;
        _send();
    }
    _seq = -1;
    _intro = _once = false;
}

void sat_music_fade(int level, int frames) {
    _target = (level < 0 ? 0 : (level > 7 ? 7 : level)) << 8;
    _step = frames > 0 ? (_target - _level) / frames : _target - _level;
    if (_step == 0) {
        _step = _target > _level ? 1 : -1;
    }
}

int sat_music_update(void) {
    int ended = 0;

    if (_pending.on && !_send()) {
        return 0; // still busy: the end of a track is not looked at before it starts
    }

    if (_level != _target) {
        _level += _step;
        if ((_step > 0 && _level > _target) || (_step < 0 && _level < _target)) {
            _level = _target;
        }
        _send_level(_level);
    }
    // The end of a range played once. PEND alone is no proof: stopping the track before raises
    // it as well, after this one has started (the star select's jingle ended at once). So it
    // counts from a second before the range should be over, and the time alone a while after.
    const uint32_t elapsed = sat_vblank_count() - _start_vbl;

    if (_seq >= 0 && (_intro || _once) && elapsed + 60 >= _length_vbl
        && ((CD_HIRQ & HIRQ_PEND) || elapsed > _length_vbl + 180)) {
        const int track = _seq + 1;

        if (_intro) {
            _intro = false;
            _play(_track_fad[track] + sat_music_loop[_seq], _track_end(track), PLAY_FOREVER);
        } else {
            _seq = -1;
            _once = false;
            ended = 1;
        }
    }
    return ended;
}

// ---- Sound effects: SCSP voices playing samples from sound RAM ----
// saturn/audio/build_sfx.py renders every sound effect with the game's audio engine (as the
// sound player sequence plays it for play_sound()): Mario's and the menus' stay in sound RAM
// for good (cd/SFXP.BIN, 8-bit PCM from address 0); the rest come in one pack per level
// (cd/SFX_nn.BIN, IMA ADPCM), read into the cart as the level starts (sat_sfx_level()) and
// decoded into a cache at the top of sound RAM the first time they play.
// sm64_audio.c turns the game's play_sound() calls into sat_sfx_*().
#include "sat_sfx_table.h"

#define SOUND_RAM ((volatile uint16_t *) 0x25A00000UL)
#define SOUND_RAM_SIZE 0x80000
#define CACHE_BASE ((SAT_SFX_PINNED_BYTES + 0xFF) & ~0xFF)
#define CACHE_END (SOUND_RAM_SIZE - 0x100) // the last 256 bytes: silence
#define VOICES 16                          // slots 0-15 (16 and 17 carry the CD's level)

#define SLOT(n, r) (*(volatile uint16_t *) (0x25B00000UL + (n) * 0x20 + (r)))
#define SCSP_MPRO ((volatile uint16_t *) 0x25B00800UL) // DSP microprogram: 128 steps of 64 bits
#define SCSP_MPRO_BYTES 0x400
#define KYONEX 0x1000
#define KYONB 0x0800
#define LPCTL_LOOP 0x0020
#define PCM8B 0x0010

struct Voice {
    const float *pos;
    uint32_t bits;      // what play_sound() asked for (bank, id, priority, flags)
    uint32_t end_vbl;   // a sound that plays once is over then
    uint32_t last_req;  // a continuous one: when it was last asked for (game frames)
    uint32_t start, bytes; // where its sample is in sound RAM
    int16_t sfx;        // a sound as _sfx_index has it, -1 free
    uint8_t loop;
};

static struct Voice _voice[VOICES];
static int32_t _sample_at(int s);
static void _use_pack(const struct SatSfxPack *p);
// (bank, id) -> sat_sfx_pinned[] index, PACK | index in the pack's table, or -1
#define PACK 0x4000
static int16_t _sfx_index[10][128];
static const struct SatSfxPack *_pack; // in the cart now
static bool _pack_resident;            // ... or already in sound RAM's cache (the title's)
extern const unsigned char sat_title_sfx_pcm[]; // sm64_title_sfx.c, in the title's overlay
extern const unsigned int sat_title_sfx_bytes;
extern const struct SatSfxPack sat_title_pack;
static int32_t _cache_at[SAT_SFX_PACK_MOST]; // where a pack's sound sits in the cache, or -1

static inline const struct SatSfx *_entry(int s) {
    return (s & PACK) ? &_pack->sfx[s & ~PACK] : &sat_sfx_pinned[s];
}
static uint32_t _cache_cursor = CACHE_BASE;
static const uint8_t *_cart_store;
static uint32_t _frame;
static bool _sfx_ready;

void sat_sfx_init(const void *pinned, unsigned int pinned_bytes, const void *cart_store) {
    const uint16_t *src = (const uint16_t *) pinned;
    uint32_t i;

    // The BIOS left its own sound driver running on the 68000, which owns the SCSP: stop it
    smpc_smc_call(SMPC_SMC_SNDOFF);
    // and its DSP program, which kept writing its ring buffer into sound RAM, over our samples:
    // some sounds (the dialogs' pages, pipes) played that instead, a loud beep. All NOPs: the
    // CD's sound reaches slots 16 and 17 without it.
    for (i = 0; i < SCSP_MPRO_BYTES / 2; i++) {
        SCSP_MPRO[i] = 0;
    }
    // and leaves its slots set up. KYONEX keys every slot on or off by its KYONB at once, so a
    // slot of the BIOS still marked on started over (garbage, at full level) with every sound
    // of ours: all 32 marked off, with no direct output. Slots 16 and 17 keep their effect
    // levels, the CD's.
    for (i = 0; i < 32; i++) {
        SLOT(i, 0x00) = 0;
        SLOT(i, 0x16) = (i == 16 || i == 17) ? SLOT(i, 0x16) & 0x00FF : 0;
    }
    SLOT(0, 0x00) = KYONEX; // key off, all of them
    for (i = 0; i < VOICES; i++) {
        _voice[i].sfx = -1;
    }
    for (i = 0; i < pinned_bytes / 2 && i < CACHE_BASE / 2; i++) {
        SOUND_RAM[i] = src[i];
    }
    for (i = CACHE_END / 2; i < SOUND_RAM_SIZE / 2; i++) {
        SOUND_RAM[i] = 0;
    }
    _cart_store = (const uint8_t *) cart_store;
    _sfx_ready = true;
    _use_pack(&sat_sfx_packs[0]); // read at boot
}

// IMA ADPCM, as build_sfx.py encodes it: 4 bits a sample, high nibble first
static const uint16_t _ima_step[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
    107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428,
    4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
    22385, 24623, 27086, 29794, 32767,
};
static const int8_t _ima_index[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

static void _decode(const uint8_t *src, uint32_t samples, uint32_t dst) {
    volatile uint16_t *out = SOUND_RAM + dst / 2;
    int32_t pred = 0, index = 0;
    uint32_t i;

    for (i = 0; i < samples; i += 2) {
        const uint32_t byte = *src++;
        uint32_t pair = 0;
        int k;

        for (k = 0; k < 2; k++) {
            const uint32_t code = k == 0 ? byte >> 4 : byte & 0xF;
            const int32_t step = _ima_step[index];
            int32_t delta = step >> 3;

            if (code & 4) delta += step;
            if (code & 2) delta += step >> 1;
            if (code & 1) delta += step >> 2;
            pred += (code & 8) ? -delta : delta;
            pred = pred < -32768 ? -32768 : (pred > 32767 ? 32767 : pred);
            index += _ima_index[code & 7];
            index = index < 0 ? 0 : (index > 88 ? 88 : index);
            pair = (pair << 8) | ((uint32_t) (pred >> 8) & 0xFF);
        }
        *out++ = (uint16_t) pair;
    }
}

static void _key_off(int v) {
    SLOT(v, 0x00) = (SLOT(v, 0x00) & ~KYONB) | KYONEX;
}

// The pack now in the cart: every sound of the old one stops, the cache starts empty
static void _use_pack(const struct SatSfxPack *p) {
    uint32_t i;

    for (i = 0; i < VOICES; i++) {
        if (_voice[i].sfx >= 0 && (_voice[i].sfx & PACK)) {
            _key_off(i);
            _voice[i].sfx = -1;
        }
    }
    _pack = p;
    _pack_resident = false;
    memset(_sfx_index, 0xFF, sizeof(_sfx_index));
    for (i = 0; i < SAT_SFX_PINNED_COUNT; i++) {
        _sfx_index[sat_sfx_pinned[i].bank][sat_sfx_pinned[i].id & 0x7F] = (int16_t) i;
    }
    for (i = 0; i < p->count; i++) {
        _sfx_index[p->sfx[i].bank][p->sfx[i].id & 0x7F] = (int16_t) (PACK | i);
    }
    for (i = 0; i < SAT_SFX_PACK_MOST; i++) {
        _cache_at[i] = -1;
    }
    _cache_cursor = CACHE_BASE;
    // Peach's letter (SOUND_PEACH_DEAR_MARIO) is the first sound of a new game and seven seconds
    // long: decoded now, not as the letter opens (about 90 ms)
    if (_sfx_index[2][0x28] >= 0) {
        _sample_at(_sfx_index[2][0x28]);
    }
}

// The title's own sounds, from its overlay (just read into the cart) into sound RAM's cache
void sat_sfx_title(void) {
    const uint16_t *src = (const uint16_t *) sat_title_sfx_pcm;
    uint32_t i;

    if (!_sfx_ready || sat_title_sfx_bytes > CACHE_END - CACHE_BASE) {
        return;
    }
    _use_pack(&sat_title_pack);
    for (i = 0; i < sat_title_sfx_bytes / 2; i++) {
        SOUND_RAM[CACHE_BASE / 2 + i] = src[i];
    }
    _pack_resident = true;
}

// The title overlay took the cart: no pack until the next level reads one
void sat_sfx_forget(void) {
    static const struct SatSfxPack none = { -2, 0, NULL };
    uint32_t i;

    if (!_sfx_ready) {
        return;
    }
    for (i = 0; i < VOICES; i++) {
        if (_voice[i].sfx >= 0 && (_voice[i].sfx & PACK)) {
            _key_off(i);
            _voice[i].sfx = -1;
        }
    }
    _pack = &none;
    _pack_resident = false;
    memset(_sfx_index, 0xFF, sizeof(_sfx_index));
    for (i = 0; i < SAT_SFX_PINNED_COUNT; i++) {
        _sfx_index[sat_sfx_pinned[i].bank][sat_sfx_pinned[i].id & 0x7F] = (int16_t) i;
    }
}

// As a level starts (its area's terrain loads, the screen black): its pack, from the CD. The
// drive stops the music to read it, about a second; the track starts over after.
void sat_sfx_level(int level) {
    const struct SatSfxPack *p = &sat_sfx_packs[0];
    char name[16];
    uint32_t i;

    // Not while the title's overlay has the cart
    if (!_sfx_ready || gSatNativeOff) {
        return;
    }
    for (i = 0; i < SAT_SFX_PACKS; i++) {
        if (sat_sfx_packs[i].level == level) {
            p = &sat_sfx_packs[i];
        }
    }
    if (p == _pack) {
        return;
    }
    for (i = 0; i < VOICES; i++) {
        if (_voice[i].sfx >= 0 && (_voice[i].sfx & PACK)) {
            _key_off(i);
            _voice[i].sfx = -1;
        }
    }
    name[0] = 'S', name[1] = 'F', name[2] = 'X', name[3] = '_';
    name[4] = (char) ('0' + p->level / 10), name[5] = (char) ('0' + p->level % 10);
    name[6] = '.', name[7] = 'B', name[8] = 'I', name[9] = 'N', name[10] = 0;
    if (sat_cd_load(name, (void *) _cart_store, SAT_SFX_CART_MAX) < 0) {
        p = &sat_sfx_packs[0]; // the cart holds no pack now: none of them plays
        _pack = p;
        memset(_sfx_index, 0xFF, sizeof(_sfx_index));
        for (i = 0; i < SAT_SFX_PINNED_COUNT; i++) {
            _sfx_index[sat_sfx_pinned[i].bank][sat_sfx_pinned[i].id & 0x7F] = (int16_t) i;
        }
    } else {
        _use_pack(p);
    }
    sat_music_resume();
}

// Where the sound's sample is in sound RAM: a cold one is decoded into the cache first,
// over the oldest there (and whatever voice still plays from that)
static int32_t _sample_at(int s) {
    const struct SatSfx *e = _entry(s);
    const uint32_t bytes = (e->length + 1) & ~1u;
    const int k = s & ~PACK;
    uint32_t at, i;

    if (!(s & PACK)) {
        return (int32_t) e->offset;
    }
    if (_pack_resident) {
        return (int32_t) (CACHE_BASE + e->offset);
    }
    if (_cache_at[k] >= 0) {
        return _cache_at[k];
    }
    if (bytes > CACHE_END - CACHE_BASE) {
        return -1;
    }
    if (_cache_cursor + bytes > CACHE_END) {
        _cache_cursor = CACHE_BASE;
    }
    at = _cache_cursor;
    _cache_cursor = (at + bytes + 3) & ~3u;
    for (i = 0; i < _pack->count; i++) {
        if (_cache_at[i] >= 0 && (uint32_t) _cache_at[i] < at + bytes
            && (uint32_t) _cache_at[i] + ((_pack->sfx[i].length + 1) & ~1u) > at) {
            _cache_at[i] = -1;
        }
    }
    for (i = 0; i < VOICES; i++) {
        if (_voice[i].sfx >= 0 && _voice[i].start < at + bytes && _voice[i].start + _voice[i].bytes > at) {
            _key_off(i);
            _voice[i].sfx = -1;
        }
    }
    _decode(_cart_store + e->offset, e->length, at);
    _cache_at[k] = (int32_t) at;
    return (int32_t) at;
}

// 0 .. 255 attenuation (0.375 dB steps) and the pan from where the sound is relative to the camera
static void _place(int v) {
    const struct Voice *vo = &_voice[v];
    uint32_t tl = 0, pan = 0;

    if (vo->pos != NULL && !(vo->bits & 0x1000000)) { // SOUND_NO_VOLUME_LOSS
        const float x = vo->pos[0], y = vo->pos[1], z = vo->pos[2];
        const float ax = x < 0 ? -x : x, ay = y < 0 ? -y : y, az = z < 0 ? -z : z;
        // Distance as the larger axis plus half the others: close enough, and no square root
        const float big = ax > ay ? (ax > az ? ax : az) : (ay > az ? ay : az);
        const float d = big + 0.5f * (ax + ay + az - big);
        const int32_t far = (int32_t) d - 500;

        if (far > 0) {
            tl = far >= 4000 ? 255 : (uint32_t) far * 110 / 4000;
        }
        if (ax + az > 1.0f) {
            // 0 .. 10 steps of about 3 dB off the far side
            const int32_t p = (int32_t) (x * 10.0f / (ax + az));

            pan = p >= 0 ? (uint32_t) p : 0x10 | (uint32_t) -p;
        }
    }
    SLOT(v, 0x0C) = tl;
    SLOT(v, 0x16) = (7 << 13) | (pan << 8);
}

static uint16_t _pitch(uint32_t rate) {
    int32_t oct = 0;
    uint32_t base = 44100;

    while (rate < base) {
        base >>= 1;
        oct--;
    }
    while (rate >= base * 2) {
        base <<= 1;
        oct++;
    }
    return (uint16_t) (((oct & 0xF) << 11) | ((((rate << 10) / base) - 1024) & 0x3FF));
}

static void _start(int v, int s, int32_t at) {
    const struct SatSfx *e = _entry(s);
    struct Voice *vo = &_voice[v];
    volatile int spin;

    // Key off first: the SCSP keys on only a voice in its release phase
    _key_off(v);
    for (spin = 0; spin < 400; spin++) {
    }
    vo->sfx = (int16_t) s;
    vo->loop = e->loop;
    vo->start = (uint32_t) at;
    vo->bytes = (e->length + 1) & ~1u;
    vo->end_vbl = sat_vblank_count() + (uint32_t) e->length * 60 / e->rate + 2;
    SLOT(v, 0x02) = (uint16_t) at;
    SLOT(v, 0x04) = 0;
    SLOT(v, 0x06) = e->length - 1;
    SLOT(v, 0x08) = 0x001F; // attack at once, no decay
    SLOT(v, 0x0A) = 0x3C1F; // no key rate scaling, quick release
    SLOT(v, 0x0E) = 0;
    SLOT(v, 0x10) = _pitch(e->rate);
    SLOT(v, 0x12) = 0;
    SLOT(v, 0x14) = 0;
    _place(v);
    SLOT(v, 0x00) = KYONEX | KYONB | (e->loop ? LPCTL_LOOP : 0) | PCM8B | ((at >> 16) & 0xF);
}

static bool _busy(int v) {
    const struct Voice *vo = &_voice[v];

    return vo->sfx >= 0 && (vo->loop || (int32_t) (sat_vblank_count() - vo->end_vbl) < 0);
}

void sat_sfx_play(unsigned int bits, const float *pos) {
    const int bank = (bits >> 28) & 0xF, id = (bits >> 16) & 0x7F;
    const uint32_t prio = (bits >> 8) & 0xFF;
    int s, v, pick = -1;
    int32_t at;

    if (!_sfx_ready || bank >= 10 || (s = _sfx_index[bank][id]) < 0) {
        return;
    }
    // The same sound from the same place: a continuous one goes on, a discrete one starts over
    for (v = 0; v < VOICES; v++) {
        if (_voice[v].sfx == s && _voice[v].pos == pos && _busy(v)) {
            if (_voice[v].loop) {
                _voice[v].last_req = _frame;
                return;
            }
            pick = v;
            break;
        }
    }
    if (pick < 0) {
        uint32_t worst = 0x100;

        for (v = 0; v < VOICES && pick < 0; v++) {
            if (!_busy(v)) {
                pick = v;
            }
        }
        // All busy: the lowest priority one that plays once gives way, if lower than this
        for (v = 0; v < VOICES && pick < 0; v++) {
            const uint32_t p = (_voice[v].bits >> 8) & 0xFF;

            if (!_voice[v].loop && p <= prio && p < worst) {
                worst = p;
                pick = v;
            }
        }
        if (pick < 0) {
            return;
        }
    }
    if ((at = _sample_at(s)) < 0) {
        return;
    }
    _voice[pick].bits = bits;
    _voice[pick].pos = pos;
    _voice[pick].last_req = _frame;
    _start(pick, s, at);
}

static void _stop_if(int v) {
    _key_off(v);
    _voice[v].sfx = -1;
}

void sat_sfx_stop(unsigned int bits, const float *pos) {
    const int bank = (bits >> 28) & 0xF, id = (bits >> 16) & 0x7F;
    int v;

    for (v = 0; v < VOICES; v++) {
        if (_voice[v].sfx >= 0 && _entry(_voice[v].sfx)->bank == bank && _entry(_voice[v].sfx)->id == id
            && _voice[v].pos == pos) {
            _stop_if(v);
        }
    }
}

void sat_sfx_stop_source(const float *pos) {
    int v;

    for (v = 0; v < VOICES; v++) {
        if (_voice[v].sfx >= 0 && _voice[v].pos == pos) {
            _stop_if(v);
        }
    }
}

void sat_sfx_stop_banks(unsigned int mask) {
    int v;

    for (v = 0; v < VOICES; v++) {
        if (_voice[v].sfx >= 0 && (mask & (1u << _entry(_voice[v].sfx)->bank))) {
            _stop_if(v);
        }
    }
}

// Once a game frame: continuous sounds nobody asked for again stop, the rest follow their source
void sat_sfx_frame(void) {
    int v;

    if (!_sfx_ready) {
        return;
    }
    _frame++;
    for (v = 0; v < VOICES; v++) {
        if (_voice[v].sfx < 0) {
            continue;
        }
        if (_voice[v].loop ? _frame - _voice[v].last_req > 2 : !_busy(v)) {
            _stop_if(v);
            continue;
        }
        _place(v);
    }
}
