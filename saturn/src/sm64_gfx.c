// Walks the F3D display list the game built for a frame (a gGfxPool buffer) and turns every
// G_TRI1 into projected VDP1 quads for sat_render.c: textured (one sprite per texture tile)
// when the texture can be mapped that way, Gouraud-shaded polygons otherwise.
//
// Integer only: N64 Mtx are already 16.16 fixed point. Matrices follow the N64 row-vector
// convention (clip = v * MV * P).
//
// This is the hottest code of the port, so it is written for the SH-2: no variable shifts
// (no barrel shifter), no 64-bit divisions (libgcc's take hundreds of cycles; the on-chip
// divider takes 39), and 64-bit products only where the high word is what we want (dmuls.l).
#include <ultra64.h>
#include "sat_bridge.h"

#define MAX_DL_DEPTH 18
#define MAX_MTX_DEPTH 16
#define NEAR_CW (8 << 8) // near plane, clip units: nothing closer than view depth 8 reaches the VDP1
#define MAX_COORD 640
#define MAX_TILE_CELLS 160 // more repeats than this per triangle: a simple polygon instead
#define TILE_MIN_PIXELS 48 // tiles smaller than this on screen (about 7x7): a simple polygon instead
#define UNKNOWN_EDGE_TILES 3 // see tile_plan()
#define CROP_MAX_TEXELS 4096 // UV boxes bigger than this are not cut out (see crop_emit())
#define CROP_MIN_AREA2 800 // triangles smaller than this (twice the screen area) are not cut out
#define CROP_MIN_AREA2_CLAMPED 32 // the same for pieces of clamped textures (see draw_clamped())
#define DECAL_BIAS 8 // world units decals and cut-outs sort nearer (see flush_tris())
enum { DEPTH_MEAN, DEPTH_NEAREST, DEPTH_FARTHEST }; // see corner_depth()
#define SPLIT_SIMPLE_AREA2 8192 // simple polygons bigger than this (twice the screen area) are split
#define MAX_COMMANDS 30000 // safety net: a list that wanders into stub data never hits G_ENDDL
// Low-detail textures (compromise for frame rate): perspective triangles are Gouraud polygons in
// their texture's average color, no tiles; cut-outs, blends over shade and screen space keep them
#ifndef SAT_LOWTEX
#define SAT_LOWTEX 1
#endif
// Static display lists compiled to native meshes (gfx_native.inc), with SAT_LOWTEX
#ifndef SAT_NATIVE
#define SAT_NATIVE 1
#endif
#define SCREEN_HALF_W 160  // half height is 3/4 of this (see project())

typedef s32 XMat4[4][4]; // 16.16

// Transformed vertex. Clip coordinates are 24.8 (the 16.16 products >> 8).
struct XVtx {
    s32 cx, cy, cw;
    s32 s, t;   // texture coordinates in texels (after G_TEXTURE scale)
    s16 x, y;   // screen position, only valid when out == 0 (keep together: see XY)
    u8 out;     // outcode, see OUT_*
    u8 r, g, b;
};

// What a textured triangle needs from the render tile. Captured per triangle, so the master
// can tile triangles the slave hands over (sm64_tile_deferred()).
struct TexInfo {
    const void *tex;
    s32 recip_s, recip_t; // 2^31 / size when the size is a power of two, else 0
    u16 w, h;
    u8 fmt;
    u8 clamp; // CLAMP_S | CLAMP_T: the render tile clamps that way instead of repeating
    u8 tint;  // SAT_TEX_TINT in fmt: RGB 3-3-2 the texels are multiplied by
    u8 cutout; // the render mode cuts the texture out by its alpha (eyes, leaves, fences)
    u8 rim_clear; // the two texels along every edge are transparent (tex_rim_clear()): like a
                  // cut-out, its shape is in the alpha (shadows)
    u8 depth_mode; // DEPTH_*: how its polygons sort (see corner_depth())
    u8 ortho; // drawn in screen space (sOrtho): no underlay under its tiles (see tile_emit())
    u8 rep;   // 1: w and h are those of the texture repeated 2 x 2 (see tex_repeat())
    u8 over_shade; // the texture blends over the shade color by its alpha (G_CC_BLENDRGBA): where
                   // it is transparent, or cannot be textured, the shade polygon under it shows
};
#define CLAMP_S 1
#define CLAMP_T 2

// Two lists: while one is filled, the master SH-2 is still turning the previous frame's into
// VDP1 commands. Each frame's list goes in HWRAM while it fits (most frames): the slave writes
// it and the master reads it back two to three times faster than from LWRAM, where a frame
// that needs more polygons goes, or moves when it runs out (poly_spill()).
#define POLY_HOT 1000
// The most one step appends at once: a triangle's tiles (MAX_TILE_CELLS) and what goes under them
#define POLY_STEP_MAX 200
static struct SatPoly sPolyHot[2][POLY_HOT];
static struct SatPoly sPolyBuf[2][SAT_MAX_POLYS] SAT_LWRAM;
static struct SatPoly *sPolys = sPolyBuf[0];
static s32 sPolyCount, sPolyCap = SAT_MAX_POLYS;
static s32 sPolyParity, sPolyLast; // the list being filled (0 or 1); the last frame's count
static s32 sVerts, sNearRejects, sCoordRejects, sTris, sCulled, sTiles;

s32 gSatDlOverruns;
// Bench builds (INSTR=1, see build_objs.sh) time the interpreter in detail; the others leave the
// timers out of the hot loops
#ifndef SAT_INSTR
#define SAT_INSTR 0
#endif
// Profiling inside the interpreter: ticks spent in vertex/triangle/matrix/other commands,
// and how many commands/vertices/triangles/tiles were processed (read by sm64_profile.c)
u32 gSatGfxTicks[5];
u32 gSatGfxCount[4];

static XMat4 sMvStack[MAX_MTX_DEPTH];
static s32 sMvTop;
static XMat4 sProj;
// The three columns of MV * P that give clip x, y and w, each stored as { translation, x, y,
// z } so the vertex loop reads them in order. Rebuilt only when a vertex needs it.
static s32 sXf[3][4];
static s32 sMvpDirty;
// Capturing a display list into a native mesh (gfx_native.inc)
static s32 sCapActive;
static void cap_vtx(const Vtx *v, s32 n, s32 v0);
extern u32 gSatNatStats[6];
// Bench diagnostics: vertices interpreted per master-list display list, this frame
#define DL_STATS 48
u32 gSatDlStats[DL_STATS][3]; // display list, vertices, ticks
static s32 sDlStat = -1;
static u16 sDlStatT0;
// Orthographic projection (the sky, menus, text, the HUD): w is scaled up by 1 << ORTHO_SHIFT,
// see update_mvp(). What it draws is not depth sorted, see flush_tris().
#define ORTHO_SHIFT 4
static s32 sOrtho;
static s32 sPerspDrawn; // triangles in perspective were drawn this frame
// gDPSetScissor box in screen pixels from the center (as XVtx x, y): left, top, right, bottom
static s32 sScissor[4] = { -SCREEN_HALF_W, -SCREEN_HALF_W * 3 / 4, SCREEN_HALF_W, SCREEN_HALF_W * 3 / 4 };
#define SVTX_COUNT 26
static struct XVtx sVtx[SVTX_COUNT]; // 16 on the N64; G_TRI1 indices are bytes / 10
static u32 sGeometryMode;
static uintptr_t sTimg;  // last G_SETTIMG address (what G_LOADBLOCK pulls into TMEM)
static struct TexInfo sTexInfo = { NULL, 0, 0, 0, 0, SAT_TEX_NONE }; // the render tile
static s32 sTextureOn;
static s32 sCombineTexel = TRUE; // the color combiner reads a texture (G_SETCOMBINE)
static s32 sCombineShade = TRUE; // ... and the vertex colors (not G_CC_DECALRGBA)
static u32 sOtherModeL;           // G_SETOTHERMODE_L state: the render mode
static u32 sOtherModeH;           // G_SETOTHERMODE_H state: the cycle type (see cmd_texrect())
static u32 sXlu;                  // SAT_TEX_XLU if the render mode blends, else 0
static u32 sEnvColor, sPrimColor; // RGBA
static u32 sAlphaSrc;             // G_ACMUX_ENVIRONMENT or _PRIMITIVE if alpha is at most that, else 0
static u32 sSolid;                // and that constant alpha is 75% or more
static u32 sTintSrc;              // G_CCMUX_ENVIRONMENT or _PRIMITIVE if the combiner tints texels, else 0
static u32 sShadeSrc;             // G_CCMUX_ENVIRONMENT or _PRIMITIVE if untextured colors are scaled by it, else 0
static s32 sShadeOnlyConst;       // ...or are that constant color alone
static u32 sTint;                 // SAT_TEX_TINT if it tints them with something other than white, else 0
// ((G_TEXTURE scale + 1) >> 1) << 12: 0xFFFF is 1.0 (rounded down, 992 / 32 texels came out 30)
static s32 sTexScaleS = 0x8000 << 12, sTexScaleT = 0x8000 << 12;
// Lights from gsSPSetLights1: L0 = diffuse color + direction, L1 = ambient color.
// The diffuse color is kept * 516, so that (k * d) >> 16 is color * d / 127.
// (Each light's color and model-space direction are rows of one array: light_vtx() walks them.)
#define MAX_LIGHTS 3
static u32 sLightKAll[MAX_LIGHTS][3] = { { 255 * 516, 255 * 516, 255 * 516 } };
#define sLightK sLightKAll[0]
static u8 sAmbientCol[3] = { 128, 128, 128 };
static s32 sLightDir[3] = { 0x28, 0x28, 0x28 }; // view space, as the game gives it
static s32 sLightModelAll[MAX_LIGHTS][3];
#define sLightModel sLightModelAll[0] // in model space, length 127 (update_light())
// More directional lights than SM64's one (gSPNumLights: Goddard's Mario head has them): the
// second and third, as the first above. The ambient one follows the last (G_MV_L0 + 2n).
static s32 sNumLights = 1;
#define sLightKx (sLightKAll + 1)
#define sLightModelX (sLightModelAll + 1)
static s32 sLightDirX[MAX_LIGHTS - 1][3];
static Light_t sLightRaw[8]; // what G_MOVEMEM loaded into each slot
static s32 sLightDirty = TRUE;

// x and y of an XVtx or a TileCorner as one word, in SatPoly.xy's layout
#define XY(v) (*(const s32 *) &(v)->x)
// SatPoly fields written in pairs, as one word each: sPolys is in LWRAM, where every store is slow
#define SHADE_PAIR(p, k) (*(u32 *) &(p)->shade[k])
#define DEPTH_COLOR(p) (*(u32 *) &(p)->depth)
#define TEX_SIZE(p) (*(u32 *) &(p)->tw)

// ---- SH-2 arithmetic ----

// On-chip divider (DIVU). GCC never uses it, so it is free for us; reading the quotient
// stalls until the 39-cycle division is done.
#define DIVU_DVSR (*(volatile s32 *) 0xFFFFFF00)
#define DIVU_DVDNT (*(volatile s32 *) 0xFFFFFF04)
#define DIVU_DVDNTH (*(volatile s32 *) 0xFFFFFF10)
#define DIVU_DVDNTL (*(volatile s32 *) 0xFFFFFF14)

// 32 / 32 signed
static inline s32 hw_div(s32 dividend, s32 divisor) {
    DIVU_DVSR = divisor;
    DIVU_DVDNT = dividend;
    return DIVU_DVDNT;
}

// (hi:lo) / divisor, 64 / 32 signed. The quotient saturates if it does not fit in 32 bits.
static inline s32 hw_div64(s32 hi, u32 lo, s32 divisor) {
    DIVU_DVSR = divisor;
    DIVU_DVDNTH = hi;
    DIVU_DVDNTL = lo;
    return DIVU_DVDNTL;
}

// High word of the signed 64-bit product: a single dmuls.l
static inline s32 mulhi(s32 a, s32 b) {
    return (s32) (((s64) a * b) >> 32);
}

// (a * u + b * v) >> 24 with a 64-bit intermediate
static inline s32 muladd24(s32 a, s32 u, s32 b, s32 v) {
    const s64 sum = (s64) a * u + (s64) b * v;

    return (s32) (((u32) (sum >> 32) << 8) | ((u32) sum >> 24));
}

static inline s32 iabs(s32 a) {
    return a < 0 ? -a : a;
}


// ---- Matrices ----

static void mtx_decode(const Mtx *m, XMat4 out) {
    const s16 *ip = (const s16 *) m;
    const u16 *fp = (const u16 *) m + 16;
    s32 i;

    for (i = 0; i < 16; i++) {
        out[i >> 2][i & 3] = ((s32) ip[i] << 16) | fp[i];
    }
}

// out = a * b (16.16); out may alias neither input
static void mtx_mul(XMat4 a, XMat4 b, XMat4 out) {
    s32 i, j;

    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            const s64 sum = (s64) a[i][0] * b[0][j] + (s64) a[i][1] * b[1][j] + (s64) a[i][2] * b[2][j]
                            + (s64) a[i][3] * b[3][j];
            out[i][j] = (s32) (((u32) (sum >> 32) << 16) | ((u32) sum >> 16));
        }
    }
}


static void update_mvp_xf(void);

// Compromise for frame rate: characters' small clamped textures (eyes, cap emblem, buttons) are
// drawn flat when the triangle covers at most SAT_FACE_PX pixels each way on screen, too few to
// show the texture's detail. Textured, each triangle was clipped against the texture's edges
// into several polygons. (A depth threshold lost the eyes in normal camera shots.)
#ifndef SAT_FACE_PX
#define SAT_FACE_PX 4
#endif

static void update_mvp(void) {
    update_mvp_xf();
}

static void update_mvp_xf(void) {
    static const u8 sColumn[3] = { 0, 1, 3 }; // clip x, y, w
    const s32 *mv = &sMvStack[sMvTop][0][0];
    s32 r, i, k;

    // Orthographic (w does not depend on z): w is 1, in front of the near plane. Scaling x, y and
    // w alike keeps the screen positions and moves it behind.
    sOrtho = sProj[2][3] == 0 && sProj[3][3] != 0;
    sTexInfo.ortho = sOrtho;
    if (sOrtho) {
        for (r = 0; r < 3; r++) {
            const s32 j = sColumn[r];

            for (i = 0; i < 4; i++) {
                const s64 sum = (s64) mv[i * 4] * sProj[0][j] + (s64) mv[i * 4 + 1] * sProj[1][j]
                                + (s64) mv[i * 4 + 2] * sProj[2][j] + (s64) mv[i * 4 + 3] * sProj[3][j];

                sXf[r][(i + 1) & 3] = (s32) (sum >> (16 - ORTHO_SHIFT));
            }
        }
        sMvpDirty = FALSE;
        return;
    }
    // A plain perspective (guPerspective: clip x, y and w each from one entry) in 12 products
    if (sProj[1][0] == 0 && sProj[2][0] == 0 && sProj[3][0] == 0 && sProj[0][1] == 0 && sProj[2][1] == 0
        && sProj[3][1] == 0 && sProj[0][3] == 0 && sProj[1][3] == 0 && sProj[3][3] == 0) {
        const s32 p0 = sProj[0][0], p1 = sProj[1][1], p3 = sProj[2][3];

        for (i = 0; i < 4; i++) {
            const s64 x = (s64) mv[i * 4] * p0, y = (s64) mv[i * 4 + 1] * p1, w = (s64) mv[i * 4 + 2] * p3;

            sXf[0][(i + 1) & 3] = (s32) (((u32) (x >> 32) << 16) | ((u32) x >> 16));
            sXf[1][(i + 1) & 3] = (s32) (((u32) (y >> 32) << 16) | ((u32) y >> 16));
            sXf[2][(i + 1) & 3] = (s32) (((u32) (w >> 32) << 16) | ((u32) w >> 16));
        }
        sMvpDirty = FALSE;
        return;
    }
    for (r = 0; r < 3; r++) {
        const s32 j = sColumn[r];

        for (i = 0; i < 4; i++) {
            s64 sum = 0;

            // Projection matrices are mostly zeros (perspective: 5 entries, ortho: 6)
            for (k = 0; k < 4; k++) {
                const s32 p = sProj[k][j];

                if (p != 0) {
                    sum += (s64) mv[i * 4 + k] * p;
                }
            }
            // Row 3 is the translation, which goes first
            sXf[r][(i + 1) & 3] = (s32) (((u32) (sum >> 32) << 16) | ((u32) sum >> 16));
        }
    }
    sMvpDirty = FALSE;
}

static void cmd_mtx(u32 params, const Mtx *m) {
    XMat4 loaded, tmp;

    sMvpDirty = sLightDirty = TRUE;
    if (params & 0x01) { // G_MTX_PROJECTION
        if (params & 0x02) {
            mtx_decode(m, sProj);
        } else {
            mtx_decode(m, loaded);
            mtx_mul(loaded, sProj, tmp);
            bcopy(tmp, sProj, sizeof(XMat4));
        }
        return;
    }
    if (params & 0x02) { // G_MTX_LOAD
        if ((params & 0x04) && sMvTop < MAX_MTX_DEPTH - 1) { // G_MTX_PUSH
            sMvTop++;
        }
        mtx_decode(m, sMvStack[sMvTop]);
        return;
    }
    mtx_decode(m, loaded);
    if ((params & 0x04) && sMvTop < MAX_MTX_DEPTH - 1) {
        mtx_mul(loaded, sMvStack[sMvTop], sMvStack[sMvTop + 1]);
        sMvTop++;
    } else {
        mtx_mul(loaded, sMvStack[sMvTop], tmp);
        bcopy(tmp, sMvStack[sMvTop], sizeof(XMat4));
    }
}

// ---- Vertices ----

// Clip-space outcodes: near plane plus a guard band around the screen (GUARD times the
// half-screen size), so nothing handed to the VDP1 is huge or behind the camera.
#define GUARD 4 // at MAX_COORD across (4 half widths): fewer big triangles near the camera need clipping
#define OUT_NEAR 0x01
#define OUT_RIGHT 0x02
#define OUT_LEFT 0x04
#define OUT_TOP 0x08
#define OUT_BOTTOM 0x10

// One column of the transform: 64-bit accumulate of translation + x*m0 + y*m1 + z*m2, >> 8.
// mac.l multiplies straight from memory into MACH:MACL, which GCC cannot generate.
#define XFORM_COLUMN(dst)                 \
    "mov.l @%[m]+, " dst "\n\t"           \
    "lds " dst ", macl\n\t"               \
    "shll " dst "\n\t"                    \
    "subc %[tmp], %[tmp]\n\t"             \
    "lds %[tmp], mach\n\t"                \
    "mac.l @%[v]+, @%[m]+\n\t"            \
    "mac.l @%[v]+, @%[m]+\n\t"            \
    "mac.l @%[v]+, @%[m]+\n\t"            \
    "add #-12, %[v]\n\t"                  \
    "sts mach, %[tmp]\n\t"                \
    "sts macl, " dst "\n\t"               \
    "shlr8 " dst "\n\t"                   \
    "shll16 %[tmp]\n\t"                   \
    "shll8 %[tmp]\n\t"                    \
    "or %[tmp], " dst "\n\t"

// Screen position from clip coordinates, given inv = (SCREEN_HALF_W << 32) / cw
#define SCREEN_X(cx, inv) mulhi(cx, inv)
#define SCREEN_Y(cy, inv) (-mulhi(cy, (s32) ((u32) ((inv) * 3) >> 2)))

