// ---- Native static meshes (included by sm64_gfx.c, SAT_LOWTEX only) ----
// SM64's level geometry is a few big display lists, drawn whole every frame: the interpreter
// went through every vertex and triangle, on screen or not. The first time the master list
// calls a big static display list (in the cart), its triangles are captured while it is
// interpreted as usual: model-space positions, and the Gouraud colors the fast path computes
// (texture average times vertex color, lit as on that frame: the lighting stays as it was then).
// They are then binned into spatial cells, each with a bounding box, in LWRAM. From the next
// frame on the call is drawn from there: whole cells off screen are skipped, and the rest
// is a transform and a polygon per triangle.
// A display list that needs anything else (textures kept as textures, a matrix of its own,
// dynamic vertices) is not captured, and stays interpreted.

#define NAT_ARENA_SIZE (512 * 1024)
#define NAT_CAP_VTX 4096 // a bigger display list stays interpreted
#define NAT_CAP_TRI 4096
#define NAT_MESHES 1024 // hash table of display lists seen, compiled or not
#define NAT_MIN_VTX 3
// Lighting is frozen as captured (SM64's light moves with the camera): fine for the level, wrong
// on a part that turns (Mario). Lit display lists smaller than this stay interpreted.
#define NAT_MIN_LIT_VTX 32
#define NAT_CELL_SHIFT 10 // 1024-unit cells
#define NAT_MAX_CELLS 512
#define NAT_CHUNK_VTX 255

#define NAT_XLU 1
#define NAT_CULL 2
#define NAT_DECAL 4
#define NAT_NEAREST 8
#define NAT_FARTHEST 16
#define NAT_CULL_INHERIT 32 // back-face culling as the caller has it (Mario's comes from a geo node)

struct NatTri {
    u8 a, b, c, flags;
    u16 shade[3];
    u16 base; // RGB1555 with the MSB set
};

struct NatChunk {
    s16 c[3];
    u16 h[3]; // bounding box: center, half extents
    u16 nv, nt;
    const s16 *v; // nv x (x, y, z): the N64's own 16 bits, half the cart reads of 32
    const struct NatTri *t;
    u32 flags; // its triangles' NAT_* flags, together
};

// A triangle whose texture clamps both ways, as clamp_sprite() draws it: the texture's four
// corners in model space (trees)
struct NatSprite {
    s32 corner[4][3];
    const void *tex;
    u16 w, h;
    u16 shade; // Gouraud entry for all four corners (the vertex color)
    u8 fmt, tint, flags; // NAT_XLU unused (in fmt), NAT_DECAL: sorts a bit nearer
};
#define NAT_MAX_SPRITES 40 // the castle grounds' tree shadows on the ground are 15

struct NatMesh {
    const Gfx *dl;
    u32 key;      // render mode it was captured with
    s32 state;    // 0 free, 1 compiled, -1 interpreted
    u32 nchunks;
    const struct NatChunk *chunks;
    u32 nsprites;
    const struct NatSprite *sprites;
    u32 mixed; // a chunk has translucent or decal triangles: those stay on the slave
};

// All of it lives in the DRAM cart, past the data loaded from CART.BIN (as fast as LWRAM, and
// LWRAM is the game's main pool): set up by nat_init()
static u8 *sNatArena;
static u32 sNatUsed;
static s32 sNatFull; // the arena ran out: start over on the next frame (nat_frame_start())
static struct NatMesh *sNatMeshes;

struct CapTri {
    u16 v[3];
    u16 shade[3];
    u16 base;
    u8 flags;
};

static s32 (*sCapVtx)[3];
static struct CapTri *sCapTri;
// nat_build() scratch
static u16 *sTriCell, *sRemap, *sRemapStamp, *sLocalTri;
static struct NatChunk *sTmpChunks;
extern u8 __banks_end[]; // sm64sat.x: past the level banks

// The title screen's overlay (sat_main.c) takes this cart RAM while it runs: no native meshes
// then (gSatNativeOff), and they start over after it (gSatNativeReset, at the next frame)
volatile int gSatNativeOff, gSatNativeReset;
static s32 sNatDone;

struct NatX {
    s32 cx, cy, cw;
    s16 x, y; // keep together: XY()
    u8 out;
};

// ---- Chunks drawn on the master ----
// The slave hands part of the native mesh work over to the master (gSatNatShare out of 256),
// which draws it while the slave interprets the next frame (sm64_nat_deferred()): the first
// chunks of a mesh, box tests and all (and its sprites, if all of it goes), or single chunks
// in view of a mesh with translucent or decal triangles, which stay with the slave (they draw
// after what is under them, and the master's polygons go first). The master has its own copy of
// the general path for untextured triangles (clipping, splitting): it needs none of the slave's
// state but the matrix and two modes, copied once per mesh call.
struct NatCall {
    s32 xf[3][4];
    u32 cull;     // the caller's G_CULL_BACK (NAT_CULL_INHERIT)
    u32 additive; // sShadeAdditive
};
#define NAT_JOB_CHUNKS 0  // p: the first chunk, n chunks, box tests to do
#define NAT_JOB_CHUNK 1   // p: one chunk in view
#define NAT_JOB_SPRITES 2 // p: the first sprite, n sprites
struct NatJob {
    const void *p;
    u16 n;
    u8 call, kind;
};
#define NAT_MAX_JOBS 512
#define NAT_MAX_CALLS 128
static struct NatJob *sNatJobBuf[2], *sNatJobs;
static struct NatCall *sNatCallBuf[2], *sNatCalls;
static s32 sNatJobCount, sNatCallCount, sNatCall; // sNatCall: this mesh call's, or -1
static u32 sNatWorkTotal, sNatWorkDeferred;
static struct NatX *sNatXMaster;
u32 gSatNatShare;
volatile u32 gSatNatMasterBusy;
u32 gSatNatMasterStats[3]; // bench, last frame: jobs, polygons, triangles through the general path
volatile u32 gSatNatMasterAdded; // polygons the master appended to the last list (the HWRAM list must hold them)

// Before the arena is emptied: the master may still be drawing the last frame's chunks from it
static void nat_wait_master(void) {
    while (*SAT_UNCACHED(&gSatNatMasterBusy)) {
    }
}

// Carves the buffers out of the free cart RAM. FALSE if they do not fit.
static s32 nat_init(void) {
#define done sNatDone
    uintptr_t p = ((uintptr_t) __banks_end + 15) & ~(uintptr_t) 15;
    s32 k;

#define NAT_CARVE(var, type, count)                                                                \
    do {                                                                                           \
        var = (type) p;                                                                            \
        p += ((count) + 15) & ~15;                                                                 \
    } while (0)
    if (done) {
        return done > 0;
    }
    NAT_CARVE(sNatArena, u8 *, NAT_ARENA_SIZE);
    NAT_CARVE(sNatMeshes, struct NatMesh *, NAT_MESHES * sizeof(struct NatMesh));
    NAT_CARVE(sCapVtx, s32(*)[3], NAT_CAP_VTX * 12);
    NAT_CARVE(sCapTri, struct CapTri *, NAT_CAP_TRI * sizeof(struct CapTri));
    NAT_CARVE(sTriCell, u16 *, NAT_CAP_TRI * 2);
    NAT_CARVE(sLocalTri, u16 *, NAT_CAP_TRI * 2);
    NAT_CARVE(sRemap, u16 *, NAT_CAP_VTX * 2);
    NAT_CARVE(sRemapStamp, u16 *, NAT_CAP_VTX * 2);
    NAT_CARVE(sTmpChunks, struct NatChunk *, NAT_MAX_CELLS * 2 * sizeof(struct NatChunk));
    NAT_CARVE(sNatJobBuf[0], struct NatJob *, NAT_MAX_JOBS * sizeof(struct NatJob));
    NAT_CARVE(sNatJobBuf[1], struct NatJob *, NAT_MAX_JOBS * sizeof(struct NatJob));
    NAT_CARVE(sNatCallBuf[0], struct NatCall *, NAT_MAX_CALLS * sizeof(struct NatCall));
    NAT_CARVE(sNatCallBuf[1], struct NatCall *, NAT_MAX_CALLS * sizeof(struct NatCall));
    NAT_CARVE(sNatXMaster, struct NatX *, (NAT_CHUNK_VTX + 1) * sizeof(struct NatX));
#undef NAT_CARVE
    if (p > SAT_SFX_CART_BASE) {
        done = -1;
        return FALSE;
    }
    for (k = 0; k < NAT_MESHES; k++) {
        sNatMeshes[k].state = 0;
    }
    for (k = 0; k < NAT_CAP_VTX; k++) {
        sRemapStamp[k] = 0;
    }
    done = 1;
    return TRUE;
}
#undef done
static s32 sCapNV, sCapNT, sCapFail, sCapDepth;
// What the captured display list set itself: lights (G_MOVEMEM), a texture (G_LOADBLOCK). One
// that relies on what an earlier list left (shared limbs lit by the parent's lights) cannot be
// frozen, since that differs from call to call.
static s32 sCapLights, sCapTexture, sCapCullSet, sCapLit;
static struct NatSprite sCapSprites[NAT_MAX_SPRITES];
static s32 sCapNS;
static u32 sCapValid; // slots loaded during this capture
static struct NatMesh *sCapMesh;
static u16 sCapSlot[16];
u32 gSatNatStats[6]; // cells drawn, cells skipped, interpreted vertices (this frame); meshes compiled,
                     // big captures that failed, and the reason of the last one

