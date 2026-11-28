// Renders SM64's music to CD audio, on the build machine. The game's own audio engine
// (sm64/src/audio: sequence player, envelopes, vibrato, reverb, mixing setup) runs here
// unchanged; what the N64 did on the RSP (the audio microcode's command list: ADPCM decoding,
// resampling, envelope mixing) is interpreted below, after the documented behaviour of the
// ABI 1 audio microcode (as emulators implement it).
//
//   render <data dir> <sequence id> <out.raw> [max seconds]
//
// <data dir> holds sound_data.ctl, sound_data.tbl, sequences.bin and bank_sets, assembled for
// this machine (little endian, 64-bit: see build_music.sh). The output is CD audio: 44.1 kHz,
// 16-bit little endian stereo, with the 2 s pregap the cue sheet expects. A looping song is
// rendered as its intro plus one pass of the loop; stdout gets "loop <byte offset>" (where the
// loop starts in the file, pregap included) or "noloop".
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include <ultra64.h>
#include "audio/internal.h"
#include "audio/external.h"
#include "audio/load.h"
#include "audio/data.h"
#include "sounds.h"
#include "seq_ids.h"

// ---- What the engine takes from the ROM and the game ----
ALIGNED16 u8 gSoundDataADSR[0x40000];
ALIGNED16 u8 gSoundDataRaw[0x400000];
ALIGNED16 u8 gMusicData[0x40000];
ALIGNED16 u8 gBankSetsData[0x1000];
ALIGNED16 u8 gAudioHeap[DOUBLE_SIZE_ON_64_BIT(0x31200)];
s16 gCurrLevelNum, gCurrAreaIndex;
s16 gMarioCurrentRoom;
u8 gMarioStates[0x200]; // only read for dynamic music, which is off (gCurrLevelNum 0)
u64 rspAspMainDataStart[1], rspAspMainDataEnd[1], rspAspMainStart[1], rspF3DBootStart[1], rspF3DBootEnd[1];

// ---- libultra ----
void osCreateMesgQueue(OSMesgQueue *mq, OSMesg *msg, s32 count) {
    mq->validCount = 0;
    mq->first = 0;
    mq->msgCount = count;
    mq->msg = msg;
}

s32 osSendMesg(OSMesgQueue *mq, OSMesg msg, UNUSED s32 flag) {
    if (mq->validCount >= mq->msgCount) {
        return -1;
    }
    mq->msg[(mq->first + mq->validCount) % mq->msgCount] = msg;
    mq->validCount++;
    return 0;
}

s32 osRecvMesg(OSMesgQueue *mq, OSMesg *msg, UNUSED s32 flag) {
    if (mq->validCount == 0) {
        return -1;
    }
    if (msg != NULL) {
        *msg = mq->msg[mq->first];
    }
    mq->first = (mq->first + 1) % mq->msgCount;
    mq->validCount--;
    return 0;
}

s32 osPiStartDma(UNUSED OSIoMesg *mb, UNUSED s32 priority, UNUSED s32 direction, uintptr_t devAddr, void *vAddr,
                 size_t nbytes, OSMesgQueue *mq) {
    memcpy(vAddr, (const void *) devAddr, nbytes);
    if (mq != NULL) {
        osSendMesg(mq, (OSMesg) 0, 0);
    }
    return 0;
}

void osInvalDCache(UNUSED void *a, UNUSED size_t b) {
}
void osWritebackDCache(UNUSED void *a, UNUSED size_t b) {
}
void osWritebackDCacheAll(void) {
}

// The audio interface: what the game queued and has not been played yet, in stereo samples.
// One vblank plays sFreq / 60 of them; the game sizes its next buffer from what is left, so
// the music keeps to real time as on the console.
static s32 sFreq = 32000;
static double sAiQueued;
static s16 *sOut;
static size_t sOutLen, sOutCap;

s32 osAiSetFrequency(u32 freq) {
    sFreq = freq;
    return freq;
}

