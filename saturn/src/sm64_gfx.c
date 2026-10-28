// Walks the F3D display list the game built this frame (gGfxPool->buffer) and turns every
// G_TRI1 into projected VDP1 quads for sat_render.c: textured (one sprite per texture tile)
// when a texture is bound, flat-colored otherwise.
//
// Integer only: N64 Mtx are already 16.16 fixed point. Matrices follow the N64 row-vector
// convention (clip = v * MV * P).
#include <ultra64.h>
#include "game/game_init.h"
#include "sat_bridge.h"

#define MAX_DL_DEPTH 18
#define MAX_MTX_DEPTH 16
#define NEAR_W (8 << 16) // reject triangles with a vertex closer than this (no clipping yet)
#define MAX_COORD 640
#define MAX_TILE_CELLS 160 // more repeats than this per triangle: stretch once instead
#define MAX_COMMANDS 30000 // safety net: a list that wanders into stub data never hits G_ENDDL

typedef s32 XMat4[4][4]; // 16.16

struct XVtx {
    s16 x, y;
    s32 cx, cy, cw; // clip coordinates >> 8 (clipping, texture tiling)
    u8 out;         // outcode, see outcode()
    s32 s, t; // texture coordinates in texels (after G_TEXTURE scale)
    s32 w; // 16.16 view depth; <= NEAR_W means unusable
    u8 r, g, b;
};

static struct SatPoly sPolys[SAT_MAX_POLYS] SAT_LWRAM;
static s32 sPolyCount;
static s32 sVerts, sNearRejects, sCoordRejects, sTris, sCulled;

s32 gSatDlOverruns;
// Profiling inside the interpreter: ticks spent in vertex/triangle/matrix commands, and
// how many commands/vertices/triangles/tiles were processed (read by sm64_profile.c)
u32 gSatGfxTicks[3];
u32 gSatGfxCount[4];

static XMat4 sMvStack[MAX_MTX_DEPTH];
static s32 sMvTop;
static XMat4 sProj;
static XMat4 sMvp;
static struct XVtx sVtx[16];
static u32 sGeometryMode;
static uintptr_t sTimg;  // last G_SETTIMG address (what G_LOADBLOCK pulls into TMEM)
static const void *sTex; // texture bound to the render tile
static u8 sTexFmt = SAT_TEX_NONE;
static u16 sTexW, sTexH;
static s32 sTextureOn;
static u32 sTexScaleS = 0xFFFF, sTexScaleT = 0xFFFF; // G_TEXTURE scale, 0.16
// Lights from gsSPSetLights1: L0 = diffuse color + direction, L1 = ambient color
static u8 sLightCol[3] = { 255, 255, 255 }, sAmbientCol[3] = { 128, 128, 128 };
static s8 sLightDir[3] = { 0x28, 0x28, 0x28 };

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
            s64 sum = (s64) a[i][0] * b[0][j] + (s64) a[i][1] * b[1][j] + (s64) a[i][2] * b[2][j]
                      + (s64) a[i][3] * b[3][j];
            out[i][j] = (s32) (sum >> 16);
        }
    }
}

static void update_mvp(void) {
    mtx_mul(sMvStack[sMvTop], sProj, sMvp);
}

static void cmd_mtx(u32 params, const Mtx *m) {
    XMat4 loaded, tmp;

    mtx_decode(m, loaded);
    if (params & 0x01) { // G_MTX_PROJECTION
        if (params & 0x02) {
            bcopy(loaded, sProj, sizeof(XMat4));
        } else {
            mtx_mul(loaded, sProj, tmp);
            bcopy(tmp, sProj, sizeof(XMat4));
        }
    } else {
        if ((params & 0x04) && sMvTop < MAX_MTX_DEPTH - 1) { // G_MTX_PUSH
            bcopy(sMvStack[sMvTop], sMvStack[sMvTop + 1], sizeof(XMat4));
            sMvTop++;
        }
        if (params & 0x02) { // G_MTX_LOAD
            bcopy(loaded, sMvStack[sMvTop], sizeof(XMat4));
        } else {
            mtx_mul(loaded, sMvStack[sMvTop], tmp);
            bcopy(tmp, sMvStack[sMvTop], sizeof(XMat4));
        }
    }
    update_mvp();
}

