// Exports what the Phase 4 debug renderer draws: every collision triangle currently loaded
// (level + objects), Lakitu's camera and Mario's position, in plain types for sat_render.c.
#include <ultra64.h>
#include "engine/surface_load.h"
#include "game/object_list_processor.h"
#include "game/level_update.h"
#include "game/camera.h"
#include "sat_bridge.h"

#define MAX_SCENE_TRIS 2300 // sSurfacePoolSize

static struct SatTri sTris[MAX_SCENE_TRIS] SAT_LWRAM;

// Shade 0..7 from how much a surface faces the light (+Y, slightly from +X).
static u8 shade_of(struct Surface *s) {
    f32 l = s->normal.y * 0.8f + s->normal.x * 0.2f;
    s32 shade = (s32) ((l + 1.0f) * 3.5f);

    return shade < 0 ? 0 : (shade > 7 ? 7 : shade);
}

void sm64_export_scene(struct SatScene *scene) {
    s32 n = gSurfacesAllocated < MAX_SCENE_TRIS ? gSurfacesAllocated : MAX_SCENE_TRIS;
    s32 i;

    for (i = 0; i < n; i++) {
        struct Surface *s = &sSurfacePool[i];
        struct SatTri *t = &sTris[i];

        t->v[0] = s->vertex1[0];
        t->v[1] = s->vertex1[1];
        t->v[2] = s->vertex1[2];
        t->v[3] = s->vertex2[0];
        t->v[4] = s->vertex2[1];
        t->v[5] = s->vertex2[2];
        t->v[6] = s->vertex3[0];
        t->v[7] = s->vertex3[1];
        t->v[8] = s->vertex3[2];
        t->kind = s->normal.y > 0.01f ? SAT_TRI_FLOOR : (s->normal.y < -0.01f ? SAT_TRI_CEIL : SAT_TRI_WALL);
        if (s->object != NULL) {
            t->kind = SAT_TRI_OBJECT;
        }
        t->shade = shade_of(s);
    }

    scene->tris = sTris;
    scene->count = n;
    for (i = 0; i < 3; i++) {
        scene->cam_pos[i] = (s32) gLakituState.curPos[i];
        scene->cam_focus[i] = (s32) gLakituState.curFocus[i];
        scene->mario[i] = (s32) gMarioStates[0].pos[i];
    }
}
