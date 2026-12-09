// Phase 4, step 1: debug renderer. Draws the collision triangles exported by sm64_scene.c as
// flat-shaded VDP1 polygons from Lakitu's camera, plus a marker on Mario.
//
// Integer-only per vertex (Q14 camera basis); the VDP1 has no depth buffer, so triangles are
// bucket-sorted far to near and drawn in that order (painter's algorithm).
#include <yaul.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sat_bridge.h"
#include "sat_texconv.h"

#define SCREEN_W 320
#define SCREEN_H 240
#define FOCAL 290 // (SCREEN_H / 2) / tan(45 deg / 2): SM64's default vertical FOV
#define NEAR_Z 64
#define FAR_Z 16383
#define MAX_COORD 640 // VDP1 time grows with polygon size; skip huge near-camera ones (no clipping yet)

#define MAX_POLYS 2000 // >= SAT_MAX_POLYS; header + polys + end must fit the 2048-entry VRAM area
#define BUCKET_SHIFT 5
// Depth sort buckets: 4 units apart up to NEAR_SORT_Z, 32 beyond, so that close-ups (the
// intro's Peach is 140 units from the camera) still sort their parts apart
#define NEAR_SORT_Z 1024
#define NEAR_BUCKETS (NEAR_SORT_Z >> 2)
#define BUCKET_COUNT (NEAR_BUCKETS + ((FAR_Z - NEAR_SORT_Z) >> BUCKET_SHIFT) + 1)

static inline uint32_t _depth_bucket(uint32_t depth) {
    const uint32_t b = depth < NEAR_SORT_Z ? depth >> 2 : NEAR_BUCKETS + ((depth - NEAR_SORT_Z) >> BUCKET_SHIFT);

    return b < BUCKET_COUNT ? b : BUCKET_COUNT - 1;
}

// CMD_CLEAR: a polygon over the whole screen in the background color. The VDP1 can erase the
// frame buffer by itself, but with a variable frame rate libyaul has it erase during VBLANK
// only, which is too short for 320x240: the lower half kept old frames wherever nothing was
// drawn (the intro's sky).
enum { CMD_SYSTEM_CLIP, CMD_LOCAL_COORD, CMD_CLEAR, CMD_FIRST_POLY };
#define BACKGROUND RGB1555(1, 2, 3, 8)

#define Q14 16384

// Static, in HWRAM: vdp1_cmdt_list_alloc() draws from libyaul's 40 KB private heap, which is too
// small, and the list must stay reachable by SCU DMA (so not LWRAM).
static vdp1_cmdt_t _cmdts[CMD_FIRST_POLY + MAX_POLYS + 2] __aligned(32);
static vdp1_cmdt_list_t _list_storage = { .cmdts = _cmdts };
static vdp1_cmdt_list_t *const _list = &_list_storage;
// Commands in the list sat_render_polys() built
static uint32_t _cmd_count;

static int16_vec2_t _proj[MAX_POLYS][3] SAT_LWRAM;
// + two in list order, see sat_render_polys()
#define BUCKET_OVERLAY BUCKET_COUNT
#define BUCKET_BACKGROUND (BUCKET_COUNT + 1)
static uint16_t _bucket_head[BUCKET_COUNT + 2];
static uint16_t _next[MAX_POLYS]; // HWRAM: read and written once per polygon, twice
#define NONE 0xFFFF

// Base colors (5-bit) per SatTriKind: floor, wall, ceiling, object
static const uint8_t _base[4][3] = {
    { 6, 22, 6 },
    { 24, 20, 12 },
    { 18, 8, 22 },
    { 8, 14, 28 },
};

// Untextured polygons need ECD|SPD set in PMOD, which vdp1_cmdt_draw_mode_set() adds for them;
// with PMOD = 0 the VDP1 treats every pixel as transparent and draws nothing.
// Translucent surfaces (xlu) use mesh (every other pixel) rather than half-transparency: the
// VDP1 draws some pixels of a distorted sprite twice, and blending them twice shows as a grid of
// lines.
static inline vdp1_cmdt_cc_t _cc(uint32_t gouraud) {
    return gouraud ? VDP1_CMDT_CC_GOURAUD : VDP1_CMDT_CC_REPLACE;
}

// gouraud: VRAM offset of a Gouraud table, 0 for none.
static void _polygon(vdp1_cmdt_t *cmd, rgb1555_t color, const int16_vec2_t *quad, uint32_t gouraud, uint32_t xlu) {
    vdp1_cmdt_polygon_set(cmd);
    vdp1_cmdt_draw_mode_set(cmd, (vdp1_cmdt_draw_mode_t) {
        .mesh_enable = xlu != 0,
        .cc_mode = _cc(gouraud),
    });
    if (gouraud) {
        vdp1_cmdt_gouraud_base_set(cmd, gouraud);
    }
    vdp1_cmdt_color_set(cmd, color);
    vdp1_cmdt_vtx_set(cmd, quad);
}

