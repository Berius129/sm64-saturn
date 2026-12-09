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

// The two SH-2 have a cache each, and neither sees what the other wrote to a line it already
// holds. Memory is always current (the caches write through), so data the other CPU wrote is
// read through the cache-through mirror of its address.
#define SAT_UNCACHED(p) ((__typeof__(p)) ((unsigned long) (p) | 0x20000000))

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
// The top of the cart RAM (cached mirror): sm64_surface_collision.c's compact copies of the
// level's surface lists. gfx_native.inc carves its buffers below.
#define SAT_SURF_CACHE_BASE 0x027C0000u
#define SAT_SURF_CACHE_SIZE 0x00040000u
// Sound effects kept in the cart (sat_audio.c, saturn/audio/build_sfx.py CART_STORE), just below
// the surface cache; the native meshes (gfx_native.inc) take the free cart RAM up to here
#define SAT_SFX_CART_MAX 0x0005A000u
#define SAT_SFX_CART_BASE (SAT_SURF_CACHE_BASE - SAT_SFX_CART_MAX)
#define SAT_TEX_NONE 0x1F
// An untextured polygon's tex: NULL, or this when it is translucent (SAT_TEX_XLU in tfmt as
// well). sat_render_polys() then needs nothing past the color from it: one cache line less to
// read from LWRAM per polygon.
#define SAT_TEX_UNTEXTURED_XLU ((const void *) 1)
#define SAT_TEX_FMT 0x1F // the format part of SatPoly.tfmt; the rest are flags
#define SAT_TEX_XLU 0x20 // flag: translucent (VDP1 half-transparency)
#define SAT_TEX_RGBA16 ((0 << 2) | 2)
#define SAT_TEX_RGBA32 ((0 << 2) | 3)
#define SAT_TEX_IA4 ((3 << 2) | 0)
#define SAT_TEX_IA8 ((3 << 2) | 1)
#define SAT_TEX_IA16 ((3 << 2) | 2)
#define SAT_TEX_I4 ((4 << 2) | 0)
#define SAT_TEX_I8 ((4 << 2) | 1)
#define SAT_TEX_CROP 0x40 // flag, see SatPoly.crop
#define SAT_TEX_TINT 0x80 // flag: the texels are multiplied by SatPoly.tint

struct SatPoly {
    // VDP1 quad: texture corners (0,0) (w,0) (w,h) (0,h), corner 3 == corner 2 if untextured.
    // Each is x << 16 | (y & 0xFFFF), laid out like an int16_vec2_t (big-endian).
    int xy[4];
    // Gouraud table for textured quads, one RGB1555 entry per corner: each 5-bit channel is
    // an offset added to the texel, 16 = unchanged. SAT_SHADE_NEUTRAL everywhere = no shading.
    // Word-aligned, as are depth and tw: sm64_gfx.c writes these pairs as single words.
    unsigned short shade[4];
    unsigned short depth; // view-space distance, world units
    unsigned short color; // RGB1555 with the MSB set (used when untextured)
    const void *tex;      // N64 texture data, or NULL
    unsigned short tw, th;
    unsigned char tfmt;   // SAT_TEX_*, | SAT_TEX_XLU, | SAT_TEX_CROP for a cut-out (crop[] below)
    // SAT_TEX_CROP: the texture is the part of tex (crop[0] * 8 by crop[1] texels) that starts at
    // texel (crop[2], crop[3]) and is tw by th, wrapping; texels outside the triangle with
    // texel coordinates (crop[4], crop[5]), (crop[6], crop[7]), (crop[8], crop[9]) in it are
    // transparent. Otherwise crop[0] * 8 by crop[1] is still tex's size, and a tw by th bigger
    // than that is tex repeated (2 x 2 on big walls, fewer polygons).
    unsigned char crop[10];
    // SAT_TEX_TINT: an RGB 3-3-2 color the texels are multiplied by (the N64 environment or
    // primitive color: text)
    unsigned char tint;
};

#define SAT_SHADE_NEUTRAL 0xC210
// SatPoly.depth values that are not distances (orthographic projection): drawn before or after
// everything else, in list order
#define SAT_DEPTH_OVERLAY 0
#define SAT_DEPTH_BACKGROUND 0xFFFF

struct SatPolyList {
    struct SatPoly *polys;
    int count;
    int cap; // room in polys (the HWRAM list holds fewer than SAT_MAX_POLYS)
    // Tiled triangles the slave left to the master (sm64_tile_deferred())
    const void *deferred;
    int deferred_count;
    // Native mesh chunks the slave left to the master (sm64_nat_deferred()), and the matrices
    // they are drawn with; then where the master put their polygons in polys (drawn before the
    // slave's, as the level's meshes come first in the display list)
    const void *nat_jobs, *nat_calls;
    int nat_job_count;
    int nat_first, nat_count;
    // Clear color (RGB1555 with the MSB set), from a full-screen G_FILLRECT
    // (GEO_BACKGROUND_COLOR without a skybox); 0 when the frame has none
    unsigned int back_color;
    // diagnostics
    int verts, near_rejects, coord_rejects, tris, culled;
};