u32 osAiGetLength(void) {
    return (u32) sAiQueued * 4;
}

s32 osAiSetNextBuffer(void *buf, u32 size) {
    const size_t n = size / 2;

    if (sOutLen + n > sOutCap) {
        sOutCap = (sOutLen + n) * 2;
        sOut = realloc(sOut, sOutCap * sizeof(s16));
    }
    memcpy(sOut + sOutLen, buf, size);
    sOutLen += n;
    sAiQueued += size / 4;
    return 0;
}

// lib/src/alBnkfNew.c
void alSeqFileNew(ALSeqFile *f, u8 *base) {
    s32 i;

    for (i = 0; i < f->seqCount; i++) {
        f->seqArray[i].offset = (u8 *) ((uintptr_t) f->seqArray[i].offset + (uintptr_t) base);
    }
}

// ---- The audio microcode (ABI 1) ----
static u8 sDmem[0x2000];
static s16 sAdpcmTable[0x100];
static u16 sIn, sOutBuf, sCount, sDryRight, sWetLeft, sWetRight;
static s16 sVol[2], sTarget[2], sDry, sWet;
static s32 sRate[2];
static uintptr_t sLoopAddr;

static inline s16 *dmem16(u32 a) {
    return (s16 *) (sDmem + (a & 0x1FFE));
}

static inline s16 clamp16(s32 v) {
    return v < -32768 ? -32768 : (v > 32767 ? 32767 : v);
}

static void a_adpcm(u32 flags, uintptr_t state) {
    s16 last[16];
    u32 in = sIn, out = sOutBuf;
    s32 count = sCount, i;

    if (flags & A_INIT) {
        memset(last, 0, sizeof(last));
    } else {
        memcpy(last, (const void *) ((flags & A_LOOP) ? sLoopAddr : state), sizeof(last));
    }
    for (i = 0; i < 16; i++, out += 2) {
        *dmem16(out) = last[i];
    }
    while (count > 0) {
        const u8 code = sDmem[in++];
        const u32 scale = code >> 4;
        const s16 *book1 = sAdpcmTable + ((code & 0xF) << 4), *book2 = book1 + 8;
        const u32 rshift = scale < 12 ? 12 - scale : 0;
        s16 frame[16];
        s32 half, k;

        for (i = 0; i < 8; i++) {
            const u8 b = sDmem[in++];

            frame[2 * i] = (s16) ((b & 0xF0) << 8) >> rshift;
            frame[2 * i + 1] = (s16) ((b & 0x0F) << 12) >> rshift;
        }
        for (half = 0; half < 2; half++) {
            const s16 *src = frame + half * 8;
            const s16 l1 = half == 0 ? last[14] : last[6], l2 = half == 0 ? last[15] : last[7];
            s16 *dst = last + half * 8;

            for (i = 0; i < 8; i++) {
                s32 acc = (s32) src[i] << 11;

                acc += book1[i] * l1 + book2[i] * l2;
                for (k = 0; k < i; k++) {
                    acc += book2[k] * src[i - 1 - k];
                }
                dst[i] = clamp16(acc >> 11);
            }
        }
        for (i = 0; i < 16; i++, out += 2) {
            *dmem16(out) = last[i];
        }
        count -= 32;
    }
    memcpy((void *) state, last, sizeof(last));
}

// 4-tap interpolation between samples 1 and 2 of 4 (Catmull-Rom), at a 16-bit fraction
static inline s32 interp4(const s16 *s, u32 frac) {
    const float t = frac / 65536.0f, t2 = t * t, t3 = t2 * t;
    const float v = 0.5f * ((2.0f * s[1]) + (-s[0] + s[2]) * t + (2.0f * s[0] - 5.0f * s[1] + 4.0f * s[2] - s[3]) * t2
                            + (-s[0] + 3.0f * s[1] - 3.0f * s[2] + s[3]) * t3);

    return (s32) lrintf(v);
}