// Clip-space outcodes: near plane plus a guard band around the screen (GUARD_X/GUARD_Y times
// the half-screen size), so nothing handed to the VDP1 is huge or behind the camera.
#define GUARD_X 3
#define GUARD_Y 3
#define OUT_NEAR 0x01
#define OUT_RIGHT 0x02
#define OUT_LEFT 0x04
#define OUT_TOP 0x08
#define OUT_BOTTOM 0x10

static u8 outcode(const struct XVtx *v) {
    u8 code = 0;

    if (v->cw < (NEAR_W >> 8)) code |= OUT_NEAR;
    if (v->cx > GUARD_X * v->cw) code |= OUT_RIGHT;
    if (v->cx < -GUARD_X * v->cw) code |= OUT_LEFT;
    if (v->cy > GUARD_Y * v->cw) code |= OUT_TOP;
    if (v->cy < -GUARD_Y * v->cw) code |= OUT_BOTTOM;
    return code;
}

// SH-2 on-chip divider (DIVU). GCC never uses it, so it is free for us; a read of the
// quotient stalls until the ~39-cycle division is done. 32 / 32 signed.
#define DIVU_DVSR (*(volatile s32 *) 0xFFFFFF00)
#define DIVU_DVDNT (*(volatile s32 *) 0xFFFFFF04)

static inline s32 hw_div(s32 dividend, s32 divisor) {
    DIVU_DVSR = divisor;
    DIVU_DVDNT = dividend;
    return DIVU_DVDNT;
}

// Perspective divide: one hardware division for 1/w (Q28 scaled by screen half-size), then
// multiplies. w must be > 0.
static inline void persp(s32 cx, s32 cy, s32 cw, s32 *sx, s32 *sy) {
    const s32 inv = hw_div(1 << 28, cw); // w >= NEAR, so this fits
    *sx = (s32) (((s64) cx * inv * 160) >> 28);
    *sy = -(s32) (((s64) cy * inv * 120) >> 28);
}

// Fills screen x/y and the 16.16 depth from the clip coordinates
static void finish_vertex(struct XVtx *v) {
    s32 x, y;

    persp(v->cx, v->cy, v->cw, &x, &y);
    v->x = x;
    v->y = y;
    v->w = v->cw << 8;
}

static void cmd_vtx(const Vtx *v, s32 n, s32 v0) {
    s32 i;

    for (i = 0; i < n && v0 + i < 16; i++) {
        const Vtx_t *src = &v[i].v;
        struct XVtx *dst = &sVtx[v0 + i];
        s32 x = src->ob[0], y = src->ob[1], z = src->ob[2];
        s64 cx = (s64) x * sMvp[0][0] + (s64) y * sMvp[1][0] + (s64) z * sMvp[2][0] + ((s64) sMvp[3][0]);
        s64 cy = (s64) x * sMvp[0][1] + (s64) y * sMvp[1][1] + (s64) z * sMvp[2][1] + ((s64) sMvp[3][1]);
        s64 cw = (s64) x * sMvp[0][3] + (s64) y * sMvp[1][3] + (s64) z * sMvp[2][3] + ((s64) sMvp[3][3]);

        sVerts++;
        gSatGfxCount[1]++;
        dst->cx = (s32) (cx >> 8);
        dst->cy = (s32) (cy >> 8);
        dst->cw = (s32) (cw >> 8);
        // tc is s10.5; scale is 0.16 -> texels
        dst->s = ((s32) src->tc[0] * (s32) (sTexScaleS >> 1)) >> 20;
        dst->t = ((s32) src->tc[1] * (s32) (sTexScaleT >> 1)) >> 20;
        dst->out = outcode(dst);
        if (dst->out == 0) {
            finish_vertex(dst);
        } else if (dst->out & OUT_NEAR) {
            sNearRejects++;
        } else {
            sCoordRejects++;
        }
        if (sGeometryMode & G_LIGHTING) {
            // cn holds a model-space normal. The RSP lights in view space; using the model-space
            // normal against the fixed light direction is a cheap stand-in.
            const s8 *nrm = ((const Vtx_tn *) src)->n;
            s32 d = (nrm[0] * sLightDir[0] + nrm[1] * sLightDir[1] + nrm[2] * sLightDir[2]) >> 7;
            s32 r, gg, bb;

            d = d < 0 ? 0 : (d > 127 ? 127 : d);
            d *= 258; // d / 127 as (d * 258) >> 15
            r = sAmbientCol[0] + ((sLightCol[0] * d) >> 15);
            gg = sAmbientCol[1] + ((sLightCol[1] * d) >> 15);
            bb = sAmbientCol[2] + ((sLightCol[2] * d) >> 15);
            dst->r = r > 255 ? 255 : r;
            dst->g = gg > 255 ? 255 : gg;
            dst->b = bb > 255 ? 255 : bb;
        } else {
            dst->r = src->cn[0];
            dst->g = src->cn[1];
            dst->b = src->cn[2];
        }
    }
}