// ---- Texture cache: N64 textures converted to RGB1555 in VDP1 VRAM on first use ----
// Cut-outs (SAT_TEX_CROP, see sm64_gfx.c) are entries of their own.
//
// VRAM is filled as a ring, in allocation order: when a new texture needs room, the oldest
// entries in its way are dropped, a few at a time, rather than the whole cache at once (which
// meant converting every texture in view again on one frame). An entry the frame being built
// already uses is never dropped: overwriting it would draw the polygons before it with the
// wrong texture; that frame then draws further new textures untextured.

#define TEX_CACHE_SIZE 1024
#define TEX_HASH_SIZE 1024

struct tex_entry {
    const void *src;
    uint32_t vram;    // byte offset into VDP1 VRAM
    uint32_t bytes;   // VRAM taken, rounded up
    uint32_t used;    // _tex_frame when last used
    uint16_t w, h;
    uint16_t next;    // next entry in its hash chain, index + 1 (0: none)
    uint16_t slot;    // its hash chain
    uint16_t anext;   // next entry up in VRAM (free entries: the next free one), index + 1
    uint16_t aprev;   // previous entry down in VRAM, index + 1
    uint8_t fmt;
    uint8_t crop[10]; // SatPoly.crop, for cut-outs
    uint8_t tint;     // SatPoly.tint, for SAT_TEX_TINT
};

// In LWRAM: HWRAM is full, and this is read once per textured polygon
static struct tex_entry _tex[TEX_CACHE_SIZE] SAT_LWRAM;
// Hash chains over _tex: index + 1, 0 = empty. In HWRAM: every textured polygon looks here first
static uint16_t _tex_hash[TEX_HASH_SIZE];
// Live entries, chained in VRAM order (anext/aprev) from _tex_first to _tex_last; free ones
// chained from _tex_free. Allocation sweeps VRAM like a clock hand: at _tex_cursor, before
// entry _tex_hand (all index + 1, 0: none).
static uint32_t _tex_count;
static uint16_t _tex_first, _tex_last, _tex_free, _tex_hand;
static uint32_t _tex_vram_base, _tex_vram_end, _tex_cursor;
static uint32_t _tex_frame;
static uint32_t _tex_flushes; // entries dropped, in all
static uint32_t _tex_bytes;   // VRAM the live entries take
static uint32_t _tex_missed;  // VRAM the frame being built asked for and did not get
// Since the last sat_render_tex_stats(): textures converted, their VRAM, cache relayouts
static uint32_t _tex_conv_count, _tex_conv_bytes, _tex_relayouts;

// Gouraud tables (8 bytes per textured quad), double-buffered: the VDP1 may still be drawing
// the previous list while this frame's tables are written
static uint32_t _gouraud_vram[2];
static uint32_t _gouraud_buf;

// Texel lookup tables for the 4- and 8-bit formats (sat_texconv.h)
static struct TexconvLuts _luts SAT_LWRAM;

static inline uint32_t _tex_slot(const struct SatPoly *p) {
    const uintptr_t a = (uintptr_t) p->tex;
    uint32_t h = (a >> 3) ^ (a >> 12);

    if (p->tfmt & SAT_TEX_CROP) {
        const uint8_t *c = p->crop;
        h ^= (c[2] * 31) ^ (c[3] * 131) ^ (c[4] * 7) ^ (c[5] * 17) ^ (c[6] * 37) ^ (c[7] * 61) ^ (c[8] * 89)
             ^ (c[9] * 113);
    }
    if (p->tfmt & SAT_TEX_TINT) {
        h ^= p->tint * 11;
    }
    return h & (TEX_HASH_SIZE - 1);
}

static inline bool _tex_match(const struct tex_entry *e, const struct SatPoly *p) {
    return e->src == p->tex && e->w == p->tw && e->h == p->th && e->fmt == p->tfmt
           && (!(p->tfmt & SAT_TEX_CROP) || memcmp(e->crop, p->crop, sizeof(e->crop)) == 0)
           && (!(p->tfmt & SAT_TEX_TINT) || e->tint == p->tint);
}