static void a_resample(u32 flags, u32 pitch, uintptr_t state) {
    s16 *st = (s16 *) state;
    s16 *src = dmem16(sIn) - 4;
    s16 *dst = dmem16(sOutBuf);
    u32 accu, i, k;
    s32 ipos = 0;

    if (flags & A_INIT) {
        for (k = 0; k < 4; k++) {
            src[k] = 0;
        }
        accu = 0;
    } else {
        for (k = 0; k < 4; k++) {
            src[k] = st[k];
        }
        accu = (u16) st[4];
    }
    for (i = 0; i < sCount; i += 2) {
        *dst++ = clamp16(interp4(src + ipos, accu));
        accu += pitch;
        ipos += accu >> 16;
        accu &= 0xFFFF;
    }
    for (k = 0; k < 4; k++) {
        st[k] = src[ipos + k];
    }
    st[4] = (s16) accu;
}

struct Ramp {
    s32 value, target, step;
};

static s16 ramp_step(struct Ramp *r) {
    s32 reached;

    r->value += r->step;
    reached = r->step <= 0 ? r->value <= r->target : r->value >= r->target;
    if (reached) {
        r->value = r->target;
        r->step = 0;
    }
    return (s16) (r->value >> 16);
}

static void a_envmixer(u32 flags, uintptr_t state) {
    const s32 n = (flags & A_AUX) ? 4 : 2;
    s16 *in = dmem16(sIn), *dl = dmem16(sOutBuf), *dr = dmem16(sDryRight), *wl = dmem16(sWetLeft),
        *wr = dmem16(sWetRight);
    s16 save[40];
    struct Ramp ramps[2];
    s32 seq[2], rates[2], wet = sWet, dry = sDry, ptr = 0, x, y, k;

    if (flags & A_INIT) {
        ramps[0].value = sVol[0] << 16;
        ramps[1].value = sVol[1] << 16;
        ramps[0].target = sTarget[0] << 16;
        ramps[1].target = sTarget[1] << 16;
        rates[0] = sRate[0];
        rates[1] = sRate[1];
        seq[0] = sVol[0] * sRate[0];
        seq[1] = sVol[1] * sRate[1];
    } else {
        memcpy(save, (const void *) state, sizeof(save));
        wet = save[0];
        dry = save[2];
        memcpy(&ramps[0].target, save + 4, 4);
        memcpy(&ramps[1].target, save + 6, 4);
        memcpy(&rates[0], save + 8, 4);
        memcpy(&rates[1], save + 10, 4);
        memcpy(&seq[0], save + 12, 4);
        memcpy(&seq[1], save + 14, 4);
        memcpy(&ramps[0].value, save + 16, 4);
        memcpy(&ramps[1].value, save + 18, 4);
    }
    ramps[0].step = ramps[0].target - ramps[0].value;
    ramps[1].step = ramps[1].target - ramps[1].value;
    for (y = 0; y < sCount; y += 16) {
        for (k = 0; k < 2; k++) {
            if (ramps[k].step != 0) {
                seq[k] = (s32) (((int64_t) seq[k] * rates[k]) >> 16);
                ramps[k].step = (seq[k] - ramps[k].value) >> 3;
            }
        }
        for (x = 0; x < 8; x++, ptr++) {
            const s32 lv = ramp_step(&ramps[0]), rv = ramp_step(&ramps[1]);
            const s32 g[4] = { clamp16((lv * dry + 0x4000) >> 15), clamp16((rv * dry + 0x4000) >> 15),
                               clamp16((lv * wet + 0x4000) >> 15), clamp16((rv * wet + 0x4000) >> 15) };
            s16 *bufs[4] = { dl + ptr, dr + ptr, wl + ptr, wr + ptr };

            for (k = 0; k < n; k++) {
                *bufs[k] = clamp16(*bufs[k] + ((in[ptr] * g[k]) >> 15));
            }
        }
    }
    memset(save, 0, sizeof(save));
    save[0] = (s16) wet;
    save[2] = (s16) dry;
    memcpy(save + 4, &ramps[0].target, 4);
    memcpy(save + 6, &ramps[1].target, 4);
    memcpy(save + 8, &rates[0], 4);
    memcpy(save + 10, &rates[1], 4);
    memcpy(save + 12, &seq[0], 4);
    memcpy(save + 14, &seq[1], 4);
    memcpy(save + 16, &ramps[0].value, 4);
    memcpy(save + 18, &ramps[1].value, 4);
    memcpy((void *) state, save, sizeof(save));
}

