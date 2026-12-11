// libultra replacement for the Saturn. Compiled with the decomp's headers and flags.
// The game's thread 5 loop runs directly on the master SH-2; every other N64 thread,
// the RSP and the VI are gone. Blocking waits resolve immediately, except the game
// vblank queue, which waits for a real Saturn vblank (two per frame -> 30 fps).
#include <ultra64.h>
#include "game/main.h"
#include "game/area.h"
#include "game/level_update.h"
#include "game/game_init.h"
#include "game/camera.h"
#include "game/object_list_processor.h"
#include "sm64.h"
#include "game/mario.h"
#include "engine/math_util.h"
#include "behavior_data.h"
#include "object_constants.h"
#include "object_fields.h"
#include "game/object_helpers.h"
#include "game/memory.h"
#include "sat_bridge.h"

extern s16 gDialogID; // src/game/ingame_menu.c, not in any header

u64 osClockRate = 62500000;
u32 osTvType = TV_TYPE_NTSC;
OSViMode osViModeTable[56];

static OSTime sTime;
static u8 sEeprom[EEPROM_MAXBLOCKS * EEPROM_BLOCK_SIZE];

void osCreateMesgQueue(OSMesgQueue *mq, OSMesg *msg, s32 count) {
    mq->mtqueue = NULL;
    mq->fullqueue = NULL;
    mq->validCount = 0;
    mq->first = 0;
    mq->msgCount = count;
    mq->msg = msg;
}

s32 osSendMesg(OSMesgQueue *mq, OSMesg msg, UNUSED s32 flag) {
    if (mq == NULL || mq->validCount >= mq->msgCount) {
        return -1;
    }
    mq->msg[(mq->first + mq->validCount) % mq->msgCount] = msg;
    mq->validCount++;
    return 0;
}

s32 osRecvMesg(OSMesgQueue *mq, OSMesg *msg, s32 flag) {
    if (mq->validCount == 0) {
        if (flag == OS_MESG_NOBLOCK) {
            return -1;
        }
        if (mq == &gGameVblankQueue) {
            sat_crumb = "wait_vblank";
            sat_wait_vblank();
            sat_crumb = "game";
        }
        if (msg != NULL) {
            *msg = NULL;
        }
        return 0;
    }
    if (msg != NULL) {
        *msg = mq->msg[mq->first];
    }
    mq->first = (mq->first + 1) % mq->msgCount;
    mq->validCount--;
    return 0;
}

void osSetEventMesg(UNUSED OSEvent e, UNUSED OSMesgQueue *mq, UNUSED OSMesg msg) {
}

void osViSetEvent(UNUSED OSMesgQueue *mq, UNUSED OSMesg msg, UNUSED u32 retraceCount) {
}

// Threads: the game loop is called directly, nothing else is scheduled.
void osCreateThread(UNUSED OSThread *t, UNUSED OSId id, UNUSED void (*entry)(void *), UNUSED void *arg,
                    UNUSED void *sp, UNUSED OSPri pri) {
}
void osStartThread(UNUSED OSThread *t) {
}
void osSetThreadPri(UNUSED OSThread *t, UNUSED OSPri pri) {
}

// With NO_SEGMENTED_MEMORY, "ROM" addresses are plain pointers into RAM.
s32 osPiStartDma(OSIoMesg *mb, UNUSED s32 pri, UNUSED s32 dir, u32 devAddr, void *vAddr, u32 nbytes,
                 OSMesgQueue *mq) {
    memcpy(vAddr, (void *) devAddr, nbytes);
    osSendMesg(mq, (OSMesg) mb, OS_MESG_NOBLOCK);
    return 0;
}

void osCreatePiManager(UNUSED OSPri pri, UNUSED OSMesgQueue *cmdQ, UNUSED OSMesg *cmdBuf,
                       UNUSED s32 cmdMsgCnt) {
}

// Controllers: one pad on port 1, read through the bridge.
s32 osContInit(UNUSED OSMesgQueue *mq, u8 *bitpattern, OSContStatus *status) {
    sat_mark("osContInit");
    *bitpattern = 1;
    status[0].type = CONT_TYPE_NORMAL;
    status[0].status = 0;
    status[0].errnum = 0;
    return 0;
}

