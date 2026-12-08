// Frame profiler. Replaces src/game/profiler.c and wraps hot functions with the linker's
// --wrap (see SH_LDFLAGS in the Makefile): only calls that cross object files are counted.
// Times are inclusive (find_floor inside update_objects counts in both).
#include <ultra64.h>
#include "game/profiler.h"
#include "engine/surface_collision.h"
#include "engine/graph_node.h"
#include "game/camera.h"
#include "game/memory.h"
#include "game/game_init.h"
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
    P_GEO_OBJ,   // inside geo_process (sm64_geo.c), outermost calls: objects (all they hold)
    P_GEO_BG,    // the skybox
    P_GEO_GEN,   // generated lists (water, environment effects...)
    P_GEO_SHADOW,
    P_GEO_ANIM,  // animated parts (Mario's limbs...)
    P_GEO_BILL,  // billboards
    P_WAIT,      // master idle until the slave finishes the previous frame
    P_TILE,      // tiles of the triangles the slave handed over
    P_VDP1,      // sort + texture cache + VDP1 command list (sat_render.c)
    P_SUBMIT,    // VDP1 list transfer
    P_EXPORT,    // slave: our display list interpreter (sm64_gfx.c)
    P_GFX_VTX,   // inside export dl (calls column = commands / vertices / tris / tiles)
    P_GFX_TRI,
    P_GFX_MTX,
    P_GFX_TILES,
    P_GFX_OTHER, // other commands
    P_GFX_NAT,   // native meshes (gfx_native.inc)
    P_POOL,      // calls column = free KB in the main pool
    P_TEX,       // calls column = texture cache entries, ms column = VRAM KB (as tenths)
    P_TEX_FLUSH, // calls column = texture cache entries dropped, in all
    P_TEX_CONV,  // calls column = textures converted per frame, ms column = their KB (as tenths)
    P_TEX_RELAYOUT, // calls column = cache relayouts in the report window
    P_CULL,      // calls column = vertex batches culled whole (sm64_gfx.c)
    P_CULL_VTX,  // calls column = cells skipped
    P_NAT_VTX,   // calls column = vertices still interpreted
    P_NAT_OK,    // calls column = meshes compiled so far
    P_NAT_FAIL,  // calls column = big display lists that could not be (last reason in ms column)
    P_FRAME,     // wall time per frame, from the vblank count
    P_COUNT
};

static const char *const sNames[P_COUNT] = {
    "logica", "render N64", " objetos", "  mario", " camara", " find_floor", " find_walls",
    " find_ceil", " col. objetos", " geo_process", "  mtxf_mul", "  guMtxF2L", "  mtxf_rot_zxy", "  objetos", "  fondo", "  generados", "  sombras", "  animacion", "  billboard",
    "espera esclavo", "teselado", "lista vdp1", "envio vdp1", "export dl (2)", " vtx", " tri", " mtx", " tiles", " otros", " nativo",
    "pool libre KB", "texturas / KB", " descartadas", " convert. / KB", " rehechas", "celdas dib.", " celdas fuera", "vtx interpret.", "mallas nativas", " fallidas", "frame total",
};

extern u32 gSatGfxTicks[5];
extern u32 gSatGfxCount[4];
extern u32 gSatGeoTicks[6];
extern u32 gSatNatStats[6];

static u32 sTicks[P_COUNT];
static u32 sCalls[P_COUNT];
static u16 sLevelStart;
static u16 sRenderStart;
static u32 sFrames;

#ifndef SAT_INSTR
#define SAT_INSTR 0
#endif
#if SAT_INSTR
#define MEASURE(id, call)                                                                          \
    do {                                                                                           \
        u16 t0_ = sat_ticks();                                                                     \
        call;                                                                                      \
        sTicks[id] += (u16) (sat_ticks() - t0_);                                                   \
        sCalls[id]++;                                                                              \
    } while (0)
#else
#define MEASURE(id, call) call
#endif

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
            break;
        default:
            break;
    }
}