static struct NatMesh *nat_find(const Gfx *dl, u32 key, s32 add) {
    const uintptr_t a = (uintptr_t) dl;
    u32 h = ((a >> 3) ^ (a >> 11) ^ key) & (NAT_MESHES - 1);
    s32 k;

    for (k = 0; k < 32; k++, h = (h + 1) & (NAT_MESHES - 1)) {
        struct NatMesh *m = &sNatMeshes[h];

        if (m->state != 0 && m->dl == dl && m->key == key) {
            return m;
        }
        if (m->state == 0) {
            if (!add) {
                return NULL;
            }
            m->dl = dl;
            m->key = key;
            m->state = -1; // until a capture succeeds
            m->nchunks = 0;
            return m;
        }
    }
    return NULL;
}

// cmd_vtx() of a capture: records the vertices' model-space positions per slot
static void cap_vtx(const Vtx *v, s32 n, s32 v0) {
    s32 k;

    if ((uintptr_t) v < CART_START || (uintptr_t) v >= CART_END || sCapNV + n > NAT_CAP_VTX) {
        gSatNatStats[5] = 1;
        sCapFail = TRUE;
        return;
    }
    sCapLit |= (sGeometryMode & G_LIGHTING) != 0;
    if ((sGeometryMode & G_LIGHTING) && !sCapLights) {
        gSatNatStats[5] = 5;
        sCapFail = TRUE;
        return;
    }
    for (k = 0; k < n; k++) {
        sCapVtx[sCapNV][0] = v[k].v.ob[0];
        sCapVtx[sCapNV][1] = v[k].v.ob[1];
        sCapVtx[sCapNV][2] = v[k].v.ob[2];
        sCapSlot[v0 + k] = sCapNV++;
        sCapValid |= 1u << (v0 + k);
    }
}

// The Gouraud corners and base color of a triangle, as the fast path draws it
static inline void tri_colors(const struct XVtx *const *v, s32 textured, u32 cr, u32 cg, u32 cb, u32 *sh,
                              u32 *base) {
    u32 rgb5[3][3], avg[3] = { 0, 0, 0 };
    s32 j;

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
    for (j = 0; j < 3; j++) {
        s32 r = (s32) rgb5[j][0] - (s32) avg[0] + 16, g = (s32) rgb5[j][1] - (s32) avg[1] + 16,
            b = (s32) rgb5[j][2] - (s32) avg[2] + 16;

        r = r < 0 ? 0 : (r > 31 ? 31 : r);
        g = g < 0 ? 0 : (g > 31 ? 31 : g);
        b = b < 0 ? 0 : (b > 31 ? 31 : b);
        sh[j] = 0x8000 | (b << 10) | (g << 5) | r;
    }
    *base = 0x8000 | (avg[2] << 10) | (avg[1] << 5) | avg[0];
}

// fast_batch() of a capture: every triangle of the batch, visible this frame or not
static void cap_tris(s32 textured, u32 cr, u32 cg, u32 cb, u32 xlu, u32 depth_mode) {
    if (textured && !sCapTexture) {
        gSatNatStats[5] = 6;
        sCapFail = TRUE;
        return;
    }
    const u32 flags = (xlu ? NAT_XLU : 0) | ((sGeometryMode & G_CULL_BACK) ? NAT_CULL : 0) | (sCapCullSet ? 0 : NAT_CULL_INHERIT)
                      | (((sOtherModeL & ZMODE_DEC) == ZMODE_DEC && sTextureOn) ? NAT_DECAL : 0)
                      | (depth_mode == DEPTH_NEAREST ? NAT_NEAREST : 0) | (depth_mode == DEPTH_FARTHEST ? NAT_FARTHEST : 0);
    s32 k, j;

    for (k = 0; k < sBatchCount && !sCapFail; k++) {
        const u8 *t = sBatch[k];
        const struct XVtx *v[3];
        struct CapTri *c;
        u32 sh[3], base;

        if (t[0] >= 16 || t[1] >= 16 || t[2] >= 16
            || !((sCapValid >> t[0]) & 1) || !((sCapValid >> t[1]) & 1) || !((sCapValid >> t[2]) & 1)
            || sCapNT >= NAT_CAP_TRI) {
            gSatNatStats[5] = 2;
            sCapFail = TRUE;
            return;
        }
        v[0] = &sVtx[t[0]];
        v[1] = &sVtx[t[1]];
        v[2] = &sVtx[t[2]];
        tri_colors(v, textured, cr, cg, cb, sh, &base);
        c = &sCapTri[sCapNT++];
        for (j = 0; j < 3; j++) {
            c->v[j] = sCapSlot[t[j]];
            c->shade[j] = sh[j];
        }
        c->base = base;
        c->flags = flags;
    }
}