// Empties the cache
static void _tex_reset(void) {
    memset(_tex_hash, 0, sizeof(_tex_hash));
    for (uint32_t i = 0; i < TEX_CACHE_SIZE; i++) {
        _tex[i].anext = i + 2 <= TEX_CACHE_SIZE ? i + 2 : 0;
    }
    _tex_free = 1;
    _tex_first = _tex_last = _tex_hand = 0;
    _tex_flushes += _tex_count;
    _tex_count = 0;
    _tex_bytes = 0;
    _tex_cursor = _tex_vram_base;
}

// What the frame being built uses cannot be dropped, and the allocator below steps over it,
// so it only misses when that is nearly all of VRAM, or scattered so that no gap is left big
// enough. Then, if the last frame missed textures that would have fit with everything it used,
// start over: one frame converts them all again, laid out in order (a slow frame: the old ring
// cache did this every couple of seconds, when its oldest entry was in use).
static void _tex_frame_start(void) {
    if (_tex_missed != 0) {
        uint32_t used = _tex_missed;

        for (uint32_t i = _tex_first; i != 0; i = _tex[i - 1].anext) {
            if (_tex[i - 1].used == _tex_frame) {
                used += _tex[i - 1].bytes;
            }
        }
        if (used <= _tex_vram_end - _tex_vram_base) {
            _tex_reset();
            _tex_relayouts++;
        }
        _tex_missed = 0;
    }
    _tex_frame++;
}

// Drops entry i (index + 1); returns the next one up in VRAM
static uint32_t _tex_drop(uint32_t i) {
    struct tex_entry *e = &_tex[i - 1];
    uint16_t *link = &_tex_hash[e->slot];
    const uint32_t next = e->anext;

    while (*link != i) {
        link = &_tex[*link - 1].next;
    }
    *link = e->next;
    if (e->aprev != 0) {
        _tex[e->aprev - 1].anext = next;
    } else {
        _tex_first = next;
    }
    if (next != 0) {
        _tex[next - 1].aprev = e->aprev;
    } else {
        _tex_last = e->aprev;
    }
    e->anext = _tex_free;
    _tex_free = i;
    _tex_bytes -= e->bytes;
    _tex_count--;
    _tex_flushes++;
    return next;
}

// A free entry for bytes of VRAM, placed in VRAM order (its vram set, the rest left to the
// caller); 0 if there is none now. From the clock hand up, entries the frame being built does
// not use are dropped and those it uses are stepped over, until a gap is big enough; at the top
// of VRAM it goes on from the bottom, once. What it drops has gone longest without a sweep.
static uint32_t _tex_alloc(uint32_t bytes) {
    uint32_t start = _tex_cursor;
    uint32_t e = _tex_hand;
    uint32_t prev = e != 0 ? _tex[e - 1].aprev : _tex_last;
    bool wrapped = false;

    while (true) {
        const uint32_t limit = e != 0 ? _tex[e - 1].vram : _tex_vram_end;

        if (wrapped && start >= _tex_cursor) {
            return 0; // all the way round
        }
        if (limit >= start + bytes && _tex_free != 0) {
            break;
        }
        if (e == 0) {
            if (wrapped) {
                return 0;
            }
            wrapped = true;
            start = _tex_vram_base;
            e = _tex_first;
            prev = 0;
        } else if (_tex[e - 1].used == _tex_frame) {
            start = _tex[e - 1].vram + _tex[e - 1].bytes;
            prev = e;
            e = _tex[e - 1].anext;
        } else {
            e = _tex_drop(e);
        }
    }

    const uint32_t i = _tex_free;
    struct tex_entry *const n = &_tex[i - 1];

    _tex_free = n->anext;
    n->vram = start;
    n->aprev = prev;
    n->anext = e;
    if (prev != 0) {
        _tex[prev - 1].anext = i;
    } else {
        _tex_first = i;
    }
    if (e != 0) {
        _tex[e - 1].aprev = i;
    } else {
        _tex_last = i;
    }
    _tex_count++;
    _tex_cursor = start + bytes;
    _tex_hand = e;
    return i;
}

// Converts p's texture into VDP1 VRAM at vram. A row at a time into work RAM (tinted there:
// VDP1 VRAM is slow to read back), then 32 bits at a time to VRAM, where each row starts
// 16-byte aligned (widths are multiples of 8 texels, entries 32-byte aligned).
static void _tex_convert(uint32_t vram, const struct SatPoly *p) {
    union {
        uint32_t w[256];
        uint16_t h[512]; // the VDP1 takes up to 504 texels a row
    } buf;
    volatile uint32_t *dst = (volatile uint32_t *) VDP1_VRAM(vram);
    const uint32_t words = p->tw >> 1;
    struct TexconvCrop crop;

    if (p->tfmt & SAT_TEX_CROP) {
        texconv_crop_init(&crop, p->crop);
    }
    for (uint32_t y = 0; y < p->th; y++, dst += words) {
        if (!texconv_poly_row(buf.h, &_luts, p, &crop, y)) {
            return;
        }
        for (uint32_t k = 0; k < words; k++) {
            dst[k] = buf.w[k];
        }
    }
}