// Commands as abi64.h packs them: the first word, then the second as 32 bits, an address as a
// signed offset from gAudioHeap
#define PTR(w) ((uintptr_t) gAudioHeap + (intptr_t) (s32) (w))

static void run_alist(const u64 *cmd, s32 count) {
    s32 i;

    for (i = 0; i < count; i++, cmd++) {
        const u32 w0 = (u32) (*cmd >> 32), w1 = (u32) *cmd;
        const u32 op = (w0 >> 24) & 0xFF, flags = (w0 >> 16) & 0xFF;

        switch (op) {
            case A_SPNOOP:
            case A_SEGMENT:
                break;
            case A_ADPCM:
                a_adpcm(flags, PTR(w1));
                break;
            case A_CLEARBUFF:
                memset(sDmem + (w0 & 0xFFFF), 0, ((w1 & 0xFFFF) + 15) & ~15);
                break;
            case A_ENVMIXER:
                a_envmixer(flags, PTR(w1));
                break;
            case A_LOADBUFF:
                memcpy(sDmem + sIn, (const void *) PTR(w1), sCount);
                break;
            case A_RESAMPLE:
                a_resample(flags, (u32) (w0 & 0xFFFF) << 1, PTR(w1));
                break;
            case A_SAVEBUFF:
                memcpy((void *) PTR(w1), sDmem + sOutBuf, sCount);
                break;
            case A_SETBUFF:
                if (flags & A_AUX) {
                    sDryRight = w0 & 0xFFFF;
                    sWetLeft = (w1 >> 16) & 0xFFFF;
                    sWetRight = w1 & 0xFFFF;
                } else {
                    sIn = w0 & 0xFFFF;
                    sOutBuf = (w1 >> 16) & 0xFFFF;
                    sCount = w1 & 0xFFFF;
                }
                break;
            case A_SETVOL: {
                const s16 v = (s16) (w0 & 0xFFFF);

                if (flags & A_AUX) {
                    sDry = v;
                    sWet = (s16) (w1 & 0xFFFF);
                } else if (flags & A_VOL) {
                    sVol[(flags & A_LEFT) ? 0 : 1] = v;
                } else {
                    sTarget[(flags & A_LEFT) ? 0 : 1] = v;
                    sRate[(flags & A_LEFT) ? 0 : 1] = (s32) (u32) w1;
                }
                break;
            }
            case A_DMEMMOVE: {
                const u32 c = w1 & 0xFFFF;

                if (c != 0) {
                    memmove(sDmem + ((w1 >> 16) & 0xFFFF), sDmem + (w0 & 0xFFFF), (c + 15) & ~15);
                }
                break;
            }
            case A_LOADADPCM:
                memcpy(sAdpcmTable, (const void *) PTR(w1), w0 & 0xFFFF);
                break;
            case A_MIXER: {
                const s16 gain = (s16) (w0 & 0xFFFF);
                s16 *dst = dmem16(w1 & 0xFFFF), *src = dmem16((w1 >> 16) & 0xFFFF);
                s32 n = ((sCount + 31) & ~31) >> 1;

                while (n-- > 0) {
                    *dst = clamp16(*dst + ((*src++ * gain) >> 15));
                    dst++;
                }
                break;
            }
            case A_INTERLEAVE: {
                const s16 *l = dmem16((w1 >> 16) & 0xFFFF), *r = dmem16(w1 & 0xFFFF);
                s16 tmp[0x800], *t = tmp;
                s32 n = sCount >> 1;

                while (n-- > 0) {
                    *t++ = *l++;
                    *t++ = *r++;
                }
                memcpy(sDmem + sOutBuf, tmp, (sCount >> 1) * 4);
                break;
            }
            case A_SETLOOP:
                sLoopAddr = PTR(w1);
                break;
            default:
                fprintf(stderr, "audio command %u not handled\n", op);
                break;
        }
    }
}