// N64 multiplies texels by the vertex color; the VDP1 can only add a -16..+15 offset per
// channel, so map the color to a darkening offset (255 -> 16 = unchanged, 0 -> 0 = -16).
static u8 sShadeLut[256]; // c * 16 / 255, filled on first use

static u16 shade_entry(s32 r, s32 g, s32 b) {
    r = r < 0 ? 0 : (r > 255 ? 255 : r);
    g = g < 0 ? 0 : (g > 255 ? 255 : g);
    b = b < 0 ? 0 : (b > 255 ? 255 : b);
    return 0x8000 | (sShadeLut[b] << 10) | (sShadeLut[g] << 5) | sShadeLut[r];
}

// Places the triangle's vertices on the VDP1 quad corners that match where each vertex sits
// in the texture (UV bounding box), so the texture is oriented right. The corner no vertex
// claims collapses onto the next corner, making a degenerate quad.
// Returns FALSE when the UVs don't map to three distinct corners.
static s32 orient_by_uv(struct SatPoly *p, struct XVtx *v0, struct XVtx *v1, struct XVtx *v2) {
    struct XVtx *v[3];
    s32 smin, smax, tmin, tmax, i, used = 0;

    v[0] = v0;
    v[1] = v1;
    v[2] = v2;
    smin = smax = v0->s;
    tmin = tmax = v0->t;
    for (i = 1; i < 3; i++) {
        if (v[i]->s < smin) smin = v[i]->s;
        if (v[i]->s > smax) smax = v[i]->s;
        if (v[i]->t < tmin) tmin = v[i]->t;
        if (v[i]->t > tmax) tmax = v[i]->t;
    }
    if (smax == smin || tmax == tmin) {
        return FALSE;
    }
    for (i = 0; i < 3; i++) {
        s32 hi_s = (v[i]->s - smin) * 2 > (smax - smin);
        s32 hi_t = (v[i]->t - tmin) * 2 > (tmax - tmin);
        // VDP1 corner order: A(0,0) B(w,0) C(w,h) D(0,h)
        s32 c = hi_t ? (hi_s ? 2 : 3) : (hi_s ? 1 : 0);
        if (used & (1 << c)) {
            return FALSE;
        }
        used |= 1 << c;
        p->x[c] = v[i]->x;
        p->y[c] = v[i]->y;
        p->shade[c] = shade_entry(v[i]->r, v[i]->g, v[i]->b);
    }
    // Missing corner: copy the vertex at the next corner around the quad
    for (i = 0; i < 4; i++) {
        if (!(used & (1 << i))) {
            s32 n = (i + 1) & 3;
            p->x[i] = p->x[n];
            p->y[i] = p->y[n];
            p->shade[i] = p->shade[n];
        }
    }
    return TRUE;
}

static s32 floor_div(s32 a, s32 b) {
    return a >= 0 ? a / b : -((-a + b - 1) / b);
}

