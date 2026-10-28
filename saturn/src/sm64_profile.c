// Frame profiler. Replaces src/game/profiler.c and wraps hot functions with the linker's
// --wrap (see SH_LDFLAGS in the Makefile): only calls that cross object files are counted.
// Times are inclusive (find_floor inside update_objects counts in both).
#include <ultra64.h>
#include "game/profiler.h"
#include "engine/surface_collision.h"
#include "engine/graph_node.h"
#include "game/camera.h"
#include "sat_bridge.h"

#define REPORT_FRAMES 30

enum {
    P_LOGIC,     // level script: objects, Mario, camera...
    P_RENDER,    // N64 display list building
    P_OBJECTS,
    P_MARIO,
    P_CAMERA,
    P_FLOOR,
    P_WALLS,
    P_CEIL,
    P_OBJ_COLLISION,
    P_GEO,
    P_MTX_MUL,
    P_MTX_F2L,
    P_MTX_RZXY,
    P_EXPORT,    // our display list interpreter (sm64_gfx.c)
    P_VDP1,      // sort + texture cache + VDP1 command list (sat_render.c)
    P_GFX_VTX,   // inside export dl (calls column = commands / vertices / tris / tiles)
    P_GFX_TRI,
    P_GFX_MTX,
    P_GFX_TILES,
    P_COUNT
};

static const char *const sNames[P_COUNT] = {
    "logica", "render N64", " objetos", "  mario", " camara", " find_floor", " find_walls",
    " find_ceil", " col. objetos", " geo_process", "  mtxf_mul", "  guMtxF2L", "  mtxf_rot_zxy",
    "export dl", "vdp1", " vtx", " tri", " mtx", " tiles",
};

extern u32 gSatGfxTicks[3];
extern u32 gSatGfxCount[4];

static u32 sTicks[P_COUNT];
static u32 sCalls[P_COUNT];
static u16 sLevelStart;
static u16 sRenderStart;
static u32 sFrames;

#define MEASURE(id, call)                                                                          \
    do {                                                                                           \
        u16 t0_ = sat_ticks();                                                                     \
        call;                                                                                      \
        sTicks[id] += (u16) (sat_ticks() - t0_);                                                   \
        sCalls[id]++;                                                                              \
    } while (0)

void profiler_log_thread5_time(enum ProfilerGameEvent eventID) {
    switch (eventID) {
        case THREAD5_START:
            sLevelStart = sat_ticks();
            break;
        case LEVEL_SCRIPT_EXECUTE:
            sRenderStart = sat_ticks();
            sTicks[P_LOGIC] += (u16) (sRenderStart - sLevelStart);
            break;
        case BEFORE_DISPLAY_LISTS:
            sTicks[P_RENDER] += (u16) (sat_ticks() - sRenderStart);
            if (++sFrames == REPORT_FRAMES) {
                sTicks[P_GFX_VTX] = gSatGfxTicks[0];
                sTicks[P_GFX_TRI] = gSatGfxTicks[1];
                sTicks[P_GFX_MTX] = gSatGfxTicks[2];
                sTicks[P_GFX_TILES] = 0;
                sCalls[P_GFX_VTX] = gSatGfxCount[1];
                sCalls[P_GFX_TRI] = gSatGfxCount[2];
                sCalls[P_GFX_MTX] = gSatGfxCount[0];
                sCalls[P_GFX_TILES] = gSatGfxCount[3];
                bzero(gSatGfxTicks, sizeof(gSatGfxTicks));
                bzero(gSatGfxCount, sizeof(gSatGfxCount));
                sat_show_profile(sNames, sTicks, sCalls, P_COUNT, REPORT_FRAMES);
                bzero(sTicks, sizeof(sTicks));
                bzero(sCalls, sizeof(sCalls));
                sFrames = 0;
            }
            break;
        default:
            break;
    }
}

void profiler_log_thread4_time(void) {
}
void profiler_log_gfx_time(UNUSED enum ProfilerGfxEvent eventID) {
}
void profiler_log_vblank_time(void) {
}
void draw_profiler(void) {
}

void __real_update_objects(s32 unused);
void __wrap_update_objects(s32 unused) {
    MEASURE(P_OBJECTS, __real_update_objects(unused));
}

s32 __real_execute_mario_action(struct Object *o);
s32 __wrap_execute_mario_action(struct Object *o) {
    s32 r;
    MEASURE(P_MARIO, r = __real_execute_mario_action(o));
    return r;
}

void __real_update_camera(struct Camera *c);
void __wrap_update_camera(struct Camera *c) {
    MEASURE(P_CAMERA, __real_update_camera(c));
}

f32 __real_find_floor(f32 x, f32 y, f32 z, struct Surface **pfloor);
f32 __wrap_find_floor(f32 x, f32 y, f32 z, struct Surface **pfloor) {
    f32 r;
    MEASURE(P_FLOOR, r = __real_find_floor(x, y, z, pfloor));
    return r;
}

s32 __real_find_wall_collisions(struct WallCollisionData *colData);
s32 __wrap_find_wall_collisions(struct WallCollisionData *colData) {
    s32 r;
    MEASURE(P_WALLS, r = __real_find_wall_collisions(colData));
    return r;
}

f32 __real_find_ceil(f32 x, f32 y, f32 z, struct Surface **pceil);
f32 __wrap_find_ceil(f32 x, f32 y, f32 z, struct Surface **pceil) {
    f32 r;
    MEASURE(P_CEIL, r = __real_find_ceil(x, y, z, pceil));
    return r;
}

void __real_load_object_collision_model(void);
void __wrap_load_object_collision_model(void) {
    MEASURE(P_OBJ_COLLISION, __real_load_object_collision_model());
}

void __real_geo_process_root(struct GraphNodeRoot *node, Vp *b, Vp *c, s32 clearColor);
void __wrap_geo_process_root(struct GraphNodeRoot *node, Vp *b, Vp *c, s32 clearColor) {
    MEASURE(P_GEO, __real_geo_process_root(node, b, c, clearColor));
}


#include "engine/math_util.h"

void __real_mtxf_mul(Mat4 dest, Mat4 a, Mat4 b);
void __wrap_mtxf_mul(Mat4 dest, Mat4 a, Mat4 b) {
    MEASURE(P_MTX_MUL, __real_mtxf_mul(dest, a, b));
}

void __real_guMtxF2L(float mf[4][4], Mtx *m);
void __wrap_guMtxF2L(float mf[4][4], Mtx *m) {
    MEASURE(P_MTX_F2L, __real_guMtxF2L(mf, m));
}

void __real_mtxf_rotate_zxy_and_translate(Mat4 dest, Vec3f translate, Vec3s rotate);
void __wrap_mtxf_rotate_zxy_and_translate(Mat4 dest, Vec3f translate, Vec3s rotate) {
    MEASURE(P_MTX_RZXY, __real_mtxf_rotate_zxy_and_translate(dest, translate, rotate));
}

void __real_sm64_export_polys(struct SatPolyList *out);
void __wrap_sm64_export_polys(struct SatPolyList *out) {
    MEASURE(P_EXPORT, __real_sm64_export_polys(out));
}

void __real_sat_render_polys(const struct SatPolyList *list);
void __wrap_sat_render_polys(const struct SatPolyList *list) {
    MEASURE(P_VDP1, __real_sat_render_polys(list));
}