// Returns the VRAM offset of the converted texture, or 0 if it can't be used.
static uint32_t _tex_get(const struct SatPoly *p) {
    // The VDP1 needs widths in multiples of 8 and heights up to 255
    if ((p->tw & 7) != 0 || p->tw == 0 || p->tw > 504 || p->th == 0 || p->th > 255) {
        return 0;
    }
    const uint32_t slot = _tex_slot(p);
    for (uint32_t i = _tex_hash[slot]; i != 0; i = _tex[i - 1].next) {
        struct tex_entry *e = &_tex[i - 1];
        if (_tex_match(e, p)) {
            e->used = _tex_frame;
            return e->vram;
        }
    }

    const uint32_t bytes = ((uint32_t) p->tw * p->th * 2 + 31) & ~31u;
    const uint32_t index = _tex_alloc(bytes);
    if (index == 0) {
        // Counted once per texture (many polygons share one), see _tex_frame_start()
        static const void *missed[32];
        static uint32_t missed_frame, missed_count;

        if (missed_frame != _tex_frame) {
            missed_frame = _tex_frame;
            missed_count = 0;
        }
        for (uint32_t k = 0; k < missed_count; k++) {
            if (missed[k] == p->tex) {
                return 0;
            }
        }
        if (missed_count < 32) {
            missed[missed_count++] = p->tex;
        }
        _tex_missed += bytes;
        return 0;
    }
    struct tex_entry *e = &_tex[index - 1];
    const uint32_t vram = e->vram;
    e->src = p->tex;
    e->bytes = bytes;
    _tex_bytes += bytes;
    e->used = _tex_frame;
    e->w = p->tw;
    e->h = p->th;
    e->fmt = p->tfmt;
    memcpy(e->crop, p->crop, sizeof(e->crop));
    e->tint = p->tint;
    e->slot = slot;
    e->next = _tex_hash[slot];
    _tex_hash[slot] = index;
    _tex_conv_count++;
    _tex_conv_bytes += bytes;
    _tex_convert(vram, p);
    return vram;
}

// ---- Overlay textures ----
// The overlay (the HUD, text) has VRAM of its own: drawn last, it would find the scene took it
// all, and a blank HUD icon shows more than a missing tree. A few dozen small textures (glyphs
// are 16x8), kept until the space runs out, then all dropped at the start of a frame.
#define OVL_VRAM_SIZE (40 * 1024)
#define OVL_CACHE_SIZE 128

static struct tex_entry _ovl[OVL_CACHE_SIZE] SAT_LWRAM; // HWRAM is full
static uint32_t _ovl_count, _ovl_base, _ovl_next;

static void _ovl_frame_start(void) {
    if (_ovl_count > OVL_CACHE_SIZE * 3 / 4 || _ovl_next > _ovl_base + OVL_VRAM_SIZE * 3 / 4) {
        _ovl_count = 0;
        _ovl_next = _ovl_base;
    }
}

static uint32_t _ovl_get(const struct SatPoly *p) {
    if ((p->tw & 7) != 0 || p->tw == 0 || p->tw > 504 || p->th == 0 || p->th > 255) {
        return 0;
    }
    for (uint32_t i = 0; i < _ovl_count; i++) {
        if (_tex_match(&_ovl[i], p)) {
            return _ovl[i].vram;
        }
    }

    const uint32_t bytes = ((uint32_t) p->tw * p->th * 2 + 31) & ~31u;
    if (_ovl_count == OVL_CACHE_SIZE || _ovl_next + bytes > _ovl_base + OVL_VRAM_SIZE) {
        return 0;
    }
    struct tex_entry *e = &_ovl[_ovl_count++];
    e->src = p->tex;
    e->vram = _ovl_next;
    e->w = p->tw;
    e->h = p->th;
    e->fmt = p->tfmt;
    memcpy(e->crop, p->crop, sizeof(e->crop));
    e->tint = p->tint;
    _ovl_next += bytes;
    _tex_convert(e->vram, p);
    return e->vram;
}

