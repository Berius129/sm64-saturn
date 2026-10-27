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

// Saturn side (sat_main.c)
void sat_wait_vblank(void);
void sat_read_pad(struct SatPad *pad);
void sat_end_frame(int level, int x, int y, int z, unsigned int action, int actionArg, int camCutscene,
                   int dialog);
// Boot diagnostics: shows the last step reached on screen (waits one vblank).
void sat_mark(const char *step);
// Profiling: FRT tick counter (~4.77 us per tick, wraps at 16 bits) and the per-subsystem report.
unsigned short sat_ticks(void);
void sat_show_profile(const char *const *names, const unsigned int *ticks, const unsigned int *calls,
                      int count, int frames);

// Decomp side (sm64_init.c)
void sm64_init_memory(void *poolStart, void *poolEnd);
void sm64_run(void);
void sm64_export_scene(struct SatScene *scene);

// Saturn side (sat_render.c)
void sat_render_init(void);
void sat_render_scene(const struct SatScene *scene);

#endif
