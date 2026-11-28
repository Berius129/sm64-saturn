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

// sqrtf: sm64_softfloat.c