// Distorted sprite over (v0, v1, v2, v2): the whole texture stretched onto the triangle.
// RGB 32768-color mode, end codes off, texel value 0 transparent.
static void _textured(vdp1_cmdt_t *cmd, uint32_t vram, uint16_t w, uint16_t h, const int16_vec2_t *quad,
                      uint32_t gouraud, uint32_t xlu) {
    vdp1_cmdt_distorted_sprite_set(cmd);
    vdp1_cmdt_draw_mode_set(cmd, (vdp1_cmdt_draw_mode_t) {
        .color_mode = VDP1_CMDT_CM_RGB_32768,
        .end_code_disable = 1,
        .mesh_enable = xlu != 0,
        .cc_mode = _cc(gouraud),
    });
    if (gouraud) {
        vdp1_cmdt_gouraud_base_set(cmd, gouraud);
    }
    vdp1_cmdt_char_base_set(cmd, vram);
    vdp1_cmdt_char_size_set(cmd, w, h);
    vdp1_cmdt_vtx_set(cmd, quad);
}

static rgb1555_t _color(const struct SatTri *t) {
    const uint32_t f = t->shade + 3; // 3..10, divided by 10 below
    const uint8_t *c = _base[t->kind & 3];

    return RGB1555(1, c[0] * f / 10, c[1] * f / 10, c[2] * f / 10);
}

// A level bank came in (sat_main.c): textures are cached by address
void sat_render_tex_flush(void) {
    _tex_reset();
    _ovl_count = 0;
    _ovl_next = _ovl_base;
}

void sat_render_init(void) {
    vdp1_env_t env;

    vdp1_env_default_init(&env);
    env.erase_color = BACKGROUND;
    vdp1_env_set(&env);
    vdp1_sync_mode_set(VDP1_SYNC_MODE_CHANGE_ONLY); // CMD_CLEAR erases
    // Variable interval: the frame buffer changes only after a new list is drawn, so the last
    // image stays on screen across the several vblanks a game frame takes.
    vdp1_sync_interval_set(-1);

    vdp1_vram_partitions_t parts;
    vdp1_vram_partitions_get(&parts);
    _tex_vram_base = (uintptr_t) parts.texture_base - VDP1_VRAM(0);
    _tex_vram_end = _tex_vram_base + parts.texture_size - 2 * MAX_POLYS * 8;
    _gouraud_vram[0] = _tex_vram_end;
    _gouraud_vram[1] = _tex_vram_end + MAX_POLYS * 8;
    _tex_vram_end -= OVL_VRAM_SIZE;
    _ovl_base = _ovl_next = _tex_vram_end;
    // .lwram is not cleared at boot
    _tex_reset();
    _tex_flushes = 0;
    texconv_luts_init(&_luts);
    vdp2_sprite_priority_set(0, 5);

    vdp1_cmdt_system_clip_coord_set(&_list->cmdts[CMD_SYSTEM_CLIP]);
    vdp1_cmdt_vtx_system_clip_coord_set(&_list->cmdts[CMD_SYSTEM_CLIP],
                                        (int16_vec2_t) INT16_VEC2_INITIALIZER(SCREEN_W - 1, SCREEN_H - 1));
    vdp1_cmdt_local_coord_set(&_list->cmdts[CMD_LOCAL_COORD]);
    vdp1_cmdt_vtx_local_coord_set(&_list->cmdts[CMD_LOCAL_COORD],
                                  (int16_vec2_t) INT16_VEC2_INITIALIZER(SCREEN_W / 2, SCREEN_H / 2));
    static const int16_vec2_t screen[4] = {
        INT16_VEC2_INITIALIZER(-SCREEN_W / 2, -SCREEN_H / 2), INT16_VEC2_INITIALIZER(SCREEN_W / 2 - 1, -SCREEN_H / 2),
        INT16_VEC2_INITIALIZER(SCREEN_W / 2 - 1, SCREEN_H / 2 - 1), INT16_VEC2_INITIALIZER(-SCREEN_W / 2, SCREEN_H / 2 - 1),
    };
    _polygon(&_list->cmdts[CMD_CLEAR], BACKGROUND, screen, 0, 0);
}

// Camera basis in Q14: right, up, forward.
struct basis {
    int32_t r[3], u[3], f[3];
};

static void _normalize(float v[3]) {
    float len2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    // A couple of Newton steps on 1/sqrt, seeded from the float bit pattern
    union {
        float f;
        uint32_t i;
    } x = { .f = len2 };
    x.i = 0x5F3759DF - (x.i >> 1);
    float inv = x.f;
    inv = inv * (1.5f - 0.5f * len2 * inv * inv);
    inv = inv * (1.5f - 0.5f * len2 * inv * inv);
    v[0] *= inv;
    v[1] *= inv;
    v[2] *= inv;
}

