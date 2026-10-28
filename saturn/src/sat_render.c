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

#define SCREEN_W 320
#define SCREEN_H 240
#define FOCAL 290 // (SCREEN_H / 2) / tan(45 deg / 2): SM64's default vertical FOV
#define NEAR_Z 64
#define FAR_Z 16383
#define MAX_COORD 640 // VDP1 time grows with polygon size; skip huge near-camera ones (no clipping yet)

#define MAX_POLYS 2000 // >= SAT_MAX_POLYS; header + polys + end must fit the 2048-entry VRAM area
#define BUCKET_SHIFT 5
#define BUCKET_COUNT ((FAR_Z >> BUCKET_SHIFT) + 1)

enum { CMD_SYSTEM_CLIP, CMD_LOCAL_COORD, CMD_FIRST_POLY };

#define Q14 16384

// Static, in HWRAM: vdp1_cmdt_list_alloc() draws from libyaul's 40 KB private heap, which is too
// small, and the list must stay reachable by SCU DMA (so not LWRAM).
static vdp1_cmdt_t _cmdts[CMD_FIRST_POLY + MAX_POLYS + 2] __aligned(32);
static vdp1_cmdt_list_t _list_storage = { .cmdts = _cmdts };
static vdp1_cmdt_list_t *const _list = &_list_storage;

static int16_vec2_t _proj[MAX_POLYS][3] SAT_LWRAM;
static uint16_t _bucket_head[BUCKET_COUNT];
static uint16_t _next[MAX_POLYS] SAT_LWRAM;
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
static void _polygon(vdp1_cmdt_t *cmd, rgb1555_t color, const int16_vec2_t *quad) {
    vdp1_cmdt_polygon_set(cmd);
    vdp1_cmdt_draw_mode_set(cmd, (vdp1_cmdt_draw_mode_t) { .raw = 0 });
    vdp1_cmdt_color_set(cmd, color);
    vdp1_cmdt_vtx_set(cmd, quad);
}

// ---- Texture cache: N64 textures converted to RGB1555 in VDP1 VRAM on first use ----

#define TEX_CACHE_SIZE 256

struct tex_entry {
    const void *src;
    uint16_t w, h;
    uint8_t fmt;
    uint32_t vram; // byte offset into VDP1 VRAM
};

static struct tex_entry _tex[TEX_CACHE_SIZE];
static uint32_t _tex_count;
static uint32_t _tex_vram_base, _tex_vram_end, _tex_vram_next;
static uint32_t _tex_flushes;

// Gouraud tables (8 bytes per textured quad), double-buffered: the VDP1 may still be drawing
// the previous list while this frame's tables are written
static uint32_t _gouraud_vram[2];
static uint32_t _gouraud_buf;

static inline uint16_t _rgb(uint32_t r5, uint32_t g5, uint32_t b5) {
    return 0x8000 | (b5 << 10) | (g5 << 5) | r5;
}

static uint16_t _texel(const uint8_t *src, uint8_t fmt, uint32_t i) {
    switch (fmt) {
        case SAT_TEX_RGBA16: {
            const uint16_t p = (src[i * 2] << 8) | src[i * 2 + 1];
            return (p & 1) ? _rgb(p >> 11, (p >> 6) & 31, (p >> 1) & 31) : 0;
        }
        case SAT_TEX_RGBA32: {
            const uint8_t *p = &src[i * 4];
            return p[3] >= 0x80 ? _rgb(p[0] >> 3, p[1] >> 3, p[2] >> 3) : 0;
        }
        case SAT_TEX_IA16: {
            const uint8_t v = src[i * 2] >> 3;
            return src[i * 2 + 1] >= 0x80 ? _rgb(v, v, v) : 0;
        }
        case SAT_TEX_IA8: {
            const uint8_t p = src[i];
            const uint8_t v = (p >> 4) * 2 + 1;
            return (p & 0x0F) >= 8 ? _rgb(v, v, v) : 0;
        }
        case SAT_TEX_IA4: {
            const uint8_t p = (i & 1) ? (src[i >> 1] & 0x0F) : (src[i >> 1] >> 4);
            const uint8_t v = (p >> 1) * 4 + 3;
            return (p & 1) ? _rgb(v, v, v) : 0;
        }
        case SAT_TEX_I8: {
            const uint8_t v = src[i] >> 3;
            return _rgb(v, v, v);
        }
        case SAT_TEX_I4: {
            const uint8_t p = (i & 1) ? (src[i >> 1] & 0x0F) : (src[i >> 1] >> 4);
            return _rgb(p * 2 + 1, p * 2 + 1, p * 2 + 1);
        }
        default:
            return 0;
    }
}