// The general path of a capture: TRUE if every triangle of the batch is one clamp_sprite()
// draws (recorded as sprites), FALSE if the display list cannot be captured
static s32 cap_sprites(void) {
    s32 k, c, j;

    if (sOrtho || !sTextureOn || !sCombineTexel || sTexInfo.tex == NULL || !sCapTexture
        || sTexInfo.clamp != (CLAMP_S | CLAMP_T) || sTileMirror || sTexInfo.over_shade || sTexInfo.rep
        || sTexInfo.w > 255 || sTexInfo.h > 255 || (sTexInfo.w & 7) != 0 || (sGeometryMode & G_LIGHTING)) {
        return FALSE;
    }
    for (k = 0; k < sBatchCount; k++) {
        const u8 *t = sBatch[k];
        const struct XVtx *v0 = &sVtx[t[0]], *v1 = &sVtx[t[1]], *v2 = &sVtx[t[2]];
        const s32 ds1 = v1->s - v0->s, dt1 = v1->t - v0->t, ds2 = v2->s - v0->s, dt2 = v2->t - v0->t;
        const s32 det = ds1 * dt2 - ds2 * dt1;
        struct NatSprite *sp;

        if (sCapNS == NAT_MAX_SPRITES || det == 0 || t[0] >= 16 || t[1] >= 16 || t[2] >= 16
            || !((sCapValid >> t[0]) & 1) || !((sCapValid >> t[1]) & 1) || !((sCapValid >> t[2]) & 1)) {
            return FALSE;
        }
        // One color for all three (the castle's window grates are shaded evenly)
        if (iabs(v1->r - v0->r) > 4 || iabs(v1->g - v0->g) > 4 || iabs(v1->b - v0->b) > 4
            || iabs(v2->r - v0->r) > 4 || iabs(v2->g - v0->g) > 4 || iabs(v2->b - v0->b) > 4) {
            return FALSE;
        }
        sp = &sCapSprites[sCapNS++];
        sp->shade = (v0->r >= 0xF0 && v0->g >= 0xF0 && v0->b >= 0xF0) ? SAT_SHADE_NEUTRAL : shade_entry(v0->r, v0->g, v0->b);
        for (c = 0; c < 4; c++) {
            const s32 S = (c == 1 || c == 2) ? sTexInfo.w : 0, T = c >= 2 ? sTexInfo.h : 0;
            const s32 na = (S - v0->s) * dt2 - (T - v0->t) * ds2;
            const s32 nb = ds1 * (T - v0->t) - dt1 * (S - v0->s);
            const s32 *o0 = sCapVtx[sCapSlot[t[0]]], *o1 = sCapVtx[sCapSlot[t[1]]], *o2 = sCapVtx[sCapSlot[t[2]]];

            for (j = 0; j < 3; j++) {
                const s64 n = (s64) na * (o1[j] - o0[j]) + (s64) nb * (o2[j] - o0[j]);

                sp->corner[c][j] = o0[j] + hw_div64((s32) (n >> 32), (u32) n, det);
            }
        }
        sp->tex = sTexInfo.tex;
        sp->w = sTexInfo.w;
        sp->h = sTexInfo.h;
        sp->fmt = sTexInfo.fmt & ~SAT_TEX_CROP;
        sp->tint = sTexInfo.tint;
        sp->flags = (sTexInfo.cutout || (sOtherModeL & ZMODE_DEC) == ZMODE_DEC) ? NAT_DECAL : 0;
        // A quad's two triangles each map the whole texture: the same sprite twice
        for (j = 0; j < sCapNS - 1; j++) {
            const struct NatSprite *o = &sCapSprites[j];

            if (o->tex == sp->tex && o->shade == sp->shade && o->flags == sp->flags) {
                s32 c2, same = TRUE;

                for (c2 = 0; c2 < 4 && same; c2++) {
                    same = iabs(o->corner[c2][0] - sp->corner[c2][0]) <= 2 && iabs(o->corner[c2][1] - sp->corner[c2][1]) <= 2
                           && iabs(o->corner[c2][2] - sp->corner[c2][2]) <= 2;
                }
                if (same) {
                    sCapNS--;
                    break;
                }
            }
        }
    }
    return TRUE;
}

static void *nat_alloc(u32 bytes) {
    void *p;

    bytes = (bytes + 3) & ~3u;
    if (sNatUsed + bytes > NAT_ARENA_SIZE) {
        sNatFull = TRUE;
        return NULL;
    }
    p = &sNatArena[sNatUsed];
    sNatUsed += bytes;
    return p;
}

static inline s32 nat_cell(const struct CapTri *t) {
    s32 c[3], j;

    for (j = 0; j < 3; j++) {
        const s32 sum = sCapVtx[t->v[0]][j] + sCapVtx[t->v[1]][j] + sCapVtx[t->v[2]][j];

        // centroid / 1024, as a signed 4-bit field per axis (cells 16 x 16 x 16 around the origin)
        c[j] = ((hw_div(sum, 3) >> NAT_CELL_SHIFT) + 8) & 15;
    }
    return (c[0] << 8) | (c[1] << 4) | c[2];
}

// Bins the captured triangles into cells and stores them as chunks. FALSE if they do not fit.
static s32 nat_build(struct NatMesh *m) {
    static u16 cellKey[NAT_MAX_CELLS];
    static u16 stamp;
    u16 *const triCell = sTriCell, *const remap = sRemap, *const remapStamp = sRemapStamp, *const localTri = sLocalTri;
    struct NatChunk *const tmpChunks = sTmpChunks;
    const u32 usedBefore = sNatUsed;
    s32 ncells = 0, nchunks = 0, k, c;

    for (k = 0; k < sCapNT; k++) {
        const s32 key = nat_cell(&sCapTri[k]);
        s32 i;

        for (i = 0; i < ncells && cellKey[i] != key; i++) {
        }
        if (i == ncells) {
            if (ncells == NAT_MAX_CELLS) {
                gSatNatStats[5] = 1;
                return FALSE;
            }
            cellKey[ncells++] = key;
        }
        triCell[k] = i;
    }
    for (c = 0; c < ncells; c++) {
        s32 first = 0;
        s32 ntris = 0;

        // The cell's triangles, in capture order (list order matters at equal depth)
        for (k = 0; k < sCapNT; k++) {
            if (triCell[k] == c) {
                localTri[ntris++] = k;
            }
        }
        while (first < ntris) {
            struct NatChunk *ch;
            s32 nv = 0, nt = 0, last, j;
            s32 lo[3] = { 0x7FFF, 0x7FFF, 0x7FFF }, hi[3] = { -0x8000, -0x8000, -0x8000 };
            s16 *verts;
            struct NatTri *tris;

            if (nchunks == NAT_MAX_CELLS * 2) {
                gSatNatStats[5] = 2;
                sNatUsed = usedBefore;
                return FALSE;
            }
            // As many triangles as fit in NAT_CHUNK_VTX vertices
            if (++stamp == 0) {
                for (k = 0; k < NAT_CAP_VTX; k++) {
                    remapStamp[k] = 0;
                }
                stamp = 1;
            }
            for (last = first; last < ntris; last++) {
                const struct CapTri *t = &sCapTri[localTri[last]];
                s32 need = 0;

                for (j = 0; j < 3; j++) {
                    need += remapStamp[t->v[j]] != stamp;
                }
                if (nv + need > NAT_CHUNK_VTX) {
                    break;
                }
                for (j = 0; j < 3; j++) {
                    if (remapStamp[t->v[j]] != stamp) {
                        remapStamp[t->v[j]] = stamp;
                        remap[t->v[j]] = nv++;
                    }
                }
            }
            nt = last - first;
            u32 cflags = 0;
            verts = (s16 *) nat_alloc(nv * 6);
            tris = (struct NatTri *) nat_alloc(nt * sizeof(struct NatTri));
            if (verts == NULL || tris == NULL) {
                gSatNatStats[5] = 3;
                sNatUsed = usedBefore;
                return FALSE;
            }
            for (k = 0; k < nt; k++) {
                const struct CapTri *t = &sCapTri[localTri[first + k]];
                struct NatTri *o = &tris[k];

                for (j = 0; j < 3; j++) {
                    const s32 local = remap[t->v[j]];
                    s32 a;

                    for (a = 0; a < 3; a++) {
                        const s32 x = sCapVtx[t->v[j]][a];

                        verts[local * 3 + a] = (s16) x;
                        lo[a] = x < lo[a] ? x : lo[a];
                        hi[a] = x > hi[a] ? x : hi[a];
                    }
                    o->shade[j] = t->shade[j];
                }
                o->a = remap[t->v[0]];
                o->b = remap[t->v[1]];
                o->c = remap[t->v[2]];
                o->flags = t->flags;
                o->base = t->base;
                cflags |= t->flags;
            }
            ch = &tmpChunks[nchunks++];
            for (j = 0; j < 3; j++) {
                ch->c[j] = (s16) ((lo[j] + hi[j]) >> 1);
                ch->h[j] = (u16) (((u32) (hi[j] - lo[j]) >> 1) + 1);
            }
            ch->nv = nv;
            ch->nt = nt;
            ch->v = verts;
            ch->t = tris;
            ch->flags = cflags;
            first = last;
        }
    }
    {
        struct NatChunk *chunks = (struct NatChunk *) nat_alloc(nchunks * sizeof(struct NatChunk));

        if (chunks == NULL) {
            sNatUsed = usedBefore;
            return FALSE;
        }
        for (k = 0; k < nchunks; k++) {
            chunks[k] = tmpChunks[k];
        }
        m->chunks = chunks;
        m->nchunks = nchunks;
        m->mixed = FALSE;
        for (k = 0; k < nchunks; k++) {
            m->mixed |= (chunks[k].flags & (NAT_XLU | NAT_DECAL)) != 0;
        }
    }
    return TRUE;
}