// The slave SH-2 is idle here, so its counters are complete. They are read through
// SAT_UNCACHED (the master's cache never saw the slave's writes) and cleared before the slave
// starts again.
void sm64_profile_frame(void) {
    const u32 *gfxTicks = SAT_UNCACHED(&gSatGfxTicks[0]);
    const u32 *gfxCount = SAT_UNCACHED(&gSatGfxCount[0]);
    unsigned int ticks[SAT_TICKS_COUNT];

#if SAT_INSTR // bench builds
    {
        extern int sat_gfx_peak;
        const s32 used = (s32) ((u8 *) gDisplayListHead - (u8 *) gGfxPool->buffer)
                         + (s32) ((u8 *) (gGfxPool->buffer + GFX_POOL_SIZE) - (u8 *) gGfxPoolEnd);

        if (used > sat_gfx_peak) {
            sat_gfx_peak = used;
        }
    }
#endif
    if (++sFrames < REPORT_FRAMES) {
        return;
    }
    sat_frame_ticks(ticks);
    sTicks[P_WAIT] = ticks[SAT_TICKS_WAIT];
    sTicks[P_SUBMIT] = ticks[SAT_TICKS_SUBMIT];
    sTicks[P_EXPORT] = ticks[SAT_TICKS_EXPORT];
    sTicks[P_VDP1] = ticks[SAT_TICKS_VDP1];
    sCalls[P_VDP1] = ticks[SAT_TICKS_POLYS]; // calls column: polygons
    sTicks[P_TILE] = ticks[SAT_TICKS_TILE];
    sCalls[P_TILE] = gSatTileShare * REPORT_FRAMES; // calls column: the share, out of 256
    sTicks[P_FRAME] = ticks[SAT_TICKS_FRAME];
    sTicks[P_GFX_VTX] = gfxTicks[0];
    sTicks[P_GFX_TRI] = gfxTicks[1];
    sTicks[P_GFX_MTX] = gfxTicks[2];
    sTicks[P_GFX_OTHER] = gfxTicks[3];
    sTicks[P_GFX_NAT] = gfxTicks[4];
    sCalls[P_GFX_VTX] = gfxCount[1];
    sCalls[P_GFX_TRI] = gfxCount[2];
    sCalls[P_GFX_MTX] = gfxCount[0];
    sCalls[P_GFX_TILES] = gfxCount[3];
    sCalls[P_POOL] = (main_pool_available() >> 10) * REPORT_FRAMES;
    {
        unsigned int entries, kb, flushes, converted, converted_kb, relayouts;

        sat_render_tex_stats(&entries, &kb, &flushes, &converted, &converted_kb, &relayouts);
        sCalls[P_TEX] = entries * REPORT_FRAMES;
        // Shown as ms: ticks of 4768 ns, so kb ticks read as kb / 10 "ms" after the frame average
        sTicks[P_TEX] = kb * REPORT_FRAMES * 21;
        sCalls[P_TEX_FLUSH] = flushes * REPORT_FRAMES;
        // Over the whole window: per frame once averaged
        sCalls[P_TEX_CONV] = converted;
        sTicks[P_TEX_CONV] = converted_kb * 21;
        sCalls[P_TEX_RELAYOUT] = relayouts * REPORT_FRAMES;
    }
    {
        const u32 *nat = SAT_UNCACHED(&gSatNatStats[0]);

        sCalls[P_CULL] = nat[0];
        sCalls[P_CULL_VTX] = nat[1];
        sCalls[P_NAT_VTX] = nat[2];
        sCalls[P_NAT_OK] = nat[3] * REPORT_FRAMES;
        sCalls[P_NAT_FAIL] = nat[4] * REPORT_FRAMES;
        sTicks[P_NAT_FAIL] = nat[5] * REPORT_FRAMES * 210; // shown as ms: the reason code
        bzero(gSatNatStats, 3 * sizeof(u32));
    }
    bzero(gSatGfxTicks, sizeof(gSatGfxTicks));
    bzero(gSatGfxCount, sizeof(gSatGfxCount));
    {
        s32 k;

        for (k = 0; k < 6; k++) {
            sTicks[P_GEO_OBJ + k] = gSatGeoTicks[k];
        }
        bzero(gSatGeoTicks, sizeof(gSatGeoTicks));
    }
    sat_show_profile(sNames, sTicks, sCalls, P_COUNT, REPORT_FRAMES);
    bzero(sTicks, sizeof(sTicks));
    bzero(sCalls, sizeof(sCalls));
    sFrames = 0;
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
    void sat_load_object_collision_model(void); // sm64_surface_collision.c: the original for near objects
    MEASURE(P_OBJ_COLLISION, sat_load_object_collision_model());
}

void __real_geo_process_root(struct GraphNodeRoot *node, Vp *b, Vp *c, s32 clearColor);
void __wrap_geo_process_root(struct GraphNodeRoot *node, Vp *b, Vp *c, s32 clearColor) {
    MEASURE(P_GEO, __real_geo_process_root(node, b, c, clearColor));
}


#include "engine/math_util.h"

// These two also swap in the integer versions from sm64_mtx.c
void sm64_mtxf_mul(Mat4 dest, Mat4 a, Mat4 b);
void __wrap_mtxf_mul(Mat4 dest, Mat4 a, Mat4 b) {
    MEASURE(P_MTX_MUL, sm64_mtxf_mul(dest, a, b));
}

void sm64_guMtxF2L(float mf[4][4], Mtx *m);
void __wrap_guMtxF2L(float mf[4][4], Mtx *m) {
    MEASURE(P_MTX_F2L, sm64_guMtxF2L(mf, m));
}

void __real_mtxf_rotate_zxy_and_translate(Mat4 dest, Vec3f translate, Vec3s rotate);
void __wrap_mtxf_rotate_zxy_and_translate(Mat4 dest, Vec3f translate, Vec3s rotate) {
    MEASURE(P_MTX_RZXY, __real_mtxf_rotate_zxy_and_translate(dest, translate, rotate));
}


