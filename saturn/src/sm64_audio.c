// The music side of sm64/src/audio/external.c for the Saturn: the same calls, with one CD audio
// track at a time (sat_audio.c) instead of sequence players.
//
// - Level music (SEQ_PLAYER_LEVEL) keeps the original's priority queue: the cap and shell
//   themes push on top of the level's and give it back when they stop.
// - Jingles and events (SEQ_PLAYER_ENV: star, key, puzzle, Toad, Peach) play once over it,
//   and the level music starts again after them (from its start: a CD track cannot pick up
//   where it was left).
// - Secondary music (the merry-go-round, the race, the endless stairs) loops over it until
//   func_80321080() stops it.
// - Volume changes (dialogs, the pause menu) set the CD's level in the SCSP mixer.
// Sound effects go to SCSP voices (sat_audio.c), from samples the game's engine rendered.
#include <ultra64.h>
#include "sm64.h"
#include "seq_ids.h"
#include "audio/external.h"
#include "sounds.h"
#include "dialog_ids.h"
#include "sat_bridge.h"

#define SEQ_PLAYER_LEVEL 0
#define SEQ_PLAYER_ENV 1
#define QUEUE_SIZE 6
#define FULL 7  // SCSP send level: 0 .. 7, each step about 6 dB
#define LOWER 5 // dialogs, cutscenes: seq_player_lower_volume() asks for 40%

extern const unsigned int sat_skip_menus; // sat_main.c: unattended runs stay silent

static struct {
    u8 seqId, priority;
} sQueue[QUEUE_SIZE];
static u8 sQueueSize;
static u8 sLevelStopped; // faded out, still queued (play_music() of it starts it again)
static s16 sEnvSeq = -1; // a jingle or secondary music over the level music
static u8 sEnvLoops;     // ... secondary: loops until stopped
static u8 sEnvRestart;   // the same jingle again: from the start
static s16 sPlaying = -1;

// What should be on the CD now; a track loops if it has a loop (the renderer found one), so
// the race and the endless stairs go on and a fanfare ends
static void refresh(void) {
    s32 want = -1;

    if (sat_skip_menus) {
        return;
    }
    if (sEnvSeq >= 0) {
        want = sEnvSeq;
    } else if (sQueueSize != 0 && !sLevelStopped) {
        want = sQueue[0].seqId;
    }
    if (want == sPlaying && !sEnvRestart) {
        return;
    }
    sEnvRestart = FALSE;
    sPlaying = want;
    if (want < 0) {
        sat_music_stop();
    } else {
        sat_music_play(want, TRUE);
    }
}

// Once per game frame (the game calls it after every update)
void audio_signal_game_loop_tick(void) {
    if (sat_skip_menus) {
        return;
    }
    sat_sfx_frame();
    if (sat_music_update()) {
        // A track without a loop is over. A jingle gives the level music back; level music
        // that ends (Peach's letter) stays over, still queued, as its sequence player would.
        if (sPlaying == sEnvSeq) {
            sEnvSeq = -1;
        } else {
            sLevelStopped = TRUE;
        }
        sPlaying = -1;
        refresh();
    }
}

void play_music(u8 player, u16 seqArgs, u16 fadeTimer) {
    const u8 seqId = seqArgs & 0x7F; // SEQ_VARIATION changes how a sequence plays, not which
    const u8 priority = seqArgs >> 8;
    u8 i, at = 0;

    (void) fadeTimer;
    if (player != SEQ_PLAYER_LEVEL) {
        if (player == SEQ_PLAYER_ENV) {
            sEnvSeq = seqId;
            sEnvLoops = FALSE;
            sEnvRestart = TRUE;
            refresh();
        }
        return;
    }
    for (i = 0; i < sQueueSize; i++) {
        if (sQueue[i].seqId == seqId) {
            if (i == 0) {
                sLevelStopped = FALSE;
                refresh();
            }
            return;
        }
    }
    if (sQueueSize == QUEUE_SIZE) {
        return;
    }
    // Before the first one of no higher priority
    for (at = 0; at < sQueueSize && sQueue[at].priority > priority; at++) {
    }
    for (i = sQueueSize; i > at; i--) {
        sQueue[i] = sQueue[i - 1];
    }
    sQueue[at].seqId = seqId;
    sQueue[at].priority = priority;
    sQueueSize++;
    if (at == 0) {
        sLevelStopped = FALSE;
    }
    refresh();
}

void stop_background_music(u16 seqId) {
    u8 i, j;

    for (i = 0; i < sQueueSize; i++) {
        if (sQueue[i].seqId == (u8) (seqId & 0x7F)) {
            for (j = i; j + 1 < sQueueSize; j++) {
                sQueue[j] = sQueue[j + 1];
            }
            sQueueSize--;
            if (i == 0) {
                sLevelStopped = FALSE;
            }
            break;
        }
    }
    refresh();
}

