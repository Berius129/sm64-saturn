// Interface between the decomp side (N64 headers) and the Saturn side (libyaul headers).
// Only plain C types cross this boundary.
#ifndef SAT_BRIDGE_H
#define SAT_BRIDGE_H

struct SatPad {
    unsigned short button; // N64 button mask
    signed char stick_x;
    signed char stick_y;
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

#endif