// Once per frame, before anything is drawn: a full arena holds meshes of levels left behind
// too, so it is emptied, and what is still in view gets captured again
u32 gSatNatResets;
u32 gSatNatUsed;

// Bench diagnostics: the table entries of display lists in [lo, hi)
void sm64_nat_dump(u32 lo, u32 hi, void (*out)(u32 dl, u32 key, s32 state, u32 nchunks)) {
    s32 k;

    if (sNatMeshes == NULL) {
        return;
    }
    for (k = 0; k < NAT_MESHES; k++) {
        const struct NatMesh *m = &sNatMeshes[k];

        if (m->state != 0 && (uintptr_t) m->dl >= lo && (uintptr_t) m->dl < hi) {
            out((u32) (uintptr_t) m->dl, m->key, m->state, m->nchunks);
        }
    }
}

#if SAT_INSTR
#define NAT_TRI_COUNT(x) x
#else
#define NAT_TRI_COUNT(x) ((void) 0)
#endif
u32 gSatNatTri[16]; // bench, per frame: vertices, triangles, clipped (general), culled, big (general), fast; ticks: boxes, vertices, triangles, all
static void nat_frame_start(void) {
    bzero(gSatNatTri, sizeof(gSatNatTri));
    s32 k;

    gSatNatUsed = sNatUsed;
    if (!sNatFull) {
        return;
    }
    gSatNatResets++;
    nat_wait_master();
    for (k = 0; k < NAT_MESHES; k++) {
        sNatMeshes[k].state = 0;
    }
    sNatUsed = 0;
    sNatFull = FALSE;
}

static void cap_start(struct NatMesh *m, s32 depth) {
    sCapActive = TRUE;
    sCapMesh = m;
    sCapNV = sCapNT = 0;
    sCapFail = FALSE;
    sCapValid = 0;
    sCapDepth = depth;
    sCapLights = sCapTexture = sCapCullSet = sCapLit = FALSE;
    sCapNS = 0;
    gSatNatStats[5] = 0;
}

u32 gSatCapFails[32][3]; // bench diagnostics: display list, reason, vertices
static u32 sCapFailCount;

static void cap_finish(void) {
    struct NatMesh *m = sCapMesh;

    sCapActive = FALSE;
    if (sCapFail && sCapFailCount < 32) {
        u32 *f = gSatCapFails[sCapFailCount++];

        f[0] = (u32) (uintptr_t) m->dl;
        f[1] = sCapFail ? gSatNatStats[5] : 999;
        f[2] = sCapNV | (sCapNT << 16);
    }
    if (!sCapFail && sCapLit && sCapNV < NAT_MIN_LIT_VTX) {
        gSatNatStats[5] = 7;
        sCapFail = TRUE;
    }
    if (sCapFail || sCapNV < NAT_MIN_VTX || (sCapNT == 0 && sCapNS == 0)) {
        if (sCapNV >= NAT_MIN_VTX) {
            gSatNatStats[4]++;
        }
        m->state = -1;
        // Bench diagnostics: why, above the "tried" bit
        m->nchunks = 1 | ((sCapFail ? gSatNatStats[5] : (sCapNV < NAT_MIN_VTX ? 97 : 98)) << 8) | (sCapNT << 16);
        return;
    }
    gSatNatStats[5] = 0;
    m->state = nat_build(m) ? 1 : -1;
    m->nsprites = 0;
    if (m->state == 1 && sCapNS > 0) {
        struct NatSprite *sp = (struct NatSprite *) nat_alloc(sCapNS * sizeof(struct NatSprite));
        s32 k;

        if (sp == NULL) {
            m->state = -1;
        } else {
            for (k = 0; k < sCapNS; k++) {
                sp[k] = sCapSprites[k];
            }
            m->sprites = sp;
            m->nsprites = sCapNS;
        }
    }
    gSatNatStats[3] += m->state == 1;
    if (m->state != 1 && sCapFailCount < 32) {
        u32 *f = gSatCapFails[sCapFailCount++];

        f[0] = (u32) (uintptr_t) m->dl;
        f[1] = 100 + gSatNatStats[5];
        f[2] = sCapNV;
    }
}

// ---- Drawing a compiled mesh ----

static struct NatX sNatX[NAT_CHUNK_VTX + 1];

// 1..5: the side of the screen a box lies beyond (see bound_side())
static s32 box_side(const s16 *c, const u16 *h) {
    s32 pos[3], cx, cy, cw, tmp;
    const s32 *m = sXf[0];
    const s32 *pv = pos;
    const s32(*x)[4] = (const s32(*)[4]) sXf;

    pos[0] = c[0];
    pos[1] = c[1];
    pos[2] = c[2];
    __asm__(XFORM_COLUMN("%[cx]") XFORM_COLUMN("%[cy]") XFORM_COLUMN("%[cw]")
            : [cx] "=&r"(cx), [cy] "=&r"(cy), [cw] "=&r"(cw), [tmp] "=&r"(tmp), [m] "+r"(m), [v] "+r"(pv)
            : "m"(pos), "m"(sXf)
            : "mach", "macl", "t");
    if (cw + box_reach(h, x[2][1], x[2][2], x[2][3]) < NEAR_CW) return 5;
    if (cx - cw > box_reach(h, x[0][1] - x[2][1], x[0][2] - x[2][2], x[0][3] - x[2][3])) return 1;
    if (-cx - cw > box_reach(h, x[0][1] + x[2][1], x[0][2] + x[2][2], x[0][3] + x[2][3])) return 2;
    if (cy - cw > box_reach(h, x[1][1] - x[2][1], x[1][2] - x[2][2], x[1][3] - x[2][3])) return 3;
    if (-cy - cw > box_reach(h, x[1][1] + x[2][1], x[1][2] + x[2][2], x[1][3] + x[2][3])) return 4;
    return 0;
}

// box_side() with the rows' absolute values worked out once per mesh, and 32-bit products:
// |row| >> 8 times the half extents (the box tests took 4 ms a frame with 64-bit ones).
// FALSE from box_rows() if a row is too big for that (then box_side()).
struct BoxRows {
    u32 a[5][3];
};

static s32 box_rows(const s32 xf[3][4], struct BoxRows *b) {
    const s32(*x)[4] = xf;
    s32 j;

    for (j = 0; j < 3; j++) {
        const s32 r[5] = { x[2][j + 1], x[0][j + 1] - x[2][j + 1], x[0][j + 1] + x[2][j + 1],
                           x[1][j + 1] - x[2][j + 1], x[1][j + 1] + x[2][j + 1] };
        s32 i;

        for (i = 0; i < 5; i++) {
            const u32 v = (u32) iabs32(r[i]);

            if (v >= (1u << 22)) {
                return FALSE;
            }
            b->a[i][j] = v >> 8;
        }
    }
    return TRUE;
}

static inline s32 row_reach(const u32 *a, const u16 *h) {
    // + the extents: what the >> 8 dropped is less than one each
    return (s32) (a[0] * h[0] + a[1] * h[1] + a[2] * h[2] + h[0] + h[1] + h[2]);
}

static s32 box_side_fast(const s32 xf[3][4], const s16 *c, const u16 *h, const struct BoxRows *b) {
    s32 pos[3], cx, cy, cw, tmp;
    const s32 *m = xf[0];
    const s32 *pv = pos;

    pos[0] = c[0];
    pos[1] = c[1];
    pos[2] = c[2];
    __asm__(XFORM_COLUMN("%[cx]") XFORM_COLUMN("%[cy]") XFORM_COLUMN("%[cw]")
            : [cx] "=&r"(cx), [cy] "=&r"(cy), [cw] "=&r"(cw), [tmp] "=&r"(tmp), [m] "+r"(m), [v] "+r"(pv)
            : "m"(pos), "m"(*xf)
            : "mach", "macl", "t");
    if (cw + row_reach(b->a[0], h) < NEAR_CW) return 5;
    if (cx - cw > row_reach(b->a[1], h)) return 1;
    if (-cx - cw > row_reach(b->a[2], h)) return 2;
    if (cy - cw > row_reach(b->a[3], h)) return 3;
    if (-cy - cw > row_reach(b->a[4], h)) return 4;
    return 0;
}