s32 osContStartReadData(OSMesgQueue *mq) {
    static int sCalls;

    if (sCalls < 3) {
        sCalls++;
        sat_mark("inicio de frame");
    }
    osSendMesg(mq, NULL, OS_MESG_NOBLOCK);
    return 0;
}

void osContGetReadData(OSContPad *pad) {
    struct SatPad p;

    sat_read_pad(&p);
    pad[0].button = p.button;
    pad[0].stick_x = p.stick_x;
    pad[0].stick_y = p.stick_y;
    pad[0].errnum = 0;
}

// EEPROM: a copy in RAM, loaded from the backup RAM on the first read and written back whole
// on every write (sat_main.c)
static s32 sEepromLoaded;
s32 osEepromProbe(UNUSED OSMesgQueue *mq) {
    sat_mark("osEepromProbe");
    return EEPROM_TYPE_4K;
}

s32 osEepromLongRead(UNUSED OSMesgQueue *mq, u8 address, u8 *buffer, int nbytes) {
    if (!sEepromLoaded) {
        sEepromLoaded = TRUE;
        sat_save_read(sEeprom, sizeof(sEeprom));
    }
    memcpy(buffer, sEeprom + address * EEPROM_BLOCK_SIZE, nbytes);
    return 0;
}

s32 osEepromLongWrite(UNUSED OSMesgQueue *mq, u8 address, u8 *buffer, int nbytes) {
    memcpy(sEeprom + address * EEPROM_BLOCK_SIZE, buffer, nbytes);
    sat_save_write(sEeprom, sizeof(sEeprom));
    return 0;
}

OSTime osGetTime(void) {
    return sTime;
}

void osSetTime(OSTime time) {
    sTime = time;
}

extern const unsigned int sat_debug_warp_frame;
extern const unsigned int sat_debug_level;
void initiate_warp(s16 destLevel, s16 destArea, s16 destWarpNode, s32 arg3);
void set_play_mode(s16 playMode);
extern const unsigned int sat_debug_health;
extern const unsigned int sat_skip_menus;
extern const unsigned int sat_tour;
extern const unsigned int sat_race;
extern volatile int gSatTourPoint;
static u32 sFrames;

// Bench TOUR=1 (sat_main.c): Koopa the Quick's race path in Bob-omb Battlefield
// (levels/bob/areas/1/trajectory.inc.c). Mario is dropped on each point, facing the next, for
// TOUR_FRAMES; the second half is measured, once the camera has caught up.
#define TOUR_FRAMES 90
static const s16 sTourPath[][3] = {
    { -2220, 204, 5520 }, { -2020, 204, 5820 }, { 760, 765, 5680 },   { 1920, 768, 5040 },
    { 2000, 768, 4360 },  { 1240, 768, 3600 },  { -280, 768, 2720 },  { -1680, 768, 1840 },
    { -2280, 0, 1800 },   { -2720, 0, 1120 },   { -2520, 0, 480 },    { -1720, 0, 120 },
    { 560, 630, -840 },   { 2700, 1571, -1500 }, { 4520, 1830, -2600 }, { 6240, 1943, -3500 },
    { 6380, 2066, -6180 }, { 4000, 2390, -7720 }, { -120, 2608, -5515 }, { -180, 2641, -4860 },
    { 580, 2769, -3380 }, { 1670, 2867, -2580 }, { 2216, 2900, -2126 }, { 3167, 2965, -1870 },
    { 4069, 3050, -2487 }, { 4880, 3037, -3416 }, { 5020, 3181, -5760 }, { 4660, 3354, -6300 },
    { 3940, 3514, -6800 }, { 3200, 3619, -6850 }, { 1290, 3768, -5793 }, { 1150, 3900, -3670 },
    { 2980, 4046, -2930 }, { 4334, 4186, -3680 }, { 4180, 4242, -4220 }, { 3660, 4242, -4380 },
};
#define TOUR_POINTS ((s32) (sizeof(sTourPath) / sizeof(sTourPath[0])))