static void _camera_basis(const struct SatScene *s, struct basis *b) {
    float f[3] = { (float) (s->cam_focus[0] - s->cam_pos[0]), (float) (s->cam_focus[1] - s->cam_pos[1]),
                   (float) (s->cam_focus[2] - s->cam_pos[2]) };
    _normalize(f);
    // right = forward x worldUp(0,1,0)
    float r[3] = { -f[2], 0.0f, f[0] };
    _normalize(r);
    // up = right x forward
    float u[3] = { r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0] };

    for (int i = 0; i < 3; i++) {
        b->r[i] = (int32_t) (r[i] * Q14);
        b->u[i] = (int32_t) (u[i] * Q14);
        b->f[i] = (int32_t) (f[i] * Q14);
    }
}

// Projects one vertex; returns its view depth, or 0 when it is too close or behind.
static int32_t _project(const struct basis *b, const int *cam, const int16_t *v, int16_vec2_t *out) {
    const int32_t dx = v[0] - cam[0];
    const int32_t dy = v[1] - cam[1];
    const int32_t dz = v[2] - cam[2];
    const int32_t z = (dx * b->f[0] + dy * b->f[1] + dz * b->f[2]) >> 14;

    if (z < NEAR_Z || z > FAR_Z) {
        return 0;
    }
    const int32_t x = (dx * b->r[0] + dy * b->r[1] + dz * b->r[2]) >> 14;
    const int32_t y = (dx * b->u[0] + dy * b->u[1] + dz * b->u[2]) >> 14;
    const int32_t sx = x * FOCAL / z;
    const int32_t sy = -y * FOCAL / z;

    if (sx < -MAX_COORD || sx > MAX_COORD || sy < -MAX_COORD || sy > MAX_COORD) {
        return 0;
    }
    out->x = sx;
    out->y = sy;
    return z;
}

// SM64 surfaces face along (v2 - v1) x (v3 - v2); keep those whose front faces the camera.
static bool _faces_camera(const int16_t *v, const int *cam) {
    const int32_t ax = v[3] - v[0], ay = v[4] - v[1], az = v[5] - v[2];
    const int32_t bx = v[6] - v[3], by = v[7] - v[4], bz = v[8] - v[5];
    const int64_t nx = (int64_t) ay * bz - (int64_t) az * by;
    const int64_t ny = (int64_t) az * bx - (int64_t) ax * bz;
    const int64_t nz = (int64_t) ax * by - (int64_t) ay * bx;

    return nx * (cam[0] - v[0]) + ny * (cam[1] - v[1]) + nz * (cam[2] - v[2]) > 0;
}

// Last frame's numbers, shown by sat_end_frame
int sat_render_stats[12];