void fadeout_background_music(u16 seqId, u16 fadeOut) {
    (void) fadeOut;
    if (sQueueSize != 0 && sQueue[0].seqId == (u8) (seqId & 0x7F)) {
        sLevelStopped = TRUE;
        refresh();
    }
}

void drop_queued_background_music(void) {
    if (sQueueSize != 0) {
        sQueueSize = 1;
    }
}

u16 get_current_background_music(void) {
    return sQueueSize != 0 ? (sQueue[0].priority << 8) + sQueue[0].seqId : (u16) -1;
}

void seq_player_fade_out(u8 player, u16 fadeDuration) {
    (void) fadeDuration;
    if (player == SEQ_PLAYER_LEVEL) {
        sLevelStopped = TRUE;
    } else if (player == SEQ_PLAYER_ENV) {
        sEnvSeq = -1;
    }
    refresh();
}

void seq_player_lower_volume(u8 player, u16 fadeDuration, u8 percentage) {
    (void) percentage;
    if (player == SEQ_PLAYER_LEVEL && !sat_skip_menus) {
        sat_music_fade(LOWER, fadeDuration / 2);
    }
}

void seq_player_unlower_volume(u8 player, u16 fadeDuration) {
    if (player == SEQ_PLAYER_LEVEL && !sat_skip_menus) {
        sat_music_fade(FULL, fadeDuration / 2);
    }
}

void set_audio_muted(u8 muted) {
    if (!sat_skip_menus) {
        sat_music_fade(muted ? 0 : FULL, 0);
    }
}

void play_secondary_music(u8 seqId, u8 bgMusicVolume, u8 volume, u16 fadeTimer) {
    (void) bgMusicVolume;
    (void) volume;
    (void) fadeTimer;
    if (sQueueSize == 0 || sQueue[0].seqId == SEQ_MENU_TITLE_SCREEN || (sEnvSeq == seqId && sEnvLoops)) {
        return;
    }
    sEnvSeq = seqId;
    sEnvLoops = TRUE;
    refresh();
}

void func_80321080(u16 fadeTimer) {
    (void) fadeTimer;
    if (sEnvSeq >= 0 && sEnvLoops) {
        sEnvSeq = -1;
        refresh();
    }
}

// Everything fades out (leaving a level, game over)
void func_803210D4(u16 fadeOutTime) {
    (void) fadeOutTime;
    sLevelStopped = TRUE;
    sEnvSeq = -1;
    refresh();
}

static void jingle(u8 seqId) {
    sEnvSeq = seqId;
    sEnvLoops = FALSE;
    sEnvRestart = TRUE;
    refresh();
}

void play_course_clear(void) {
    jingle(SEQ_EVENT_CUTSCENE_COLLECT_STAR);
}

void play_peachs_jingle(void) {
    jingle(SEQ_EVENT_PEACH_MESSAGE);
}

void play_puzzle_jingle(void) {
    jingle(SEQ_EVENT_SOLVE_PUZZLE);
}

void play_star_fanfare(void) {
    jingle(SEQ_EVENT_HIGH_SCORE);
}

void play_power_star_jingle(u8 arg0) {
    (void) arg0;
    jingle(SEQ_EVENT_CUTSCENE_STAR_SPAWN);
}

void play_race_fanfare(void) {
    jingle(SEQ_EVENT_RACE);
}

void play_toads_jingle(void) {
    jingle(SEQ_EVENT_TOAD_MESSAGE);
}

// The audio session starts over: every sequence stops (sound_init() empties the queue)
void sound_reset(u8 presetId) {
    (void) presetId;
    sQueueSize = 0;
    sLevelStopped = FALSE;
    sEnvSeq = -1;
    refresh();
}

// ---- Sound effects ----
static u16 sBanksDisabled; // sound_banks_disable(): bit per bank

void play_sound(s32 soundBits, f32 *pos) {
    if (sat_skip_menus || (sBanksDisabled & (1 << ((u32) soundBits >> 28)))) {
        return;
    }
    sat_sfx_play((u32) soundBits, pos);
}

void stop_sound(u32 soundBits, f32 *pos) {
    sat_sfx_stop(soundBits, pos);
}

void stop_sounds_from_source(f32 *pos) {
    sat_sfx_stop_source(pos);
}

void stop_sounds_in_continuous_banks(void) {
    sat_sfx_stop_banks((1 << SOUND_BANK_MOVING) | (1 << SOUND_BANK_ENV) | (1 << SOUND_BANK_AIR));
}

void sound_banks_disable(u8 player, u16 bankMask) {
    (void) player;
    sBanksDisabled |= bankMask;
    sat_sfx_stop_banks(bankMask);
}

void sound_banks_enable(u8 player, u16 bankMask) {
    (void) player;
    sBanksDisabled &= ~bankMask;
}