// ---- 32 kHz (or whatever the session runs at) to 44.1 kHz, windowed sinc ----
#define TAPS 16
static void resample_to_cd(const s16 *in, size_t frames, s16 **out, size_t *outFrames) {
    const double ratio = (double) sFreq / 44100.0;
    const size_t n = (size_t) (frames / ratio);
    s16 *o = malloc(n * 2 * sizeof(s16));
    size_t i;

    for (i = 0; i < n; i++) {
        const double pos = i * ratio;
        const long base = (long) floor(pos);
        double acc[2] = { 0, 0 }, wsum = 0;
        long k;

        for (k = base - TAPS / 2 + 1; k <= base + TAPS / 2; k++) {
            const double x = pos - k;
            const double sinc = fabs(x) < 1e-9 ? 1.0 : sin(M_PI * x) / (M_PI * x);
            const double win = 0.5 + 0.5 * cos(M_PI * x / (TAPS / 2));
            const double w = sinc * win;

            if (k >= 0 && (size_t) k < frames) {
                acc[0] += in[k * 2] * w;
                acc[1] += in[k * 2 + 1] * w;
            }
            wsum += w;
        }
        o[i * 2] = clamp16((s32) lrint(acc[0] / wsum));
        o[i * 2 + 1] = clamp16((s32) lrint(acc[1] / wsum));
    }
    *out = o;
    *outFrames = n;
}

static size_t load(const char *dir, const char *name, u8 *dst, size_t cap) {
    char path[1024];
    FILE *f;
    size_t n;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    f = fopen(path, "rb");
    if (f == NULL) {
        perror(path);
        exit(1);
    }
    n = fread(dst, 1, cap, f);
    if (!feof(f)) {
        fprintf(stderr, "%s: bigger than %zu\n", path, cap);
        exit(1);
    }
    fclose(f);
    return n;
}