void sat_render_scene(const struct SatScene *s) {
    struct basis b;
    int culled = 0, clipped = 0;
    _camera_basis(s, &b);

    memset(_bucket_head, 0xFF, sizeof(_bucket_head));

    const int count = s->count < MAX_POLYS ? s->count : MAX_POLYS;

    for (int i = 0; i < count; i++) {
        const struct SatTri *t = &s->tris[i];

        if (!_faces_camera(t->v, s->cam_pos)) {
            culled++;
            continue;
        }
        const int32_t z0 = _project(&b, s->cam_pos, &t->v[0], &_proj[i][0]);
        const int32_t z1 = z0 ? _project(&b, s->cam_pos, &t->v[3], &_proj[i][1]) : 0;
        const int32_t z2 = z1 ? _project(&b, s->cam_pos, &t->v[6], &_proj[i][2]) : 0;

        if (z2 == 0) {
            clipped++;
            continue;
        }
        const uint32_t bucket = ((z0 + z1 + z2) / 3) >> BUCKET_SHIFT;
        _next[i] = _bucket_head[bucket];
        _bucket_head[bucket] = i;
    }

    // Far to near
    vdp1_cmdt_t *cmd = &_list->cmdts[CMD_FIRST_POLY];
    for (int k = BUCKET_COUNT - 1; k >= 0; k--) {
        for (uint16_t i = _bucket_head[k]; i != NONE; i = _next[i]) {
            const int16_vec2_t quad[4] = { _proj[i][0], _proj[i][1], _proj[i][2], _proj[i][2] };

            _polygon(cmd, _color(&s->tris[i]), quad, 0, 0);
            cmd++;
        }
    }

    // Liveness bar along the top edge: grows by one pixel per rendered frame (VDP1-only, so
    // it keeps working even if the VDP2 debug text stalls)
    {
        static int16_t calls;
        const int16_t w = (calls++ % 300) - 150;
        const int16_vec2_t quad[4] = {
            INT16_VEC2_INITIALIZER(-150, 114), INT16_VEC2_INITIALIZER(w, 114),
            INT16_VEC2_INITIALIZER(w, 117), INT16_VEC2_INITIALIZER(-150, 117),
        };
        _polygon(cmd, RGB1555(1, 31, 31, 31), quad, 0, 0);
        cmd++;
    }

    // Mario marker, on top
    int16_vec2_t m;
    const int16_t mario[3] = { s->mario[0], s->mario[1] + 80, s->mario[2] };
    if (_project(&b, s->cam_pos, mario, &m)) {
        const int16_vec2_t quad[4] = {
            INT16_VEC2_INITIALIZER(m.x - 4, m.y - 8), INT16_VEC2_INITIALIZER(m.x + 4, m.y - 8),
            INT16_VEC2_INITIALIZER(m.x + 4, m.y + 8), INT16_VEC2_INITIALIZER(m.x - 4, m.y + 8),
        };
        _polygon(cmd, RGB1555(1, 31, 2, 2), quad, 0, 0);
        cmd++;
    }

    sat_render_stats[0] = s->count;
    sat_render_stats[1] = culled;
    sat_render_stats[2] = clipped;
    sat_render_stats[3] = cmd - &_list->cmdts[CMD_FIRST_POLY];
    sat_render_stats[4] = s->cam_pos[0];
    sat_render_stats[5] = s->cam_pos[1];
    sat_render_stats[6] = s->cam_pos[2];
    sat_render_stats[7] = b.f[1];
    sat_render_stats[8] = s->cam_focus[0];
    sat_render_stats[9] = s->cam_focus[1];
    sat_render_stats[10] = s->cam_focus[2];
    sat_render_stats[11] = b.f[2];

    vdp1_cmdt_end_set(cmd);
    _list->count = (cmd - _list->cmdts) + 1;

    // Never block on the VDP1: if it is still plotting the previous list (big polygons near
    // the camera can take longer than a game frame), drop this one and keep the old image.
    // Waiting inside vdp1_sync_cmdt_list_put() here froze the game.
    if (vdp1_sync_busy()) {
        sat_render_stats[3] = -1;
        return;
    }
    vdp1_sync_cmdt_list_put(_list, 0);
    vdp1_sync_render();
    vdp1_sync();
}