// Clip coords (>> 8) to screen; FALSE if too close or too far off screen
static s32 project(s32 cx, s32 cy, s32 cw, s16 *sx, s16 *sy) {
    s32 x, y;

    if (cw <= (NEAR_W >> 8)) {
        return FALSE;
    }
    persp(cx, cy, cw, &x, &y);
    if (x < -MAX_COORD || x > MAX_COORD || y < -MAX_COORD || y > MAX_COORD) {
        return FALSE;
    }
    *sx = x;
    *sy = y;
    return TRUE;
}

// Textures that repeat across a triangle: split it into one sprite per texture tile.
// The UV -> clip-space mapping is affine over the triangle, so each tile's corners are
// placed exactly (perspective included). A tile is drawn whole by the triangle that holds
// its center; the part outside lands on the neighbouring triangle of the same surface,
// which shows the same texels. Returns FALSE to fall back to a single stretched sprite.
//
// Cost: the per-texel gradients of each attribute need 12 64-bit divisions per triangle;
// tile corners are then evaluated with multiplies and shared between neighbouring tiles.
#define MAX_GRID 400

enum { A_CX, A_CY, A_CW, A_R, A_G, A_B, A_COUNT };

struct TileCorner {
    s16 x, y;
    u16 shade;
    u16 depth;
    s8 state; // 0 = not computed, 1 = ok, -1 = not projectable
};

static struct TileCorner sGrid[MAX_GRID];

static s32 emit_tiled(struct XVtx *v0, struct XVtx *v1, struct XVtx *v2, u16 color) {
    const s32 tw = sTexW, th = sTexH;
    s32 smin, smax, tmin, tmax, i0, i1, j0, j1, i, j, k, ncol, nrow;
    s32 e1s, e1t, e2s, e2t, det;
    s32 f0[A_COUNT];
    s64 grad_s[A_COUNT], grad_t[A_COUNT]; // Q16 per texel

    if (tw == 0 || th == 0) {
        return FALSE;
    }
    smin = MIN(v0->s, MIN(v1->s, v2->s));
    smax = MAX(v0->s, MAX(v1->s, v2->s));
    tmin = MIN(v0->t, MIN(v1->t, v2->t));
    tmax = MAX(v0->t, MAX(v1->t, v2->t));
    i0 = floor_div(smin, tw);
    i1 = floor_div(smax - 1, tw);
    j0 = floor_div(tmin, th);
    j1 = floor_div(tmax - 1, th);
    ncol = i1 - i0 + 2;
    nrow = j1 - j0 + 2;
    if ((i1 == i0 && j1 == j0) || (i1 - i0 + 1) * (j1 - j0 + 1) > MAX_TILE_CELLS || ncol * nrow > MAX_GRID) {
        return FALSE;
    }
    e1s = v1->s - v0->s;
    e1t = v1->t - v0->t;
    e2s = v2->s - v0->s;
    e2t = v2->t - v0->t;
    det = e1s * e2t - e2s * e1t;
    if (det == 0) {
        return FALSE;
    }

    {
        const s32 d1[A_COUNT] = { v1->cx - v0->cx, v1->cy - v0->cy, v1->cw - v0->cw,
                                  v1->r - v0->r, v1->g - v0->g, v1->b - v0->b };
        const s32 d2[A_COUNT] = { v2->cx - v0->cx, v2->cy - v0->cy, v2->cw - v0->cw,
                                  v2->r - v0->r, v2->g - v0->g, v2->b - v0->b };
        f0[A_CX] = v0->cx;
        f0[A_CY] = v0->cy;
        f0[A_CW] = v0->cw;
        f0[A_R] = v0->r;
        f0[A_G] = v0->g;
        f0[A_B] = v0->b;
        for (k = 0; k < A_COUNT; k++) {
            grad_s[k] = (((s64) d1[k] * e2t - (s64) d2[k] * e1t) << 16) / det;
            grad_t[k] = (((s64) d2[k] * e1s - (s64) d1[k] * e2s) << 16) / det;
        }
    }
    bzero(sGrid, ncol * nrow * sizeof(struct TileCorner));

    for (j = j0; j <= j1; j++) {
        for (i = i0; i <= i1; i++) {
            // Is the tile center inside the triangle (in UV)?
            s32 ds = (i * tw + tw / 2) - v0->s, dt = (j * th + th / 2) - v0->t;
            s32 na = ds * e2t - dt * e2s, nb = e1s * dt - e1t * ds;
            s32 inside = det > 0 ? (na >= 0 && nb >= 0 && na + nb <= det)
                                 : (na <= 0 && nb <= 0 && na + nb >= det);
            struct SatPoly *p;
            s32 wsum = 0;

            if (!inside || sPolyCount >= SAT_MAX_POLYS) {
                continue;
            }
            p = &sPolys[sPolyCount];
            for (k = 0; k < 4; k++) {
                // Corner order A(0,0) B(w,0) C(w,h) D(0,h)
                const s32 ci = i - i0 + (k == 1 || k == 2), cj = j - j0 + (k >= 2);
                struct TileCorner *c = &sGrid[cj * ncol + ci];

                if (c->state == 0) {
                    s32 val[A_COUNT], q;
                    ds = (i0 + ci) * tw - v0->s;
                    dt = (j0 + cj) * th - v0->t;
                    for (q = 0; q < A_COUNT; q++) {
                        val[q] = f0[q] + (s32) ((grad_s[q] * ds + grad_t[q] * dt) >> 16);
                    }
                    if (project(val[A_CX], val[A_CY], val[A_CW], &c->x, &c->y)) {
                        c->state = 1;
                        c->depth = val[A_CW] >> 8;
                        c->shade = shade_entry(val[A_R], val[A_G], val[A_B]);
                    } else {
                        c->state = -1;
                    }
                }
                if (c->state < 0) {
                    break;
                }
                p->x[k] = c->x;
                p->y[k] = c->y;
                p->shade[k] = c->shade;
                wsum += c->depth;
            }
            if (k < 4) {
                continue;
            }
            p->depth = (u16) (wsum >> 2);
            p->color = color;
            p->tex = sTex;
            p->tfmt = sTexFmt;
            p->tw = tw;
            p->th = th;
            sPolyCount++;
            gSatGfxCount[3]++;
        }
    }
    return TRUE;
}