// Hands work over to the master (NAT_JOB_*), with this mesh call's matrix. FALSE if no room.
static s32 nat_job(const void *p, u32 n, u32 kind, u32 cull) {
    struct NatJob *j;
    s32 i;

    if (sNatJobCount >= NAT_MAX_JOBS || n > 0xFFFF) {
        return FALSE;
    }
    if (sNatCall < 0) {
        struct NatCall *c;

        if (sNatCallCount >= NAT_MAX_CALLS) {
            return FALSE;
        }
        c = &sNatCalls[sNatCall = sNatCallCount++];
        for (i = 0; i < 12; i++) {
            c->xf[i >> 2][i & 3] = sXf[i >> 2][i & 3];
        }
        c->cull = cull;
        c->additive = sShadeAdditive;
    }
    j = &sNatJobs[sNatJobCount++];
    j->p = p;
    j->n = n;
    j->call = sNatCall;
    j->kind = kind;
    return TRUE;
}

// A triangle the fast loop cannot take (clipped, or big): through the general path, untextured,
// with its colors back from the base and the Gouraud offsets
static void nat_general(const struct NatTri *t, const struct NatX *const *x) {
    struct XVtx v[3];
    const s32 first = sPolyCount;
    const u32 base = t->base;
    s32 j, k;

    for (j = 0; j < 3; j++) {
        const u32 sh = t->shade[j];
        s32 r = (s32) (base & 31) + (s32) (sh & 31) - 16, g = (s32) ((base >> 5) & 31) + (s32) ((sh >> 5) & 31) - 16,
            b = (s32) ((base >> 10) & 31) + (s32) ((sh >> 10) & 31) - 16;

        v[j].cx = x[j]->cx;
        v[j].cy = x[j]->cy;
        v[j].cw = x[j]->cw;
        v[j].x = x[j]->x;
        v[j].y = x[j]->y;
        v[j].out = x[j]->out;
        v[j].s = v[j].t = 0;
        v[j].r = (r < 0 ? 0 : (r > 31 ? 31 : r)) << 3;
        v[j].g = (g < 0 ? 0 : (g > 31 ? 31 : g)) << 3;
        v[j].b = (b < 0 ? 0 : (b > 31 ? 31 : b)) << 3;
    }
    sXlu = (t->flags & NAT_XLU) ? SAT_TEX_XLU : 0;
    sTexInfo.depth_mode = (t->flags & NAT_NEAREST) ? DEPTH_NEAREST : ((t->flags & NAT_FARTHEST) ? DEPTH_FARTHEST : DEPTH_MEAN);
    if (!(t->flags & NAT_CULL_INHERIT)) {
        sGeometryMode = (t->flags & NAT_CULL) ? (sGeometryMode | G_CULL_BACK) : (sGeometryMode & ~G_CULL_BACK);
    }
    cmd_tri(&v[0], &v[1], &v[2], NULL);
    if (t->flags & NAT_DECAL) {
        for (k = first; k < sPolyCount; k++) {
            const u32 depth = sPolys[k].depth;

            sPolys[k].depth = depth > DECAL_BIAS ? depth - DECAL_BIAS : 1;
        }
    }
}

