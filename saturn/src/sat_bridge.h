// Interface between the decomp side (N64 headers) and the Saturn side (libyaul headers).
// Only plain C types cross this boundary.
#ifndef SAT_BRIDGE_H
#define SAT_BRIDGE_H

struct SatPad {
    unsigned short button; // N64 button mask
    signed char stick_x;
    signed char stick_y;
};

// Places a zero-initialized buffer in low work RAM (see sm64sat.x)
#define SAT_LWRAM __attribute__((section(".lwram")))

enum SatTriKind { SAT_TRI_FLOOR, SAT_TRI_WALL, SAT_TRI_CEIL, SAT_TRI_OBJECT };

struct SatTri {
    short v[9]; // three world-space vertices (x, y, z)
    unsigned char kind;
    unsigned char shade; // 0 (dark) .. 7 (lit)
};

struct SatScene {
    const struct SatTri *tris;
    int count;
    int cam_pos[3];
    int cam_focus[3];
    int mario[3];
};

// Step 2: triangles from the game's own display lists, already projected (screen-centered
// coordinates, +y down) and flat-colored.
#define SAT_MAX_POLYS 1990 // the VDP1 VRAM command area holds 2048 entries

// N64 texture formats as fmt << 2 | siz (G_IM_FMT_*, G_IM_SIZ_*)
#define SAT_TEX_NONE 0xFF
#define SAT_TEX_RGBA16 ((0 << 2) | 2)
#define SAT_TEX_RGBA32 ((0 << 2) | 3)
#define SAT_TEX_IA4 ((3 << 2) | 0)
#define SAT_TEX_IA8 ((3 << 2) | 1)
#define SAT_TEX_IA16 ((3 << 2) | 2)
#define SAT_TEX_I4 ((4 << 2) | 0)
#define SAT_TEX_I8 ((4 << 2) | 1)

struct SatPoly {
    short x[4], y[4]; // VDP1 quad: texture corners (0,0) (w,0) (w,h) (0,h); x[3]==x[2] etc. if untextured
    unsigned short depth; // view-space distance, world units
    unsigned short color; // RGB1555 with the MSB set (used when untextured)
    const void *tex;      // N64 texture data, or NULL
    unsigned short tw, th;
    unsigned char tfmt;   // SAT_TEX_*
    // Gouraud table for textured quads, one RGB1555 entry per corner: each 5-bit channel is
    // an offset added to the texel, 16 = unchanged. SAT_SHADE_NEUTRAL everywhere = no shading.
    unsigned short shade[4];
};

#define SAT_SHADE_NEUTRAL 0xC210

struct SatPolyList {
    const struct SatPoly *polys;
    int count;
    // diagnostics
    int verts, near_rejects, coord_rejects, tris, culled;
};

// Saturn side (sat_main.c)
void sat_wait_vblank(void);
void sat_read_pad(struct SatPad *pad);
void sat_end_frame(int level, int x, int y, int z, unsigned int action, int actionArg, int camCutscene,
                   int dialog);
// Boot diagnostics: shows the last step reached on screen (waits one vblank).
void sat_mark(const char *step);
// Last step reached, printed by the exception screen
extern const char *sat_crumb;
// Profiling: FRT tick counter (~4.77 us per tick, wraps at 16 bits) and the per-subsystem report.
unsigned short sat_ticks(void);
void sat_show_profile(const char *const *names, const unsigned int *ticks, const unsigned int *calls,
                      int count, int frames);

// Decomp side (sm64_init.c)
void sm64_init_memory(void *poolStart, void *poolEnd);
void sm64_run(void);
void sm64_export_scene(struct SatScene *scene);
void sm64_export_polys(struct SatPolyList *out);

// Saturn side (sat_render.c)
void sat_render_init(void);
void sat_render_scene(const struct SatScene *scene);
void sat_render_polys(const struct SatPolyList *list);

#endif