static void draw_tri(struct XVtx *v0, struct XVtx *v1, struct XVtx *v2) {
    struct SatPoly *p;
    s32 cross, r, g, bl;
    u16 color;

    if (sPolyCount >= SAT_MAX_POLYS) {
        return;
    }
    // Screen y points down, so N64 front faces (counter-clockwise) come out clockwise here
    cross = (v1->x - v0->x) * (v2->y - v0->y) - (v1->y - v0->y) * (v2->x - v0->x);
    if (cross <= 0 && (sGeometryMode & G_CULL_BACK)) {
        sCulled++;
        return;
    }
    // x / 3 as (x * 21846) >> 16
    r = ((v0->r + v1->r + v2->r) * 21846) >> 16;
    g = ((v0->g + v1->g + v2->g) * 21846) >> 16;
    bl = ((v0->b + v1->b + v2->b) * 21846) >> 16;
    color = 0x8000 | ((bl >> 3) << 10) | ((g >> 3) << 5) | (r >> 3);
    if (sTextureOn && sTex != NULL && emit_tiled(v0, v1, v2, color)) {
        return;
    }
    p = &sPolys[sPolyCount++];
    p->x[0] = v0->x;
    p->y[0] = v0->y;
    p->x[1] = v1->x;
    p->y[1] = v1->y;
    p->x[2] = v2->x;
    p->y[2] = v2->y;
    p->x[3] = v2->x;
    p->y[3] = v2->y;
    p->depth = (u16) ((((v0->w >> 16) + (v1->w >> 16) + (v2->w >> 16)) * 21846) >> 16);
    p->color = color;
    if (sTextureOn && sTex != NULL && orient_by_uv(p, v0, v1, v2)) {
        p->tex = sTex;
        p->tfmt = sTexFmt;
        p->tw = sTexW;
        p->th = sTexH;
    } else {
        p->tex = NULL;
        p->tfmt = SAT_TEX_NONE;
    }
}

