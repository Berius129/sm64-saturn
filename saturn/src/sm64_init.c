// Saturn replacement for the boot path of src/game/main.c (main_func -> thread3_main).
#include <ultra64.h>
#include "game/main.h"
#include "game/memory.h"
#include "game/game_init.h"
#include "sat_bridge.h"

void setup_mesg_queues(void); // src/game/main.c, not in any header

void sm64_init_memory(void *poolStart, void *poolEnd) {
    setup_mesg_queues();
    main_pool_init(poolStart, poolEnd);
    gEffectsMemoryPool = mem_pool_init(0x4000, MEMORY_POOL_LEFT);
}

void sm64_run(void) {
    thread5_game_loop(NULL);
}

// N64 square root is a single FPU instruction; here it is soft-float Newton-Raphson.
float sqrtf(float x) {
    union {
        float f;
        u32 i;
    } u;
    float y;

    if (x <= 0.0f) {
        return 0.0f;
    }
    u.f = x;
    u.i = 0x1FBD1DF5 + (u.i >> 1);
    y = u.f;
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    return y;
}
