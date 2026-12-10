// Compromise for frame rate: models with levels of detail (Mario: full under 600 units from the
// camera, medium up to 1600, low beyond) always use the one meant for far away. Ranges that end
// by LOD_FAR are never drawn, and the one that starts by then reaches down to the camera.
// Ranges used only to stop drawing far objects are left alone.
// Replaces init_graph_node_render_range() through the linker's --wrap (see the Makefile).
#include <ultra64.h>
#include "engine/graph_node.h"

#define LOD_FAR 1600

struct GraphNodeLevelOfDetail *__real_init_graph_node_render_range(struct AllocOnlyPool *pool,
                                                                   struct GraphNodeLevelOfDetail *graphNode,
                                                                   s16 minDistance, s16 maxDistance);

// Pairs too: a range that starts where the one just made ended (by LOD_PAIR_FAR; the castle's
// doors: full model under 3500, a flat textured door beyond) also replaces that one at every
// distance. Ranges are made in geo layout order, so the two belong to the same model.
#define LOD_PAIR_FAR 4000

struct GraphNodeLevelOfDetail *__wrap_init_graph_node_render_range(struct AllocOnlyPool *pool,
                                                                   struct GraphNodeLevelOfDetail *graphNode,
                                                                   s16 minDistance, s16 maxDistance) {
    static struct GraphNodeLevelOfDetail *sPrev;
    static s16 sPrevMax;
    struct GraphNodeLevelOfDetail *node;

    if (sPrev != NULL && minDistance > 0 && minDistance == sPrevMax && minDistance <= LOD_PAIR_FAR) {
        sPrev->minDistance = sPrev->maxDistance = 0; // the nearer model: never
        minDistance = -0x8000;
    }
    if (maxDistance <= LOD_FAR) {
        minDistance = maxDistance = 0; // min <= d < max never holds
    } else if (minDistance > 0 && minDistance <= LOD_FAR) {
        minDistance = -0x8000;
    }
    node = __real_init_graph_node_render_range(pool, graphNode, minDistance, maxDistance);
    sPrev = node;
    sPrevMax = maxDistance;
    return node;
}

// Compromise for frame rate: objects far from Mario run their behavior every other frame
// beyond THROTTLE_DIST, every fourth beyond twice that (spread over the frames by pool slot).
// Their animations still play every frame (geo), but what they do (a bird's flight, a far
// enemy's walk) slows down until Mario comes closer. Objects that do not track their distance
// to him (trees) get it as |dx| + |dz|. Mario, platforms (they carry him), held objects and
// objects meant to act from afar are never skipped.
// Also a compromise: objects are drawn up to DRAW_DIST_MAX from Mario (the game's default is
// 4000; it already uses 2000 in Tick Tock Clock). Coins, enemies and signs appear closer.
// cur_obj_update() hides objects beyond their oDrawingDistance; platforms (collision) and
// objects that do not track their distance to Mario (cutscene characters) are left alone, as
// there. Whomp's Fortress: 35.0 -> 33.3 ms a frame.
// Replaces cur_obj_update() through the linker's --wrap (see the Makefile).
#include "game/object_list_processor.h"
#include "game/level_update.h"
#include "game/game_init.h"
#include "game/camera.h"
#include "engine/behavior_script.h"
#include "object_fields.h"
#include "object_constants.h"

#define THROTTLE_DIST 1500.0f
#define DRAW_DIST_MAX 2000.0f
#ifndef SAT_BHV_STATS
#define SAT_BHV_STATS (SAT_INSTR >= 2) // bench.sh INSTR=2: time per behavior
#endif

void __real_cur_obj_update(void);

// All in integers: on the SH-2 every float operation is a soft-float call, and this runs for
// most objects every frame (it was ~8 calls each, 3-8% of the master SH-2).

// A float's bits. For floats >= 0 the bits order as the values do.
static inline s32 f_bits(f32 f) {
    union {
        f32 f;
        s32 i;
    } u;

    u.f = f;
    return u.i;
}

static const u32 sPow2[32] = {
    1u << 0,  1u << 1,  1u << 2,  1u << 3,  1u << 4,  1u << 5,  1u << 6,  1u << 7,
    1u << 8,  1u << 9,  1u << 10, 1u << 11, 1u << 12, 1u << 13, 1u << 14, 1u << 15,
    1u << 16, 1u << 17, 1u << 18, 1u << 19, 1u << 20, 1u << 21, 1u << 22, 1u << 23,
    1u << 24, 1u << 25, 1u << 26, 1u << 27, 1u << 28, 1u << 29, 1u << 30, 1u << 31,
};

// A coordinate truncated to an integer, inline (no __fixsfsi call). The SH-2 has no variable
// shift: the right shift is the high word of a multiply. Clamped at 2^23, far beyond any level.
static inline s32 f_int(f32 f) {
    const u32 u = (u32) f_bits(f);
    const s32 e = (s32) ((u >> 23) & 0xFF) - 127;
    u32 m;

    if (e < 0) {
        return 0;
    }
    m = e >= 23 ? 0x800000u : (u32) (((u64) ((u & 0x7FFFFF) | 0x800000) * sPow2[32 - (23 - e)]) >> 32);
    return (s32) u < 0 ? -(s32) m : (s32) m;
}