// Distance of a vertex to a clip plane (>= 0 means inside)
static s32 plane_dist(const struct XVtx *v, u8 plane) {
    switch (plane) {
        case OUT_NEAR: return v->cw - (NEAR_W >> 8);
        case OUT_RIGHT: return GUARD_X * v->cw - v->cx;
        case OUT_LEFT: return GUARD_X * v->cw + v->cx;
        case OUT_TOP: return GUARD_Y * v->cw - v->cy;
        default: return GUARD_Y * v->cw + v->cy;
    }
}

static void lerp_vertex(const struct XVtx *a, const struct XVtx *b, s32 da, s32 db, struct XVtx *out) {
    const s64 den = (s64) da - db;
#define LERP(f) (a->f + (s32) (((s64) (b->f - a->f) * da) / den))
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

#define MAX_CLIP_VERTS 9

// Sutherland-Hodgman against each plane in `planes`; returns the vertex count of the result
static s32 clip_polygon(struct XVtx *poly, s32 n, u8 planes) {
    static struct XVtx tmp[MAX_CLIP_VERTS];
    u8 plane;
    s32 i, m;

    for (plane = OUT_NEAR; plane <= OUT_BOTTOM && n >= 3; plane <<= 1) {
        if (!(planes & plane)) {
            continue;
        }
        m = 0;
        for (i = 0; i < n; i++) {
            const struct XVtx *a = &poly[i], *b = &poly[(i + 1) % n];
            const s32 da = plane_dist(a, plane), db = plane_dist(b, plane);

            if (da >= 0 && m < MAX_CLIP_VERTS) {
                tmp[m++] = *a;
            }
            if ((da >= 0) != (db >= 0) && m < MAX_CLIP_VERTS) {
                lerp_vertex(a, b, da, db, &tmp[m++]);
            }
        }
        bcopy(tmp, poly, m * sizeof(struct XVtx));
        n = m;
    }
    return n;
}

static void cmd_tri(s32 a, s32 b, s32 c) {
    static struct XVtx poly[MAX_CLIP_VERTS];
    struct XVtx *v0 = &sVtx[a], *v1 = &sVtx[b], *v2 = &sVtx[c];
    s32 n, i;

    sTris++;
    if ((v0->out | v1->out | v2->out) == 0) {
        draw_tri(v0, v1, v2);
        return;
    }
    if (v0->out & v1->out & v2->out) {
        return; // all outside the same plane
    }
    poly[0] = *v0;
    poly[1] = *v1;
    poly[2] = *v2;
    n = clip_polygon(poly, 3, v0->out | v1->out | v2->out);
    for (i = 0; i < n; i++) {
        finish_vertex(&poly[i]);
    }
    for (i = 1; i + 1 < n; i++) {
        draw_tri(&poly[0], &poly[i], &poly[i + 1]);
    }
}


static void run_dl(const Gfx *dl) {
    const Gfx *stack[MAX_DL_DEPTH];
    s32 sp = 0;
    s32 budget = MAX_COMMANDS;

    while (dl != NULL) {
        if (--budget == 0) {
            gSatDlOverruns++;
            return;
        }
        u32 w0 = dl->words.w0;
        gSatGfxCount[0]++;
        uintptr_t w1 = dl->words.w1;

        // F3D defines its immediate opcodes as negative numbers (G_IMMFIRST - n), so compare
        // everything as an unsigned byte
        switch ((u8) (w0 >> 24)) {
            case (u8) G_MTX: {
                const u16 t0 = sat_ticks();
                cmd_mtx((w0 >> 16) & 0xFF, (const Mtx *) w1);
                gSatGfxTicks[2] += (u16) (sat_ticks() - t0);
                break;
            }
            case (u8) G_VTX: {
                const u16 t0 = sat_ticks();
                cmd_vtx((const Vtx *) w1, ((w0 >> 20) & 0xF) + 1, (w0 >> 16) & 0xF);
                gSatGfxTicks[0] += (u16) (sat_ticks() - t0);
                break;
            }
            case (u8) G_TRI1: {
                const u16 t0 = sat_ticks();
                cmd_tri(((w1 >> 16) & 0xFF) / 10, ((w1 >> 8) & 0xFF) / 10, (w1 & 0xFF) / 10);
                gSatGfxTicks[1] += (u16) (sat_ticks() - t0);
                gSatGfxCount[2]++;
                break;
            }
            case (u8) G_POPMTX:
                if (sMvTop > 0) {
                    sMvTop--;
                    update_mvp();
                }
                break;
            case (u8) G_DL:
                if (((w0 >> 16) & 0xFF) == G_DL_PUSH && sp < MAX_DL_DEPTH) {
                    stack[sp++] = dl + 1;
                }
                dl = (const Gfx *) w1;
                continue;
            case (u8) G_ENDDL:
                dl = sp > 0 ? stack[--sp] : NULL;
                continue;
            case (u8) G_SETGEOMETRYMODE:
                sGeometryMode |= w1;
                break;
            case (u8) G_CLEARGEOMETRYMODE:
                sGeometryMode &= ~w1;
                break;
            case (u8) G_SETTIMG:
                sTimg = w1;
                break;
            case (u8) G_MOVEMEM: {
                const Light_t *l = (const Light_t *) w1;
                switch ((w0 >> 16) & 0xFF) {
                    case G_MV_L0:
                        sLightCol[0] = l->col[0];
                        sLightCol[1] = l->col[1];
                        sLightCol[2] = l->col[2];
                        sLightDir[0] = l->dir[0];
                        sLightDir[1] = l->dir[1];
                        sLightDir[2] = l->dir[2];
                        break;
                    case G_MV_L1:
                        sAmbientCol[0] = l->col[0];
                        sAmbientCol[1] = l->col[1];
                        sAmbientCol[2] = l->col[2];
                        break;
                }
                break;
            }
            case (u8) G_LOADBLOCK:
            case (u8) G_LOADTILE:
                // SM64 sets the render tile once per material group and then swaps textures
                // with SETTIMG + LOADBLOCK, so the texture is whatever was loaded last
                sTex = (const void *) sTimg;
                break;
            case (u8) G_SETTILE:
                if (((w1 >> 24) & 7) == G_TX_RENDERTILE) {
                    sTexFmt = (((w0 >> 21) & 7) << 2) | ((w0 >> 19) & 3);
                }
                break;
            case (u8) G_SETTILESIZE:
                if (((w1 >> 24) & 7) == G_TX_RENDERTILE) {
                    sTexW = ((((w1 >> 12) & 0xFFF) - ((w0 >> 12) & 0xFFF)) >> 2) + 1;
                    sTexH = (((w1 & 0xFFF) - (w0 & 0xFFF)) >> 2) + 1;
                }
                break;
            case (u8) G_TEXTURE:
                sTextureOn = w0 & 0xFF; // "on" flag of gSPTexture
                sTexScaleS = w1 >> 16;
                sTexScaleT = w1 & 0xFFFF;
                break;
            default:
                break;
        }
        dl++;
    }
}

void sm64_export_polys(struct SatPolyList *out) {
    sPolyCount = sVerts = sNearRejects = sCoordRejects = sTris = sCulled = 0;
    if (sShadeLut[255] == 0) {
        s32 c;
        for (c = 0; c < 256; c++) {
            sShadeLut[c] = c * 16 / 255;
        }
    }
    sMvTop = 0;
    sGeometryMode = 0;
    sTex = NULL;
    sTextureOn = 0;
    bzero(sMvStack[0], sizeof(XMat4));
    bzero(sProj, sizeof(XMat4));
    update_mvp();

    run_dl(gGfxPool->buffer);

    out->polys = sPolys;
    out->count = sPolyCount;
    out->verts = sVerts;
    out->near_rejects = sNearRejects;
    out->coord_rejects = sCoordRejects;
    out->tris = sTris;
    out->culled = sCulled;
}