void set_sound_moving_speed(u8 bank, u8 speed) {
    (void) bank;
    (void) speed;
}

// Who speaks a dialog, and how they sound (sm64/src/audio/external.c, US)
#define UKIKI 0
#define TUXIE 1
#define BOWS1 2 // Bowser Intro / Doors Laugh
#define KOOPA 3
#define KBOMB 4
#define BOO 5
#define BOMB 6
#define BOWS2 7 // Bowser Battle Laugh
#define GRUNT 8
#define WIGLR 9
#define YOSHI 10
#define _ 0xFF

#ifdef VERSION_JP
#define DIFF KOOPA
#else
#define DIFF TUXIE
#endif

static const u8 sDialogSpeaker[] = {
    //       0      1      2      3      4      5      6      7      8      9
    /* 0*/ _,     BOMB,  BOMB,  BOMB,  BOMB,  KOOPA, KOOPA, KOOPA, _,     KOOPA,
    /* 1*/ _,     _,     _,     _,     _,     _,     _,     KBOMB, _,     _,
    /* 2*/ _,     BOWS1, BOWS1, BOWS1, BOWS1, BOWS1, BOWS1, BOWS1, BOWS1, BOWS1,
    /* 3*/ _,     _,     _,     _,     _,     _,     _,     DIFF,  _,     _,
    /* 4*/ _,     KOOPA, _,     _,     _,     _,     _,     BOMB,  _,     _,
    /* 5*/ _,     _,     _,     _,     _,     TUXIE, TUXIE, TUXIE, TUXIE, TUXIE,
    /* 6*/ _,     _,     _,     _,     _,     _,     _,     BOWS2, _,     _,
    /* 7*/ _,     _,     _,     _,     _,     _,     _,     _,     _,     UKIKI,
    /* 8*/ UKIKI, _,     _,     _,     _,     BOO,   _,     _,     _,     _,
    /* 9*/ BOWS2, _,     BOWS2, BOWS2, _,     _,     _,     _,     BOO,   BOO,
    /*10*/ UKIKI, UKIKI, _,     _,     _,     BOMB,  BOMB,  BOO,   BOO,   _,
    /*11*/ _,     _,     _,     _,     GRUNT, GRUNT, KBOMB, GRUNT, GRUNT, _,
    /*12*/ _,     _,     _,     _,     _,     _,     _,     _,     KBOMB, _,
    /*13*/ _,     _,     TUXIE, _,     _,     _,     _,     _,     _,     _,
    /*14*/ _,     _,     _,     _,     _,     _,     _,     _,     _,     _,
    /*15*/ WIGLR, WIGLR, WIGLR, _,     _,     _,     _,     _,     _,     _,
    /*16*/ _,     YOSHI, _,     _,     _,     _,     _,     _,     WIGLR, _
};
#undef _
STATIC_ASSERT(ARRAY_COUNT(sDialogSpeaker) == DIALOG_COUNT,
              "change this array if you are adding dialogs");

static const s32 sDialogSpeakerVoice[] = {
    SOUND_OBJ_UKIKI_CHATTER_LONG,
    SOUND_OBJ_BIG_PENGUIN_YELL,
    SOUND_OBJ_BOWSER_INTRO_LAUGH,
    SOUND_OBJ_KOOPA_TALK,
    SOUND_OBJ_KING_BOBOMB_TALK,
    SOUND_OBJ_BOO_LAUGH_LONG,
    SOUND_OBJ_BOBOMB_BUDDY_TALK,
    SOUND_OBJ_BOWSER_LAUGH,
    SOUND_OBJ2_BOSS_DIALOG_GRUNT,
    SOUND_OBJ_WIGGLER_TALK,
    SOUND_GENERAL_YOSHI_TALK,
#if defined(VERSION_JP) || defined(VERSION_US)
    NO_SOUND,
    NO_SOUND,
    NO_SOUND,
    NO_SOUND,
#endif
};


void play_dialog_sound(u8 dialogID) {
    u8 speaker;

    if (dialogID >= DIALOG_COUNT) {
        dialogID = 0;
    }
    speaker = sDialogSpeaker[dialogID];
    if (speaker != 0xFF) {
        play_sound(sDialogSpeakerVoice[speaker], gGlobalSoundSource);
        if (speaker == BOWS1) {
            play_music(SEQ_PLAYER_ENV, SEQUENCE_ARGS(0, SEQ_EVENT_KOOPA_MESSAGE), 0);
        }
    }
    // "You've stepped on the (Wing|Metal|Vanish) Cap Switch"
    if (dialogID == DIALOG_010 || dialogID == DIALOG_011 || dialogID == DIALOG_012) {
        play_puzzle_jingle();
    }
}

f32 gGlobalSoundSource[3] = { 0.0f, 0.0f, 0.0f };