static void sat_tour_step(struct MarioState *m) {
    static u32 sTourFrames;
    s32 i;

    if (gCurrLevelNum != LEVEL_BOB || gMarioObject == NULL) {
        return;
    }
    i = sTourFrames / TOUR_FRAMES;
    if (i >= TOUR_POINTS) {
        gSatTourPoint = -1;
        return;
    }
    if (sTourFrames % TOUR_FRAMES == 0) {
        const s32 j = i + 1 < TOUR_POINTS ? i + 1 : i - 1;

        m->pos[0] = sTourPath[i][0];
        m->pos[1] = sTourPath[i][1] + 100;
        m->pos[2] = sTourPath[i][2];
        vec3f_set(m->vel, 0, 0, 0);
        m->forwardVel = 0;
        m->faceAngle[1] = atan2s(sTourPath[j][2] - sTourPath[i][2], sTourPath[j][0] - sTourPath[i][0]);
        set_mario_action(m, ACT_FREEFALL, 0);
        gSatTourPoint = -1;
    } else if (sTourFrames % TOUR_FRAMES == TOUR_FRAMES / 2) {
        gSatTourPoint = i;
    }
    sTourFrames++;
}

// Bench RACE=1 (with TOUR=1): Koopa the Quick races as if Mario had said yes, and Mario follows
// RACE_TRAIL frames behind him on the spot Koopa was then (always on his path). The point
// measured is Koopa's waypoint. RACE +2 hides Koopa, +4 the timer: the game plays the same.
#define RACE_TRAIL 16
extern const Trajectory bob_seg7_trajectory_koopa[];

static void sat_race_step(struct MarioState *m) {
    static struct Object *sKoopa;
    static s16 sTrail[RACE_TRAIL][4];
    static u32 sRaceFrames;
    struct Object *k = sKoopa;
    s32 t;

    if (gCurrLevelNum != LEVEL_BOB || gMarioObject == NULL) {
        return;
    }
    if (k == NULL) {
        const void *bhv = segmented_to_virtual(bhvKoopa);
        s32 i;

        for (i = 0; i < OBJECT_POOL_CAPACITY; i++) {
            struct Object *o = &gObjectPool[i];

            if ((o->activeFlags & ACTIVE_FLAG_ACTIVE) && o->behavior == bhv
                && o->oKoopaMovementType == KOOPA_BP_KOOPA_THE_QUICK_BOB) {
                k = o;
            }
        }
        if (k == NULL) {
            return;
        }
        // koopa_the_quick_act_show_init_text(), answer yes
        {
            struct Object *prev = gCurrentObject;

            gCurrentObject = k;
            gMarioShotFromCannon = FALSE;
            k->oAction = k->oPrevAction = KOOPA_THE_QUICK_ACT_RACE;
            k->oSubAction = 0;
            k->oTimer = 0;
            k->oForwardVel = 0.0f;
            k->parentObj = cur_obj_nearest_object_with_behavior(bhvKoopaRaceEndpoint);
            k->oPathedStartWaypoint = k->oPathedPrevWaypoint = segmented_to_virtual(bob_seg7_trajectory_koopa);
            k->oKoopaTurningAwayFromWall = FALSE;
            k->oFlags |= OBJ_FLAG_ACTIVE_FROM_AFAR;
            gCurrentObject = prev;
        }
        sKoopa = k;
        // Until he has run RACE_TRAIL frames: behind his start, away from the first stretch
        {
            const s16 *w = (const s16 *) segmented_to_virtual(bob_seg7_trajectory_koopa);
            const s16 yaw = atan2s(w[7] - w[3], w[5] - w[1]);

            for (t = 0; t < RACE_TRAIL; t++) {
                sTrail[t][0] = (s16) (k->oPosX - sins(yaw) * 400.0f);
                sTrail[t][1] = (s16) k->oPosY;
                sTrail[t][2] = (s16) (k->oPosZ - coss(yaw) * 400.0f);
                sTrail[t][3] = yaw;
            }
        }
    }
    if (sat_race & 2) {
        k->header.gfx.node.flags |= GRAPH_RENDER_INVISIBLE;
    }
    if (sat_race & 4) {
        gHudDisplay.flags &= ~HUD_DISPLAY_FLAG_TIMER;
    }
    gSatTourPoint = k->oAction == KOOPA_THE_QUICK_ACT_RACE && k->oTimer > 50
                        ? (s32) (k->oPathedPrevWaypointFlags & WAYPOINT_MASK_00FF)
                        : -1;
    t = sRaceFrames % RACE_TRAIL;
    m->pos[0] = sTrail[t][0];
    m->pos[1] = sTrail[t][1];
    m->pos[2] = sTrail[t][2];
    m->faceAngle[1] = sTrail[t][3];
    vec3f_set(m->vel, 0, 0, 0);
    m->forwardVel = 0;
    if (k->oTimer > 50) {
        sTrail[t][0] = (s16) k->oPosX;
        sTrail[t][1] = (s16) k->oPosY;
        sTrail[t][2] = (s16) k->oPosZ;
        sTrail[t][3] = (s16) k->oMoveAngleYaw;
    }
    sRaceFrames++;
}