// Returns the VRAM offset of the converted texture, or 0 if it can't be used.
static uint32_t _tex_get(const struct SatPoly *p) {
    // The VDP1 needs widths in multiples of 8 and heights up to 255
    if ((p->tw & 7) != 0 || p->tw == 0 || p->th == 0 || p->th > 255) {
        return 0;
    }
    for (uint32_t i = 0; i < _tex_count; i++) {
        const struct tex_entry *e = &_tex[i];
        if (e->src == p->tex && e->w == p->tw && e->h == p->th && e->fmt == p->tfmt) {
            return e->vram;
        }
    }

    const uint32_t bytes = (uint32_t) p->tw * p->th * 2;
    if (_tex_count == TEX_CACHE_SIZE || _tex_vram_next + bytes > _tex_vram_end) {
        // Out of room: start over (textures in the current list stay valid until overwritten)
        _tex_count = 0;
        _tex_vram_next = _tex_vram_base;
        _tex_flushes++;
    }

    struct tex_entry *e = &_tex[_tex_count++];
    e->src = p->tex;
    e->w = p->tw;
    e->h = p->th;
    e->fmt = p->tfmt;
    e->vram = _tex_vram_next;
    _tex_vram_next += (bytes + 31) & ~31u;

    volatile uint16_t *dst = (volatile uint16_t *) VDP1_VRAM(e->vram);
    const uint32_t n = (uint32_t) p->tw * p->th;
    for (uint32_t i = 0; i < n; i++) {
        dst[i] = _texel(p->tex, p->tfmt, i);
    }
    return e->vram;
}