static u32 isqrt(u32 x) {
    u32 r = 0, bit = 1u << 30;

    while (bit > x) {
        bit >>= 2;
    }
    while (bit != 0) {
        if (x >= r + bit) {
            x -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

// Like the RSP, light in model space: the light direction (view space: SM64's light comes from
// the camera's upper right) goes through the transposed modelview rotation, (M L)_i =
// sum_j M[i][j] L_j, and is normalized, here to length 127 so that n . L >> 7 (normals have
// length 127) is 127 cos. Unnormalized, SM64's (40, 40, 40) lit at 54% at most.
static void model_light(const s32 *dir, s32 *out) {
    const s32(*m)[4] = sMvStack[sMvTop];
    s32 l[3], k, big;
    u32 len;

    for (k = 0; k < 3; k++) {
        const s64 sum = (s64) m[k][0] * dir[0] + (s64) m[k][1] * dir[1] + (s64) m[k][2] * dir[2];

        l[k] = (s32) (sum >> 8);
    }
    big = iabs(l[0]) | iabs(l[1]) | iabs(l[2]);
    while (big >= 1 << 15) {
        l[0] >>= 1;
        l[1] >>= 1;
        l[2] >>= 1;
        big >>= 1;
    }
    len = isqrt((u32) (l[0] * l[0]) + (u32) (l[1] * l[1]) + (u32) (l[2] * l[2]));
    for (k = 0; k < 3; k++) {
        out[k] = len != 0 ? hw_div(l[k] * 127, (s32) len) : 0;
    }
}

static s32 sLightsModelled = 1; // how many lights update_light() last put in model space

static void update_light(void) {
    s32 i;

    sLightsModelled = sNumLights;
    model_light(sLightDir, sLightModel);
    for (i = 1; i < sNumLights; i++) {
        model_light(sLightDirX[i - 1], sLightModelX[i - 1]);
    }
    sLightDirty = FALSE;
}

// The lights as the slots and gSPNumLights have them: directional ones from slot 0, the
// ambient one after them
static void set_lights(void) {
    const Light_t *a = &sLightRaw[sNumLights];
    s32 i, k, moved = FALSE;

    // Only a new direction needs the lights in model space again (update_light()): materials
    // (Goddard sets lights for each one) mostly change colors
    for (k = 0; k < 3; k++) {
        sLightK[k] = sLightRaw[0].col[k] * 516;
        moved |= sLightDir[k] != sLightRaw[0].dir[k];
        sLightDir[k] = sLightRaw[0].dir[k];
        sAmbientCol[k] = a->col[k];
    }
    for (i = 1; i < sNumLights; i++) {
        for (k = 0; k < 3; k++) {
            sLightKx[i - 1][k] = sLightRaw[i].col[k] * 516;
            moved |= sLightDirX[i - 1][k] != sLightRaw[i].dir[k];
            sLightDirX[i - 1][k] = sLightRaw[i].dir[k];
        }
    }
    if (moved || sNumLights != sLightsModelled) {
        sLightDirty = TRUE;
    }
}

// The diffuse lights on a model-space normal (the light is in model space too, update_light()),
// plus the ambient one, as 0x00RRGGBB. A leaf out of line: inside the vertex loop its values
// spilled to the stack, and every store costs a bus write (the SH-2's cache writes through).
static __attribute__((noinline)) u32 light_vtx(const s8 *nrm) {
    const s32 nx = nrm[0], ny = nrm[1], nz = nrm[2];
    const s32 *l = sLightModelAll[0];
    const s32 *const end = sLightModelAll[sNumLights];
    const u32 *k = sLightKAll[0];
    u32 r = sAmbientCol[0], g = sAmbientCol[1], b = sAmbientCol[2];

    do {
        s32 d = nx * l[0] + ny * l[1] + nz * l[2];

        if (d > 0) {
            d = (u32) (d << 1) >> 8; // d >> 7
            if (d > 127) {
                d = 127;
            }
            r += (k[0] * d) >> 16;
            g += (k[1] * d) >> 16;
            b += (k[2] * d) >> 16;
        }
        l += 3;
        k += 3;
    } while (l != end);
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return (r << 16) | (g << 8) | b;
}

// One vertex: clip coordinates, outcode, screen position, texture coordinates and color.
// Inlined into the loops that call it, and stores whole words: out, r, g, b as one, x and y as
// another (every store is a bus write).
_Static_assert(__builtin_offsetof(struct XVtx, x) == 20 && __builtin_offsetof(struct XVtx, out) == 24 && sizeof(struct XVtx) == 28, "XVtx words");
static inline __attribute__((always_inline)) void xform_vtx(const Vtx *v, struct XVtx *dst, u32 lit, s32 scaleS, s32 scaleT) {
    const Vtx_t *src = &v->v;
    const s32 *m = sXf[0];
    s32 pos[3];
    const s32 *pv = pos;
    s32 cx, cy, cw, tmp, lim;
    u32 out = 0, rgb;

    pos[0] = src->ob[0];
    pos[1] = src->ob[1];
    pos[2] = src->ob[2];
    __asm__(XFORM_COLUMN("%[cx]") XFORM_COLUMN("%[cy]") XFORM_COLUMN("%[cw]")
            : [cx] "=&r"(cx), [cy] "=&r"(cy), [cw] "=&r"(cw), [tmp] "=&r"(tmp), [m] "+r"(m), [v] "+r"(pv)
            : "m"(pos), "m"(sXf)
            : "mach", "macl", "t");
    dst->cx = cx;
    dst->cy = cy;
    dst->cw = cw;
    lim = GUARD * cw;
    if (cw < NEAR_CW) out |= OUT_NEAR;
    if (cx > lim) out |= OUT_RIGHT;
    if (cx < -lim) out |= OUT_LEFT;
    if (cy > lim) out |= OUT_TOP;
    if (cy < -lim) out |= OUT_BOTTOM;
    if (out == 0) {
        // Perspective: start 1/w on the divider now, it runs while the rest is computed
        DIVU_DVSR = cw;
        DIVU_DVDNTH = SCREEN_HALF_W;
        DIVU_DVDNTL = 0;
    } else if (out & OUT_NEAR) {
        sNearRejects++;
    } else {
        sCoordRejects++;
    }
    // tc is s10.5; the scale is 0.16 -> texels
    dst->s = mulhi(src->tc[0], scaleS);
    dst->t = mulhi(src->tc[1], scaleT);
    if (lit) {
        rgb = light_vtx(((const Vtx_tn *) src)->n); // cn holds a model-space normal
    } else {
        rgb = ((u32) src->cn[0] << 16) | ((u32) src->cn[1] << 8) | src->cn[2];
    }
    *(u32 *) &dst->out = (out << 24) | rgb;
    if (out == 0) {
        const s32 inv = DIVU_DVDNTL;

        *(u32 *) &dst->x = ((u32) SCREEN_X(cx, inv) << 16) | (u16) SCREEN_Y(cy, inv);
    }
}

// ---- Vertex batch culling ----
// Static vertex arrays (in the cart) get a bounding sphere, cached by address. A batch whose
// sphere lies wholly beyond one side of the screen (or behind the near plane) is not
// transformed: its slots remember the side (sCullPlane) and their source. A triangle with all
// three corners beyond the same side is dropped; one that needs such a vertex otherwise
// transforms it then (cull_finish()), with the same state: anything that changes the transform
// finishes the pending ones first (cull_flush()).
#ifndef SAT_VTXCULL
#define SAT_VTXCULL 0
#endif
#define BOUND_CACHE_SIZE 1024
#define OUT_CULLED 0x20 // in XVtx.out: not transformed yet, see sCullPlane
struct BoundEntry {
    const Vtx *v;
    s16 c[3];
    u16 h[3]; // half extents
    u8 n;
};
static struct BoundEntry sBounds[SAT_VTXCULL ? BOUND_CACHE_SIZE : 1] SAT_LWRAM;
static u8 sCullPlane[26];
static const Vtx *sCullSrc[26];
static s32 sCullPending;
u32 gSatCullStats[2]; // batches culled, vertices skipped (this frame)

#define CART_START 0x02400000u
#define CART_END 0x02800000u

static const struct BoundEntry *bound_get(const Vtx *v, s32 n) {
    const uintptr_t a = (uintptr_t) v;
    struct BoundEntry *e = &sBounds[((a >> 4) ^ (a >> 14)) & ((SAT_VTXCULL ? BOUND_CACHE_SIZE : 1) - 1)];
    s32 lo[3], hi[3], k, j;

    if (e->v == v && e->n == n) {
        return e;
    }
    for (j = 0; j < 3; j++) {
        lo[j] = hi[j] = v[0].v.ob[j];
    }
    for (k = 1; k < n; k++) {
        for (j = 0; j < 3; j++) {
            const s32 c = v[k].v.ob[j];

            lo[j] = c < lo[j] ? c : lo[j];
            hi[j] = c > hi[j] ? c : hi[j];
        }
    }
    for (j = 0; j < 3; j++) {
        e->c[j] = (s16) ((lo[j] + hi[j]) >> 1);
        e->h[j] = (u16) (((u32) (hi[j] - lo[j]) >> 1) + 1);
    }
    e->v = v;
    e->n = (u8) n;
    return e;
}

static inline s32 iabs32(s32 a) {
    return a < 0 ? -a : a;
}

// How far a box of half extents h reaches along a row of the transform (clip units, >> 8 as the
// transform): the box's support, exact
static inline s32 box_reach(const u16 *h, s32 m1, s32 m2, s32 m3) {
    return (s32) (((s64) h[0] * iabs32(m1) + (s64) h[1] * iabs32(m2) + (s64) h[2] * iabs32(m3)) >> 8);
}

// 1..5: the side of the screen the whole box lies beyond (right, left, top, bottom, behind)
static s32 bound_side(const struct BoundEntry *e) {
    s32 pos[3], cx, cy, cw, tmp;
    const s32 *m = sXf[0];
    const s32 *pv = pos;
    const s32(*x)[4] = (const s32(*)[4]) sXf;

    pos[0] = e->c[0];
    pos[1] = e->c[1];
    pos[2] = e->c[2];
    __asm__(XFORM_COLUMN("%[cx]") XFORM_COLUMN("%[cy]") XFORM_COLUMN("%[cw]")
            : [cx] "=&r"(cx), [cy] "=&r"(cy), [cw] "=&r"(cw), [tmp] "=&r"(tmp), [m] "+r"(m), [v] "+r"(pv)
            : "m"(pos), "m"(sXf)
            : "mach", "macl", "t");
    if (cw + box_reach(e->h, x[2][1], x[2][2], x[2][3]) < NEAR_CW) return 5;
    if (cx - cw > box_reach(e->h, x[0][1] - x[2][1], x[0][2] - x[2][2], x[0][3] - x[2][3])) return 1;
    if (-cx - cw > box_reach(e->h, x[0][1] + x[2][1], x[0][2] + x[2][2], x[0][3] + x[2][3])) return 2;
    if (cy - cw > box_reach(e->h, x[1][1] - x[2][1], x[1][2] - x[2][2], x[1][3] - x[2][3])) return 3;
    if (-cy - cw > box_reach(e->h, x[1][1] + x[2][1], x[1][2] + x[2][2], x[1][3] + x[2][3])) return 4;
    return 0;
}

// ---- Cart vertices, copied to HWRAM ----
// The cart reads at 2.5 times the HWRAM's cost, and every vertex loaded from it was a cache
// miss or two (about a tenth of the slave SH-2 at the castle grounds: Mario's limbs, objects).
// Static vertex arrays in the cart (actors, the level bank) are copied into this HWRAM pool
// the first time they are loaded, and read from the copy after that. The pool fills and stays;
// it starts over when the cart's data changes (a level bank comes in, the title screen leaves:
// gSatNativeReset) and when much of what is loaded is not in it (another part of a level).
// Not while the title screen runs: Goddard's heap is in the cart then, its vertices change.
#ifndef SAT_VTXCACHE
#define SAT_VTXCACHE 1
#endif
#define VC_VERTS 384  // 6 KB
#define VC_SLOTS 128  // a power of 2
#define VC_WINDOW 64  // frames between checks
struct VcEntry {
    const Vtx *src;
    u16 at, n; // in sVcPool
};
static Vtx sVcPool[SAT_VTXCACHE ? VC_VERTS : 1] __attribute__((aligned(16))); // a vertex per cache line
static struct VcEntry sVcTab[SAT_VTXCACHE ? VC_SLOTS : 1];
static u32 sVcUsed, sVcHits, sVcMisses, sVcFrames;

static void vc_flush(void) {
    bzero(sVcTab, sizeof(sVcTab));
    sVcUsed = 0;
}

// Once a frame: start over if a fair share of the cart vertices went without a copy
static void vc_frame(void) {
    if (++sVcFrames >= VC_WINDOW) {
        if (sVcMisses > sVcHits / 4) {
            vc_flush();
        }
        sVcFrames = sVcHits = sVcMisses = 0;
    }
}

// v[0..n) from the cart: the copy, made now if it fits
static const Vtx *vc_get(const Vtx *v, s32 n) {
    const uintptr_t a = (uintptr_t) v;
    struct VcEntry *e = &sVcTab[((a >> 4) ^ (a >> 11)) & (VC_SLOTS - 1)];

    if (e->src == v && e->n >= n) {
        sVcHits += n;
        return &sVcPool[e->at];
    }
    if (e->src == NULL && sVcUsed + n <= VC_VERTS) {
        const u32 *src = (const u32 *) v;
        u32 *dst = (u32 *) &sVcPool[sVcUsed];
        s32 k;

        for (k = 0; k < n * 4; k += 4) {
            dst[k] = src[k];
            dst[k + 1] = src[k + 1];
            dst[k + 2] = src[k + 2];
            dst[k + 3] = src[k + 3];
        }
        e->src = v;
        e->at = sVcUsed;
        e->n = n;
        sVcUsed += n;
        sVcHits += n;
        return (const Vtx *) dst;
    }
    sVcMisses += n;
    return v;
}

static void cmd_vtx(const Vtx *v, s32 n, s32 v0) {
    struct XVtx *dst = &sVtx[v0];
    const u32 lit = sGeometryMode & G_LIGHTING;
    const s32 scaleS = sTexScaleS, scaleT = sTexScaleT;
    s32 k;

    if (n > 16 - v0) {
        n = 16 - v0;
    }
    if (n <= 0) {
        return;
    }
#if SAT_LOWTEX
    if (sCapActive) {
        cap_vtx(v, n, v0);
    }
#endif
    if (sMvpDirty) {
        update_mvp();
    }
    if (lit && sLightDirty) {
        update_light();
    }
    // Static data only: the bounds are cached by address. Goddard's heap is in the cart while the
    // title runs, its vertices change every frame, and stale bounds dropped Mario's eyes.
    if (SAT_VTXCULL && !sOrtho && n >= 3 && !gSatNativeOff && (uintptr_t) v >= CART_START && (uintptr_t) v < CART_END) {
        const s32 side = bound_side(bound_get(v, n));

        if (side != 0) {
            for (k = 0; k < n; k++) {
                sCullPlane[v0 + k] = side;
                sCullSrc[v0 + k] = v + k;
                dst[k].out = OUT_CULLED;
            }
            sCullPending = TRUE;
            gSatCullStats[0]++;
            gSatCullStats[1] += n;
            return;
        }
    }
    sVerts += n;
#if SAT_LOWTEX
    gSatNatStats[2] += n;
#if SAT_INSTR
    if (sDlStat >= 0) {
        gSatDlStats[sDlStat][1] += n;
    }
#endif
#endif
#if SAT_VTXCACHE
    if ((uintptr_t) v - CART_START < CART_END - CART_START && !gSatNativeOff) {
        v = vc_get(v, n);
    }
#endif
    for (k = 0; k < n; k++) {
        sCullPlane[v0 + k] = 0;
        xform_vtx(v + k, dst + k, lit, scaleS, scaleT);
    }
}

// Transforms a vertex its batch culling left out
static void cull_finish(s32 slot) {
    sVerts++;
    xform_vtx(sCullSrc[slot], &sVtx[slot], sGeometryMode & G_LIGHTING, sTexScaleS, sTexScaleT);
    sCullPlane[slot] = 0;
}

// Before the transform state changes: every vertex left out, transformed
static void cull_flush(void) {
    s32 k;

    if (!sCullPending) {
        return;
    }
    for (k = 0; k < 16; k++) {
        if (sCullPlane[k] != 0) {
            cull_finish(k);
        }
    }
    sCullPending = FALSE;
}

// A triangle of slots a, b, c: TRUE if it lies beyond one side with its batches (drop it);
// otherwise its corners are all transformed
static inline s32 cull_tri(s32 a, s32 b, s32 c) {
    const u32 pa = sCullPlane[a], pb = sCullPlane[b], pc = sCullPlane[c];

    if ((pa | pb | pc) == 0) {
        return FALSE;
    }
    if (pa != 0 && pa == pb && pa == pc) {
        return TRUE;
    }
    if (pa != 0) cull_finish(a);
    if (pb != 0) cull_finish(b);
    if (pc != 0) cull_finish(c);
    return FALSE;
}

// Clip coordinates to screen. cw must be near NEAR_CW or more for the quotient to fit.
static inline void project(s32 cx, s32 cy, s32 cw, s32 *sx, s32 *sy) {
    const s32 inv = hw_div64(SCREEN_HALF_W, 0, cw);

    *sx = SCREEN_X(cx, inv);
    *sy = SCREEN_Y(cy, inv);
}

// ---- Triangles ----

// N64 multiplies texels by the vertex color; the VDP1 can only add a -16..+15 offset per
// channel, so map the color to a darkening offset (255 -> 16 = unchanged, 0 -> 0 = -16).
static u8 sShadeLut[256]; // c * 16 / 255, filled on first use

static u16 shade_entry(s32 r, s32 g, s32 b) {
    r = r < 0 ? 0 : (r > 255 ? 255 : r);
    g = g < 0 ? 0 : (g > 255 ? 255 : g);
    b = b < 0 ? 0 : (b > 255 ? 255 : b);
    return 0x8000 | (sShadeLut[b] << 10) | (sShadeLut[g] << 5) | sShadeLut[r];
}

// floor(a / size) for a texel coordinate
static s32 tile_index(s32 a, s32 size, s32 recip) {
    if (recip != 0) {
        return mulhi(a << 1, recip);
    }
    return a >= 0 ? hw_div(a, size) : -hw_div(-a + size - 1, size);
}

static s32 tile_recip(s32 size) {
    if (size < 2 || (size & (size - 1)) != 0) {
        return 0;
    }
    return hw_div(1 << 30, size) << 1;
}

// ---- Repeated textures ----
// A tile is a VDP1 sprite of the whole texture. On big repeating surfaces (the castle walls) the
// sprite can hold the texture repeated 2 x 2 instead: a quarter of the polygons, and the VDP1
// list (SAT_MAX_POLYS) ran out of them at the castle front, losing the tower. It takes 4 times
// the VRAM, once per texture.
#define REPEAT_MIN_CELLS 6       // tiles of the plain texture a triangle must span
#define REPEAT_MAX_TEXELS 1024   // up to 32 x 32 texels (8 KB repeated)

// The texture as the triangle uses it, given its repeat ti
static void tex_base(const struct TexInfo *ti, struct TexInfo *out) {
    *out = *ti;
    if (ti->rep) {
        out->w >>= 1;
        out->h >>= 1;
        out->recip_s = tile_recip(out->w);
        out->recip_t = tile_recip(out->h);
        out->rep = 0;
    }
}

// ti repeated 2 x 2, if it can be
static s32 tex_repeat(const struct TexInfo *ti, struct TexInfo *out) {
    if (ti->clamp || ti->rep || ti->w * ti->h > REPEAT_MAX_TEXELS || ti->w * 2 > 248 || ti->h * 2 > 255) {
        return FALSE;
    }
    *out = *ti;
    out->w <<= 1;
    out->h <<= 1;
    out->recip_s = tile_recip(out->w);
    out->recip_t = tile_recip(out->h);
    out->rep = 1;
    return TRUE;
}

// ---- Simple polygons ----
// The VDP1 maps a whole texture onto a quad, so a triangle that uses only part of a texture
// cannot be textured right. Those are drawn untextured instead, Gouraud-shaded with the
// texture's colors under their corners (times the vertex colors): a simpler texture, but
// no stretched spikes. Untextured triangles go the same way with just their vertex colors.

#define AVG_CACHE_SIZE 512 // a frame binds ~200 textures: fewer entries kept evicting each other

struct AvgEntry {
    const void *tex;
    u32 rgb; // 0xFFFFFFFF: all transparent
    u8 fmt;
};

// One per SH-2 (both draw simple polygons)
struct AvgCache {
    struct AvgEntry e[AVG_CACHE_SIZE];
};

static struct AvgCache sAvgCache[2] SAT_LWRAM;

// Texel (s, t), clamped or wrapped as the tile says, as 0xRRGGBB; FALSE if it is transparent
static s32 tex_sample(const struct TexInfo *ti, s32 s, s32 t, u32 *rgb) {
    const u8 *src = (const u8 *) ti->tex;
    u32 i, r, g, b;

    if (ti->clamp & CLAMP_S) {
        s = s < 0 ? 0 : (s >= ti->w ? ti->w - 1 : s);
    }
    if (ti->clamp & CLAMP_T) {
        t = t < 0 ? 0 : (t >= ti->h ? ti->h - 1 : t);
    }
    s -= tile_index(s, ti->w, ti->recip_s) * ti->w;
    t -= tile_index(t, ti->h, ti->recip_t) * ti->h;
    i = (u32) t * ti->w + s;
    switch (ti->fmt & SAT_TEX_FMT) {
        case SAT_TEX_RGBA16: {
            const u32 p = (src[i * 2] << 8) | src[i * 2 + 1];
            if (!(p & 1)) {
                return FALSE;
            }
            r = (p >> 11) << 3;
            g = ((p >> 6) & 31) << 3;
            b = ((p >> 1) & 31) << 3;
            break;
        }
        case SAT_TEX_RGBA32:
            src += i * 4;
            if (src[3] < 0x80) {
                return FALSE;
            }
            r = src[0];
            g = src[1];
            b = src[2];
            break;
        case SAT_TEX_IA16:
            if (src[i * 2 + 1] < 0x80) {
                return FALSE;
            }
            r = g = b = src[i * 2];
            break;
        case SAT_TEX_IA8:
            if ((src[i] & 0x0F) < 8) {
                return FALSE;
            }
            r = g = b = (src[i] & 0xF0) | 8;
            break;
        case SAT_TEX_IA4: {
            const u32 p = (i & 1) ? (src[i >> 1] & 0x0F) : (src[i >> 1] >> 4);
            if (!(p & 1)) {
                return FALSE;
            }
            r = g = b = (p << 4) | 0x10;
            break;
        }
        case SAT_TEX_I8:
            r = g = b = src[i];
            break;
        case SAT_TEX_I4: {
            const u32 p = (i & 1) ? (src[i >> 1] & 0x0F) : (src[i >> 1] >> 4);
            r = g = b = (p << 4) | p;
            break;
        }
        default:
            r = g = b = 255; // a format we do not decode: vertex colors only
            break;
    }
    *rgb = (r << 16) | (g << 8) | b;
    return TRUE;
}

// c * v / 255 for 8-bit channels
#define MODULATE(c, v) (((u32) (c) * (v) * 257) >> 16)

// Average color of a whole texture as 0xRRGGBB (from every fourth texel each way), cached:
// a one-texel mipmap for triangles far away. FALSE if the texture is all transparent.
static s32 tex_average(struct AvgCache *cache, const struct TexInfo *ti, u32 *rgb) {
    const uintptr_t a = (uintptr_t) ti->tex;
    struct AvgEntry *e = &cache->e[((a >> 3) ^ (a >> 12)) & (AVG_CACHE_SIZE - 1)];
    const s32 step_t = ti->h >= 8 ? 4 : 1;
    u32 r = 0, g = 0, b = 0, n = 0, c;
    s32 s, t;

    if (e->tex == ti->tex && e->fmt == ti->fmt) {
        *rgb = e->rgb;
        return e->rgb != 0xFFFFFFFF;
    }
    for (t = 0; t < ti->h; t += step_t) {
        for (s = 0; s < ti->w; s += 4) {
            if (tex_sample(ti, s, t, &c)) {
                r += c >> 16;
                g += (c >> 8) & 0xFF;
                b += c & 0xFF;
                n++;
            }
        }
    }
    e->tex = ti->tex;
    e->fmt = ti->fmt;
    e->rgb = n == 0 ? 0xFFFFFFFF : ((u32) hw_div(r, n) << 16) | ((u32) hw_div(g, n) << 8) | (u32) hw_div(b, n);
    *rgb = e->rgb;
    return n != 0;
}

// Untextured Gouraud polygon: ti NULL for vertex colors only; far: the texture's average
// instead of samples. FALSE if there is nothing to draw (all transparent).
// Set by draw_clamped() for faces (keep_face_texture()): the texture's color as the base and the
// vertex colors as Gouraud offsets (shade_entry()), the way the textured part next to it is
// shaded. Multiplied instead, the skin around Peach's eyes was grayer in the shade than the
// eyes' own skin texels, which VDP1 darkens by subtracting.
static s32 sShadeAdditive;

static s32 simple_poly(struct AvgCache *cache, const struct TexInfo *ti, s32 far, const struct XVtx *v0,
                       const struct XVtx *v1, const struct XVtx *v2, struct SatPoly *p) {
    const struct XVtx *v[3];
    const u32 xlu = ti != NULL ? ti->fmt & SAT_TEX_XLU : sXlu;
    u32 rgb[3], opaque = 0, k, base;
    s32 avg[3] = { 0, 0, 0 }, cs = 0, ct = 0;

    v[0] = v0;
    v[1] = v1;
    v[2] = v2;
    if (ti != NULL && (ti->w == 0 || ti->h == 0)) {
        ti = NULL; // no texture to sample
    }
    if (ti != NULL && far) {
        u32 c;

        if (!tex_average(cache, ti, &c)) {
            return FALSE;
        }
        for (k = 0; k < 3; k++) {
            rgb[k] = (MODULATE(c >> 16, v[k]->r) << 16) | (MODULATE((c >> 8) & 0xFF, v[k]->g) << 8)
                     | MODULATE(c & 0xFF, v[k]->b);
        }
        opaque = 3;
        ti = NULL; // no samples below
    } else if (ti != NULL) {
        // Centroid in texels
        cs = hw_div(v0->s + v1->s + v2->s, 3);
        ct = hw_div(v0->t + v1->t + v2->t, 3);
    }
    for (k = 0; k < 3 && opaque < 3; k++) {
        u32 c = 0xFFFFFF;

        if (ti != NULL) {
            // A quarter of the way from the vertex to the centroid: inside the part of the
            // texture the triangle shows, away from wrapping edges
            if (!tex_sample(ti, (v[k]->s * 3 + cs) >> 2, (v[k]->t * 3 + ct) >> 2, &c)) {
                rgb[k] = 0xFFFFFFFF;
                continue;
            }
        }
        rgb[k] = sShadeAdditive ? c & 0xFFFFFF
                                : (MODULATE(c >> 16, v[k]->r) << 16) | (MODULATE((c >> 8) & 0xFF, v[k]->g) << 8)
                                      | MODULATE(c & 0xFF, v[k]->b);
        opaque++;
    }
    if (opaque == 0) {
        return FALSE;
    }
    // A transparent sample takes an opaque neighbour's color
    for (k = 0; k < 3; k++) {
        if (rgb[k] == 0xFFFFFFFF) {
            rgb[k] = rgb[0] != 0xFFFFFFFF ? rgb[0] : (rgb[1] != 0xFFFFFFFF ? rgb[1] : rgb[2]);
        }
        avg[0] += rgb[k] >> 16;
        avg[1] += (rgb[k] >> 8) & 0xFF;
        avg[2] += rgb[k] & 0xFF;
    }
    // Base color: the average (x / 3 as (x * 21846) >> 16), 5 bits per channel
    for (k = 0; k < 3; k++) {
        avg[k] = (((u32) avg[k] * 21846) >> 16) >> 3;
    }
    base = 0x8000 | (avg[2] << 10) | (avg[1] << 5) | avg[0];
    // Corners: Gouraud offsets from the base, 16 = none
    for (k = 0; k < 3; k++) {
        s32 r = (s32) (rgb[k] >> 19) - avg[0] + 16, g = (s32) ((rgb[k] >> 11) & 31) - avg[1] + 16,
            b = (s32) ((rgb[k] >> 3) & 31) - avg[2] + 16;
        r = r < 0 ? 0 : (r > 31 ? 31 : r);
        g = g < 0 ? 0 : (g > 31 ? 31 : g);
        b = b < 0 ? 0 : (b > 31 ? 31 : b);
        p->shade[k] = sShadeAdditive ? shade_entry(v[k]->r, v[k]->g, v[k]->b) : 0x8000 | (b << 10) | (g << 5) | r;
    }
    p->shade[3] = p->shade[2];
    p->xy[0] = XY(v0);
    p->xy[1] = XY(v1);
    p->xy[2] = p->xy[3] = XY(v2);
    // Mean view depth: (sum / 3) >> 8 as one multiply by 2^32 / 768; or the nearest or farthest
    // vertex, as corner_depth() has it (untextured: by the current render mode)
    {
        const s32 mode = ti != NULL ? ti->depth_mode : sTexInfo.depth_mode;

        if (mode == DEPTH_NEAREST) {
            DEPTH_COLOR(p) = ((u32) (MIN(v0->cw, MIN(v1->cw, v2->cw)) >> 8) << 16) | base;
        } else if (mode == DEPTH_FARTHEST) {
            DEPTH_COLOR(p) = ((u32) (MAX(v0->cw, MAX(v1->cw, v2->cw)) >> 8) << 16) | base;
        } else {
            DEPTH_COLOR(p) = (mulhi(v0->cw + v1->cw + v2->cw, 5592405) << 16) | base;
        }
    }
    p->tex = xlu ? SAT_TEX_UNTEXTURED_XLU : NULL;
    p->tfmt = SAT_TEX_NONE | xlu;
    return TRUE;
}

// ---- Tiled textures ----
// Textures that cover a triangle (whole or repeating): one sprite per texture tile.
// The UV -> clip-space mapping is affine over the triangle, so each tile's corners are
// placed exactly (perspective included).
//
// Tiles at the triangle's edges stick out of it. Across an interior edge (the neighbouring
// triangle carries on with the same mapping, see flush_tris()) that is fine: the part outside
// lands on the neighbour, which shows the same texels, and the tile is drawn by the triangle
// that holds its center. Across any other edge (a silhouette, or a crease like the ridge of a
// roof) the tile would hang in the air, so its corners beyond that edge are pulled back onto
// it: the texture is squeezed a little there instead. A triangle that would mostly squeeze
// (it covers a small part of its tiles) is drawn by simple_poly() instead.
//
// Corners are shared between neighbouring tiles through a grid. The clip coordinates and
// color of a corner are affine in its grid position: they are set up once per triangle
// (tile_setup), and a corner costs a few multiplies and one division, for the perspective.
#define MAX_GRID 400

enum { A_CX, A_CY, A_CW, A_R, A_G, A_B, A_COUNT };

// Triangle edges, as bits of a mask: barycentric u = 0 is the edge v0-v2, v = 0 is v0-v1 and
// u + v = 1 is v1-v2
#define EDGE_U 1
#define EDGE_V 2
#define EDGE_UV 4
#define ALL_EDGES 7

struct TileCorner {
    s32 xy; // x << 16 | (y & 0xFFFF), as in SatPoly
    u32 sd; // shade << 16 | depth; 0: not projectable
};

// Per-triangle constants for its tile corners
struct TileTri {
    s32 f0[A_COUNT];              // attributes at v0 (colors as 8.8)
    s32 d1[A_COUNT], d2[A_COUNT]; // attribute deltas along the two edges
    // Attributes at grid corner (0, 0) and their steps per column and row
    s32 a0[A_COUNT], ai[A_COUNT], aj[A_COUNT];
    // Barycentric numerators (u = na / det, v = nb / det) at grid corner (0, 0), and steps
    s32 na0, nai, naj, nb0, nbi, nbj;
    s32 det;
    u32 boundary;                 // EDGE_* that are not interior: corners get clamped there
    s32 flat;                     // same color at the three vertices...
    u16 shade0;                   // ...and its Gouraud entry
};

// Tiling scratch state. One per SH-2: the master tiles the triangles the slave hands over
// (sm64_tile_deferred()) while the slave works on the next frame.
struct TileCtx {
    // The triangle being split. Not a local: as one, GCC re-stored some of it before every
    // tile_corner() call.
    struct TileTri tri;
    struct TileCorner grid[MAX_GRID];
    u16 stamps[MAX_GRID]; // stamp of the triangle that computed each corner
    u8 drawn[MAX_TILE_CELLS]; // see mark_cells()
    u8 clamped[MAX_GRID];     // the grid corner was pulled back onto a boundary edge
    u16 stamp;
    s32 cap; // room in the list the tiles go to
};

enum { CTX_SLAVE, CTX_MASTER };
static struct TileCtx sTileCtx[2];

// The list in HWRAM ran out: on to the LWRAM one, the polygons so far with it. Indices into
// sPolys stay valid; pointers into it do not, so callers check for room (POLY_ROOM()) before
// they take any. FALSE if even that list is full.
static __attribute__((noinline)) s32 poly_spill(s32 n) {
    if (sPolys != sPolyBuf[sPolyParity]) {
        bcopy(sPolys, sPolyBuf[sPolyParity], sPolyCount * sizeof(struct SatPoly));
        sPolys = sPolyBuf[sPolyParity];
        sPolyCap = sTileCtx[CTX_SLAVE].cap = SAT_MAX_POLYS;
    }
    return sPolyCount + n <= SAT_MAX_POLYS;
}
// Room for n more polygons
#define POLY_ROOM(n) (sPolyCount + (n) <= sPolyCap || poly_spill(n))

// Which tiles a triangle draws
struct TilePlan {
    s32 i0, j0, cols, rows; // tile grid
    u32 interior;           // EDGE_* shared with a neighbour that continues the mapping
};

// The edges a point is beyond, given its barycentric numerators
// det is positive (see numerators()). Sign bits are taken with unsigned shifts: GCC turns the
// plain comparisons into signed shifts by 30, a libgcc call on the SH-2.
static inline u32 edges_out(s32 na, s32 nb, s32 det) {
    return ((u32) na >> 31) | (((u32) nb >> 31) << 1) | (((u32) (det - na - nb) >> 31) << 2);
}

// Barycentric numerators of grid corner (0, 0) of a plan, and their steps: na = ds * e2t -
// dt * e2s, nb = e1s * dt - e1t * ds with (ds, dt) the corner in texels from v0. det > 0.
struct Numerators {
    s32 na0, nai, naj, nb0, nbi, nbj, det;
};

static s32 numerators(const struct TexInfo *ti, const struct TilePlan *pl, const struct XVtx *v0,
                      const struct XVtx *v1, const struct XVtx *v2, struct Numerators *n) {
    const s32 e1s = v1->s - v0->s, e1t = v1->t - v0->t, e2s = v2->s - v0->s, e2t = v2->t - v0->t;
    const s32 ds = pl->i0 * ti->w - v0->s, dt = pl->j0 * ti->h - v0->t;

    n->det = e1s * e2t - e2s * e1t;
    n->na0 = ds * e2t - dt * e2s;
    n->nb0 = e1s * dt - e1t * ds;
    n->nai = ti->w * e2t;
    n->naj = -ti->h * e2s;
    n->nbi = -ti->w * e1t;
    n->nbj = ti->h * e1s;
    // u = na / det and v = nb / det do not change if all are negated: make det positive, so
    // the inside tests need no sign cases
    if (n->det < 0) {
        n->det = -n->det;
        n->na0 = -n->na0;
        n->nb0 = -n->nb0;
        n->nai = -n->nai;
        n->naj = -n->naj;
        n->nbi = -n->nbi;
        n->nbj = -n->nbj;
    }
    return n->det != 0;
}

// Marks the tile cells that get drawn in drawn[] (row by row) and returns how many. A cell's
// center must be inside the triangle as far as the interior edges go (one triangle owns it),
// and the cell must reach into the triangle.
static __attribute__((noinline)) s32 mark_cells(const struct Numerators *n, s32 cols, s32 rows, u32 interior,
                                                u8 *drawn) {
    const s32 det = n->det, nai = n->nai, naj = n->naj, nbi = n->nbi, nbj = n->nbj;
    s32 i, j, count = 0;

    for (j = 0; j < rows; j++) {
        // Numerators at the cell's corner (0, 0)
        s32 na = n->na0 + j * naj, nb = n->nb0 + j * nbj;

        for (i = 0; i < cols; i++, na += nai, nb += nbi, drawn++) {
            const u32 center = edges_out(na + ((nai + naj) >> 1), nb + ((nbi + nbj) >> 1), det);

            // Usually the center decides; the corners only matter for a cell whose center is
            // beyond a boundary edge (does the triangle reach into it at all?)
            *drawn = (center & interior) == 0
                     && (center == 0
                         || (edges_out(na, nb, det) & edges_out(na + nai, nb + nbi, det)
                             & edges_out(na + nai + naj, nb + nbi + nbj, det) & edges_out(na + naj, nb + nbj, det))
                                == 0);
            count += *drawn;
        }
    }
    return count;
}

// Does the UV -> clip mapping of triangle (a, b, c), extended, put vertex p where it is? Then a
// tile hanging out of the triangle towards p lands on p's triangle with the same texels.
static s32 same_mapping(const struct XVtx *a, const struct XVtx *b, const struct XVtx *c, const struct XVtx *p) {
    const s32 e1s = b->s - a->s, e1t = b->t - a->t, e2s = c->s - a->s, e2t = c->t - a->t;
    const s32 det = e1s * e2t - e2s * e1t, ds = p->s - a->s, dt = p->t - a->t;
    const s32 na = ds * e2t - dt * e2s, nb = e1s * dt - e1t * ds;
    const s32 *const pa = &a->cx, *const pb = &b->cx, *const pc = &c->cx, *const pp = &p->cx;
    s32 k;

    if (det == 0) {
        return FALSE;
    }
    // For cx, cy and cw: det * (p - a) = na * (b - a) + nb * (c - a), within a quarter of the
    // sizes involved: gently rolling ground passes (a tile hanging onto it is hardly off), a roof
    // ridge does not
    for (k = 0; k < 3; k++) {
        const s32 d1 = pb[k] - pa[k], d2 = pc[k] - pa[k], got = pp[k] - pa[k];
        const s64 err = (s64) got * det - (s64) na * d1 - (s64) nb * d2;
        const s64 tol = (s64) (s32) ((u32) (iabs(d1) + iabs(d2) + iabs(got)) >> 2) * iabs(det);

        if (err > tol || err < -tol) {
            return FALSE;
        }
    }
    return TRUE;
}

// Twice the UV area of a triangle
static inline u32 uv_det2(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2) {
    return iabs((v1->s - v0->s) * (v2->t - v0->t) - (v2->s - v0->s) * (v1->t - v0->t));
}

// Thin in UV: twice the area under a quarter of its longest edge squared (an equilateral
// triangle has 0.87, a right isosceles one 0.5). det2: twice the UV area.
static s32 is_sliver(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2, u32 det2) {
    const s32 as = v1->s - v0->s, at = v1->t - v0->t, bs = v2->s - v1->s, bt = v2->t - v1->t;
    const s32 cs = v0->s - v2->s, ct = v0->t - v2->t;
    u32 l = (u32) (as * as + at * at), m = (u32) (bs * bs + bt * bt), k = (u32) (cs * cs + ct * ct);

    if (m > l) l = m;
    if (k > l) l = k;
    return det2 * 4 < l;
}

enum {
    PLAN_SIMPLE, // simple_poly()
    PLAN_TILES,  // tile_emit(), which still checks how well the tiles fit
    PLAN_FAR,    // tiles too small to bother: simple_poly() with the texture's average color
    PLAN_SPLIT,  // more tiles than a grid holds: split the triangle
};

// Does the edge from a to b (s or t of its ends) run along a tile line, within tol texels? Quads
// often map a texture as 0..31 of 32 texels (the clouds' mist, billboards): their tiles hang
// out by a texel, a 32nd of the quad, which beats leaving the tile out (three corners beyond
// boundary edges) for a flat polygon in the average color.
static inline s32 on_tile_line(s32 a, s32 b, s32 size, s32 recip, s32 tol) {
    const s32 line = tile_index(a + tol, size, recip) * size;

    return iabs(a - line) <= tol && iabs(b - line) <= tol;
}

// Texture rims: the tree shadows (ground quads, a 32 x 32 disc) map 0..990 of 1024, which the
// texel truncation makes 0..30: two texels short of the tile line, and they lost their tile for
// a dark triangle in the average color. Where the two texels along every edge are transparent,
// a tile may hang out by two: all it shows past the triangle is see-through. Slave only (tile_plan()).
#define RIM_BITS 8
#define RIM_CACHE_SIZE (1 << RIM_BITS)

struct RimEntry {
    const void *tex;
    u16 w, h;
    u8 fmt, clear;
};

static struct RimEntry sRims[RIM_CACHE_SIZE];

static s32 tex_rim_clear(const struct TexInfo *ti) {
    // Textures are 2 KB apart or so: a multiplicative hash spreads them
    struct RimEntry *e = &sRims[((u32) (uintptr_t) ti->tex * 2654435761u) >> (32 - RIM_BITS)];
    const u8 fmt = ti->fmt & SAT_TEX_FMT;
    u32 c;
    s32 k;

    if (e->tex == ti->tex && e->w == ti->w && e->h == ti->h && e->fmt == fmt) {
        return e->clear;
    }
    e->tex = ti->tex;
    e->w = ti->w;
    e->h = ti->h;
    e->fmt = fmt;
    e->clear = ti->w >= 8 && ti->h >= 8;
    for (k = 0; k < ti->w && e->clear; k++) {
        e->clear = !tex_sample(ti, k, 0, &c) && !tex_sample(ti, k, 1, &c) && !tex_sample(ti, k, ti->h - 2, &c)
                   && !tex_sample(ti, k, ti->h - 1, &c);
    }
    for (k = 0; k < ti->h && e->clear; k++) {
        e->clear = !tex_sample(ti, 0, k, &c) && !tex_sample(ti, 1, k, &c) && !tex_sample(ti, ti->w - 2, k, &c)
                   && !tex_sample(ti, ti->w - 1, k, &c);
    }
    return e->clear;
}

// The edges (EDGE_*) that run along tile lines: tiles may hang out of them, see on_tile_line()
static u32 tile_line_edges(const struct TexInfo *ti, const struct XVtx *v0, const struct XVtx *v1,
                           const struct XVtx *v2) {
    const s32 tol = ti->rim_clear ? 2 : 1;

#define ALONG(p, q)                                                                                \
    (on_tile_line((p)->s, (q)->s, ti->w, ti->recip_s, tol) || on_tile_line((p)->t, (q)->t, ti->h, ti->recip_t, tol))
    return (ALONG(v0, v2) ? EDGE_U : 0) | (ALONG(v0, v1) ? EDGE_V : 0) | (ALONG(v1, v2) ? EDGE_UV : 0);
#undef ALONG
}

#define INTERIOR_FROM_NBR 0x80

// interior: EDGE_* that are interior, or INTERIOR_FROM_NBR to work them out from nbr: for each
// edge (EDGE_U, EDGE_V, EDGE_UV), the third vertex of the neighbour across it, or NULL.
// screen2: twice the screen area. pl->interior is set unless PLAN_SIMPLE or PLAN_FAR.
static s32 tile_plan(const struct TexInfo *ti, const struct XVtx *v0, const struct XVtx *v1,
                     const struct XVtx *v2, const struct XVtx *const *nbr, u32 interior, s32 screen2,
                     struct TilePlan *pl) {
    const s32 tw = ti->w, th = ti->h;
    struct Numerators n;
    s32 smin, smax, tmin, tmax, far;
    u32 adet;

    pl->interior = ALL_EDGES;
    // The VDP1 needs texture widths in multiples of 8 and heights up to 255
    if (tw == 0 || th == 0 || (tw & 7) != 0 || th > 255) {
        return PLAN_SIMPLE;
    }
    smin = MIN(v0->s, MIN(v1->s, v2->s));
    smax = MAX(v0->s, MAX(v1->s, v2->s));
    tmin = MIN(v0->t, MIN(v1->t, v2->t));
    tmax = MAX(v0->t, MAX(v1->t, v2->t));
    pl->i0 = tile_index(smin, tw, ti->recip_s);
    pl->j0 = tile_index(tmin, th, ti->recip_t);
    pl->cols = tile_index(smax - 1, tw, ti->recip_s) - pl->i0 + 1;
    pl->rows = tile_index(tmax - 1, th, ti->recip_t) - pl->j0 + 1;
    if (!numerators(ti, pl, v0, v1, v2, &n)) {
        return PLAN_SIMPLE;
    }
    adet = n.det;
    // Far away, tiles smaller than TILE_MIN_PIXELS on screen are mostly noise: a tile covers
    // screen2 * tw * th / |det| pixels (screen2: twice the screen area)
    far = screen2 != 0 && (u64) (u32) screen2 * (u32) (tw * th) < (u64) TILE_MIN_PIXELS * adet;
    if (far && screen2 <= SPLIT_SIMPLE_AREA2) {
        return PLAN_FAR;
    }
    // Only now, as few triangles get this far. An edge whose neighbour we do not see (it is in
    // another vertex batch: SM64 loads 16 vertices at a time) is taken as interior on a big
    // triangle, since meshes mostly carry on and a tile hangs out by half a tile at most, a
    // small part of it; and on a sliver, whose tiles hang out onto the neighbours along its
    // length. A small compact one (the face of a pyramid roof) treats it as a boundary: there
    // half a tile would stick far out.
    if (interior == INTERIOR_FROM_NBR) {
        // Not with the 2 x 2 repeat: its tiles would hang out twice as far (into the castle's window
        // opening, different ones each frame: it flickered)
        const s32 unknown = !ti->rep && (adet >= UNKNOWN_EDGE_TILES * 2 * (u32) (tw * th) || is_sliver(v0, v1, v2, adet));

        interior = nbr == NULL ? ALL_EDGES
                               : ((nbr[0] == NULL ? unknown : same_mapping(v0, v1, v2, nbr[0])) ? EDGE_U : 0)
                                     | ((nbr[1] == NULL ? unknown : same_mapping(v0, v1, v2, nbr[1])) ? EDGE_V : 0)
                                     | ((nbr[2] == NULL ? unknown : same_mapping(v0, v1, v2, nbr[2])) ? EDGE_UV : 0);
    }
    pl->interior = interior | tile_line_edges(ti, v0, v1, v2);
    if (far) {
        return PLAN_FAR; // big on screen: draw_textured() splits it
    }
    return pl->cols * pl->rows > MAX_TILE_CELLS || (pl->cols + 1) * (pl->rows + 1) > MAX_GRID ? PLAN_SPLIT : PLAN_TILES;
}

// A barycentric numerator 64 triangle widths away or more: of no use, and n / det would not
// fit in 8.24
static inline s32 bary_far(s32 n, u32 adet) {
    return ((u32) iabs(n) >> 6) >= adet;
}

// n / det as 8.24
static inline s32 bary_div(s32 n, s32 det) {
    // mulhi(n, 1 << 24) is n >> 8 without the shift loop
    return hw_div64(mulhi(n, 1 << 24), (u32) n << 24, det);
}

// FALSE if some corner of the grid is too far from the triangle (a sliver much thinner than
// a tile)
static __attribute__((noinline)) s32 tile_setup(struct TileTri *tt, const struct Numerators *n, s32 cols, s32 rows) {
    const s32 det = n->det;
    const u32 adet = iabs(det);
    const s32 na = n->na0, nb = n->nb0, nai = n->nai, naj = n->naj, nbi = n->nbi, nbj = n->nbj;
    const s32 nac = na + cols * nai, nbc = nb + cols * nbi;
    s32 u0, ui, uj, v0, vi, vj, k;

    // The numerators are affine as well, so the four ends of the grid bound all of it
    if (bary_far(na, adet) || bary_far(nac, adet) || bary_far(na + rows * naj, adet)
        || bary_far(nac + rows * naj, adet) || bary_far(nb, adet) || bary_far(nbc, adet)
        || bary_far(nb + rows * nbj, adet) || bary_far(nbc + rows * nbj, adet)
        || bary_far(nai, adet) || bary_far(naj, adet) || bary_far(nbi, adet) || bary_far(nbj, adet)) {
        return FALSE;
    }
    tt->na0 = na;
    tt->nai = nai;
    tt->naj = naj;
    tt->nb0 = nb;
    tt->nbi = nbi;
    tt->nbj = nbj;
    tt->det = det;
    // Barycentric coordinates (8.24) of corner (0, 0) and their steps
    u0 = bary_div(na, det);
    ui = bary_div(nai, det);
    uj = bary_div(naj, det);
    v0 = bary_div(nb, det);
    vi = bary_div(nbi, det);
    vj = bary_div(nbj, det);
    for (k = 0; k < A_COUNT; k++) {
        tt->a0[k] = tt->f0[k] + muladd24(tt->d1[k], u0, tt->d2[k], v0);
        tt->ai[k] = muladd24(tt->d1[k], ui, tt->d2[k], vi);
        tt->aj[k] = muladd24(tt->d1[k], uj, tt->d2[k], vj);
    }
    tt->flat = (tt->d1[A_R] | tt->d1[A_G] | tt->d1[A_B] | tt->d2[A_R] | tt->d2[A_G] | tt->d2[A_B]) == 0;
    // Gouraud entry of every corner when flat, else filled in by corner_shade()
    tt->shade0 = tt->flat ? shade_entry((u32) tt->f0[A_R] >> 8, (u32) tt->f0[A_G] >> 8, (u32) tt->f0[A_B] >> 8) : 0;
    return TRUE;
}

// Attributes at grid corner (ci, cj)
#define CORNER_ATTR(tt, a, ci, cj) ((tt)->a0[a] + (ci) * (tt)->ai[a] + (cj) * (tt)->aj[a])
// An 8.8 color channel as an integer, negatives as 0 (signed >> 8 is a libgcc call on the SH-2)
#define COLOR88(v) ((v) < 0 ? 0 : (s32) ((u32) (v) >> 8))
#define BARY_ONE (1 << 24)

// Projects clip coordinates into a corner; FALSE if not projectable
static inline s32 corner_put(struct TileCorner *c, s32 cx, s32 cy, s32 cw, u32 shade) {
    s32 x, y;

    if (cw <= NEAR_CW) {
        c->sd = 0;
        return FALSE;
    }
    project(cx, cy, cw, &x, &y);
    if (x < -MAX_COORD || x > MAX_COORD || y < -MAX_COORD || y > MAX_COORD) {
        c->sd = 0;
        return FALSE;
    }
    c->xy = (x << 16) | (y & 0xFFFF);
    // depth is at least NEAR_CW >> 8, never 0
    c->sd = (shade << 16) | (((u32) cw >> 8) & 0xFFFF);
    return TRUE;
}

// A corner beyond some boundary edges: pulled back onto them, with its color. Rare, so it
// recomputes what tile_corner() found (a fifth argument would go on the stack and cost
// tile_corner() its tail calls).
static __attribute__((noinline)) s32 corner_clamped(struct TileCorner *c, const struct TileTri *tt, s32 ci, s32 cj) {
    const s32 na = tt->na0 + ci * tt->nai + cj * tt->naj, nb = tt->nb0 + ci * tt->nbi + cj * tt->nbj;
    const u32 out = edges_out(na, nb, tt->det) & tt->boundary;
    s32 u = bary_div(na, tt->det), v = bary_div(nb, tt->det), k;
    s32 attr[A_COUNT];

    if (out & EDGE_U) {
        u = 0;
    }
    if (out & EDGE_V) {
        v = 0;
    }
    if ((out & EDGE_UV) && u + v > BARY_ONE) {
        // Straight across onto u + v = 1
        const s32 d = (u + v - BARY_ONE) >> 1;
        u -= d;
        v -= d;
    }
    for (k = 0; k < A_COUNT; k++) {
        attr[k] = tt->f0[k] + muladd24(tt->d1[k], u, tt->d2[k], v);
    }
    corner_put(c, attr[A_CX], attr[A_CY], attr[A_CW],
               tt->flat ? tt->shade0 : shade_entry(COLOR88(attr[A_R]), COLOR88(attr[A_G]), COLOR88(attr[A_B])));
    return FALSE; // its color is done
}

// The usual corner. A leaf that needs no callee-saved registers (no pushes), and a corner is
// two words: this runs for every corner of every tile.
static __attribute__((noinline)) s32 corner_affine(struct TileCorner *c, const struct TileTri *tt, s32 ci, s32 cj) {
    const s32 cw = CORNER_ATTR(tt, A_CW, ci, cj);
    s32 x, y;

    if (cw <= NEAR_CW) {
        c->sd = 0;
        return FALSE;
    }
    project(CORNER_ATTR(tt, A_CX, ci, cj), CORNER_ATTR(tt, A_CY, ci, cj), cw, &x, &y);
    if (x < -MAX_COORD || x > MAX_COORD || y < -MAX_COORD || y > MAX_COORD) {
        c->sd = 0;
        return FALSE;
    }
    c->xy = (x << 16) | (y & 0xFFFF);
    // depth is at least NEAR_CW >> 8, never 0
    c->sd = ((u32) tt->shade0 << 16) | (((u32) cw >> 8) & 0xFFFF);
    return TRUE;
}

// TRUE if the corner's color is still to be filled in. Only tail calls, so no pushes either.
static __attribute__((noinline)) s32 tile_corner(struct TileCorner *c, const struct TileTri *tt, s32 ci, s32 cj) {
    const s32 na = tt->na0 + ci * tt->nai + cj * tt->naj, nb = tt->nb0 + ci * tt->nbi + cj * tt->nbj;

    if ((edges_out(na, nb, tt->det) & tt->boundary) != 0) {
        return corner_clamped(c, tt, ci, cj);
    }
    return corner_affine(c, tt, ci, cj);
}

static __attribute__((noinline)) u32 corner_shade(const struct TileTri *tt, s32 ci, s32 cj) {
    return shade_entry(COLOR88(CORNER_ATTR(tt, A_R, ci, cj)), COLOR88(CORNER_ATTR(tt, A_G, ci, cj)),
                       COLOR88(CORNER_ATTR(tt, A_B, ci, cj)));
}

// Grid corner `index`, computed on first use by this triangle
static inline const struct TileCorner *grid_corner(struct TileCtx *ctx, s32 index, s32 ci, s32 cj) {
    struct TileCorner *c = &ctx->grid[index];

    if (ctx->stamps[index] != ctx->stamp) {
        ctx->stamps[index] = ctx->stamp;
        const struct TileTri *tt = &ctx->tri;

        if (tile_corner(c, tt, ci, cj) && !tt->flat) {
            c->sd |= corner_shade(tt, ci, cj) << 16;
        }
        ctx->clamped[index] = (edges_out(tt->na0 + ci * tt->nai + cj * tt->naj, tt->nb0 + ci * tt->nbi + cj * tt->nbj, tt->det)
                               & tt->boundary) != 0;
    }
    return c;
}

// Attributes at v0 and their deltas along the two edges
static void tile_tri_init(struct TileTri *tt, const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2) {
    tt->f0[A_CX] = v0->cx;
    tt->f0[A_CY] = v0->cy;
    tt->f0[A_CW] = v0->cw;
    tt->f0[A_R] = v0->r << 8;
    tt->f0[A_G] = v0->g << 8;
    tt->f0[A_B] = v0->b << 8;
    tt->d1[A_CX] = v1->cx - v0->cx;
    tt->d1[A_CY] = v1->cy - v0->cy;
    tt->d1[A_CW] = v1->cw - v0->cw;
    tt->d1[A_R] = (v1->r - v0->r) << 8;
    tt->d1[A_G] = (v1->g - v0->g) << 8;
    tt->d1[A_B] = (v1->b - v0->b) << 8;
    tt->d2[A_CX] = v2->cx - v0->cx;
    tt->d2[A_CY] = v2->cy - v0->cy;
    tt->d2[A_CW] = v2->cw - v0->cw;
    tt->d2[A_R] = (v2->r - v0->r) << 8;
    tt->d2[A_G] = (v2->g - v0->g) << 8;
    tt->d2[A_B] = (v2->b - v0->b) << 8;
}

// Moves polys[mid .. end) in front of polys[first .. mid), keeping both in order. At equal
// depth, sat_render_polys() draws in list order: what goes under something else comes first.
static void polys_to_front(struct SatPoly *polys, s32 first, s32 mid, s32 end) {
    for (; mid < end; mid++, first++) {
        const struct SatPoly p = polys[mid];

        bcopy(&polys[first], &polys[first + 1], (mid - first) * sizeof(struct SatPoly));
        polys[first] = p;
    }
}

// A quad's depth from its corners' (sd & 0xFFFF), by mode (DEPTH_*):
// - DEPTH_NEAREST, cut-outs: one on a wall (the castle's stained glass, a window, a fence) sorts
//   in front of the wall's tiles however the camera looks at it; by the mean, the wall tiles
//   across the window's lower half came out nearer, different ones each frame (it flickered).
// - DEPTH_FARTHEST, translucent surfaces: water is a big plane under the ground, which the
//   z-buffer hides; by the mean, its pieces at the shore came out in front of the ground over
//   them, popping in and out.
// A tree, a cloud or a particle faces the camera: its corners are about as near, it hardly
// changes.
static inline u32 corner_depth(u32 a, u32 b, u32 c, u32 d, s32 mode) {
    a &= 0xFFFF;
    b &= 0xFFFF;
    c &= 0xFFFF;
    d &= 0xFFFF;
    if (mode == DEPTH_NEAREST) {
        a = a < b ? a : b;
        c = c < d ? c : d;
        return a < c ? a : c;
    }
    if (mode == DEPTH_FARTHEST) {
        a = a > b ? a : b;
        c = c > d ? c : d;
        return a > c ? a : c;
    }
    return (a + b + c + d) >> 2;
}

// Appends the tiles of a planned triangle to polys[*count]. FALSE (nothing appended) if the
// grid cannot be set up.
static s32 tile_emit(struct TileCtx *ctx, const struct TexInfo *ti, const struct TilePlan *pl,
                     const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2, u16 color,
                     struct SatPoly *polys, s32 *count) {
    struct TileTri *const tt = &ctx->tri;
    const s32 cols = pl->cols, rows = pl->rows, stride = cols + 1;
    const u32 tsize = ((u32) ti->w << 16) | ti->h;
    struct Numerators n;
    s32 i, j, drawn, c = *count, skipped = FALSE;
    u32 far_depth = 0;

    tile_tri_init(tt, v0, v1, v2);
    tt->boundary = ALL_EDGES & ~pl->interior;
    if (!numerators(ti, pl, v0, v1, v2, &n)) {
        return FALSE;
    }
    // Enough of the drawn tiles must be inside the triangle, or the texture squeezes at the
    // boundary edges: the UV area (det / 2) must be at least 15% of them (the worst tiles are
    // left out below). The rest is for crop_emit() or a simple polygon
    drawn = mark_cells(&n, cols, rows, pl->interior, ctx->drawn);
    if (drawn == 0) {
        // No tile center inside. The neighbours' tiles may well cover it, but not always (the
        // water showed holes): a simple polygon is the safe side. In screen space (a text glyph,
        // a HUD icon) the quad's other triangle draws the one tile: a simple polygon over it
        // was a white wedge across the letter.
        return ti->ortho;
    }
    // A cut-out is cut out instead unless it covers half (two triangles mapping the whole texture
    // each do): where a tile is left out the simple polygon is the texture average, which for
    // Lakitu's eyes (white, black outline, transparent around) was a dark gray patch
    // In screen space the quad's other triangle leaves the tile to this one (drawn == 0 above),
    // so a cut-out here must take it: HUD quads map texels 0..31 of 32 (the power meter's halves
    // and wedges), a hair under half, and lost the other triangle's half.
    if ((ti->cutout || ti->over_shade) ? (ti->ortho ? (u32) n.det * 8 < 7 * (u32) (drawn * ti->w * ti->h)
                                                    : (u32) n.det < (u32) (drawn * ti->w * ti->h))
                                          : (u32) n.det * 20 < 6 * (u32) (drawn * ti->w * ti->h)) { // det / 2 < 0.15 * drawn tiles
        return FALSE;
    }
    if (!tile_setup(tt, &n, cols, rows)) {
        return FALSE;
    }

    // A new stamp invalidates every grid corner at once
    if (++ctx->stamp == 0) {
        bzero(ctx->stamps, sizeof(ctx->stamps));
        ctx->stamp = 1;
    }
    for (j = 0; j < rows; j++) {
        for (i = 0; i < cols; i++) {
            const s32 a = j * stride + i;
            const struct TileCorner *ca, *cb, *cc, *cd;
            struct SatPoly *p;

            if (!ctx->drawn[j * cols + i]) {
                continue;
            }
            if (c >= ctx->cap) {
                goto done;
            }
            // Corners A(0,0) B(w,0) C(w,h) D(0,h)
            ca = grid_corner(ctx, a, i, j);
            cb = grid_corner(ctx, a + 1, i + 1, j);
            cc = grid_corner(ctx, a + stride + 1, i + 1, j + 1);
            cd = grid_corner(ctx, a + stride, i, j + 1);
            // A tile with three corners beyond boundary edges would squeeze into a spike, and one
            // with a corner behind the camera cannot be drawn: leave them to the simple polygon
            // below (dropped, they left holes near the camera, different ones each frame)
            if (ca->sd == 0 || cb->sd == 0 || cc->sd == 0 || cd->sd == 0
                || ctx->clamped[a] + ctx->clamped[a + 1] + ctx->clamped[a + stride + 1] + ctx->clamped[a + stride] >= 3) {
                if (ti->rep) {
                    return FALSE; // the plain texture's smaller tiles fit better: see draw_textured()
                }
                skipped = TRUE;
                continue;
            }
            p = &polys[c++];
            p->xy[0] = ca->xy;
            p->xy[1] = cb->xy;
            p->xy[2] = cc->xy;
            p->xy[3] = cd->xy;
            SHADE_PAIR(p, 0) = (ca->sd & 0xFFFF0000) | (cb->sd >> 16);
            SHADE_PAIR(p, 2) = (cc->sd & 0xFFFF0000) | (cd->sd >> 16);
            DEPTH_COLOR(p) = (corner_depth(ca->sd, cb->sd, cc->sd, cd->sd, ti->depth_mode) << 16) | color;
            p->tex = ti->tex;
            TEX_SIZE(p) = tsize;
            p->tfmt = ti->fmt;
            p->tint = ti->tint;
            // The texture's own size: sat_render.c repeats it when the tile is bigger
            p->crop[0] = (ti->w >> ti->rep) >> 3;
            p->crop[1] = ti->h >> ti->rep;
            if (p->depth > far_depth) {
                far_depth = p->depth;
            }
        }
    }
    // Every tile left out (a door's face maps the middle of its texture: all its edges are
    // boundaries, and its one tile had three corners beyond them): the triangle is better cut
    // out (crop_emit()) than drawn in the average color, which left half of every door flat
    if (skipped && c == *count) {
        return FALSE;
    }
    // Under the tiles, the triangle in the texture's average color: as deep as the farthest one,
    // and before them in the list, which at equal depth draws it first (sat_render_polys()).
    // Needed where tiles were left out, and wherever a cell is left to a neighbour that does not
    // draw it after all (it tiles another way, with another grid, or not at all): those showed
    // the sky through the ground, different spots each frame. Not under cut-outs, the HUD and
    // translucent surfaces, whose see-through parts it would fill.
    if ((skipped || (!ti->cutout && !ti->rim_clear && !ti->ortho && !(ti->fmt & SAT_TEX_XLU))) && c < ctx->cap && !ti->over_shade) {
        struct TexInfo base;

        tex_base(ti, &base);
        if (simple_poly(&sAvgCache[ctx == &sTileCtx[CTX_MASTER] ? CTX_MASTER : CTX_SLAVE], &base, TRUE, v0, v1, v2, &polys[c])) {
            if (far_depth != 0) {
                polys[c].depth = far_depth;
            }
            c++;
            polys_to_front(polys, *count, c - 1, c);
        }
    }
done:
    *count = c;
    return TRUE;
}

// ---- Cut-out textures ----
// A triangle that uses part of its texture (a face, a sliver of a wall, a particle with
// transparency): the master cuts that part out of the texture into VRAM (its UV bounding
// box, the texels outside the triangle transparent, see sat_render.c) and the quad is the
// box's four corners, placed like tile corners. Exact: nothing hangs out, and transparency
// is kept. Each cut-out takes VRAM and a conversion on first use, hence CROP_MAX_TEXELS.

// Formats sat_render.c converts
static inline s32 crop_format(u32 fmt) {
    fmt &= SAT_TEX_FMT;
    return fmt == SAT_TEX_RGBA16 || fmt == SAT_TEX_RGBA32 || fmt == SAT_TEX_IA4 || fmt == SAT_TEX_IA8
           || fmt == SAT_TEX_IA16 || fmt == SAT_TEX_I4 || fmt == SAT_TEX_I8;
}

// Writes the cut-out quad into p; FALSE if the triangle cannot be cut out
static s32 crop_emit(struct TileCtx *ctx, const struct TexInfo *ti, const struct XVtx *v0, const struct XVtx *v1,
                     const struct XVtx *v2, u16 color, s32 min_area2, struct SatPoly *p) {
    struct TileTri *const tt = &ctx->tri;
    s32 smin = MIN(v0->s, MIN(v1->s, v2->s)), smax = MAX(v0->s, MAX(v1->s, v2->s));
    s32 tmin = MIN(v0->t, MIN(v1->t, v2->t)), tmax = MAX(v0->t, MAX(v1->t, v2->t));
    const s32 e1s = v1->s - v0->s, e1t = v1->t - v0->t, e2s = v2->s - v0->s, e2t = v2->t - v0->t;
    s32 cw, ch, ds, dt;
    struct Numerators n;
    struct TileCorner c[4];
    s32 k;

    // Small on screen, a simple polygon looks about the same and costs no VRAM: every cut-out is a
    // texture of its own, and the cache would fill up
    const s32 screen2 = (s16) (v1->x - v0->x) * (s16) (v2->y - v0->y) - (s16) (v1->y - v0->y) * (s16) (v2->x - v0->x);

    if (iabs(screen2) < min_area2) {
        return FALSE;
    }
    if (!crop_format(ti->fmt) || ti->w == 0 || ti->h == 0 || ti->w > 248 || ti->h > 255) {
        return FALSE;
    }
    // Only boxes inside one texture tile: a repeating surface has tiles, and its UVs may scroll
    // (water), which would make a new cut-out every frame. Allowing more fills VDP1 VRAM.
    // A texel past a tile edge stays in, though: UVs that round to just outside the texture
    // (Lakitu's eyes: t = -26/32 is -1) lost the whole cut-out, and his eyes with it.
    if (tile_index(smin, ti->w, ti->recip_s) != tile_index(smax - 1, ti->w, ti->recip_s)) {
        if (tile_index(smin + 1, ti->w, ti->recip_s) == tile_index(smax - 1, ti->w, ti->recip_s)) {
            smin++;
        } else if (tile_index(smin, ti->w, ti->recip_s) == tile_index(smax - 2, ti->w, ti->recip_s)) {
            smax--;
        } else {
            return FALSE;
        }
    }
    if (tile_index(tmin, ti->h, ti->recip_t) != tile_index(tmax - 1, ti->h, ti->recip_t)) {
        if (tile_index(tmin + 1, ti->h, ti->recip_t) == tile_index(tmax - 1, ti->h, ti->recip_t)) {
            tmin++;
        } else if (tile_index(tmin, ti->h, ti->recip_t) == tile_index(tmax - 2, ti->h, ti->recip_t)) {
            tmax--;
        } else {
            return FALSE;
        }
    }
    // The box ends on the tile's last texel: one on the next tile's edge (s = 32 of a texture 32
    // wide, the power meter's right half) wrapped round to column 0, a line down the meter
    {
        const s32 send = tile_index(smin, ti->w, ti->recip_s) * ti->w + ti->w - 1;
        const s32 tend = tile_index(tmin, ti->h, ti->recip_t) * ti->h + ti->h - 1;

        smax = smax > send ? send : smax;
        tmax = tmax > tend ? tend : tmax;
    }
    // The VDP1 wants widths in multiples of 8
    cw = (smax - smin + 8) & ~7;
    ch = tmax - tmin + 1;
    if (cw > 248 || ch > 255 || cw * ch > CROP_MAX_TEXELS) {
        return FALSE;
    }
    ds = smin - v0->s;
    dt = tmin - v0->t;
    // Barycentric numerators of the box's corner (0, 0) and its steps, as in numerators()
    n.det = e1s * e2t - e2s * e1t;
    n.na0 = ds * e2t - dt * e2s;
    n.nb0 = e1s * dt - e1t * ds;
    n.nai = cw * e2t;
    n.naj = -ch * e2s;
    n.nbi = -cw * e1t;
    n.nbj = ch * e1s;
    if (n.det == 0) {
        return FALSE;
    }
    if (n.det < 0) {
        n.det = -n.det;
        n.na0 = -n.na0;
        n.nb0 = -n.nb0;
        n.nai = -n.nai;
        n.naj = -n.naj;
        n.nbi = -n.nbi;
        n.nbj = -n.nbj;
    }
    tile_tri_init(tt, v0, v1, v2);
    tt->boundary = 0;
    if (!tile_setup(tt, &n, 1, 1)) {
        return FALSE;
    }
    // Corners A(0,0) B(w,0) C(w,h) D(0,h)
    for (k = 0; k < 4; k++) {
        const s32 ci = k == 1 || k == 2, cj = k >= 2;

        if (!corner_affine(&c[k], tt, ci, cj)) {
            return FALSE;
        }
        if (!tt->flat) {
            c[k].sd |= corner_shade(tt, ci, cj) << 16;
        }
        p->xy[k] = c[k].xy;
    }
    SHADE_PAIR(p, 0) = (c[0].sd & 0xFFFF0000) | (c[1].sd >> 16);
    SHADE_PAIR(p, 2) = (c[2].sd & 0xFFFF0000) | (c[3].sd >> 16);
    DEPTH_COLOR(p) = (corner_depth(c[0].sd, c[1].sd, c[2].sd, c[3].sd, ti->depth_mode) << 16) | color;
    p->tex = ti->tex;
    TEX_SIZE(p) = ((u32) cw << 16) | ch;
    p->tfmt = ti->fmt | SAT_TEX_CROP;
    p->tint = ti->tint;
    p->crop[0] = ti->w >> 3;
    p->crop[1] = ti->h;
    // The box's origin, wrapped into the texture
    p->crop[2] = smin - tile_index(smin, ti->w, ti->recip_s) * ti->w;
    p->crop[3] = tmin - tile_index(tmin, ti->h, ti->recip_t) * ti->h;
    // Vertices in box texels; one let a texel out of the tile above is put back on its edge
#define BOX(a, hi) ((a) < 0 ? 0 : ((a) > (hi) ? (hi) : (a)))
    p->crop[4] = BOX(v0->s - smin, cw);
    p->crop[5] = BOX(v0->t - tmin, ch);
    p->crop[6] = BOX(v1->s - smin, cw);
    p->crop[7] = BOX(v1->t - tmin, ch);
    p->crop[8] = BOX(v2->s - smin, cw);
    p->crop[9] = BOX(v2->t - tmin, ch);
#undef BOX
    return TRUE;
}

// ---- Tiling on the master ----
// The slave hands part of the tiled triangles over to the master, which tiles them while the
// slave interprets the next frame (sm64_tile_deferred()). gSatTileShare (out of 256) is the
// part of the tile work to hand over; sat_main.c adjusts it from how long the master waits.
struct DeferredTri {
    struct XVtx v[3];
    struct TexInfo tex;
    struct TilePlan plan;
    struct TilePlan plain; // tex.rep: the plan for the plain texture, if the repeat does not fit
    u16 color;
};

#define MAX_DEFERRED 320
static struct DeferredTri sDeferredBuf[2][MAX_DEFERRED] SAT_LWRAM; // as sPolyBuf
static struct DeferredTri *sDeferred = sDeferredBuf[0];
static s32 sDeferredCount;
static s32 sWorkTotal, sWorkDeferred; // tile cells this frame
u32 gSatTileShare;

// nbr: as for tile_plan()
static void draw_textured(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2,
                          const struct XVtx *const *nbr, u32 interior, s32 screen2, s32 depth);

// The middle of edge a-b, projected
static void midpoint(const struct XVtx *a, const struct XVtx *b, struct XVtx *m) {
    s32 x, y;

    m->cx = (a->cx + b->cx) >> 1;
    m->cy = (a->cy + b->cy) >> 1;
    m->cw = (a->cw + b->cw) >> 1;
    m->s = (a->s + b->s) >> 1;
    m->t = (a->t + b->t) >> 1;
    m->r = (a->r + b->r) >> 1;
    m->g = (a->g + b->g) >> 1;
    m->b = (a->b + b->b) >> 1;
    m->out = 0;
    project(m->cx, m->cy, m->cw < NEAR_CW / 2 ? NEAR_CW / 2 : m->cw, &x, &y);
    m->x = x;
    m->y = y;
}

// Four triangles from the edge midpoints. Clip coordinates, UVs and colors are all linear
// over the triangle, so the halves are exact; the new inner edges are interior.
static void split_tri(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2, u32 interior,
                      s32 screen2, s32 depth) {
    struct XVtx m01, m12, m20;

    midpoint(v0, v1, &m01);
    midpoint(v1, v2, &m12);
    midpoint(v2, v0, &m20);
    screen2 >>= 2;
    draw_textured(v0, &m01, &m20, NULL, (interior & (EDGE_U | EDGE_V)) | EDGE_UV, screen2, depth);
    draw_textured(&m01, v1, &m12, NULL, (interior & (EDGE_V | EDGE_UV)) | EDGE_U, screen2, depth);
    draw_textured(&m20, &m12, v2, NULL, (interior & (EDGE_U | EDGE_UV)) | EDGE_V, screen2, depth);
    draw_textured(&m01, &m12, &m20, NULL, ALL_EDGES, screen2, depth);
}

#define MAX_SPLIT_DEPTH 3
// Big flat polygons are split for sorting (draw_untextured()): each level is 4 times the
// polygons. Compromise for frame rate: fewer levels.
#define MAX_SIMPLE_SPLIT_DEPTH 1

// A front-facing textured triangle; nbr, interior: see tile_plan()
// A lit model's small texture (32 x 32 at most: not the doors' 32 x 64) clamped both ways is a
// face (Peach's, Toad's: eyes and mouth on a small texture stretched at the edges): it keeps its texels, the average color would wipe the
// eyes out. SAT_LOWTEX makes everything else in perspective its average color.
// Only in characters' models (the actors' block of the cart, sm64sat.x, with the shared enemies:
// Goombas, Bob-ombs; Mario's group and the shared objects of common1 left out: his eyes are drawn
// their own way, and the star doors' signs cost 2 ms textured): level geometry with
// such textures (the castle's ornaments) stays in the average color, and compiled.
extern u8 __cart_actors_start[], __cart_actors_end[];
static uintptr_t sTopDl; // the display list the master list called last
// The level bank's actors (sm64sat.x: first in each bank), set by sm64_gfx_bank_changed()
static uintptr_t sBankActorsStart, sBankActorsEnd;
static inline s32 actor_dl(void) {
    return (sTopDl >= (uintptr_t) __cart_actors_start && sTopDl < (uintptr_t) __cart_actors_end)
           || (sTopDl >= sBankActorsStart && sTopDl < sBankActorsEnd);
}

// A level bank came in (sat_main.c), with the slave idle: what was cached by address belonged
// to the last level's data
void sm64_gfx_bank_changed(const void *start, const void *actors_end) {
    sBankActorsStart = (uintptr_t) start;
    sBankActorsEnd = (uintptr_t) actors_end;
    bzero(sAvgCache, sizeof(sAvgCache));
    bzero(sRims, sizeof(sRims));
    bzero(sBounds, sizeof(sBounds));
}
static inline s32 keep_face_texture(void) {
    return sTexInfo.clamp == (CLAMP_S | CLAMP_T) && (sGeometryMode & G_LIGHTING) && sTexInfo.w * sTexInfo.h <= 32 * 32
           && actor_dl();
}

static void draw_textured(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2,
                          const struct XVtx *const *nbr, u32 interior, s32 screen2, s32 depth) {
    struct TilePlan pl;
    struct TexInfo rep;
    const struct TexInfo *ti = &sTexInfo; // what the tiles use

    if (!POLY_ROOM(POLY_STEP_MAX)) {
        return;
    }
#if SAT_LOWTEX
    if (!sOrtho && !sTexInfo.cutout && !sTexInfo.over_shade && !sTexInfo.rim_clear && !keep_face_texture()) {
        if (screen2 > SPLIT_SIMPLE_AREA2 && depth < MAX_SIMPLE_SPLIT_DEPTH) {
            split_tri(v0, v1, v2, ALL_EDGES, screen2, depth + 1);
        } else if (simple_poly(&sAvgCache[CTX_SLAVE], &sTexInfo, TRUE, v0, v1, v2, &sPolys[sPolyCount])) {
            sPolyCount++;
        }
        return;
    }
#endif
    const s32 plan = tile_plan(&sTexInfo, v0, v1, v2, nbr, interior, screen2, &pl);

    if (plan == PLAN_SPLIT && depth < MAX_SPLIT_DEPTH) {
        split_tri(v0, v1, v2, pl.interior, screen2, depth + 1);
        return;
    }
    const struct TilePlan plain = pl;

    if (plan == PLAN_TILES && pl.cols >= 2 && pl.rows >= 2 && pl.cols * pl.rows >= REPEAT_MIN_CELLS
        && tex_repeat(&sTexInfo, &rep)) {
        struct TilePlan pr;

        if (tile_plan(&rep, v0, v1, v2, nbr, interior, screen2, &pr) == PLAN_TILES) {
            pl = pr;
            ti = &rep;
        }
    }
    if (plan == PLAN_TILES) {
        // Untextured fallback color when the texture cannot go to VRAM: the vertex average
        const u32 r = ((u32) (v0->r + v1->r + v2->r) * 21846) >> 16;
        const u32 g = ((u32) (v0->g + v1->g + v2->g) * 21846) >> 16;
        const u32 b = ((u32) (v0->b + v1->b + v2->b) * 21846) >> 16;
        const u16 color = 0x8000 | ((b >> 3) << 10) | ((g >> 3) << 5) | (r >> 3);
        const s32 work = pl.cols * pl.rows + 2; // + the setup
        const s32 before = sPolyCount;

        sWorkTotal += work;
        if (!sOrtho && !sTexInfo.over_shade && sDeferredCount < MAX_DEFERRED && (u32) (sWorkDeferred + work) * 256 <= gSatTileShare * (u32) sWorkTotal) {
            struct DeferredTri *d = &sDeferred[sDeferredCount++];

            d->v[0] = *v0;
            d->v[1] = *v1;
            d->v[2] = *v2;
            d->tex = *ti;
            d->plan = pl;
            d->plain = plain;
            d->color = color;
            sWorkDeferred += work;
            return;
        }
        if (tile_emit(&sTileCtx[CTX_SLAVE], ti, &pl, v0, v1, v2, color, sPolys, &sPolyCount)) {
            sTiles += sPolyCount - before;
            return;
        }
        // The repeat did not fit (a tile would have been left out): the plain texture's tiles
        if (ti == &rep && tile_emit(&sTileCtx[CTX_SLAVE], &sTexInfo, &plain, v0, v1, v2, color, sPolys, &sPolyCount)) {
            sTiles += sPolyCount - before;
            return;
        }
    }
    // A cut-out texture (eyes, leaves, fences: alpha decides coverage, see TexInfo) cannot be a
    // flat polygon, so it is cut out down to small triangles, and even far away
    if (plan != PLAN_FAR || sTexInfo.cutout || sTexInfo.over_shade || sTexInfo.rim_clear) {
        const u32 r = ((u32) (v0->r + v1->r + v2->r) * 21846) >> 16;
        const u32 g = ((u32) (v0->g + v1->g + v2->g) * 21846) >> 16;
        const u32 b = ((u32) (v0->b + v1->b + v2->b) * 21846) >> 16;

        // A character's cut-out (Bob-ombs' eyes) is cut out however small: in the average color
        // its triangles were one white box over both eyes
        const s32 min_area2 = sTexInfo.cutout && actor_dl() ? 1
                              : sTexInfo.cutout || sTexInfo.over_shade || sTexInfo.rim_clear ? CROP_MIN_AREA2_CLAMPED
                                                                                              : CROP_MIN_AREA2;

        if (crop_emit(&sTileCtx[CTX_SLAVE], &sTexInfo, v0, v1, v2, 0x8000 | ((b >> 3) << 10) | ((g >> 3) << 5) | (r >> 3), min_area2,
                      &sPolys[sPolyCount])) {
            sPolyCount++;
            return;
        }
    }
    // One big simple polygon sorts at one depth, and its far end can cover what lies in front of
    // it (the water behind Mario at the castle): split it, so that the pieces sort on their own
    // (and the near ones may get tiles)
    if (screen2 > SPLIT_SIMPLE_AREA2 && depth < MAX_SPLIT_DEPTH) {
        split_tri(v0, v1, v2, pl.interior, screen2, depth + 1);
        return;
    }
    // Far, or covering half a tile or more: the texture's average color stands for it better
    // than three samples
    if (!sTexInfo.over_shade && simple_poly(&sAvgCache[CTX_SLAVE], &sTexInfo, plan == PLAN_FAR || uv_det2(v0, v1, v2) >= (u32) (sTexInfo.w * sTexInfo.h),
                    v0, v1, v2, &sPolys[sPolyCount])) {
        sPolyCount++;
    }
}

// A Gouraud polygon (vertex colors, times texture samples if ti is not NULL), split while big
// for the same reason as simple polygons in draw_textured(): one big triangle sorts at one depth
static void draw_untextured(const struct TexInfo *ti, const struct XVtx *v0, const struct XVtx *v1,
                            const struct XVtx *v2, s32 screen2, s32 depth) {
    if (!POLY_ROOM(1)) {
        return;
    }
    if (screen2 > SPLIT_SIMPLE_AREA2 && depth < MAX_SIMPLE_SPLIT_DEPTH) {
        struct XVtx m01, m12, m20;

        midpoint(v0, v1, &m01);
        midpoint(v1, v2, &m12);
        midpoint(v2, v0, &m20);
        screen2 >>= 2;
        depth++;
        draw_untextured(ti, v0, &m01, &m20, screen2, depth);
        draw_untextured(ti, &m01, v1, &m12, screen2, depth);
        draw_untextured(ti, &m20, &m12, v2, screen2, depth);
        draw_untextured(ti, &m01, &m12, &m20, screen2, depth);
        return;
    }
    if (simple_poly(NULL, ti, FALSE, v0, v1, v2, &sPolys[sPolyCount])) {
        sPolyCount++;
    }
}

static void draw_clamped(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2);

// Does the triangle reach past a clamped edge of the texture?
static inline s32 needs_clamp(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2) {
    const s32 w = sTexInfo.w, h = sTexInfo.h;

    if ((sTexInfo.clamp & CLAMP_S)
        && (v0->s < 0 || v1->s < 0 || v2->s < 0 || v0->s > w || v1->s > w || v2->s > w)) {
        return TRUE;
    }
    return (sTexInfo.clamp & CLAMP_T) && (v0->t < 0 || v1->t < 0 || v2->t < 0 || v0->t > h || v1->t > h || v2->t > h);
}

// A vertex's color as the combiner has it for untextured triangles (sShadeSrc): times the
// environment or primitive color, or that color alone
static void shade_color(struct XVtx *v) {
    const u32 k = sShadeSrc == G_CCMUX_ENVIRONMENT ? sEnvColor : sPrimColor;
    const u32 r = k >> 24, g = (k >> 16) & 0xFF, b = (k >> 8) & 0xFF;

    if (sShadeOnlyConst) {
        v->r = r;
        v->g = g;
        v->b = b;
    } else {
        v->r = MODULATE(v->r, r);
        v->g = MODULATE(v->g, g);
        v->b = MODULATE(v->b, b);
    }
}

// ---- Mirrored textures ----
// A render tile can mirror (G_TX_MIRROR): every other repeat of the texture is flipped. Shadows
// do, with a quarter circle (16 x 16) that the mirroring makes whole around UV (0, 0); repeated
// instead, the tiles fit nothing and shadows were a dark triangle in the average color. Here
// such a texture becomes a copy holding the flipped repeats too, twice as wide (and/or high),
// which then simply repeats. The copy starts half a period on, and so do the triangle's UVs:
// the same texels, but the shadow's -15..15 lands inside one copy (1..31), where the whole
// circle can be cut out (crop_emit()) instead of straddling four tiles.
#define MIRROR_S 1
#define MIRROR_T 2
#define MIRROR_POOL 16384
#define MIRROR_ENTRIES 8

struct MirrorCopy {
    const u8 *src;
    u16 w, h, off;
    u8 siz, flags;
};

static u8 sMirrorPool[MIRROR_POOL] SAT_LWRAM; // copies made by the slave, read by the master
static struct MirrorCopy sMirrors[MIRROR_ENTRIES];
static s32 sMirrorCount;
static u32 sMirrorUsed;
static u8 sTileMirror;   // MIRROR_S | MIRROR_T of the render tile (G_SETTILE)
static s32 sMirrorDone;  // mirror_apply() ran for the current texture
static s32 sMirrorActive; // ... and sTexInfo holds the copy, with the original in sMirrorBase
static struct TexInfo sMirrorBase;

// Texel i of N64 texture data, siz: G_IM_SIZ_* (4, 8, 16, 32 bits)
static u32 texel_get(const u8 *t, u32 siz, u32 i) {
    switch (siz) {
        case 0:
            return (i & 1) ? t[i >> 1] & 0x0F : t[i >> 1] >> 4;
        case 1:
            return t[i];
        case 2:
            return (t[i * 2] << 8) | t[i * 2 + 1];
        default:
            return ((u32) t[i * 4] << 24) | (t[i * 4 + 1] << 16) | (t[i * 4 + 2] << 8) | t[i * 4 + 3];
    }
}

// Into data cleared beforehand (4-bit texels share bytes)
static void texel_put(u8 *t, u32 siz, u32 i, u32 v) {
    switch (siz) {
        case 0:
            t[i >> 1] |= (i & 1) ? v : v << 4;
            break;
        case 1:
            t[i] = v;
            break;
        case 2:
            t[i * 2] = v >> 8;
            t[i * 2 + 1] = v;
            break;
        default:
            t[i * 4] = v >> 24;
            t[i * 4 + 1] = v >> 16;
            t[i * 4 + 2] = v >> 8;
            t[i * 4 + 3] = v;
            break;
    }
}

// What the N64 samples at coordinate c of a texture size n wide, mirrored
static inline u32 mirror_coord(s32 c, s32 n) {
    const s32 u = c & (2 * n - 1); // n is a power of two (the tile's mask)

    return u < n ? u : 2 * n - 1 - u;
}

// sTexInfo back to the texture the display list loaded
static void mirror_undo(void) {
    if (sMirrorActive) {
        sTexInfo.tex = sMirrorBase.tex;
        sTexInfo.w = sMirrorBase.w;
        sTexInfo.h = sMirrorBase.h;
        sTexInfo.recip_s = sMirrorBase.recip_s;
        sTexInfo.recip_t = sMirrorBase.recip_t;
        sMirrorActive = FALSE;
    }
    sMirrorDone = FALSE;
}

static void mirror_apply(void) {
    struct TexInfo *const ti = &sTexInfo;
    const u32 siz = (ti->fmt & SAT_TEX_FMT) & 3;
    const u32 flags = sTileMirror;
    const s32 w = ti->w, h = ti->h;
    const s32 w2 = (flags & MIRROR_S) ? 2 * w : w, h2 = (flags & MIRROR_T) ? 2 * h : h;
    const u32 bytes = ((((u32) (w2 * h2) << siz) >> 1) + 7) & ~7u;
    const struct MirrorCopy *m = NULL;
    s32 k, x, y;

    sMirrorDone = TRUE;
    if (ti->tex == NULL || w == 0 || h == 0 || (w & (w - 1)) != 0 || (h & (h - 1)) != 0 || bytes > MIRROR_POOL
        || w2 > 248 || h2 > 255) {
        return;
    }
    for (k = 0; k < sMirrorCount; k++) {
        const struct MirrorCopy *c = &sMirrors[k];

        if (c->src == ti->tex && c->w == w && c->h == h && c->siz == siz && c->flags == flags) {
            m = c;
            break;
        }
    }
    if (m == NULL) {
        struct MirrorCopy *c;
        u8 *dst;

        // Full: start over. A copy still in the master's VDP1 list could be overwritten for a
        // frame; a handful of mirrored textures (two shadows) never get there.
        if (sMirrorCount == MIRROR_ENTRIES || sMirrorUsed + bytes > MIRROR_POOL) {
            sMirrorCount = 0;
            sMirrorUsed = 0;
        }
        c = &sMirrors[sMirrorCount++];
        c->src = (const u8 *) ti->tex;
        c->w = w;
        c->h = h;
        c->siz = siz;
        c->flags = flags;
        c->off = sMirrorUsed;
        sMirrorUsed += bytes;
        dst = &sMirrorPool[c->off];
        bzero(dst, bytes);
        for (y = 0; y < h2; y++) {
            const u32 sy = (flags & MIRROR_T) ? mirror_coord(y - h, h) : (u32) y;

            for (x = 0; x < w2; x++) {
                const u32 sx = (flags & MIRROR_S) ? mirror_coord(x - w, w) : (u32) x;

                texel_put(dst, siz, y * w2 + x, texel_get(c->src, siz, sy * w + sx));
            }
        }
        m = c;
    }
    sMirrorBase = *ti;
    sMirrorActive = TRUE;
    ti->tex = &sMirrorPool[m->off];
    ti->w = w2;
    ti->h = h2;
    ti->recip_s = tile_recip(w2);
    ti->recip_t = tile_recip(h2);
}

// v moved by the half period the copy starts on (see above)
static inline void mirror_shift(struct XVtx *v) {
    if (sTileMirror & MIRROR_S) {
        v->s += sMirrorBase.w;
    }
    if (sTileMirror & MIRROR_T) {
        v->t += sMirrorBase.h;
    }
}

// nbr, interior: as for tile_plan()
#if SAT_LOWTEX
// A triangle whose texture clamps both ways (trees, signs: a cut-out image on a bigger
// triangle): the whole texture as one sprite, its corners where the triangle's mapping puts
// them. The mapping is affine in clip space, so the corners are exact; what the N64 would cut
// at the triangle's edges is left to the texture's transparent texels. FALSE if it cannot be.
static s32 clamp_sprite(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2) {
    const s32 ds1 = v1->s - v0->s, dt1 = v1->t - v0->t, ds2 = v2->s - v0->s, dt2 = v2->t - v0->t;
    const s32 det = ds1 * dt2 - ds2 * dt1;
    const s32 w = sTexInfo.w, h = sTexInfo.h;
    static const u8 sCorner[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
    struct SatPoly *p;
    u32 nearest = 0xFFFFFFFF;
    s32 k;

    if (det == 0 || w > 255 || (w & 7) != 0 || !POLY_ROOM(1) || h > 255 || h > 255 || (w & 7) != 0) {
        return FALSE;
    }
    // One color for all three, or the general path (shaded across)
    if (iabs(v1->r - v0->r) > 4 || iabs(v1->g - v0->g) > 4 || iabs(v1->b - v0->b) > 4 || iabs(v2->r - v0->r) > 4
        || iabs(v2->g - v0->g) > 4 || iabs(v2->b - v0->b) > 4) {
        return FALSE;
    }
    p = &sPolys[sPolyCount];
    for (k = 0; k < 4; k++) {
        const s32 S = sCorner[k][0] ? w : 0, T = sCorner[k][1] ? h : 0;
        // Barycentric weights of the corner, times det
        const s32 na = (S - v0->s) * dt2 - (T - v0->t) * ds2;
        const s32 nb = ds1 * (T - v0->t) - dt1 * (S - v0->s);
        const s64 ncx = (s64) na * (v1->cx - v0->cx) + (s64) nb * (v2->cx - v0->cx);
        const s64 ncy = (s64) na * (v1->cy - v0->cy) + (s64) nb * (v2->cy - v0->cy);
        const s64 ncw = (s64) na * (v1->cw - v0->cw) + (s64) nb * (v2->cw - v0->cw);
        const s32 cx = v0->cx + hw_div64((s32) (ncx >> 32), (u32) ncx, det);
        const s32 cy = v0->cy + hw_div64((s32) (ncy >> 32), (u32) ncy, det);
        const s32 cw = v0->cw + hw_div64((s32) (ncw >> 32), (u32) ncw, det);
        s32 x, y;

        if (cw < NEAR_CW || cx > GUARD * cw || cx < -GUARD * cw || cy > GUARD * cw || cy < -GUARD * cw) {
            return FALSE;
        }
        project(cx, cy, cw, &x, &y);
        p->xy[k] = (x << 16) | (y & 0xFFFF);
        if ((u32) cw < nearest) {
            nearest = cw;
        }
    }
    {
        const u32 sh = (v0->r >= 0xF0 && v0->g >= 0xF0 && v0->b >= 0xF0) ? SAT_SHADE_NEUTRAL : shade_entry(v0->r, v0->g, v0->b);

        SHADE_PAIR(p, 0) = (sh << 16) | sh;
        SHADE_PAIR(p, 2) = (sh << 16) | sh;
    }
    DEPTH_COLOR(p) = ((nearest >> 8) << 16) | 0x8000;
    p->tex = sTexInfo.tex;
    TEX_SIZE(p) = ((u32) w << 16) | (u32) h;
    p->tfmt = sTexInfo.fmt & ~SAT_TEX_CROP;
    p->crop[0] = w >> 3;
    p->crop[1] = h;
    p->tint = sTexInfo.tint;
    // A quad's other triangle made the same sprite just before: once is enough
    if (sPolyCount > 0) {
        const struct SatPoly *q = &sPolys[sPolyCount - 1];

        if (q->tex == p->tex && q->xy[0] == p->xy[0] && q->xy[1] == p->xy[1] && q->xy[2] == p->xy[2] && q->xy[3] == p->xy[3]) {
            return TRUE;
        }
    }
    sPolyCount++;
    return TRUE;
}
#endif

#if SAT_LOWTEX
// Compromise: the round shadow (dl_shadow_9_verts: a 3 x 3 grid of vertices, 8 triangles of a
// mirrored quarter circle, each cut out on its own: 2.3 ms of the slave for Mario's) as one
// sprite of the mirrored copy, placed by three grid corners. It no longer bends over uneven
// ground. FALSE if it cannot be (then the display list is interpreted as usual).
extern const Gfx dl_shadow_9_verts[];
static s32 shadow_sprite(void) {
    const s32 first = sPolyCount;
    struct XVtx c[3];
    s32 k;

    if (sOrtho || !sTextureOn || !sCombineTexel || sTexInfo.tex == NULL || sTexInfo.over_shade) {
        return FALSE;
    }
    if (sTileMirror && !sMirrorDone) {
        mirror_apply();
    }
    if (sTileMirror && !sMirrorActive) {
        return FALSE;
    }
    c[0] = sVtx[0];
    c[1] = sVtx[2];
    c[2] = sVtx[8];
    if (sMirrorActive) {
        for (k = 0; k < 3; k++) {
            mirror_shift(&c[k]);
        }
    }
    if (!clamp_sprite(&c[0], &c[1], &c[2])) {
        return FALSE;
    }
    sTris += 8;
    sPerspDrawn = TRUE;
    // A decal: a bit nearer than the ground under it (see flush_tris())
    for (k = first; k < sPolyCount; k++) {
        const u32 depth = sPolys[k].depth;

        sPolys[k].depth = depth > DECAL_BIAS ? depth - DECAL_BIAS : 1;
    }
    return TRUE;
}
#endif

// The whole triangle on one side outside the screen (projected vertices only): the VDP1 would
// clip all of it away. The guard band lets such triangles through to this point.
static inline s32 off_screen(const struct XVtx *a, const struct XVtx *b, const struct XVtx *c) {
    const s32 w = SCREEN_HALF_W, h = SCREEN_HALF_W * 3 / 4;

    return (a->x < -w && b->x < -w && c->x < -w) || (a->x > w && b->x > w && c->x > w)
           || (a->y < -h && b->y < -h && c->y < -h) || (a->y > h && b->y > h && c->y > h);
}

static inline s32 face_tiny(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2) {
    const s32 x0 = v0->x, x1 = v1->x, x2 = v2->x, y0 = v0->y, y1 = v1->y, y2 = v2->y;
    const s32 xmin = MIN(x0, MIN(x1, x2)), xmax = MAX(x0, MAX(x1, x2));
    const s32 ymin = MIN(y0, MIN(y1, y2)), ymax = MAX(y0, MAX(y1, y2));

    return xmax - xmin <= SAT_FACE_PX && ymax - ymin <= SAT_FACE_PX;
}

static void draw_tri(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2,
                     const struct XVtx *const *nbr, u32 interior) {
    s32 cross;

    if (!POLY_ROOM(1)) {
        return;
    }
    // N64 front faces are counter-clockwise with y up. Screen y points down here, which flips
    // the sign of the cross product: front faces have cross < 0.
    // Screen coordinates stay inside the guard band, so 16-bit multiplies are enough.
    cross = (s16) (v1->x - v0->x) * (s16) (v2->y - v0->y) - (s16) (v1->y - v0->y) * (s16) (v2->x - v0->x);
    if (cross >= 0 && (sGeometryMode & G_CULL_BACK)) {
        sCulled++;
        return;
    }
    if (!sOrtho && off_screen(v0, v1, v2)) {
        sCulled++;
        return;
    }
    // The scissor box, in screen space only: the dialog box draws the lines it scrolls to and
    // past it, cut by the scissor. Whole triangles by their center (text glyphs are small).
    if (sOrtho) {
        const s32 cx = (v0->x + v1->x + v2->x) * 21846 >> 16, cy = (v0->y + v1->y + v2->y) * 21846 >> 16;

        if (cx < sScissor[0] || cx >= sScissor[2] || cy < sScissor[1] || cy >= sScissor[3]) {
            return;
        }
    }
    if (sTextureOn && sCombineTexel && sTexInfo.tex != NULL) {
        const s32 first = sPolyCount;
        u32 far = 0;
        s32 k, mid;
        struct XVtx mv[3], mn[3];
        const struct XVtx *mnp[3];

        if (sTileMirror && !sMirrorDone) {
            mirror_apply();
        }
        sTexInfo.rim_clear = tex_rim_clear(&sTexInfo);
        if (sMirrorActive) {
            mv[0] = *v0;
            mv[1] = *v1;
            mv[2] = *v2;
            for (k = 0; k < 3; k++) {
                mirror_shift(&mv[k]);
                mnp[k] = NULL;
                if (nbr != NULL && nbr[k] != NULL) {
                    mn[k] = *nbr[k];
                    mirror_shift(&mn[k]);
                    mnp[k] = &mn[k];
                }
            }
            v0 = &mv[0];
            v1 = &mv[1];
            v2 = &mv[2];
            if (nbr != NULL) {
                nbr = mnp;
            }
        }

        // Compromise for frame rate: tiny on screen (face_tiny()), a character's small clamped textures
        // (eyes, cap emblem, buttons) are flat: the shade alone where it shows through the
        // texture (Mario's skin around his eyes), else the texture's average color
        if (!sOrtho && sTexInfo.clamp == (CLAMP_S | CLAMP_T) && (sGeometryMode & G_LIGHTING)
            && sTexInfo.w * sTexInfo.h <= 32 * 32 && face_tiny(v0, v1, v2)) {
            if (sTexInfo.over_shade) {
                draw_untextured(NULL, v0, v1, v2, iabs(cross), 0);
            } else {
                draw_untextured(&sTexInfo, v0, v1, v2, iabs(cross), 0);
            }
            return;
        }
        if (SAT_LOWTEX && !sOrtho && sTexInfo.clamp == (CLAMP_S | CLAMP_T) && !sMirrorActive && !sTexInfo.over_shade
            && !sTexInfo.rep && (sTexInfo.cutout || !keep_face_texture()) && clamp_sprite(v0, v1, v2)) {
            // one sprite
        } else if (sTexInfo.clamp && needs_clamp(v0, v1, v2)) {
            draw_clamped(v0, v1, v2);
        } else {
            // Orthographic quads (text, menus) map their textures edge to edge: tiles may fill them
            draw_textured(v0, v1, v2, nbr, sOrtho ? ALL_EDGES : interior, iabs(cross), 0);
        }
        if (!sTexInfo.over_shade) {
            return;
        }
        // Where the texture is transparent the shade shows (the skin around Mario's eyes): the
        // shade polygon goes under it, as deep as its farthest piece and before them in the list,
        // which at equal depth draws it first
        for (k = first; k < sPolyCount; k++) {
            if (sPolys[k].depth > far) {
                far = sPolys[k].depth;
            }
        }
        k = sPolyCount;
        draw_untextured(NULL, v0, v1, v2, iabs(cross), 0);
        for (mid = k; k < sPolyCount; k++) {
            if (sPolys[k].depth < far) {
                sPolys[k].depth = far;
            }
        }
        polys_to_front(sPolys, first, mid, sPolyCount);
        return;
    }
    if (sShadeSrc != 0) {
        // The combiner scales the vertex colors by a constant, or uses it alone (shade_color())
        struct XVtx t[3];

        t[0] = *v0;
        t[1] = *v1;
        t[2] = *v2;
        shade_color(&t[0]);
        shade_color(&t[1]);
        shade_color(&t[2]);
        draw_untextured(NULL, &t[0], &t[1], &t[2], iabs(cross), 0);
        return;
    }
    draw_untextured(NULL, v0, v1, v2, iabs(cross), 0);
}

// Master side: tiles the triangles the slave handed over with the list it filled, appending
// to it. Returns the number of tiles.
s32 sm64_tile_deferred(struct SatPolyList *list) {
    const struct DeferredTri *d = (const struct DeferredTri *) list->deferred;
    s32 n = list->count, k;

    sTileCtx[CTX_MASTER].cap = list->cap;
    for (k = 0; k < list->deferred_count && n < SAT_MAX_POLYS; k++, d++) {
        struct TexInfo base;

        // As poly_spill(), here: the list in HWRAM ran out
        if (n + POLY_STEP_MAX > list->cap && list->cap < SAT_MAX_POLYS) {
            struct SatPoly *const cold = sPolyBuf[list->polys == sPolyHot[1]];

            bcopy(list->polys, cold, n * sizeof(struct SatPoly));
            list->polys = cold;
            list->cap = sTileCtx[CTX_MASTER].cap = SAT_MAX_POLYS;
        }
        if (n >= list->cap) {
            break;
        }
        if (tile_emit(&sTileCtx[CTX_MASTER], &d->tex, &d->plan, &d->v[0], &d->v[1], &d->v[2], d->color,
                      list->polys, &n)) {
            continue;
        }
        // The plain texture's tiles if the repeat did not fit; the fallbacks sample the texture
        // itself too
        tex_base(&d->tex, &base);
        if (d->tex.rep && tile_emit(&sTileCtx[CTX_MASTER], &base, &d->plain, &d->v[0], &d->v[1], &d->v[2], d->color,
                                    list->polys, &n)) {
            continue;
        }
        if (crop_emit(&sTileCtx[CTX_MASTER], &base, &d->v[0], &d->v[1], &d->v[2], d->color,
                      base.cutout || base.rim_clear ? CROP_MIN_AREA2_CLAMPED : CROP_MIN_AREA2, &list->polys[n])) {
            n++;
        } else if (simple_poly(&sAvgCache[CTX_MASTER], &base, uv_det2(&d->v[0], &d->v[1], &d->v[2]) >= (u32) (base.w * base.h),
                               &d->v[0], &d->v[1], &d->v[2], &list->polys[n])) {
            n++;
        }
    }
    k = n - list->count;
    list->count = n;
    return k;
}

// ---- Clipping ----

// Distance of a vertex to a clip plane (>= 0 means inside)
static s32 plane_dist(const struct XVtx *v, u32 plane) {
    switch (plane) {
        case OUT_NEAR: return v->cw - NEAR_CW;
        case OUT_RIGHT: return GUARD * v->cw - v->cx;
        case OUT_LEFT: return GUARD * v->cw + v->cx;
        case OUT_TOP: return GUARD * v->cw - v->cy;
        default: return GUARD * v->cw + v->cy;
    }
}

// The point where the edge a-b crosses a plane; da and db are the plane distances of a and b,
// on opposite sides.
static void lerp_vertex(const struct XVtx *a, const struct XVtx *b, s32 da, s32 db, struct XVtx *out) {
    // 0 <= frac <= 1 as 2.30, from one 64 / 32 division
    const s32 frac = hw_div64(da >> 2, (u32) da << 30, da - db);
#define LERP(f) (a->f + mulhi((b->f - a->f) << 2, frac))
    out->cx = LERP(cx);
    out->cy = LERP(cy);
    out->cw = LERP(cw);
    out->s = LERP(s);
    out->t = LERP(t);
    out->r = LERP(r);
    out->g = LERP(g);
    out->b = LERP(b);
#undef LERP
}

// A guard plane cut, moved out along the edge (from `in`, inside, towards `out`) to where s or
// t, whichever changes more along it, is a multiple of a few texels. The exact cut lands on new
// UVs whenever the camera moves, and a piece that becomes a cut-out (crop_emit()) was a new
// texture to convert every frame (some 20 a frame walking around the castle). Moved, it lands
// on a few fixed UVs, and further off-screen, where nothing shows. The coarsest grid of 8, 4
// and 2 texels that keeps it within the VDP1's reach (MAX_COORD: 4 half widths across, 5.3
// half heights down; the guard band is at 3) is taken; with none, the exact cut.
static void clip_guard_vertex(const struct XVtx *in, const struct XVtx *out, s32 din, s32 dout, struct XVtx *v) {
    const s32 ds = out->s - in->s, dt = out->t - in->t;
    const s32 use_s = iabs(ds) >= iabs(dt);
    const s32 d = use_s ? ds : dt;
    const s32 c0 = use_s ? in->s : in->t;
    s32 c, grid;

    lerp_vertex(in, out, din, dout, v);
    if (d == 0) {
        return; // the same UV all along
    }
    c = use_s ? v->s : v->t;
    for (grid = 8; grid >= 2; grid >>= 1) {
        const s32 target = d > 0 ? (c + grid - 1) & ~(grid - 1) : c & ~(grid - 1);
        const s32 num = iabs(target - c0), den = iabs(d);
        struct XVtx snap;

        if (num >= den) {
            continue; // at or past `out`
        }
        lerp_vertex(in, out, num, num - den, &snap);
        if (snap.cw <= NEAR_CW || (s64) iabs(snap.cx) * 4 > (s64) 15 * snap.cw
            || (s64) iabs(snap.cy) > (s64) 5 * snap.cw) {
            continue;
        }
        if (use_s) {
            snap.s = target;
        } else {
            snap.t = target;
        }
        *v = snap;
        return;
    }
}

#define MAX_CLIP_VERTS 9

static struct XVtx sClip[2][MAX_CLIP_VERTS];

// Sutherland-Hodgman against each plane in `planes`. The polygon starts in sClip[0] and
// moves between the two buffers; returns the one that holds the result.
static struct XVtx *clip_polygon_buf(struct XVtx (*buf)[MAX_CLIP_VERTS], s32 *count, u32 planes) {
    struct XVtx *src = buf[0], *dst = buf[1], *swap;
    s32 n = *count, i, m;
    u32 plane;

    for (plane = OUT_NEAR; plane <= OUT_BOTTOM && n >= 3; plane <<= 1) {
        const struct XVtx *a = src;
        s32 da;

        if (!(planes & plane)) {
            continue;
        }
        m = 0;
        da = plane_dist(a, plane);
        for (i = 1; i <= n; i++) {
            const struct XVtx *b = i < n ? &src[i] : src;
            const s32 db = plane_dist(b, plane);

            if (da >= 0 && m < MAX_CLIP_VERTS) {
                dst[m++] = *a;
            }
            if ((da >= 0) != (db >= 0) && m < MAX_CLIP_VERTS) {
                if (plane == OUT_NEAR) {
                    lerp_vertex(a, b, da, db, &dst[m++]);
                } else if (da >= 0) {
                    clip_guard_vertex(a, b, da, db, &dst[m++]);
                } else {
                    clip_guard_vertex(b, a, db, da, &dst[m++]);
                }
            }
            a = b;
            da = db;
        }
        swap = src;
        src = dst;
        dst = swap;
        n = m;
    }
    *count = n;
    return src;
}

// The slave's (the master's native meshes have their own buffers, gfx_native.inc)
static inline struct XVtx *clip_polygon(s32 *count, u32 planes) {
    return clip_polygon_buf(sClip, count, planes);
}

// ---- Clamped textures ----
// A render tile can clamp instead of repeating: past the texture's edges the edge texels
// stretch out. Faces do this (Peach's 32x32 face texture spans s = -6..36, t = -33..0 and so
// on). Sprites can only repeat, so such triangles are cut along the edges they cross: the
// piece over the texture gets it as usual, the rest are Gouraud polygons in the edge colors.

// Distance in texels to one of the render tile's texture edges (0: s = 0, 1: s = w, 2: t = 0,
// 3: t = h), >= 0 on the texture's side
static s32 uv_dist(const struct XVtx *v, s32 edge) {
    switch (edge) {
        case 0: return v->s;
        case 1: return sTexInfo.w - v->s;
        case 2: return v->t;
        default: return sTexInfo.h - v->t;
    }
}

// Splits polygon src (n vertices) by one of the render tile's texture edges: the part on the
// texture's side into in (returns its vertex count), the part past it into past (*npast), at
// most MAX_CLIP_VERTS each. Both parts share the points where the edges cross it (the same
// fraction either way), worked out once. With all of it inside, in is src and nothing is copied.
static s32 uv_split(struct XVtx *src, s32 n, s32 edge, struct XVtx **in, struct XVtx *past, s32 *npast) {
    s32 d[MAX_CLIP_VERTS], i, m = 0, mp = 0, any_out = FALSE;
    struct XVtx *dst = *in;
    const struct XVtx *a;
    s32 da;

    for (i = 0; i < n; i++) {
        d[i] = uv_dist(&src[i], edge);
        any_out |= d[i] <= 0;
    }
    if (!any_out) {
        *in = src;
        *npast = 0;
        return n;
    }
    a = &src[n - 1];
    da = d[n - 1];
    for (i = 0; i < n; i++) {
        const struct XVtx *b = &src[i];
        const s32 db = d[i];

        if ((da > 0 && db < 0) || (da < 0 && db > 0)) {
            struct XVtx v;
            s32 x, y;

            lerp_vertex(a, b, da, db, &v);
            // Exactly on the edge, whatever the rounding
            if (edge == 0) {
                v.s = 0;
            } else if (edge == 1) {
                v.s = sTexInfo.w;
            } else if (edge == 2) {
                v.t = 0;
            } else {
                v.t = sTexInfo.h;
            }
            project(v.cx, v.cy, v.cw, &x, &y);
            v.x = x;
            v.y = y;
            v.out = 0;
            if (m < MAX_CLIP_VERTS) {
                dst[m++] = v;
            }
            if (mp < MAX_CLIP_VERTS) {
                past[mp++] = v;
            }
        }
        if (db >= 0 && m < MAX_CLIP_VERTS) {
            dst[m++] = *b;
        }
        if (db <= 0 && mp < MAX_CLIP_VERTS) {
            past[mp++] = *b;
        }
        a = b;
        da = db;
    }
    *npast = mp;
    return m;
}


static inline s32 screen_area2(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2) {
    return iabs((s16) (v1->x - v0->x) * (s16) (v2->y - v0->y) - (s16) (v1->y - v0->y) * (s16) (v2->x - v0->x));
}

// Own buffers: the triangle may come from clip_polygon()'s
static struct XVtx sUvClip[3][MAX_CLIP_VERTS]; // characters' faces go through it every frame

static void draw_clamped(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2) {
    struct XVtx *poly = sUvClip[0], *next = sUvClip[1], *past = sUvClip[2], *swap;
    s32 n = 3, m, edge, i;

    poly[0] = *v0;
    poly[1] = *v1;
    poly[2] = *v2;
    for (edge = 0; edge < 4; edge++) {
        struct XVtx *in = next;

        if (!(sTexInfo.clamp & (edge < 2 ? CLAMP_S : CLAMP_T))) {
            continue;
        }
        n = uv_split(poly, n, edge, &in, past, &m);
        for (i = 1; i + 1 < m; i++) {
            if (!sTexInfo.over_shade) { // the shade under it shows there
                sShadeAdditive = keep_face_texture();
                draw_untextured(&sTexInfo, &past[0], &past[i], &past[i + 1], screen_area2(&past[0], &past[i], &past[i + 1]), 0);
                sShadeAdditive = FALSE;
            }
        }
        if (n < 3) {
            return;
        }
        if (in != poly) {
            swap = poly;
            poly = next;
            next = swap;
        }
    }
    // The pieces over the texture lie within one texture tile, and their cut edges are
    // boundaries a whole-texture sprite would stick out of: a cut-out of the texture fits them
    for (i = 1; i + 1 < n && POLY_ROOM(1); i++) {
        const struct XVtx *a = &poly[0], *b = &poly[i], *c = &poly[i + 1];
        const s32 area2 = screen_area2(a, b, c);
        const u32 r = ((u32) (a->r + b->r + c->r) * 21846) >> 16;
        const u32 g = ((u32) (a->g + b->g + c->g) * 21846) >> 16;
        const u32 bl = ((u32) (a->b + b->b + c->b) * 21846) >> 16;

        if (area2 == 0) {
            continue;
        }
        if (crop_emit(&sTileCtx[CTX_SLAVE], &sTexInfo, a, b, c, 0x8000 | ((bl >> 3) << 10) | ((g >> 3) << 5) | (r >> 3), CROP_MIN_AREA2_CLAMPED,
                      &sPolys[sPolyCount])) {
            sPolyCount++;
            continue;
        }
        draw_textured(a, b, c, NULL, INTERIOR_FROM_NBR, area2, 0);
    }
}

// A vertex clip_polygon() put on the near plane (give or take rounding)
#define ON_NEAR(v) ((v)->cw <= NEAR_CW + 16)

// nbr: as for tile_plan()
static void cmd_tri(const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2,
                    const struct XVtx *const *nbr) {
    const u32 any = v0->out | v1->out | v2->out;
    struct XVtx *poly;
    s32 n = 3, i;

    sTris++;
    if (any == 0) {
        draw_tri(v0, v1, v2, nbr, INTERIOR_FROM_NBR);
        return;
    }
    if (v0->out & v1->out & v2->out) {
        return; // all outside the same plane
    }
    sClip[0][0] = *v0;
    sClip[0][1] = *v1;
    sClip[0][2] = *v2;
    poly = clip_polygon(&n, any);
    if (n < 3) {
        return;
    }
    for (i = 0; i < n; i++) {
        struct XVtx *v = &poly[i];
        s32 x, y;

        // Rounding can leave a clipped vertex a hair in front of the near plane
        project(v->cx, v->cy, v->cw < NEAR_CW / 2 ? NEAR_CW / 2 : v->cw, &x, &y);
        v->x = x;
        v->y = y;
    }
    // A fan of pieces: tiles may hang out across the fan's diagonals and the polygon's other
    // edges (the neighbours are lost), but not out of an edge the near plane cut, whose
    // vertices both lie on it: there a tile hangs out behind the camera, where it cannot be
    // drawn (the water and walls next to the camera kept losing pieces)
    for (i = 1; i + 1 < n; i++) {
        const struct XVtx *a = &poly[0], *b = &poly[i], *c = &poly[i + 1];
        u32 interior = ALL_EDGES;

        // EDGE_V is a-b, EDGE_U a-c, EDGE_UV b-c (see tile_plan())
        if (i == 1 && ON_NEAR(a) && ON_NEAR(b)) {
            interior &= ~EDGE_V;
        }
        if (i + 2 == n && ON_NEAR(a) && ON_NEAR(c)) {
            interior &= ~EDGE_U;
        }
        if (ON_NEAR(b) && ON_NEAR(c)) {
            interior &= ~EDGE_UV;
        }
        draw_tri(a, b, c, NULL, interior);
    }
}

// ---- Triangle batches ----
// G_TRI1 commands are collected until the next other command (all of them use the same vertex
// buffer and texture), so that each triangle knows which of its edges are interior: shared
// with a neighbour that carries on the same texture mapping (see "Tiled textures").
#define MAX_BATCH 32 // a bit each in flush_tris()
static u8 sBatch[MAX_BATCH][3]; // sVtx indices
static s32 sBatchCount;

// Index of the lowest set bit of x (nonzero), with a de Bruijn sequence: no loops, no shifts
// by a variable amount
static inline s32 lowest_bit(u32 x) {
    static const u8 sIndex[32] = {
        0, 1, 28, 2, 29, 14, 24, 3, 30, 22, 20, 15, 25, 17, 4, 8,
        31, 27, 13, 23, 21, 19, 16, 7, 26, 12, 18, 6, 11, 5, 10, 9,
    };
    return sIndex[((x & -x) * 0x077CB531u) >> 27];
}

// Sum of the vertex indices of the first triangle in a set of batch bits
static inline s32 opp_sum(u32 bits) {
    const u8 *o = sBatch[lowest_bit(bits)];

    return o[0] + o[1] + o[2];
}

// The polygons from first on were drawn in screen space (orthographic). Before anything in
// perspective it is the sky: behind everything. After, text, menus and the HUD: over everything.
// Both in display list order (sat_render_polys()).
// The VDP1 has 50% mesh only, and blending by a constant alpha of 75% or more (solid: the intro
// letter and its text have 200) looks closer opaque; text strokes are a pixel wide, in mesh
// half of them would be gone. Not so in perspective: shadows have 200 too.
static void mark_screen_space(s32 first, s32 solid) {
    const u16 depth = sPerspDrawn ? SAT_DEPTH_OVERLAY : SAT_DEPTH_BACKGROUND;
    const u8 keep = solid ? (u8) ~SAT_TEX_XLU : 0xFF;
    s32 k;

    for (k = first; k < sPolyCount; k++) {
        sPolys[k].depth = depth;
        sPolys[k].tfmt &= keep;
        if (solid && sPolys[k].tex == SAT_TEX_UNTEXTURED_XLU) {
            sPolys[k].tex = NULL;
        }
    }
}

#if SAT_LOWTEX
#include "gfx_native.inc"

// The batch's triangles in one tight loop, when none of them needs more than a Gouraud polygon
// in the texture's average color (what draw_textured() does with SAT_LOWTEX, without the
// neighbours, plans and checks): FALSE if the batch must take the general path.
static s32 fast_batch(void) {
    const s32 textured = sTextureOn && sCombineTexel && sTexInfo.tex != NULL;
    u32 c = 0xFFFFFF, xlu, depth_mode, tfmt;
    s32 k;

    if (sOrtho) {
        return FALSE;
    }
    if (textured) {
        // Compromise: a cut-out that repeats (fences, grates) is a flat polygon in the average
        // color of its opaque texels. Clamped ones stay sprites (trees: clamp_sprite()), and so
        // do characters' (Lakitu's eyes repeat, and were a gray box: white and black averaged).
        if ((sTexInfo.cutout && (sTexInfo.clamp == (CLAMP_S | CLAMP_T) || actor_dl())) || sTexInfo.over_shade || sTileMirror
            || sTexInfo.w == 0 || sTexInfo.h == 0 || keep_face_texture()) {
            return FALSE;
        }
        sTexInfo.rim_clear = sTexInfo.cutout ? FALSE : tex_rim_clear(&sTexInfo);
        if (sTexInfo.rim_clear) {
            return FALSE;
        }
        if (!tex_average(&sAvgCache[CTX_SLAVE], &sTexInfo, &c)) {
            sTris += sBatchCount;
            return TRUE; // all transparent: nothing to draw
        }
        xlu = sTexInfo.fmt & SAT_TEX_XLU;
    } else {
        if (sShadeSrc != 0) {
            return FALSE;
        }
        xlu = sXlu;
    }
    depth_mode = sTexInfo.depth_mode;
    tfmt = SAT_TEX_NONE | xlu;
    if (sCapActive) {
        cap_tris(textured, c >> 16, (c >> 8) & 0xFF, c & 0xFF, xlu, depth_mode);
    }
    {
        const u32 cr = c >> 16, cg = (c >> 8) & 0xFF, cb = c & 0xFF;
        const u32 cull = sGeometryMode & G_CULL_BACK;

        for (k = 0; k < sBatchCount; k++) {
            const u8 *t = sBatch[k];
            const struct XVtx *v[3];
            s32 cross, j;
            u32 rgb5[3][3], avg[3] = { 0, 0, 0 };
            struct SatPoly *p;

            if (cull_tri(t[0], t[1], t[2])) {
                sTris++;
                continue;
            }
            v[0] = &sVtx[t[0]];
            v[1] = &sVtx[t[1]];
            v[2] = &sVtx[t[2]];
            if (v[0]->out | v[1]->out | v[2]->out) {
                cmd_tri(v[0], v[1], v[2], NULL); // clipped: the general path
                continue;
            }
            sTris++;
            cross = (s16) (v[1]->x - v[0]->x) * (s16) (v[2]->y - v[0]->y)
                    - (s16) (v[1]->y - v[0]->y) * (s16) (v[2]->x - v[0]->x);
            if ((cross >= 0 && cull) || off_screen(v[0], v[1], v[2])) {
                sCulled++;
                continue;
            }
            if (iabs(cross) > SPLIT_SIMPLE_AREA2) {
                draw_tri(v[0], v[1], v[2], NULL, ALL_EDGES); // big: split for sorting
                continue;
            }
            if (!POLY_ROOM(1)) {
                return TRUE;
            }
            for (j = 0; j < 3; j++) {
                const u32 r = textured ? MODULATE(cr, v[j]->r) : v[j]->r;
                const u32 g = textured ? MODULATE(cg, v[j]->g) : v[j]->g;
                const u32 b = textured ? MODULATE(cb, v[j]->b) : v[j]->b;

                avg[0] += r;
                avg[1] += g;
                avg[2] += b;
                rgb5[j][0] = r >> 3;
                rgb5[j][1] = g >> 3;
                rgb5[j][2] = b >> 3;
            }
            for (j = 0; j < 3; j++) {
                avg[j] = ((avg[j] * 21846) >> 16) >> 3;
            }
            p = &sPolys[sPolyCount++];
            {
                u32 sh[3];

                for (j = 0; j < 3; j++) {
                    s32 r = (s32) rgb5[j][0] - (s32) avg[0] + 16, g = (s32) rgb5[j][1] - (s32) avg[1] + 16,
                        b = (s32) rgb5[j][2] - (s32) avg[2] + 16;

                    r = r < 0 ? 0 : (r > 31 ? 31 : r);
                    g = g < 0 ? 0 : (g > 31 ? 31 : g);
                    b = b < 0 ? 0 : (b > 31 ? 31 : b);
                    sh[j] = 0x8000 | (b << 10) | (g << 5) | r;
                }
                SHADE_PAIR(p, 0) = (sh[0] << 16) | sh[1];
                SHADE_PAIR(p, 2) = (sh[2] << 16) | sh[2];
            }
            p->xy[0] = XY(v[0]);
            p->xy[1] = XY(v[1]);
            p->xy[2] = p->xy[3] = XY(v[2]);
            {
                const u32 base = 0x8000 | (avg[2] << 10) | (avg[1] << 5) | avg[0];
                u32 d;

                if (depth_mode == DEPTH_NEAREST) {
                    d = MIN(v[0]->cw, MIN(v[1]->cw, v[2]->cw)) >> 8;
                } else if (depth_mode == DEPTH_FARTHEST) {
                    d = MAX(v[0]->cw, MAX(v[1]->cw, v[2]->cw)) >> 8;
                } else {
                    d = mulhi(v[0]->cw + v[1]->cw + v[2]->cw, 5592405);
                }
                DEPTH_COLOR(p) = (d << 16) | base;
            }
            p->tex = (tfmt & SAT_TEX_XLU) ? SAT_TEX_UNTEXTURED_XLU : NULL;
            p->tfmt = tfmt;
        }
    }
    return TRUE;
}
#endif

// Screen space (the sky, the HUD, dialog text): two triangles that together map a whole
// texture, corner to corner, are one sprite. The general path tiled each triangle on its own
// (the sky took 3.7 ms of the slave for its nine tiles).
// The texture corner a vertex sits on: 0 (0,0), 1 (w,0), 2 (w,h), 3 (0,h); -1 if none
static inline s32 tex_corner(const struct XVtx *v, s32 w, s32 h) {
    const s32 right = v->s >= w - 1 && v->s <= w + 1, bottom = v->t >= h - 1 && v->t <= h + 1;

    if (!right && iabs(v->s) > 1) {
        return -1;
    }
    if (!bottom && iabs(v->t) > 1) {
        return -1;
    }
    return bottom ? (right ? 2 : 3) : (right ? 1 : 0);
}

// The quad of batch triangles k and k + 1 by texture corner, FALSE if they are not one
static s32 ortho_quad(s32 k, const struct XVtx **c) {
    const u8 *a = sBatch[k], *b = sBatch[k + 1];
    u32 seen = 0, idx[4];
    s32 n = 0, j, shared = 0;

    for (j = 0; j < 3; j++) {
        idx[n++] = a[j];
    }
    for (j = 0; j < 3; j++) {
        if (b[j] == a[0] || b[j] == a[1] || b[j] == a[2]) {
            shared++;
        } else {
            idx[3] = b[j];
        }
    }
    if (shared != 2) {
        return FALSE;
    }
    for (j = 0; j < 4; j++) {
        const struct XVtx *v = &sVtx[idx[j]];
        const s32 corner = tex_corner(v, sTexInfo.w, sTexInfo.h);

        if (corner < 0 || (seen & (1u << corner)) || v->out != 0) {
            return FALSE;
        }
        seen |= 1u << corner;
        c[corner] = v;
    }
    return TRUE;
}

static s32 ortho_quads(void) {
    const struct XVtx *c[4];
    const s32 smooth = (sGeometryMode & G_SHADING_SMOOTH) != 0;
    s32 k, j;

    if (!(sTextureOn && sCombineTexel && sTexInfo.tex != NULL) || sTileMirror || sTexInfo.over_shade
        || (sBatchCount & 1) || sTexInfo.w == 0 || sTexInfo.h == 0 || (sTexInfo.w & 7) != 0 || sTexInfo.w > 255
        || sTexInfo.h > 255 || !POLY_ROOM(sBatchCount >> 1)) {
        return FALSE;
    }
    for (k = 0; k < sBatchCount; k += 2) {
        if (!ortho_quad(k, c)) {
            return FALSE;
        }
    }
    for (k = 0; k < sBatchCount; k += 2) {
        const struct XVtx *const *t = (const struct XVtx *const *) c;
        const struct XVtx *v0 = &sVtx[sBatch[k][0]], *v1 = &sVtx[sBatch[k][1]], *v2 = &sVtx[sBatch[k][2]];
        const s32 cross = (s16) (v1->x - v0->x) * (s16) (v2->y - v0->y) - (s16) (v1->y - v0->y) * (s16) (v2->x - v0->x);
        struct SatPoly *p;
        s32 cx, cy;
        u16 sh[4];

        ortho_quad(k, c);
        sTris += 2;
        if (cross >= 0 && (sGeometryMode & G_CULL_BACK)) {
            sCulled += 2;
            continue;
        }
        // The scissor box: small quads (text glyphs, see draw_tri()) by their center, big ones
        // (sky tiles reaching past the screen edge) only when wholly outside
        {
            const s32 x0 = MIN(MIN(t[0]->x, t[1]->x), MIN(t[2]->x, t[3]->x)), x1 = MAX(MAX(t[0]->x, t[1]->x), MAX(t[2]->x, t[3]->x));
            const s32 y0 = MIN(MIN(t[0]->y, t[1]->y), MIN(t[2]->y, t[3]->y)), y1 = MAX(MAX(t[0]->y, t[1]->y), MAX(t[2]->y, t[3]->y));

            cx = (x0 + x1) >> 1;
            cy = (y0 + y1) >> 1;
            if (x1 < sScissor[0] || x0 >= sScissor[2] || y1 < sScissor[1] || y0 >= sScissor[3]) {
                continue;
            }
            if (x1 - x0 <= 32 && y1 - y0 <= 32
                && (cx < sScissor[0] || cx >= sScissor[2] || cy < sScissor[1] || cy >= sScissor[3])) {
                continue;
            }
        }
        for (j = 0; j < 4; j++) {
            const struct XVtx *v = smooth ? t[j] : v0;

            // G_CC_DECALRGBA ignores them: the act selector's wood sign has (0, 0, 127) there
            sh[j] = !sCombineShade || (v->r & v->g & v->b) == 255 ? SAT_SHADE_NEUTRAL : shade_entry(v->r, v->g, v->b);
        }
        p = &sPolys[sPolyCount++];
        for (j = 0; j < 4; j++) {
            p->xy[j] = XY(t[j]);
        }
        SHADE_PAIR(p, 0) = ((u32) sh[0] << 16) | sh[1];
        SHADE_PAIR(p, 2) = ((u32) sh[2] << 16) | sh[3];
        DEPTH_COLOR(p) = 0x8000;
        p->tex = sTexInfo.tex;
        TEX_SIZE(p) = ((u32) sTexInfo.w << 16) | sTexInfo.h;
        p->tfmt = sTexInfo.fmt & ~SAT_TEX_CROP;
        p->crop[0] = sTexInfo.w >> 3;
        p->crop[1] = sTexInfo.h;
        p->tint = sTexInfo.tint;
    }
    return TRUE;
}

static void flush_tris(void) {
    // For every vertex, the triangles of the batch that use it, as bits
    u32 uses[SVTX_COUNT];
    u32 bit;
    s32 k;
    const s32 first = sPolyCount;

#if SAT_LOWTEX
    if (fast_batch()) {
        sBatchCount = 0;
        // Decals sort a bit nearer, as below
        if ((sOtherModeL & ZMODE_DEC) == ZMODE_DEC && sTextureOn) {
            sPerspDrawn = TRUE;
            for (k = first; k < sPolyCount; k++) {
                const u32 depth = sPolys[k].depth;

                sPolys[k].depth = depth > DECAL_BIAS ? depth - DECAL_BIAS : 1;
            }
        }
        sPerspDrawn = TRUE;
        return;
    }
    if (sOrtho && !sCapActive && ortho_quads()) {
        sBatchCount = 0;
        mark_screen_space(first, sSolid);
        return;
    }
#endif
    // Neighbours and tiles read any vertex of the batch: none may be left out
    cull_flush();
#if SAT_LOWTEX
    if (sCapActive && !sCapFail && !cap_sprites()) {
        gSatNatStats[5] = 3 + (sOrtho ? 10 : 0) + (sTexInfo.cutout ? 20 : 0) + (sTexInfo.over_shade ? 40 : 0) + (sShadeSrc ? 80 : 0);
        sCapFail = TRUE; // more than flat polygons and sprites: stays interpreted
    }
#endif
    for (k = 0; k < (s32) SVTX_COUNT; k++) {
        uses[k] = 0;
    }
    for (k = 0, bit = 1; k < sBatchCount; k++, bit <<= 1) {
        uses[sBatch[k][0]] |= bit;
        uses[sBatch[k][1]] |= bit;
        uses[sBatch[k][2]] |= bit;
    }
    for (k = 0, bit = 1; k < sBatchCount; k++, bit <<= 1) {
        const u8 *t = sBatch[k];
        const struct XVtx *a = &sVtx[t[0]], *b = &sVtx[t[1]], *c = &sVtx[t[2]];
        // Neighbours across each edge (see EDGE_*)
        const u32 nu = uses[t[0]] & uses[t[2]] & ~bit, nv = uses[t[0]] & uses[t[1]] & ~bit,
                  nuv = uses[t[1]] & uses[t[2]] & ~bit;
        const struct XVtx *nbr[3];

        // The neighbour's third vertex: the sum of its indices minus the shared two
        nbr[0] = nu != 0 ? &sVtx[opp_sum(nu) - t[0] - t[2]] : NULL;
        nbr[1] = nv != 0 ? &sVtx[opp_sum(nv) - t[0] - t[1]] : NULL;
        nbr[2] = nuv != 0 ? &sVtx[opp_sum(nuv) - t[1] - t[2]] : NULL;
        cmd_tri(a, b, c, nbr);
    }
    sBatchCount = 0;
    if (sOrtho) {
        mark_screen_space(first, sSolid);
    } else {
        sPerspDrawn = TRUE;
        // Decals and cut-outs lie on other surfaces (Lakitu's eyes on his head, shadows on the
        // ground), which the N64 z-buffer sorts out by a hair: here they sort a bit nearer
        if ((sTexInfo.cutout || (sOtherModeL & ZMODE_DEC) == ZMODE_DEC) && sTextureOn) {
            for (k = first; k < sPolyCount; k++) {
                const u32 depth = sPolys[k].depth;

                sPolys[k].depth = depth > DECAL_BIAS ? depth - DECAL_BIAS : 1;
            }
        }
    }
}

// ---- Texture rectangles ----
// gSPTextureRectangle (the HUD, the intro letter's signature): a screen-space rectangle with
// texel steps per pixel. Drawn as two orthographic triangles.
static void cmd_texrect(u32 w0, u32 w1, u32 st, u32 step, s32 flip) {
    // 10.2 pixels, xh and yh exclusive; copy mode includes them and steps 4 texels a pixel
    const s32 copy = (sOtherModeH & (3 << G_MDSFT_CYCLETYPE)) == G_CYC_COPY;
    const s32 xl = (w1 >> 12) & 0xFFF, yl = w1 & 0xFFF;
    const s32 xh = ((w0 >> 12) & 0xFFF) + (copy ? 4 : 0), yh = (w0 & 0xFFF) + (copy ? 4 : 0);
    const s32 dsdx = (s16) (step >> 16) >> (copy ? 2 : 0), dtdy = (s16) step; // 5.10
    const s32 s0 = (s16) (st >> 16), t0 = (s16) st;                          // 10.5
    // Flipped, s goes down and t across
    const s32 sx = flip ? 0 : dsdx, sy = flip ? dsdx : 0, tx = flip ? dtdy : 0, ty = flip ? 0 : dtdy;
    const struct TexInfo saved = sTexInfo;
    const u32 geometry = sGeometryMode;
    const s32 ortho = sOrtho, textureOn = sTextureOn, combineTexel = sCombineTexel, first = sPolyCount;
    struct XVtx v[4];
    s32 k;

    if (xh <= xl || yh <= yl || sTexInfo.tex == NULL) {
        return;
    }
    // Corners clockwise from the top left, as clip coordinates at w = ORTHO_SHIFT's 16 units
    for (k = 0; k < 4; k++) {
        const s32 right = k == 1 || k == 2, bottom = k >= 2;
        const s32 x = right ? xh : xl, y = bottom ? yh : yl;

        v[k].cw = 1 << (8 + ORTHO_SHIFT);
        v[k].cx = (x - 4 * SCREEN_HALF_W) * (v[k].cw / 4) / SCREEN_HALF_W;
        v[k].cy = -(y - 3 * SCREEN_HALF_W) * (v[k].cw / 3) / SCREEN_HALF_W;
        v[k].x = (x >> 2) - SCREEN_HALF_W;
        v[k].y = (y >> 2) - SCREEN_HALF_W * 3 / 4;
        // Texels (10.5): pixels (10.2) * step (5.10) >> 7
        v[k].s = (s0 + (((x - xl) * sx + (y - yl) * sy) >> 7)) >> 5;
        v[k].t = (t0 + (((x - xl) * tx + (y - yl) * ty) >> 7)) >> 5;
        v[k].out = 0;
        v[k].r = v[k].g = v[k].b = 0xFF;
    }
    // Copy mode skips the combiner and the blender: no tint, no translucency
    if (copy) {
        sTexInfo.fmt &= SAT_TEX_FMT;
    }
    sTris += 2;
#if SAT_LOWTEX
    // The whole texture, unflipped (HUD glyphs): one sprite
    if (!flip && !sTileMirror && sTexInfo.w <= 255 && sTexInfo.h <= 255
        && (sTexInfo.w & 7) == 0 && iabs(v[0].s) <= 1 && iabs(v[0].t) <= 1 && iabs(v[2].s - sTexInfo.w) <= 1
        && iabs(v[2].t - sTexInfo.h) <= 1 && POLY_ROOM(1)) {
        struct SatPoly *p = &sPolys[sPolyCount++];

        for (k = 0; k < 4; k++) {
            p->xy[k] = XY(&v[k]);
        }
        SHADE_PAIR(p, 0) = (SAT_SHADE_NEUTRAL << 16) | SAT_SHADE_NEUTRAL;
        SHADE_PAIR(p, 2) = (SAT_SHADE_NEUTRAL << 16) | SAT_SHADE_NEUTRAL;
        DEPTH_COLOR(p) = 0x8000;
        p->tex = sTexInfo.tex;
        TEX_SIZE(p) = ((u32) sTexInfo.w << 16) | sTexInfo.h;
        p->tfmt = sTexInfo.fmt & ~SAT_TEX_CROP;
        p->crop[0] = sTexInfo.w >> 3;
        p->crop[1] = sTexInfo.h;
        p->tint = sTexInfo.tint;
        sOrtho = TRUE;
        mark_screen_space(first, sSolid || copy);
        sTexInfo = saved;
        sOrtho = ortho;
        return;
    }
#endif
    sGeometryMode &= ~G_CULL_BOTH;
    sOrtho = sTextureOn = sCombineTexel = TRUE;
    sTexInfo.ortho = TRUE;
    draw_tri(&v[0], &v[1], &v[2], NULL, ALL_EDGES);
    draw_tri(&v[0], &v[2], &v[3], NULL, ALL_EDGES);
    mark_screen_space(first, sSolid || copy);
    sTexInfo = saved;
    sGeometryMode = geometry;
    sOrtho = ortho;
    sTextureOn = textureOn;
    sCombineTexel = combineTexel;
}

// ---- Display list ----

// Time per command class. The timer is only read when the class changes (vertex and
// triangle commands come in runs), so profiling costs next to nothing.
enum { PROF_VTX, PROF_TRI, PROF_MTX, PROF_OTHER, PROF_NAT };

static u32 sProfClass;
static u16 sProfLast;

static void prof_switch(u32 cls) {
    const u16 now = sat_ticks();

    gSatGfxTicks[sProfClass] += (u16) (now - sProfLast);
    sProfLast = now;
    sProfClass = cls;
}

#if SAT_INSTR
#define PROF(cls)                 \
    do {                          \
        if (sProfClass != (cls)) { \
            prof_switch(cls);     \
        }                         \
    } while (0)
#else
#define PROF(cls) do { } while (0)
#endif

// The render tile's flags from the render mode, the combiner and the colors it reads.
// sTint: white (or close: the text's 255) is no tint. sSolid: see flush_tris().
static void update_flags(void) {
    const u32 c = sTintSrc == G_CCMUX_ENVIRONMENT ? sEnvColor : sPrimColor;
    const u32 r = c >> 24, g = (c >> 16) & 0xFF, b = (c >> 8) & 0xFF;

    if (sTintSrc == 0 || (r >= 0xF0 && g >= 0xF0 && b >= 0xF0)) {
        sTint = 0;
        sTexInfo.tint = 0xFF;
    } else {
        sTint = SAT_TEX_TINT;
        sTexInfo.tint = (r & 0xE0) | ((g >> 3) & 0x1C) | (b >> 6);
    }
    sSolid = sAlphaSrc != 0 && ((sAlphaSrc == G_ACMUX_ENVIRONMENT ? sEnvColor : sPrimColor) & 0xFF) >= 192;
    sTexInfo.fmt = (sTexInfo.fmt & SAT_TEX_FMT) | sXlu | sTint;
}

// G_SETFILLCOLOR; the frame's back screen color (struct SatPolyList.back_color)
static u32 sFillColor, sBackColor;

static void run_dl(const Gfx *dl) {
    const Gfx *stack[MAX_DL_DEPTH];
    s32 sp = 0;
    s32 budget = MAX_COMMANDS;

    while (dl != NULL) {
        const u32 w0 = dl->words.w0;
        const uintptr_t w1 = dl->words.w1;
        // F3D defines its immediate opcodes as negative numbers (G_IMMFIRST - n), so compare
        // everything as an unsigned byte
        const u32 op = w0 >> 24;

        if (--budget == 0) {
            gSatDlOverruns++;
            break;
        }
        if (op == (u8) G_TRI1) {
            if (sBatchCount == MAX_BATCH) {
                PROF(PROF_TRI);
                flush_tris();
            }
            sBatch[sBatchCount][0] = ((w1 >> 16) & 0xFF) / 10;
            sBatch[sBatchCount][1] = ((w1 >> 8) & 0xFF) / 10;
            sBatch[sBatchCount][2] = (w1 & 0xFF) / 10;
            sBatchCount++;
            dl++;
            continue;
        }
        if (sBatchCount != 0) {
            PROF(PROF_TRI);
            flush_tris();
        }
        if (op == (u8) G_VTX) {
            PROF(PROF_VTX);
            cmd_vtx((const Vtx *) w1, ((w0 >> 20) & 0xF) + 1, (w0 >> 16) & 0xF);
            dl++;
            continue;
        }
        if (op == (u8) G_MTX) {
            PROF(PROF_MTX);
            cull_flush();
#if SAT_LOWTEX
            if (sCapActive) {
                gSatNatStats[5] = 4;
                sCapFail = TRUE;
            }
#endif
            cmd_mtx((w0 >> 16) & 0xFF, (const Mtx *) w1);
            dl++;
            continue;
        }
        PROF(PROF_OTHER);
        switch (op) {
            case (u8) G_POPMTX:
                cull_flush();
#if SAT_LOWTEX
                if (sCapActive) {
                    sCapFail = TRUE;
                }
#endif
                if (sMvTop > 0) {
                    sMvTop--;
                    sMvpDirty = sLightDirty = TRUE;
                }
                break;
            case (u8) G_DL:
                if (sp == 0) {
                    sTopDl = w1;
                }
#if SAT_LOWTEX
                if ((const Gfx *) w1 == dl_shadow_9_verts && !sCapActive && shadow_sprite()) {
                    dl++;
                    continue;
                }
#if SAT_INSTR
                if (sp == 0 && ((w0 >> 16) & 0xFF) == G_DL_PUSH) {
                    s32 i;
                    const u16 now = sat_ticks();

                    if (sDlStat >= 0) {
                        gSatDlStats[sDlStat][2] += (u16) (now - sDlStatT0);
                    }
                    sDlStatT0 = now;

                    for (i = 0; i < DL_STATS && gSatDlStats[i][0] != 0 && gSatDlStats[i][0] != w1; i++) {
                    }
                    sDlStat = i < DL_STATS ? i : -1;
                    if (i < DL_STATS) {
                        gSatDlStats[i][0] = w1;
                    }
                }
#endif
                // Called from the master list: a static mesh, compiled or to be captured
                // (sOrtho is only brought up to date with the matrices when they are used)
                if (SAT_NATIVE && sp == 0 && sMvpDirty && ((w0 >> 16) & 0xFF) == G_DL_PUSH) {
                    update_mvp();
                }
                if (SAT_NATIVE && sp == 0 && !gSatNativeOff && nat_init() && !sCapActive && !sOrtho && ((w0 >> 16) & 0xFF) == G_DL_PUSH && w1 >= CART_START
                    && w1 < CART_END) {
                    struct NatMesh *m = nat_find((const Gfx *) w1, sOtherModeL, TRUE);

                    if (m != NULL && m->state == 1) {
                        PROF(PROF_NAT);
                        nat_draw(m);
                        dl++;
                        continue;
                    }
                    if (m != NULL && m->state == -1 && m->nchunks == 0) {
                        // First time seen: capture it while it is interpreted
                        m->nchunks = 1; // tried
                        cap_start(m, 1);
                    }
                }
#endif
                if (((w0 >> 16) & 0xFF) == G_DL_PUSH && sp < MAX_DL_DEPTH) {
                    stack[sp++] = dl + 1;
                }
                dl = (const Gfx *) w1;
                continue;
            case (u8) G_ENDDL:
#if SAT_LOWTEX
                if (sCapActive && sp == sCapDepth) {
                    cap_finish();
                }
#endif
                dl = sp > 0 ? stack[--sp] : NULL;
                continue;
            case (u8) G_SETGEOMETRYMODE:
                cull_flush();
#if SAT_LOWTEX
                if (w1 & G_CULL_BACK) {
                    sCapCullSet = TRUE;
                }
#endif
                sGeometryMode |= w1;
                break;
            case (u8) G_CLEARGEOMETRYMODE:
                cull_flush();
#if SAT_LOWTEX
                if (w1 & G_CULL_BACK) {
                    sCapCullSet = TRUE;
                }
#endif
                sGeometryMode &= ~w1;
                break;
            case (u8) G_SETSCISSOR:
                // 10.2 pixels from the top left corner: ulx, uly in w0, lrx, lry in w1
                sScissor[0] = (s32) (((w0 >> 12) & 0xFFF) >> 2) - SCREEN_HALF_W;
                sScissor[1] = (s32) ((w0 & 0xFFF) >> 2) - SCREEN_HALF_W * 3 / 4;
                sScissor[2] = (s32) (((w1 >> 12) & 0xFFF) >> 2) - SCREEN_HALF_W;
                sScissor[3] = (s32) ((w1 & 0xFFF) >> 2) - SCREEN_HALF_W * 3 / 4;
                break;
            case (u8) G_TEXRECT:
            case (u8) G_TEXRECTFLIP:
#if SAT_LOWTEX
                if (sCapActive) {
                    sCapFail = TRUE;
                }
#endif
                // Two more words follow: s, t and the steps (G_RDPHALF_2, G_RDPHALF_CONT)
                cmd_texrect(w0, w1, dl[1].words.w1, dl[2].words.w1, op == (u8) G_TEXRECTFLIP);
                dl += 3;
                continue;
            case (u8) G_SETOTHERMODE_H: {
                const u32 shift = (w0 >> 8) & 0xFF, len = w0 & 0xFF;
                const u32 mask = (len >= 32 ? 0xFFFFFFFF : (1u << len) - 1) << shift;

                sOtherModeH = (sOtherModeH & ~mask) | (w1 & mask);
                break;
            }
            case (u8) G_SETOTHERMODE_L: {
                // Bits shift .. shift + len - 1 of the low word; the render mode is in there
                const u32 shift = (w0 >> 8) & 0xFF, len = w0 & 0xFF;
                const u32 mask = (len >= 32 ? 0xFFFFFFFF : (1u << len) - 1) << shift;

                sOtherModeL = (sOtherModeL & ~mask) | (w1 & mask);
                // Cut-outs (G_RM_AA_ZB_TEX_EDGE): coverage times texel alpha
                sTexInfo.cutout = (sOtherModeL & CVG_X_ALPHA) != 0;
                // Translucent surfaces (water, shadows, smoke) blend with what is behind: forced
                // blending of the input color with memory by alpha (cycle 2 blender: CLR_MEM *
                // 1MA). FORCE_BL alone is no sign, G_RM_OPA_SURF has it too (the sky).
                sXlu = ((sOtherModeL & FORCE_BL) && ((sOtherModeL >> 20) & 3) == G_BL_CLR_MEM
                        && ((sOtherModeL >> 16) & 3) == G_BL_1MA)
                           ? SAT_TEX_XLU
                           : 0;
                // How its polygons sort (corner_depth()): cut-outs by their nearest corner, the rest
                // by the mean. Not water by its farthest: then the lake bed under it, once the
                // underlays closed its gaps, hid the water altogether.
                sTexInfo.depth_mode = sTexInfo.cutout ? DEPTH_NEAREST : DEPTH_MEAN;
                update_flags();
                break;
            }
            case (u8) G_SETTIMG:
                sTimg = w1;
                break;
            case (u8) G_SETCOMBINE: {
                // Cycle 0 inputs: color a, b, c, d and alpha a, b, c, d. Texturing is on only if
                // the combiner reads a texel: SM64 often leaves the texture loaded and on for
                // shade-only materials (Mario's arms come after his textured face).
                const u32 a = (w0 >> 20) & 0xF, c = (w0 >> 15) & 0x1F, b = (w1 >> 28) & 0xF, d = (w1 >> 15) & 7;
                const u32 aa = (w0 >> 12) & 7, ac = (w0 >> 9) & 7, ab = (w1 >> 12) & 7, ad = (w1 >> 9) & 7;

                sCombineTexel = a == G_CCMUX_TEXEL0 || a == G_CCMUX_TEXEL1 || b == G_CCMUX_TEXEL0
                                || b == G_CCMUX_TEXEL1 || c == G_CCMUX_TEXEL0 || c == G_CCMUX_TEXEL1
                                || c == G_CCMUX_TEXEL0_ALPHA || c == G_CCMUX_TEXEL1_ALPHA || d == G_CCMUX_TEXEL0
                                || d == G_CCMUX_TEXEL1 || aa == G_ACMUX_TEXEL0 || aa == G_ACMUX_TEXEL1
                                || ab == G_ACMUX_TEXEL0 || ab == G_ACMUX_TEXEL1 || ac == G_ACMUX_TEXEL0
                                || ac == G_ACMUX_TEXEL1 || ad == G_ACMUX_TEXEL0 || ad == G_ACMUX_TEXEL1;
                // Highlights ((prim - shade) * texel + shade, G_CC_HILITERGB(A): Goddard's Mario
                // head) take the texel's coordinates from the normals (G_TEXTURE_GEN), which is not
                // done here: the shade alone, the face without its shine. Times the texture as
                // it came, it was black (the shine texture is dark but for its spot).
                if (a == G_CCMUX_PRIMITIVE && b == G_CCMUX_SHADE && c == G_CCMUX_TEXEL0 && d == G_CCMUX_SHADE) {
                    sCombineTexel = FALSE;
                }
                sCombineShade = a == G_CCMUX_SHADE || b == G_CCMUX_SHADE || c == G_CCMUX_SHADE
                                || c == G_CCMUX_SHADE_ALPHA || d == G_CCMUX_SHADE;
                // Texel times the environment or primitive color (G_CC_FADEA: text): (a - 0) * c + 0
                // with a texel and the other a constant. 0 is 15 in a and b, 7 in d.
                // (texel - shade) * texel alpha + shade: Mario's eyes, mustache, sideburns, cap logo,
                // transparent where the skin shows (see draw_tri())
                sTexInfo.over_shade = a == G_CCMUX_TEXEL0 && b == G_CCMUX_SHADE && c == G_CCMUX_TEXEL0_ALPHA && d == G_CCMUX_SHADE;
                sTintSrc = 0;
                if (b == 15 && d == 7) {
                    const u32 k = a == G_CCMUX_TEXEL0 ? c : (c == G_CCMUX_TEXEL0 ? a : 0);

                    if (k == G_CCMUX_ENVIRONMENT || k == G_CCMUX_PRIMITIVE) {
                        sTintSrc = k;
                    }
                }
                // Untextured: shade times a constant ((a - 0) * c + 0, G_CC_FADE: the dialog box
                // and the pause menu's darkening, white vertices times a black environment color),
                // or just the constant (0, 0, 0, d: G_CC_PRIMITIVE). See shade_color().
                sShadeSrc = 0;
                sShadeOnlyConst = FALSE;
                if (b == 15 && d == 7) {
                    const u32 k = a == G_CCMUX_SHADE ? c : (c == G_CCMUX_SHADE ? a : 0);

                    if (k == G_CCMUX_ENVIRONMENT || k == G_CCMUX_PRIMITIVE) {
                        sShadeSrc = k;
                    }
                } else if (a == 15 && b == 15 && c == 31 && (d == G_CCMUX_ENVIRONMENT || d == G_CCMUX_PRIMITIVE)) {
                    sShadeSrc = d;
                    sShadeOnlyConst = TRUE;
                }
                // Alpha (aa - 0) * ac + 0 with ac a constant: the blend is by at most that
                sAlphaSrc = 0;
                if (ab == 7 && ad == 7 && (ac == G_ACMUX_ENVIRONMENT || ac == G_ACMUX_PRIMITIVE)) {
                    sAlphaSrc = ac;
                }
                update_flags();
                break;
            }
            case (u8) G_SETFILLCOLOR:
                sFillColor = w1;
                break;
            case (u8) G_FILLRECT:
                // Only the background node's full-screen fill: it becomes the color of the
                // frame's clear polygon (sat_render.c). lrx, lry in w0, ulx, uly in w1 (10.2)
                if ((((w0 >> 12) & 0xFFF) >> 2) - (((w1 >> 12) & 0xFFF) >> 2) >= 300
                    && ((w0 & 0xFFF) >> 2) - ((w1 & 0xFFF) >> 2) >= 200) {
                    const u32 c = sFillColor & 0xFFFF; // RGBA5551

                    sBackColor = 0x8000 | ((c >> 1) & 31) << 10 | ((c >> 6) & 31) << 5 | ((c >> 11) & 31);
                }
                break;
            case (u8) G_MOVEWORD:
                // gSPNumLights (F3D: NUML(n) = (n + 1) * 32 + 0x80000000)
                if ((w0 & 0xFF) == G_MW_NUMLIGHT) {
                    s32 n = (s32) (((u32) w1 - 0x80000000u) >> 5) - 1;

                    sNumLights = n < 1 ? 1 : (n > MAX_LIGHTS ? MAX_LIGHTS : n);
                    set_lights();
                }
                break;
            case (u8) G_SETENVCOLOR:
                sEnvColor = w1;
                update_flags();
                break;
            case (u8) G_SETPRIMCOLOR:
                sPrimColor = w1;
                update_flags();
                break;
            case (u8) G_MOVEMEM: {
                cull_flush();
#if SAT_LOWTEX
                sCapLights = TRUE;
#endif
                const u32 index = (w0 >> 16) & 0xFF;

                if (index >= G_MV_L0 && index <= G_MV_L0 + 14 && !((index - G_MV_L0) & 1)) {
                    sLightRaw[(index - G_MV_L0) >> 1] = *(const Light_t *) w1;
                    set_lights();
                }
                break;
            }
            case (u8) G_LOADBLOCK:
            case (u8) G_LOADTILE:
                // SM64 sets the render tile once per material group and then swaps textures
                // with SETTIMG + LOADBLOCK, so the texture is whatever was loaded last
                mirror_undo();
                sTexInfo.tex = (const void *) sTimg;
#if SAT_LOWTEX
                sCapTexture = TRUE;
#endif
                break;
            case (u8) G_SETTILE:
                if (((w1 >> 24) & 7) == G_TX_RENDERTILE) {
                    mirror_undo();
                    sTileMirror = ((w1 & (G_TX_MIRROR << 8)) ? MIRROR_S : 0) | ((w1 & (G_TX_MIRROR << 18)) ? MIRROR_T : 0);
                    sTexInfo.fmt = (((w0 >> 21) & 7) << 2) | ((w0 >> 19) & 3) | sXlu | sTint;
                    // cms in bits 8-9, cmt in bits 18-19
                    sTexInfo.clamp = ((w1 & (G_TX_CLAMP << 8)) ? CLAMP_S : 0) | ((w1 & (G_TX_CLAMP << 18)) ? CLAMP_T : 0);
                }
                break;
            case (u8) G_SETTILESIZE:
                if (((w1 >> 24) & 7) == G_TX_RENDERTILE) {
                    mirror_undo();
                    sTexInfo.w = ((((w1 >> 12) & 0xFFF) - ((w0 >> 12) & 0xFFF)) >> 2) + 1;
                    sTexInfo.h = (((w1 & 0xFFF) - (w0 & 0xFFF)) >> 2) + 1;
                    sTexInfo.recip_s = tile_recip(sTexInfo.w);
                    sTexInfo.recip_t = tile_recip(sTexInfo.h);
                }
                break;
            case (u8) G_TEXTURE:
                cull_flush();
                sTextureOn = w0 & 0xFF; // "on" flag of gSPTexture
                sTexScaleS = (s32) (((w1 >> 16) + 1) >> 1) << 12;
                sTexScaleT = (s32) (((w1 & 0xFFFF) + 1) >> 1) << 12;
                break;
            default:
                break;
        }
        dl++;
    }
    if (sBatchCount != 0) {
        PROF(PROF_TRI);
        flush_tris();
    }
    gSatGfxCount[0] += MAX_COMMANDS - budget;
}

void sm64_export_polys(const void *displayList, struct SatPolyList *out) {
    u32 sr;

    // HWRAM while the last frame's list fitted there with room to spare
    sPolyParity ^= 1;
    if (sPolyLast + POLY_STEP_MAX <= POLY_HOT) {
        sPolys = sPolyHot[sPolyParity];
        sPolyCap = POLY_HOT;
    } else {
        sPolys = sPolyBuf[sPolyParity];
        sPolyCap = SAT_MAX_POLYS;
    }
    sTileCtx[CTX_SLAVE].cap = sPolyCap;
    sDeferred = sDeferred == sDeferredBuf[0] ? sDeferredBuf[1] : sDeferredBuf[0];
    sDeferredCount = sWorkTotal = sWorkDeferred = 0;
    sPolyCount = sVerts = sNearRejects = sCoordRejects = sTris = sCulled = sTiles = 0;
    sTileMirror = 0;
    sBackColor = 0;
    sMirrorActive = sMirrorDone = FALSE;
#if SAT_LOWTEX
    if (gSatNativeReset) {
        gSatNativeReset = 0;
        nat_wait_master();
        sNatDone = 0; // carved and cleared again by nat_init()
#if SAT_VTXCACHE
        vc_flush();
#endif
    }
#if SAT_VTXCACHE
    vc_frame();
#endif
    if (!gSatNativeOff && nat_init()) {
        nat_frame_start();
        nat_jobs_start();
    } else {
        sNatJobs = NULL;
        sNatJobCount = 0;
    }
#if SAT_INSTR
    {
        s32 i;

        for (i = 0; i < DL_STATS; i++) {
            gSatDlStats[i][0] = gSatDlStats[i][1] = gSatDlStats[i][2] = 0;
        }
        sDlStat = -1;
    }
#endif
#endif
    {
        s32 k;

        for (k = 0; k < 26; k++) {
            sCullPlane[k] = 0;
        }
        sCullPending = FALSE;
    }
    if (sShadeLut[255] == 0) {
        s32 c;
        for (c = 0; c < 256; c++) {
            sShadeLut[c] = c * 16 / 255;
        }
    }
    // mac.l saturates at 48 bits when SR.S is set. Nothing sets it, but its reset value is
    // undefined, so clear it.
    __asm__ volatile("stc sr, %0" : "=r"(sr));
    sr &= ~2u;
    __asm__ volatile("ldc %0, sr" : : "r"(sr) : "t");

    sMvTop = 0;
    if (sNumLights != 1) {
        sNumLights = 1;
        set_lights();
    }
    sGeometryMode = 0;
    sTexInfo.tex = NULL;
    sTextureOn = 0;
    sCombineTexel = sCombineShade = TRUE;
    sOtherModeL = sOtherModeH = 0;
    sTexInfo.cutout = FALSE;
    sTexInfo.depth_mode = DEPTH_MEAN;
    sXlu = 0;
    sPerspDrawn = FALSE;
    sScissor[0] = -SCREEN_HALF_W;
    sScissor[1] = -SCREEN_HALF_W * 3 / 4;
    sScissor[2] = SCREEN_HALF_W;
    sScissor[3] = SCREEN_HALF_W * 3 / 4;
    sEnvColor = sPrimColor = 0xFFFFFFFF;
    sTintSrc = sTint = sAlphaSrc = sSolid = sShadeSrc = sShadeOnlyConst = 0;
    sTexInfo.over_shade = 0;
    sTexInfo.tint = 0xFF;
    sTexInfo.fmt = SAT_TEX_NONE;
    bzero(sMvStack[0], sizeof(XMat4));
    bzero(sProj, sizeof(XMat4));
    sMvpDirty = sLightDirty = TRUE;

    sProfClass = PROF_OTHER;
    sProfLast = sat_ticks();
    run_dl(displayList);
#if SAT_INSTR
    prof_switch(PROF_OTHER);
#endif
    gSatGfxCount[1] += sVerts;
    gSatGfxCount[2] += sTris;
    gSatGfxCount[3] += sTiles;

    out->polys = sPolys;
    out->count = sPolyCount;
    // With what the master added to the last one (native meshes, sm64_nat_deferred())
    sPolyLast = sPolyCount + *SAT_UNCACHED(&gSatNatMasterAdded);
    out->nat_jobs = sNatJobs;
    out->nat_calls = sNatCalls;
    out->nat_job_count = sNatJobCount;
    out->nat_first = out->nat_count = 0;
    out->cap = sPolyCap;
    out->deferred = sDeferred;
    out->deferred_count = sDeferredCount;
    out->back_color = sBackColor;
    out->verts = sVerts;
    out->near_rejects = sNearRejects;
    out->coord_rejects = sCoordRejects;
    out->tris = sTris;
    out->culled = sCulled;
}