static void nat_draw(const struct NatMesh *m) {
    // State the general path reads, restored after
    const s32 textureOn = sTextureOn;
    const u32 xlu = sXlu, geometryMode = sGeometryMode, shadeSrc = sShadeSrc;
    const u8 depthMode = sTexInfo.depth_mode;
    const u32 callerCull = geometryMode & G_CULL_BACK;
    u32 ci;
#if SAT_INSTR
    const u16 natT0 = sat_ticks();
#endif

    if (sMvpDirty) {
        update_mvp();
    }
    struct BoxRows rows;
    const s32 fastBoxes = box_rows((const s32(*)[4]) sXf, &rows);
    const s32 defer = fastBoxes && sNatJobs != NULL;
    u32 first = 0; // chunks [0, first) went to the master

    sNatCall = -1;
    if (defer && !m->mixed) {
        // As many of the first chunks as the share has room for: work counted in chunks
        u32 want, k;

        sNatWorkTotal += m->nchunks;
        want = (gSatNatShare * sNatWorkTotal) >> 8;
        k = want > sNatWorkDeferred ? want - sNatWorkDeferred : 0;
        k = k < m->nchunks ? k : m->nchunks;
        if (k != 0 && nat_job(m->chunks, k, NAT_JOB_CHUNKS, callerCull)) {
            sNatWorkDeferred += k;
            first = k;
            if (first == m->nchunks && m->nsprites != 0 && nat_job(m->sprites, m->nsprites, NAT_JOB_SPRITES, callerCull)) {
                sPerspDrawn = TRUE;
                return;
            }
        }
    }
    sTextureOn = FALSE;
    sShadeSrc = 0;
    for (ci = first; ci < m->nchunks; ci++) {
        const struct NatChunk *ch = &m->chunks[ci];
        const s16 *pv = ch->v;
        s32 i;
        NAT_TRI_COUNT(const u16 b0 = sat_ticks());
        const s32 side = fastBoxes ? box_side_fast((const s32(*)[4]) sXf, ch->c, ch->h, &rows) : box_side(ch->c, ch->h);
        NAT_TRI_COUNT(gSatNatTri[6] += (u16) (sat_ticks() - b0));

        if (side != 0) {
            gSatNatStats[1]++;
            continue;
        }
        gSatNatStats[0]++;
        if (defer && m->mixed && !(ch->flags & (NAT_XLU | NAT_DECAL))) {
            sNatWorkTotal++;
            if ((sNatWorkDeferred + 1) * 256 <= gSatNatShare * sNatWorkTotal && nat_job(ch, 1, NAT_JOB_CHUNK, callerCull)) {
                sNatWorkDeferred++;
                continue;
            }
        }
        sVerts += ch->nv;
        NAT_TRI_COUNT(const u16 v0t = sat_ticks());
        NAT_TRI_COUNT(gSatNatTri[0] += ch->nv);
        NAT_TRI_COUNT(gSatNatTri[1] += ch->nt);
        for (i = 0; i < ch->nv; i++, pv += 3) {
            struct NatX *d = &sNatX[i];
            const s32 *mx = sXf[0];
            s32 pos[3];
            const s32 *pp = pos;
            s32 cx, cy, cw, tmp, lim;
            u32 out = 0;

            pos[0] = pv[0];
            pos[1] = pv[1];
            pos[2] = pv[2];
            __asm__(XFORM_COLUMN("%[cx]") XFORM_COLUMN("%[cy]") XFORM_COLUMN("%[cw]")
                    : [cx] "=&r"(cx), [cy] "=&r"(cy), [cw] "=&r"(cw), [tmp] "=&r"(tmp), [m] "+r"(mx), [v] "+r"(pp)
                    : "m"(pos), "m"(sXf)
                    : "mach", "macl", "t");
            // 1 / w on the divider first: it runs while the rest is worked out
            if (cw >= NEAR_CW) {
                DIVU_DVSR = cw;
                DIVU_DVDNTH = SCREEN_HALF_W;
                DIVU_DVDNTL = 0;
            }
            d->cx = cx;
            d->cy = cy;
            d->cw = cw;
            lim = GUARD * cw;
            if (cw < NEAR_CW) out |= OUT_NEAR;
            if (cx > lim) out |= OUT_RIGHT;
            if (cx < -lim) out |= OUT_LEFT;
            if (cy > lim) out |= OUT_TOP;
            if (cy < -lim) out |= OUT_BOTTOM;
            d->out = out;
            if (out == 0) {
                const s32 inv = DIVU_DVDNTL;

                d->x = SCREEN_X(cx, inv);
                d->y = SCREEN_Y(cy, inv);
            }
        }
        NAT_TRI_COUNT(const u16 t0t = sat_ticks());
        NAT_TRI_COUNT(gSatNatTri[12] += (u16) (t0t - v0t));
        {
            const struct NatTri *t = ch->t;
            const s32 w = SCREEN_HALF_W, h = SCREEN_HALF_W * 3 / 4;

            for (i = 0; i < ch->nt; i++, t++) {
                const struct NatX *x[3];
                s32 cross;
                u32 d;
                struct SatPoly *p;

                x[0] = &sNatX[t->a];
                x[1] = &sNatX[t->b];
                x[2] = &sNatX[t->c];
                sTris++;
                if (x[0]->out | x[1]->out | x[2]->out) {
                    if (!(x[0]->out & x[1]->out & x[2]->out)) {
                        NAT_TRI_COUNT(gSatNatTri[2]++);
                        NAT_TRI_COUNT(const u16 g0 = sat_ticks());
                        nat_general(t, x);
                        NAT_TRI_COUNT(gSatNatTri[9] += (u16) (sat_ticks() - g0));
                    }
                    continue;
                }
                cross = (s16) (x[1]->x - x[0]->x) * (s16) (x[2]->y - x[0]->y)
                        - (s16) (x[1]->y - x[0]->y) * (s16) (x[2]->x - x[0]->x);
                if ((cross >= 0 && ((t->flags & NAT_CULL_INHERIT) ? callerCull : (t->flags & NAT_CULL)))
                    || (x[0]->x < -w && x[1]->x < -w && x[2]->x < -w) || (x[0]->x > w && x[1]->x > w && x[2]->x > w)
                    || (x[0]->y < -h && x[1]->y < -h && x[2]->y < -h) || (x[0]->y > h && x[1]->y > h && x[2]->y > h)) {
                    sCulled++;
                    NAT_TRI_COUNT(gSatNatTri[3]++);
                    continue;
                }
                if (iabs(cross) > SPLIT_SIMPLE_AREA2) {
                    NAT_TRI_COUNT(gSatNatTri[4]++);
                    NAT_TRI_COUNT(const u16 g0 = sat_ticks());
                    nat_general(t, x);
                    NAT_TRI_COUNT(gSatNatTri[10] += (u16) (sat_ticks() - g0));
                    continue;
                }
                if (!POLY_ROOM(1)) {
                    break;
                }
                NAT_TRI_COUNT(gSatNatTri[5]++);
                p = &sPolys[sPolyCount++];
                SHADE_PAIR(p, 0) = ((u32) t->shade[0] << 16) | t->shade[1];
                SHADE_PAIR(p, 2) = ((u32) t->shade[2] << 16) | t->shade[2];
                p->xy[0] = XY(x[0]);
                p->xy[1] = XY(x[1]);
                p->xy[2] = p->xy[3] = XY(x[2]);
                if (t->flags & NAT_NEAREST) {
                    d = MIN(x[0]->cw, MIN(x[1]->cw, x[2]->cw)) >> 8;
                } else if (t->flags & NAT_FARTHEST) {
                    d = MAX(x[0]->cw, MAX(x[1]->cw, x[2]->cw)) >> 8;
                } else {
                    d = mulhi(x[0]->cw + x[1]->cw + x[2]->cw, 5592405);
                }
                if ((t->flags & NAT_DECAL) && d > DECAL_BIAS) {
                    d -= DECAL_BIAS;
                }
                DEPTH_COLOR(p) = (d << 16) | t->base;
                p->tex = (t->flags & NAT_XLU) ? SAT_TEX_UNTEXTURED_XLU : NULL;
                p->tfmt = SAT_TEX_NONE | ((t->flags & NAT_XLU) ? SAT_TEX_XLU : 0);
            }
        }
        NAT_TRI_COUNT(gSatNatTri[13] += (u16) (sat_ticks() - t0t));
    }
    NAT_TRI_COUNT(const u16 s0 = sat_ticks());
    NAT_TRI_COUNT(gSatNatTri[14]++);
    NAT_TRI_COUNT(gSatNatTri[15] += m->nchunks);
    NAT_TRI_COUNT(gSatNatTri[7] += !fastBoxes);
    for (ci = 0; ci < m->nsprites && POLY_ROOM(1); ci++) {
        const struct NatSprite *sp = &m->sprites[ci];
        struct SatPoly *p = &sPolys[sPolyCount];
        u32 nearest = 0xFFFFFFFF;
        s32 k, ok = TRUE;

        for (k = 0; k < 4; k++) {
            const s32 *mx = sXf[0];
            const s32 *pp = sp->corner[k];
            s32 cx, cy, cw, tmp, x, y;

            __asm__(XFORM_COLUMN("%[cx]") XFORM_COLUMN("%[cy]") XFORM_COLUMN("%[cw]")
                    : [cx] "=&r"(cx), [cy] "=&r"(cy), [cw] "=&r"(cw), [tmp] "=&r"(tmp), [m] "+r"(mx), [v] "+r"(pp)
                    : "m"(sp->corner[k]), "m"(sXf)
                    : "mach", "macl", "t");
            if (cw < NEAR_CW || cx > GUARD * cw || cx < -GUARD * cw || cy > GUARD * cw || cy < -GUARD * cw) {
                ok = FALSE;
                break;
            }
            project(cx, cy, cw, &x, &y);
            p->xy[k] = (x << 16) | (y & 0xFFFF);
            if ((u32) cw < nearest) {
                nearest = cw;
            }
        }
        if (!ok) {
            continue;
        }
        nearest >>= 8;
        if ((sp->flags & NAT_DECAL) && nearest > DECAL_BIAS) {
            nearest -= DECAL_BIAS;
        }
        SHADE_PAIR(p, 0) = ((u32) sp->shade << 16) | sp->shade;
        SHADE_PAIR(p, 2) = ((u32) sp->shade << 16) | sp->shade;
        DEPTH_COLOR(p) = (nearest << 16) | 0x8000;
        p->tex = sp->tex;
        TEX_SIZE(p) = ((u32) sp->w << 16) | sp->h;
        p->tfmt = sp->fmt;
        p->crop[0] = sp->w >> 3;
        p->crop[1] = sp->h;
        p->tint = sp->tint;
        sPolyCount++;
    }
    NAT_TRI_COUNT(gSatNatTri[8] += (u16) (sat_ticks() - s0));
    sPerspDrawn = TRUE;
#if SAT_INSTR
    gSatNatTri[11] += (u16) (sat_ticks() - natT0);
#endif
    sTextureOn = textureOn;
    sXlu = xlu;
    sGeometryMode = geometryMode;
    sShadeSrc = shadeSrc;
    sTexInfo.depth_mode = depthMode;
}

// Once per frame, on the slave: the other job list (the master may still read the last one)
static void nat_jobs_start(void) {
    const s32 k = sNatJobs == sNatJobBuf[0];

    sNatJobs = sNatJobBuf[k];
    sNatCalls = sNatCallBuf[k];
    sNatJobCount = sNatCallCount = 0;
    sNatWorkTotal = sNatWorkDeferred = 0;
}

// ---- The master's side ----
// What nat_draw() and the general path (nat_general(), cmd_tri(), draw_tri(), draw_untextured(),
// simple_poly()) do for these untextured, opaque, non-decal triangles, with the slave's state
// as arguments: the same polygons.

struct NatOut {
    struct SatPolyList *list;
    s32 n;
};

