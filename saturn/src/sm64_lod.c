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
// beyond THROTTLE_DIST, every fourth beyond twice that (spread over the frames by address).
// Their animations still play every frame (geo), but what they do (a bird's flight, a far
// enemy's walk) slows down until Mario comes closer. Objects that do not track their distance
// to him (trees) get it as |dx| + |dz|. Mario, platforms (they carry him), held objects and
// objects meant to act from afar are never skipped.
// Replaces cur_obj_update() through the linker's --wrap (see the Makefile).
#include "game/object_list_processor.h"
#include "game/level_update.h"
#include "game/game_init.h"
#include "game/camera.h"
#include "engine/behavior_script.h"
#include "object_fields.h"
#include "object_constants.h"

#define THROTTLE_DIST 2500.0f
#ifndef SAT_BHV_STATS
#define SAT_BHV_STATS 0
#endif

void __real_cur_obj_update(void);

// How far from Mario, and from the camera: what moves near the camera (Lakitu, who follows
// it; the intro's flight) stays smooth even far from Mario
static f32 throttle_dist(struct Object *o) {
    f32 dx, dz, d, c;

    if (o->oFlags & OBJ_FLAG_COMPUTE_DIST_TO_MARIO) {
        d = o->oDistanceToMario;
    } else {
        dx = o->oPosX - gMarioObject->oPosX;
        dz = o->oPosZ - gMarioObject->oPosZ;
        d = (dx < 0 ? -dx : dx) + (dz < 0 ? -dz : dz);
    }
    dx = o->oPosX - gLakituState.curPos[0];
    dz = o->oPosZ - gLakituState.curPos[2];
    c = (dx < 0 ? -dx : dx) + (dz < 0 ? -dz : dz);
    return c < d ? c : d;
}

void __wrap_cur_obj_update(void) {
    struct Object *o = gCurrentObject;
    const u32 phase = gGlobalTimer + ((uintptr_t) o >> 7);

    // Near: every frame. Beyond THROTTLE_DIST: even phases. Beyond twice: one phase in four.
    // Never during cutscenes (the intro's Lakitu and his cloud moved in jerks)
    if ((phase & 3) != 0 && o != gMarioObject && gMarioObject != NULL && o->collisionData == NULL
        && (gCamera == NULL || gCamera->cutscene == 0)
        && !(o->oFlags & OBJ_FLAG_ACTIVE_FROM_AFAR) && o->oHeldState == HELD_FREE) {
        const f32 d = throttle_dist(o);

        if (d > THROTTLE_DIST * 2 || ((phase & 1) && d > THROTTLE_DIST)) {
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
