// Saturn replacement for src/buffers/: only what the game logic touches.
// No audio heap, framebuffers or Z-buffer (the VDP1 has its own framebuffers).
#include <ultra64.h>
#include "buffers/buffers.h"
#include "config.h"

// Declared full-size in buffers/{framebuffers,zbuffer,gfx_output_buffer}.h, or the RSP task's
// stack and yield buffer (game_init.c); the game only
// takes their addresses for RDP commands, so tiny placeholders are enough.

ALIGNED8 u8 gDecompressionHeap[0xD000];
ALIGNED8 u8 gIdleThreadStack[8];
ALIGNED8 u8 gThread3Stack[8];
ALIGNED8 u8 gThread4Stack[8];
ALIGNED8 u8 gThread5Stack[8];
ALIGNED8 u8 gGfxSPTaskStack[8];
ALIGNED8 u8 gGfxSPTaskYieldBuffer[8];
ALIGNED8 struct SaveBuffer gSaveBuffer;
struct GfxPool gGfxPools[2];

ALIGNED8 u16 gZBuffer[8];
ALIGNED8 u16 gFramebuffers[3][8];
u64 gGfxSPTaskOutputBuffer[8];