// Room for need more polygons; as poly_spill(): the list in HWRAM ran out
static s32 nat_room(struct NatOut *o, s32 need) {
    struct SatPolyList *const list = o->list;

    if (o->n + need <= list->cap) {
        return TRUE;
    }
    if (list->cap < SAT_MAX_POLYS) {
        struct SatPoly *const cold = sPolyBuf[list->polys == sPolyHot[1]];

        bcopy(list->polys, cold, o->n * sizeof(struct SatPoly));
        list->polys = cold;
        list->cap = SAT_MAX_POLYS;
    }
    return o->n + need <= list->cap;
}

// simple_poly() without a texture, opaque
static void nat_m_simple(struct NatOut *o, const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2,
                         u32 mode, u32 additive) {
    struct SatPoly *p = &o->list->polys[o->n++];
    const struct XVtx *v[3];
    u32 rgb[3], k, base;
    s32 avg[3] = { 0, 0, 0 };

    v[0] = v0;
    v[1] = v1;
    v[2] = v2;
    for (k = 0; k < 3; k++) {
        rgb[k] = additive ? 0xFFFFFF
                          : (MODULATE(0xFF, v[k]->r) << 16) | (MODULATE(0xFF, v[k]->g) << 8) | MODULATE(0xFF, v[k]->b);
        avg[0] += rgb[k] >> 16;
        avg[1] += (rgb[k] >> 8) & 0xFF;
        avg[2] += rgb[k] & 0xFF;
    }
    for (k = 0; k < 3; k++) {
        avg[k] = (((u32) avg[k] * 21846) >> 16) >> 3;
    }
    base = 0x8000 | (avg[2] << 10) | (avg[1] << 5) | avg[0];
    for (k = 0; k < 3; k++) {
        s32 r = (s32) (rgb[k] >> 19) - avg[0] + 16, g = (s32) ((rgb[k] >> 11) & 31) - avg[1] + 16,
            b = (s32) ((rgb[k] >> 3) & 31) - avg[2] + 16;
        r = r < 0 ? 0 : (r > 31 ? 31 : r);
        g = g < 0 ? 0 : (g > 31 ? 31 : g);
        b = b < 0 ? 0 : (b > 31 ? 31 : b);
        p->shade[k] = additive ? shade_entry(v[k]->r, v[k]->g, v[k]->b) : 0x8000 | (b << 10) | (g << 5) | r;
    }
    p->shade[3] = p->shade[2];
    p->xy[0] = XY(v0);
    p->xy[1] = XY(v1);
    p->xy[2] = p->xy[3] = XY(v2);
    if (mode == DEPTH_NEAREST) {
        DEPTH_COLOR(p) = ((u32) (MIN(v0->cw, MIN(v1->cw, v2->cw)) >> 8) << 16) | base;
    } else if (mode == DEPTH_FARTHEST) {
        DEPTH_COLOR(p) = ((u32) (MAX(v0->cw, MAX(v1->cw, v2->cw)) >> 8) << 16) | base;
    } else {
        DEPTH_COLOR(p) = (mulhi(v0->cw + v1->cw + v2->cw, 5592405) << 16) | base;
    }
    p->tex = NULL;
    p->tfmt = SAT_TEX_NONE;
}

// draw_untextured()
static void nat_m_untextured(struct NatOut *o, const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2,
                             s32 screen2, s32 depth, u32 mode, u32 additive) {
    if (!nat_room(o, 1)) {
        return;
    }
    if (screen2 > SPLIT_SIMPLE_AREA2 && depth < MAX_SIMPLE_SPLIT_DEPTH) {
        struct XVtx m01, m12, m20;

        midpoint(v0, v1, &m01);
        midpoint(v1, v2, &m12);
        midpoint(v2, v0, &m20);
        screen2 >>= 2;
        depth++;
        nat_m_untextured(o, v0, &m01, &m20, screen2, depth, mode, additive);
        nat_m_untextured(o, &m01, v1, &m12, screen2, depth, mode, additive);
        nat_m_untextured(o, &m20, &m12, v2, screen2, depth, mode, additive);
        nat_m_untextured(o, &m01, &m12, &m20, screen2, depth, mode, additive);
        return;
    }
    nat_m_simple(o, v0, v1, v2, mode, additive);
}

// draw_tri()
static void nat_m_tri(struct NatOut *o, const struct XVtx *v0, const struct XVtx *v1, const struct XVtx *v2, u32 cull,
                      u32 mode, u32 additive) {
    const s32 cross = (s16) (v1->x - v0->x) * (s16) (v2->y - v0->y) - (s16) (v1->y - v0->y) * (s16) (v2->x - v0->x);

    if ((cross >= 0 && cull) || off_screen(v0, v1, v2)) {
        return;
    }
    nat_m_untextured(o, v0, v1, v2, iabs(cross), 0, mode, additive);
}

// nat_general() and cmd_tri()
static struct XVtx sClipMaster[2][MAX_CLIP_VERTS];
static void nat_m_general(struct NatOut *o, const struct NatTri *t, const struct NatX *const *x,
                          const struct NatCall *call) {
    struct XVtx v[3];
    const u32 base = t->base;
    const u32 mode = (t->flags & NAT_NEAREST) ? DEPTH_NEAREST : ((t->flags & NAT_FARTHEST) ? DEPTH_FARTHEST : DEPTH_MEAN);
    const u32 cull = (t->flags & NAT_CULL_INHERIT) ? call->cull : (t->flags & NAT_CULL);
    u32 any;
    s32 j, n = 3;
    struct XVtx *poly;

    gSatNatMasterStats[2]++;
    for (j = 0; j < 3; j++) {
        const u32 sh = t->shade[j];
        s32 r = (s32) (base & 31) + (s32) (sh & 31) - 16, g = (s32) ((base >> 5) & 31) + (s32) ((sh >> 5) & 31) - 16,
            b = (s32) ((base >> 10) & 31) + (s32) ((sh >> 10) & 31) - 16;

        v[j].cx = x[j]->cx;
        v[j].cy = x[j]->cy;
        v[j].cw = x[j]->cw;
        v[j].x = x[j]->x;
        v[j].y = x[j]->y;
        v[j].out = x[j]->out;
        v[j].s = v[j].t = 0;
        v[j].r = (r < 0 ? 0 : (r > 31 ? 31 : r)) << 3;
        v[j].g = (g < 0 ? 0 : (g > 31 ? 31 : g)) << 3;
        v[j].b = (b < 0 ? 0 : (b > 31 ? 31 : b)) << 3;
    }
    any = v[0].out | v[1].out | v[2].out;
    if (any == 0) {
        nat_m_tri(o, &v[0], &v[1], &v[2], cull, mode, call->additive);
        return;
    }
    if (v[0].out & v[1].out & v[2].out) {
        return;
    }
    sClipMaster[0][0] = v[0];
    sClipMaster[0][1] = v[1];
    sClipMaster[0][2] = v[2];
    poly = clip_polygon_buf(sClipMaster, &n, any);
    if (n < 3) {
        return;
    }
    for (j = 0; j < n; j++) {
        struct XVtx *c = &poly[j];
        s32 sx, sy;

        project(c->cx, c->cy, c->cw < NEAR_CW / 2 ? NEAR_CW / 2 : c->cw, &sx, &sy);
        c->x = sx;
        c->y = sy;
    }
    for (j = 1; j + 1 < n; j++) {
        nat_m_tri(o, &poly[0], &poly[j], &poly[j + 1], cull, mode, call->additive);
    }
}

// The most polygons one triangle makes: a clipped polygon's fan, each piece split in 4
#define NAT_TRI_MAX_POLYS ((MAX_CLIP_VERTS - 2) * 4)