// Distorted sprite over (v0, v1, v2, v2): the whole texture stretched onto the triangle.
// RGB 32768-color mode, end codes off, texel value 0 transparent.
static void _textured(vdp1_cmdt_t *cmd, uint32_t vram, uint16_t w, uint16_t h, const int16_vec2_t *quad,
                      uint32_t gouraud) {
    vdp1_cmdt_distorted_sprite_set(cmd);
    vdp1_cmdt_draw_mode_set(cmd, (vdp1_cmdt_draw_mode_t) {
        .color_mode = VDP1_CMDT_CM_RGB_32768,
        .end_code_disable = 1,
        .cc_mode = gouraud ? VDP1_CMDT_CC_GOURAUD : VDP1_CMDT_CC_REPLACE,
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

void sat_render_init(void) {
    vdp1_env_t env;

    vdp1_env_default_init(&env);
    env.erase_color = RGB1555(1, 2, 3, 8);
    vdp1_env_set(&env);
    // Variable interval: the frame buffer changes only after a new list is drawn, so the last
    // image stays on screen across the several vblanks a game frame takes.
    vdp1_sync_interval_set(-1);

    vdp1_vram_partitions_t parts;
    vdp1_vram_partitions_get(&parts);
    _tex_vram_base = (uintptr_t) parts.texture_base - VDP1_VRAM(0);
    _tex_vram_end = _tex_vram_base + parts.texture_size - 2 * MAX_POLYS * 8;
    _gouraud_vram[0] = _tex_vram_end;
    _gouraud_vram[1] = _tex_vram_end + MAX_POLYS * 8;
    _tex_vram_next = _tex_vram_base;
    vdp2_sprite_priority_set(0, 5);

    vdp1_cmdt_system_clip_coord_set(&_list->cmdts[CMD_SYSTEM_CLIP]);
    vdp1_cmdt_vtx_system_clip_coord_set(&_list->cmdts[CMD_SYSTEM_CLIP],
                                        (int16_vec2_t) INT16_VEC2_INITIALIZER(SCREEN_W - 1, SCREEN_H - 1));
    vdp1_cmdt_local_coord_set(&_list->cmdts[CMD_LOCAL_COORD]);
    vdp1_cmdt_vtx_local_coord_set(&_list->cmdts[CMD_LOCAL_COORD],
                                  (int16_vec2_t) INT16_VEC2_INITIALIZER(SCREEN_W / 2, SCREEN_H / 2));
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

            _polygon(cmd, _color(&s->tris[i]), quad);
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
        _polygon(cmd, RGB1555(1, 31, 31, 31), quad);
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
        _polygon(cmd, RGB1555(1, 31, 2, 2), quad);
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


// Step 2: draw the projected display-list triangles, far to near.
void sat_render_polys(const struct SatPolyList *list) {
    const int count = list->count < MAX_POLYS ? list->count : MAX_POLYS;

    memset(_bucket_head, 0xFF, sizeof(_bucket_head));
    for (int i = 0; i < count; i++) {
        uint32_t bucket = list->polys[i].depth >> BUCKET_SHIFT;

        if (bucket >= BUCKET_COUNT) {
            bucket = BUCKET_COUNT - 1;
        }
        _next[i] = _bucket_head[bucket];
        _bucket_head[bucket] = i;
    }

    vdp1_cmdt_t *cmd = &_list->cmdts[CMD_FIRST_POLY];
    uint32_t gouraud_next = _gouraud_vram[_gouraud_buf];
    for (int k = BUCKET_COUNT - 1; k >= 0; k--) {
        for (uint16_t i = _bucket_head[k]; i != NONE; i = _next[i]) {
            const struct SatPoly *p = &list->polys[i];
            const int16_vec2_t quad[4] = {
                INT16_VEC2_INITIALIZER(p->x[0], p->y[0]), INT16_VEC2_INITIALIZER(p->x[1], p->y[1]),
                INT16_VEC2_INITIALIZER(p->x[2], p->y[2]), INT16_VEC2_INITIALIZER(p->x[3], p->y[3]),
            };
            const uint32_t vram = (p->tex != NULL && p->tfmt != SAT_TEX_NONE) ? _tex_get(p) : 0;
            if (vram != 0) {
                uint32_t gouraud = 0;
                if (p->shade[0] != SAT_SHADE_NEUTRAL || p->shade[1] != SAT_SHADE_NEUTRAL
                    || p->shade[2] != SAT_SHADE_NEUTRAL || p->shade[3] != SAT_SHADE_NEUTRAL) {
                    volatile uint16_t *table = (volatile uint16_t *) VDP1_VRAM(gouraud_next);
                    table[0] = p->shade[0];
                    table[1] = p->shade[1];
                    table[2] = p->shade[2];
                    table[3] = p->shade[3];
                    gouraud = gouraud_next;
                    gouraud_next += 8;
                }
                _textured(cmd, vram, p->tw, p->th, quad, gouraud);
            } else {
                _polygon(cmd, (rgb1555_t) { .raw = p->color }, quad);
            }
            cmd++;
        }
    }

    sat_render_stats[0] = list->count;

    sat_render_stats[3] = cmd - &_list->cmdts[CMD_FIRST_POLY];

    vdp1_cmdt_end_set(cmd);
    _list->count = (cmd - _list->cmdts) + 1;

    if (vdp1_sync_busy()) {
        sat_render_stats[3] = -1;
        return;
    }
    vdp1_sync_cmdt_list_put(_list, 0);
    vdp1_sync_render();
    vdp1_sync();
    _gouraud_buf ^= 1;
}