// Saturn side (sat_main.c)
void sat_wait_vblank(void);
void sat_read_pad(struct SatPad *pad);
void sat_end_frame(int level, int x, int y, int z, unsigned int action, int actionArg, int camCutscene,
                   int dialog);
// Music as CD audio (sat_audio.c): track seq + 1 for sequence seq. loop: from its loop point
// on repeat (when the track has one). sat_music_update() once a frame: fades, and 1 when a
// track that plays once has ended. Levels 0 .. 7 (SCSP send level, about 6 dB a step).
void sat_music_init(void);
unsigned int sat_vblank_count(void); // sat_main.c: 60 a second
// Sound effects (sat_audio.c): play_sound()'s bits and source (camera space, or NULL)
void sat_sfx_init(const void *pinned, unsigned int pinned_bytes, const void *cart_store);
void sat_sfx_play(unsigned int bits, const float *pos);
void sat_sfx_stop(unsigned int bits, const float *pos);
void sat_sfx_stop_source(const float *pos);
void sat_sfx_stop_banks(unsigned int mask);
void sat_sfx_frame(void);
void sat_sfx_level(int level); // the level's pack of sounds (reads the CD)
void sat_music_resume(void);   // after a read from the CD
void sat_sfx_forget(void);     // the cart lost the level's pack (the title overlay)
void sat_sfx_title(void);      // the title's sounds, once its overlay is in
// The title screen's overlay (sat_main.c): read into the cart as the title starts; Goddard's
// heap after it. sat_title_leave() as the file select starts.
void sat_title_enter(void);
// Level banks (sat_main.c): the level's own data, read from the CD as the level starts
void sat_level_bank(int level);
void sm64_gfx_bank_changed(const void *start, const void *actors_end); // sm64_gfx.c
void sat_render_tex_flush(void);                                       // sat_render.c
void sat_title_leave(void);
void *sat_title_heap(unsigned int size);
unsigned int sat_title_heap_room(void);
extern volatile int gSatNativeOff, gSatNativeReset; // gfx_native.inc
// sat_main.c: a file of the CD's root into dest (at most max bytes): its size, or -1
int sat_cd_load(const char *name, void *dest, unsigned int max);
void sat_music_play(int seq, int loop);
void sat_music_stop(void);
void sat_music_fade(int level, int frames);
int sat_music_update(void);
// Save data (the N64 EEPROM image) in the internal backup RAM, as one file through the BIOS.
// sat_save_read() returns 0 when there is none (or no backup RAM): the game then starts clean.
int sat_save_read(void *buf, unsigned int size);
void sat_save_write(const void *buf, unsigned int size);
// Boot diagnostics: shows the last step reached on screen (waits one vblank).
void sat_mark(const char *step);
// Last step reached, printed by the exception screen
extern const char *sat_crumb;
// Profiling: FRT tick counter (~4.77 us per tick, wraps at 16 bits) and the per-subsystem report.
unsigned short sat_ticks(void);
void sat_show_profile(const char *const *names, const unsigned int *ticks, const unsigned int *calls,
                      int count, int frames);
// Draws the frame the slave SH-2 interpreted last and starts it on this display list.
void sat_present(const void *displayList);
// Ticks spent since the last call (clears them). Only while the slave is idle.
enum { SAT_TICKS_WAIT, SAT_TICKS_SUBMIT, SAT_TICKS_EXPORT, SAT_TICKS_TILE, SAT_TICKS_VDP1, SAT_TICKS_FRAME, SAT_TICKS_POLYS, SAT_TICKS_COUNT };
void sat_frame_ticks(unsigned int ticks[SAT_TICKS_COUNT]);

// Decomp side (sm64_init.c)
void sm64_init_memory(void *poolStart, void *poolEnd);
void sm64_run(void);
void sm64_export_scene(struct SatScene *scene);
void sm64_export_polys(const void *displayList, struct SatPolyList *out);
// Master side: tiles the triangles the slave handed over, appending to the list; returns
// how many tiles. gSatTileShare (out of 256) is how much tile work the slave hands over.
int sm64_tile_deferred(struct SatPolyList *list);
extern unsigned int gSatTileShare;
// Master side, before sm64_tile_deferred(): draws the native mesh chunks the slave handed over,
// appending to the list; returns how many polygons. gSatNatShare (out of 256) is how much of
// the native mesh work the slave hands over. gSatNatMasterBusy is set while the master may read
// the slave's last chunks: the slave waits for it to clear before it empties the mesh arena.
int sm64_nat_deferred(struct SatPolyList *list);
extern unsigned int gSatNatShare;
extern volatile unsigned int gSatNatMasterBusy;
// Once per frame, while the slave SH-2 is idle: the profile report
void sm64_profile_frame(void);

// Saturn side (sat_render.c)
void sat_render_init(void);
void sat_render_scene(const struct SatScene *scene);
void sat_render_polys(const struct SatPolyList *list);
void sat_render_submit(void);
// Texture cache use: entries and VRAM KB now, entries dropped so far; since the last call:
// textures converted, their VRAM KB, cache relayouts (_tex_frame_start())
void sat_render_tex_stats(unsigned int *entries, unsigned int *kb, unsigned int *flushes, unsigned int *converted,
                          unsigned int *converted_kb, unsigned int *relayouts);

#endif