// One chunk in view: nat_draw()'s loops
static void nat_m_chunk(struct NatOut *o, const struct NatChunk *ch, const struct NatCall *call) {
    struct NatX *const nx = sNatXMaster;
    const s16 *pv = ch->v;
    const struct NatTri *t = ch->t;
    const s32 w = SCREEN_HALF_W, h = SCREEN_HALF_W * 3 / 4;
    s32 i;

    for (i = 0; i < ch->nv; i++, pv += 3) {
        struct NatX *d = &nx[i];
        const s32 *mx = call->xf[0];
        s32 pos[3];
        const s32 *pp = pos;
        s32 cx, cy, cw, tmp, lim;
        u32 out = 0;

        pos[0] = pv[0];
        pos[1] = pv[1];
        pos[2] = pv[2];
        __asm__(XFORM_COLUMN("%[cx]") XFORM_COLUMN("%[cy]") XFORM_COLUMN("%[cw]")
                : [cx] "=&r"(cx), [cy] "=&r"(cy), [cw] "=&r"(cw), [tmp] "=&r"(tmp), [m] "+r"(mx), [v] "+r"(pp)
                : "m"(pos), "m"(call->xf)
                : "mach", "macl", "t");
        if (cw >= NEAR_CW) {
            DIVU_DVSR = cw;
            DIVU_DVDNTH = SCREEN_HALF_W;
            DIVU_DVDNTL = 0;
        }
        d->cx = cx;
        d->cy = cy;
        d->cw = cw;
        lim = GUARD * cw;
        if (cw < NEAR_CW) out |= OUT_NEAR;
        if (cx > lim) out |= OUT_RIGHT;
        if (cx < -lim) out |= OUT_LEFT;
        if (cy > lim) out |= OUT_TOP;
        if (cy < -lim) out |= OUT_BOTTOM;
        d->out = out;
        if (out == 0) {
            const s32 inv = DIVU_DVDNTL;

            d->x = SCREEN_X(cx, inv);
            d->y = SCREEN_Y(cy, inv);
        }
    }
    for (i = 0; i < ch->nt; i++, t++) {
        const struct NatX *x[3];
        s32 cross;
        u32 d;
        struct SatPoly *p;

        x[0] = &nx[t->a];
        x[1] = &nx[t->b];
        x[2] = &nx[t->c];
        if (x[0]->out | x[1]->out | x[2]->out) {
            if (!(x[0]->out & x[1]->out & x[2]->out) && nat_room(o, NAT_TRI_MAX_POLYS)) {
                nat_m_general(o, t, x, call);
            }
            continue;
        }
        cross = (s16) (x[1]->x - x[0]->x) * (s16) (x[2]->y - x[0]->y) - (s16) (x[1]->y - x[0]->y) * (s16) (x[2]->x - x[0]->x);
        if ((cross >= 0 && ((t->flags & NAT_CULL_INHERIT) ? call->cull : (t->flags & NAT_CULL)))
            || (x[0]->x < -w && x[1]->x < -w && x[2]->x < -w) || (x[0]->x > w && x[1]->x > w && x[2]->x > w)
            || (x[0]->y < -h && x[1]->y < -h && x[2]->y < -h) || (x[0]->y > h && x[1]->y > h && x[2]->y > h)) {
            continue;
        }
        if (iabs(cross) > SPLIT_SIMPLE_AREA2) {
            if (nat_room(o, NAT_TRI_MAX_POLYS)) {
                nat_m_general(o, t, x, call);
            }
            continue;
        }
        if (!nat_room(o, 1)) {
            return;
        }
        p = &o->list->polys[o->n++];
        SHADE_PAIR(p, 0) = ((u32) t->shade[0] << 16) | t->shade[1];
        SHADE_PAIR(p, 2) = ((u32) t->shade[2] << 16) | t->shade[2];
        p->xy[0] = XY(x[0]);
        p->xy[1] = XY(x[1]);
        p->xy[2] = p->xy[3] = XY(x[2]);
        if (t->flags & NAT_NEAREST) {
            d = MIN(x[0]->cw, MIN(x[1]->cw, x[2]->cw)) >> 8;
        } else if (t->flags & NAT_FARTHEST) {
            d = MAX(x[0]->cw, MAX(x[1]->cw, x[2]->cw)) >> 8;
        } else {
            d = mulhi(x[0]->cw + x[1]->cw + x[2]->cw, 5592405);
        }
        DEPTH_COLOR(p) = (d << 16) | t->base;
        p->tex = NULL;
        p->tfmt = SAT_TEX_NONE;
    }
}

// A mesh's sprites: nat_draw()'s last loop
static void nat_m_sprites(struct NatOut *o, const struct NatSprite *sp, u32 n, const struct NatCall *call) {
    u32 ci;

    for (ci = 0; ci < n && nat_room(o, 1); ci++, sp++) {
        struct SatPoly *p = &o->list->polys[o->n];
        u32 nearest = 0xFFFFFFFF;
        s32 k, ok = TRUE;

        for (k = 0; k < 4; k++) {
            const s32 *mx = call->xf[0];
            const s32 *pp = sp->corner[k];
            s32 cx, cy, cw, tmp, x, y;

            __asm__(XFORM_COLUMN("%[cx]") XFORM_COLUMN("%[cy]") XFORM_COLUMN("%[cw]")
                    : [cx] "=&r"(cx), [cy] "=&r"(cy), [cw] "=&r"(cw), [tmp] "=&r"(tmp), [m] "+r"(mx), [v] "+r"(pp)
                    : "m"(sp->corner[k]), "m"(call->xf)
                    : "mach", "macl", "t");
            if (cw < NEAR_CW || cx > GUARD * cw || cx < -GUARD * cw || cy > GUARD * cw || cy < -GUARD * cw) {
                ok = FALSE;
                break;
            }
            project(cx, cy, cw, &x, &y);
            p->xy[k] = (x << 16) | (y & 0xFFFF);
            if ((u32) cw < nearest) {
                nearest = cw;
            }
        }
        if (!ok) {
            continue;
        }
        nearest >>= 8;
        if ((sp->flags & NAT_DECAL) && nearest > DECAL_BIAS) {
            nearest -= DECAL_BIAS;
        }
        SHADE_PAIR(p, 0) = ((u32) sp->shade << 16) | sp->shade;
        SHADE_PAIR(p, 2) = ((u32) sp->shade << 16) | sp->shade;
        DEPTH_COLOR(p) = (nearest << 16) | 0x8000;
        p->tex = sp->tex;
        TEX_SIZE(p) = ((u32) sp->w << 16) | sp->h;
        p->tfmt = sp->fmt;
        p->crop[0] = sp->w >> 3;
        p->crop[1] = sp->h;
        p->tint = sp->tint;
        o->n++;
    }
}

// Master side: the work the slave handed over with the list it filled, appended to it
s32 sm64_nat_deferred(struct SatPolyList *list) {
    const struct NatJob *j = (const struct NatJob *) list->nat_jobs;
    const struct NatCall *calls = (const struct NatCall *) list->nat_calls;
    struct NatOut o;
    struct BoxRows rows;
    s32 k, rowsCall = -1;

    o.list = list;
    o.n = list->count;
    list->nat_first = o.n;
    list->nat_count = 0;
    gSatNatMasterStats[0] = list->nat_job_count;
    gSatNatMasterStats[2] = 0;
    for (k = 0; k < list->nat_job_count; k++, j++) {
        const struct NatCall *call = &calls[j->call];

        if (j->kind == NAT_JOB_CHUNKS) {
            const struct NatChunk *ch = (const struct NatChunk *) j->p;
            u32 i;

            // The slave checked that box_rows() works for this matrix
            if (rowsCall != j->call) {
                box_rows(call->xf, &rows);
                rowsCall = j->call;
            }
            for (i = 0; i < j->n; i++, ch++) {
                if (box_side_fast(call->xf, ch->c, ch->h, &rows) == 0) {
                    nat_m_chunk(&o, ch, call);
                }
            }
        } else if (j->kind == NAT_JOB_CHUNK) {
            nat_m_chunk(&o, (const struct NatChunk *) j->p, call);
        } else {
            nat_m_sprites(&o, (const struct NatSprite *) j->p, j->n, call);
        }
    }
    list->nat_count = o.n - list->count;
    list->count = o.n;
    gSatNatMasterStats[1] = list->nat_count;
    *SAT_UNCACHED(&gSatNatMasterAdded) = list->nat_count;
    return list->nat_count;
}