static inline s32 i_abs(s32 a) {
    return a < 0 ? -a : a;
}

#define THROTTLE_BITS f_bits(THROTTLE_DIST)
#define THROTTLE2_BITS f_bits(THROTTLE_DIST * 2)

// How far from Mario, and from the camera: what moves near the camera (Lakitu, who follows
// it; the intro's flight) stays smooth even far from Mario. Returns 2 beyond twice
// THROTTLE_DIST from both, 1 beyond THROTTLE_DIST, else 0.
static s32 throttle_level(struct Object *o) {
    const s32 x = f_int(o->oPosX), z = f_int(o->oPosZ);
    const s32 c = i_abs(x - f_int(gLakituState.curPos[0])) + i_abs(z - f_int(gLakituState.curPos[2]));
    s32 dm; // from Mario: 2, 1 or 0, as the return value

    if (o->oFlags & OBJ_FLAG_COMPUTE_DIST_TO_MARIO) {
        const s32 b = f_bits(o->oDistanceToMario); // a distance: >= 0

        dm = b > THROTTLE2_BITS ? 2 : (b > THROTTLE_BITS ? 1 : 0);
    } else {
        const s32 d = i_abs(x - f_int(gMarioObject->oPosX)) + i_abs(z - f_int(gMarioObject->oPosZ));

        dm = d > (s32) (THROTTLE_DIST * 2) ? 2 : (d > (s32) THROTTLE_DIST ? 1 : 0);
    }
    // The nearer of the two decides
    if (c <= (s32) THROTTLE_DIST) {
        return 0;
    }
    if (c <= (s32) (THROTTLE_DIST * 2)) {
        return dm > 1 ? 1 : dm;
    }
    return dm;
}

void __wrap_cur_obj_update(void) {
    struct Object *o = gCurrentObject;
    // (by its place in the pool, not its address: the pool moves with every build, and with it
    // the frames far objects ran on, so two builds played differently)
    const u32 phase = gGlobalTimer + (u32) (o - gObjectPool);

    if (f_bits(o->oDrawingDistance) > f_bits(DRAW_DIST_MAX)) {
        o->oDrawingDistance = DRAW_DIST_MAX;
    }

    // Near: every frame. Beyond THROTTLE_DIST: even phases. Beyond twice: one phase in four.
    // Never during cutscenes (the intro's Lakitu and his cloud moved in jerks)
    if ((phase & 3) != 0 && o != gMarioObject && gMarioObject != NULL && o->collisionData == NULL
        && (gCamera == NULL || gCamera->cutscene == 0)
        && !(o->oFlags & OBJ_FLAG_ACTIVE_FROM_AFAR) && o->oHeldState == HELD_FREE) {
        const s32 level = throttle_level(o);

        if (level == 2 || ((phase & 1) && level == 1)) {
            return;
        }
    }
#if SAT_BHV_STATS
    {
        extern unsigned short sat_ticks(void);
        extern u32 gSatBhvStats[32][3];
        const u16 t0 = sat_ticks();
        s32 k;

        __real_cur_obj_update();
        for (k = 0; k < 32; k++) {
            if (gSatBhvStats[k][0] == (u32) (uintptr_t) o->behavior || gSatBhvStats[k][0] == 0) {
                gSatBhvStats[k][0] = (u32) (uintptr_t) o->behavior;
                gSatBhvStats[k][1] += (u16) (sat_ticks() - t0);
                gSatBhvStats[k][2]++;
                break;
            }
        }
        return;
    }
#endif
    __real_cur_obj_update();
}
#if SAT_BHV_STATS
u32 gSatBhvStats[32][3]; // bench: behavior, ticks, updates
#endif

// Compromise for frame rate: standing still, Mario's model skips the levels of detail and is
// always the full one (geo_switch_mario_stand_run(): case 0 loads it directly). Here he always
// takes the branch with the levels of detail, which the wrapper above keeps at the low one:
// the full model was most of the slave SH-2 whenever he stopped.
// Replaces geo_switch_mario_stand_run() through the linker's --wrap (see the Makefile).
#include "engine/graph_node.h"

Gfx *__wrap_geo_switch_mario_stand_run(s32 callContext, struct GraphNode *node, UNUSED Mat4 *mtx) {
    if (callContext == GEO_CONTEXT_RENDER) {
        ((struct GraphNodeSwitchCase *) node)->selectedCase = 1;
    }
    return NULL;
}

// Compromise for frame rate: Mario's open hands exist only as the full model (2 ms of the slave
// each, swimming and in some poses); his low-poly fists stand in for them.
// Replaces geo_switch_mario_hand() through the linker's --wrap (see the Makefile).
Gfx *__real_geo_switch_mario_hand(s32 callContext, struct GraphNode *node, Mat4 *mtx);

Gfx *__wrap_geo_switch_mario_hand(s32 callContext, struct GraphNode *node, Mat4 *mtx) {
    Gfx *ret = __real_geo_switch_mario_hand(callContext, node, mtx);
    struct GraphNodeSwitchCase *sw = (struct GraphNodeSwitchCase *) node;

    if (callContext == GEO_CONTEXT_RENDER && sw->selectedCase == 1) { // MARIO_HAND_OPEN
        sw->selectedCase = 0; // MARIO_HAND_FISTS
    }
    return ret;
}