// Step 2: build the VDP1 list for the projected display-list triangles, far to near.
// sat_render_submit() sends the result.
void sat_render_polys(const struct SatPolyList *list) {
    const int count = list->count < MAX_POLYS ? list->count : MAX_POLYS;

    // The game's own background color, when it has one (the act selector's white)
    vdp1_cmdt_color_set(&_list->cmdts[CMD_CLEAR],
                        list->back_color != 0 ? (rgb1555_t) { .raw = list->back_color } : BACKGROUND);

    // Each bucket keeps list order (chained from the last polygon back): at equal depth, what
    // the game draws later goes on top, as the N64 z-buffer has it for a window or a decal on a
    // wall (the castle's stained glass sank into its wall the other way round).
    // SAT_DEPTH_BACKGROUND and SAT_DEPTH_OVERLAY (orthographic: the sky; text, menus, the HUD)
    // are the two extra buckets.
    _tex_frame_start();
    // The native mesh polygons the master appended (nat_first, nat_count) come first: the level's
    // meshes lead the display list. So the chaining goes through the tiles after them, then the
    // slave's polygons, then those.
    memset(_bucket_head, 0xFF, sizeof(_bucket_head));
    const int nat0 = list->nat_first < count ? list->nat_first : count;
    const int nat1 = list->nat_first + list->nat_count < count ? list->nat_first + list->nat_count : count;
    const int16_t from[3] = { count - 1, nat0 - 1, nat1 - 1 }, to[3] = { nat1, 0, nat0 };
    for (int r = 0; r < 3; r++) {
        for (int i = from[r]; i >= to[r]; i--) {
            const uint32_t depth = list->polys[i].depth;
            const uint32_t bucket = depth == SAT_DEPTH_OVERLAY      ? BUCKET_OVERLAY
                                    : depth == SAT_DEPTH_BACKGROUND ? BUCKET_BACKGROUND
                                                                    : _depth_bucket(depth);

            _next[i] = _bucket_head[bucket];
            _bucket_head[bucket] = i;
        }
    }

    _ovl_frame_start();

    vdp1_cmdt_t *cmd = &_list->cmdts[CMD_FIRST_POLY];
    uint32_t gouraud_next = _gouraud_vram[_gouraud_buf];
    for (int s = 0; s < BUCKET_COUNT + 2; s++) {
        // The background, the buckets far to near, the overlay
        const int k = s == 0 ? BUCKET_BACKGROUND : (s == BUCKET_COUNT + 1 ? BUCKET_OVERLAY : BUCKET_COUNT - s);

        for (uint16_t i = _bucket_head[k]; i != NONE; i = _next[i]) {
            const struct SatPoly *p = &list->polys[i];
            const int16_vec2_t *const quad = (const int16_vec2_t *) p->xy;
            // Untextured (tex NULL or SAT_TEX_UNTEXTURED_XLU): tfmt is not read, it is a cache line on
            const void *const tex = p->tex;
            const uint32_t untextured = (uintptr_t) tex <= (uintptr_t) SAT_TEX_UNTEXTURED_XLU;
            const uint32_t vram = (!untextured && (p->tfmt & SAT_TEX_FMT) != SAT_TEX_NONE) ? (k == BUCKET_OVERLAY ? _ovl_get(p) : _tex_get(p)) : 0;
            const uint32_t xlu = untextured ? tex == SAT_TEX_UNTEXTURED_XLU : p->tfmt & SAT_TEX_XLU;
            // Per-corner offsets, on the texels or on the polygon color alike
            uint32_t gouraud = 0;
            // The four entries as two words: one compare and one VRAM store each
            const uint32_t sh01 = *(const uint32_t *) &p->shade[0], sh23 = *(const uint32_t *) &p->shade[2];
            if (sh01 != ((SAT_SHADE_NEUTRAL << 16) | SAT_SHADE_NEUTRAL) || sh23 != ((SAT_SHADE_NEUTRAL << 16) | SAT_SHADE_NEUTRAL)) {
                volatile uint32_t *table = (volatile uint32_t *) VDP1_VRAM(gouraud_next);
                table[0] = sh01;
                table[1] = sh23;
                gouraud = gouraud_next;
                gouraud_next += 8;
            }
            // The command as 8 words: what _textured() and _polygon() write, without their
            // field-by-field stores and read-modify-writes
            {
                uint32_t *const w = (uint32_t *) cmd;
                const uint32_t pmod = (xlu ? 0x100 : 0) | (gouraud ? VDP1_CMDT_CC_GOURAUD : VDP1_CMDT_CC_REPLACE);

                if (vram != 0) {
                    // Distorted sprite: RGB 32768 (bits 5-3), end codes off (bit 7)
                    w[0] = (uint32_t) VDP1_CMDT_DISTORTED_SPRITE << 16;
                    w[1] = (pmod | (VDP1_CMDT_CM_RGB_32768 << 3) | 0x80) << 16;
                    w[2] = (((vram >> 3) & 0xFFFF) << 16) | ((((uint32_t) (p->tw >> 3) << 8) | p->th) & 0x3FFF);
                } else {
                    // Polygon: end code and transparent pixel bits set, or the VDP1 draws nothing
                    w[0] = (uint32_t) VDP1_CMDT_POLYGON << 16;
                    w[1] = ((pmod | 0xC0) << 16) | p->color;
                    w[2] = 0;
                }
                w[3] = (uint32_t) p->xy[0];
                w[4] = (uint32_t) p->xy[1];
                w[5] = (uint32_t) p->xy[2];
                w[6] = (uint32_t) p->xy[3];
                w[7] = ((gouraud >> 3) & 0xFFFF) << 16;
                (void) quad;
            }
            cmd++;
        }
    }

    sat_render_stats[0] = list->count;

    sat_render_stats[3] = cmd - &_list->cmdts[CMD_FIRST_POLY];

    vdp1_cmdt_end_set(cmd);
    _cmd_count = (cmd - _list->cmdts) + 1;
}

// Sends the list sat_render_polys() built to the VDP1
void sat_render_tex_stats(unsigned int *entries, unsigned int *kb, unsigned int *flushes, unsigned int *converted,
                          unsigned int *converted_kb, unsigned int *relayouts) {
    *entries = _tex_count;
    *kb = _tex_bytes >> 10;
    *flushes = _tex_flushes;
    *converted = _tex_conv_count;
    *converted_kb = _tex_conv_bytes >> 10;
    *relayouts = _tex_relayouts;
    _tex_conv_count = _tex_conv_bytes = _tex_relayouts = 0;
}

void sat_render_submit(void) {
    const uint32_t count = _cmd_count;

    if (count == 0) {
        return;
    }
    if (vdp1_sync_busy()) {
        // Still drawing the previous list: drop this one
        sat_render_stats[3] = -1;
        return;
    }
    vdp1_sync_cmdt_put(_cmdts, count, 0);
    vdp1_sync_render();
    vdp1_sync();
    _gouraud_buf ^= 1;
}