// One sound effect, as the sound player sequence (sequence 0) plays it for play_sound(bits)
// at the listener: mono 16-bit little endian at the session's rate, from the first sound on,
// until it has been silent for a while. A continuous sound (no SOUND_DISCRETE) is asked for
// every game frame, as the game does, for `hold` seconds.
static int render_sfx(const char *dir, u32 bits, const char *out, double hold) {
    const s32 continuous = !(bits & SOUND_DISCRETE);
    s32 frame, start = -1, quiet = 0, stopAt = -1;
    size_t i, first = 0, last = 0;
    FILE *f;

    load(dir, "sound_data.ctl", gSoundDataADSR, sizeof(gSoundDataADSR));
    load(dir, "sound_data.tbl", gSoundDataRaw, sizeof(gSoundDataRaw));
    load(dir, "sequences.bin", gMusicData, sizeof(gMusicData));
    load(dir, "bank_sets", gBankSetsData, sizeof(gBankSetsData));
    audio_init();
    sound_init();
    play_music(SEQ_PLAYER_SFX, SEQUENCE_ARGS(0, SEQ_SOUND_PLAYER), 0);

    for (frame = 0; frame < 60 * 12; frame++) {
        struct SPTask *task;

        if ((frame & 1) == 0) {
            if (frame == 30 || (continuous && frame > 30 && frame < 30 + hold * 60)) {
                play_sound(bits, gGlobalSoundSource);
            }
            audio_signal_game_loop_tick();
        }
        task = create_next_audio_frame_task();
        if (task != NULL) {
            run_alist((const u64 *) task->task.t.data_ptr, task->task.t.data_size / sizeof(u64));
        }
        sAiQueued -= sFreq / 60.0;
        if (sAiQueued < 0) {
            sAiQueued = 0;
        }
        // Silence: a quarter of a second without a sample over a few units
        if (frame > 34) {
            size_t n = sOutLen / 2, from = n > (size_t) (sFreq / 60) ? n - sFreq / 60 : 0;
            s32 loud = 0;

            for (i = from; i < n; i++) {
                const s32 m = (sOut[i * 2] + sOut[i * 2 + 1]) / 2;

                if (m > 24 || m < -24) {
                    loud = 1;
                    break;
                }
            }
            if (loud) {
                quiet = 0;
                if (start < 0) {
                    start = frame;
                }
            } else if (start >= 0 && ++quiet > 15 && (!continuous || frame > 30 + hold * 60)) {
                break;
            } else if (start < 0 && frame > 30 + 120) {
                break; // never made a sound
            }
        }
        (void) stopAt;
    }
    // Mono, from the first audible sample to the last
    {
        const size_t n = sOutLen / 2;
        s16 *mono = malloc((n + 1) * sizeof(s16));

        for (i = 0; i < n; i++) {
            mono[i] = (s16) ((sOut[i * 2] + sOut[i * 2 + 1]) / 2);
        }
        for (first = 0; first < n && mono[first] > -24 && mono[first] < 24; first++) {
        }
        for (last = n; last > first && mono[last - 1] > -24 && mono[last - 1] < 24; last--) {
        }
        f = fopen(out, "wb");
        if (f == NULL) {
            perror(out);
            return 1;
        }
        fwrite(mono + first, sizeof(s16), last - first, f);
        fclose(f);
        printf("rate %d samples %zu\n", sFreq, last - first);
    }
    return 0;
}