// Video: one call per frame, used as the per-frame hook.
void osViSwapBuffer(UNUSED void *vaddr) {
    struct MarioState *m = &gMarioStates[0];

    sTime += osClockRate / 30 * 3 / 4; // CPU count ticks at 3/4 of the clock rate
    sat_crumb = "present";
    // A frame the game drew nothing in (a level loading) leaves the pool's display list of two
    // frames ago, and its data may be gone: a level bank came in over it (sat_level_bank())
    sat_present(gDisplayListHead != gGfxPool->buffer ? gGfxPool->buffer : NULL);
    sat_crumb = "end_frame";
    static u32 sHealthFrames;
    if (sat_debug_health != 0 && ++sHealthFrames > 1600 && m->health > 0x100) {
        m->health = sat_debug_health;
    }
    if (sat_tour && sat_race) {
        sat_race_step(m);
    } else if (sat_tour) {
        sat_tour_step(m);
    }
    sat_end_frame(gCurrLevelNum, (s32) m->pos[0], (s32) m->pos[1], (s32) m->pos[2], m->action, m->actionArg,
                  gCamera != NULL ? gCamera->cutscene : -1, gDialogID);
    // Debug warp (sat_main.c): Mario's own behavior params name the castle grounds' warp node 0,
    // the front door into the castle
    // With LEVELWARP=<level> instead: straight to that level's entry (node 0x0A, where paintings
    // and pipes lead)
    // With the menus on, the frames count from Mario's arrival in the castle grounds
    if (!sat_skip_menus && gCurrLevelNum != LEVEL_CASTLE_GROUNDS) {
        sFrames = 0;
    }
    if (sat_debug_warp_frame != 0 && ++sFrames == sat_debug_warp_frame && gCurrLevelNum == LEVEL_CASTLE_GROUNDS
        && gMarioObject != NULL) {
        if (sat_debug_level != 0) {
            // As a painting does: the destination, then straight into the level change (on the
            // next frame warp_area() would take it for a spawn in this level)
            initiate_warp(sat_debug_level, 1, 0x0A, 0);
            set_play_mode(4); // PLAY_MODE_CHANGE_LEVEL
        } else {
            m->usedObj = gMarioObject;
            level_trigger_warp(m, WARP_OP_WARP_DOOR);
        }
    }
}

void osViSetMode(UNUSED OSViMode *mode) {
}
void osViSetSpecialFeatures(UNUSED u32 func) {
}
void osViBlack(UNUSED u8 active) {
}
void osCreateViManager(UNUSED OSPri pri) {
}

// RSP: display lists are built but not executed yet (renderer is Phase 4).
void osSpTaskLoad(UNUSED OSTask *task) {
}
void osSpTaskStartGo(UNUSED OSTask *task) {
    static int sCalls;

    if (sCalls < 3) {
        sCalls++;
        sat_mark("display list lista");
    }
}
void osSpTaskYield(void) {
}
OSYieldResult osSpTaskYielded(UNUSED OSTask *task) {
    return 0;
}

void osInitialize(void) {
}
void osInvalDCache(UNUSED void *vaddr, UNUSED size_t nbytes) {
}
void osWritebackDCacheAll(void) {
}
void osMapTLB(UNUSED s32 index, UNUSED OSPageMask pm, UNUSED void *vaddr, UNUSED u32 evenpaddr,
              UNUSED u32 oddpaddr, UNUSED s32 asid) {
}
void osUnmapTLBAll(void) {
}

// Goddard's display lists take "physical" addresses: there is one address space here
u32 osVirtualToPhysical(void *addr) {
    return (u32) (uintptr_t) addr;
}