int main(int argc, char **argv) {
    const s32 seqId = argc > 2 ? (s32) strtol(argv[2], NULL, 0) : -1;

    if (argc >= 5 && strcmp(argv[2], "sfx") == 0) {
        return render_sfx(argv[1], (u32) strtoul(argv[3], NULL, 0), argv[4], argc > 5 ? atof(argv[5]) : 1.0);
    }
    const double maxSeconds = argc > 4 ? atof(argv[4]) : 300.0;
    struct SequencePlayer *player = &gSequencePlayers[SEQ_PLAYER_LEVEL];
    s32 frame, started = 0, endFrame = -1;
    s32 loopFrame = -1, loopEndFrame = -1;
    size_t loopSample = 0, loopEndSample = 0;
    // First frame each sequence-level script offset was seen at, for the loop point
    static s32 firstSeen[0x10000];
    uintptr_t prevPc = 0;
    u32 prevDelay = 0;

    if (argc < 4) {
        fprintf(stderr, "usage: %s <data dir> <sequence id> <out.raw> [max seconds]\n", argv[0]);
        return 2;
    }
    load(argv[1], "sound_data.ctl", gSoundDataADSR, sizeof(gSoundDataADSR));
    load(argv[1], "sound_data.tbl", gSoundDataRaw, sizeof(gSoundDataRaw));
    load(argv[1], "sequences.bin", gMusicData, sizeof(gMusicData));
    load(argv[1], "bank_sets", gBankSetsData, sizeof(gBankSetsData));
    memset(firstSeen, 0xFF, sizeof(firstSeen));

    audio_init();
    sound_init();

    for (frame = 0; frame < (s32) (maxSeconds * 60) + 120; frame++) {
        struct SPTask *task;

        // The game loop runs at 30 Hz, the audio thread on every vblank
        if ((frame & 1) == 0) {
            audio_signal_game_loop_tick();
        }
        if (frame == 4) {
            play_music(SEQ_PLAYER_LEVEL, SEQUENCE_ARGS(4, seqId), 0);
        }
        task = create_next_audio_frame_task();
        if (task != NULL) {
            run_alist((const u64 *) task->task.t.data_ptr, task->task.t.data_size / sizeof(u64));
        }
        sAiQueued -= sFreq / 60.0;
        if (sAiQueued < 0) {
            sAiQueued = 0;
        }

        if (!started) {
            started = player->enabled && player->seqId == seqId;
            continue;
        }
        if (loopEndFrame >= 0) {
            // A few frames more: the AI is two frames behind the command lists
            if (frame >= loopEndFrame + 6) {
                break;
            }
            continue;
        }
        if (!player->enabled) {
            // The song ended by itself (a jingle): keep its release and reverb tail
            if (endFrame < 0) {
                endFrame = frame + 90;
            }
            if (frame >= endFrame) {
                break;
            }
            continue;
        }
        {
            const uintptr_t pc = (uintptr_t) player->scriptState.pc - (uintptr_t) player->seqData;

            if (pc < 0x10000 && firstSeen[pc] < 0) {
                firstSeen[pc] = frame;
            }
            // The sequence-level loop: an unconditional jump (0xFB) back from where the script
            // waited. The loop starts where the target region was first entered. Most songs
            // wait right before their jump and are back at the same wait within the same tick:
            // then only the wait starting over tells (the delay grew instead of counting down).
            const s32 jumped = pc < prevPc || (pc == prevPc && player->delay > prevDelay);

            if (prevPc != 0 && jumped && player->seqData[prevPc] == 0xFB && loopFrame < 0) {
                const u32 target = (player->seqData[prevPc + 1] << 8) | player->seqData[prevPc + 2];
                u32 a;

                loopFrame = frame;
                for (a = target; a <= prevPc; a++) {
                    if (firstSeen[a] >= 0 && firstSeen[a] < loopFrame) {
                        loopFrame = firstSeen[a];
                    }
                }
                loopEndFrame = frame;
            }
            prevPc = pc;
            prevDelay = player->delay;
        }
    }

    // Frames to output samples: the AI plays what was queued two frames before, so map frames
    // through the samples delivered by then. sOut holds everything delivered.
    {
        const double perFrame = sFreq / 60.0;
        size_t total = sOutLen / 2, start;
        s16 *cd;
        size_t cdFrames, i;
        const size_t pregap = 44100 * 2;
        FILE *f;

        // The music starts at frame 4: drop the silence before
        start = (size_t) (4 * perFrame);
        if (loopFrame >= 0) {
            loopSample = (size_t) (loopFrame * perFrame);
            loopEndSample = (size_t) (loopEndFrame * perFrame);
            total = loopEndSample < total ? loopEndSample : total;
        } else if (total > (size_t) (maxSeconds * sFreq)) {
            total = (size_t) (maxSeconds * sFreq);
        }
        resample_to_cd(sOut + start * 2, total - start, &cd, &cdFrames);
        // Whole CD sectors (588 frames)
        cdFrames = (cdFrames + 587) / 588 * 588;
        cd = realloc(cd, cdFrames * 4 + 4 * 588);
        f = fopen(argv[3], "wb");
        if (f == NULL) {
            perror(argv[3]);
            return 1;
        }
        {
            static s16 zero[44100 * 2 * 2];
            fwrite(zero, 4, pregap, f);
        }
        for (i = (size_t) ((total - start) / ((double) sFreq / 44100.0)); i < cdFrames; i++) {
            cd[i * 2] = cd[i * 2 + 1] = 0;
        }
        fwrite(cd, 4, cdFrames, f);
        fclose(f);
        if (loopFrame >= 0) {
            const size_t loopCd = (size_t) ((loopSample - start) / ((double) sFreq / 44100.0));
            printf("loop %zu frames %zu\n", (pregap + loopCd) * 4, cdFrames);
        } else {
            printf("noloop frames %zu\n", cdFrames);
        }
    }
    return 0;
}
