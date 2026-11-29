// The title screen: the "SUPER MARIO 64" logo, then Goddard's Mario head. All of it (the intro
// level, src/goddard, title_screen.c, intro_geo.c) is an overlay in the cart (sm64sat.x .title),
// read from the CD as the title starts, over the native meshes and the level's sound pack: the
// cart has no room left for it during the game. sat_main.c does the reading.
#include <ultra64.h>
#include "sm64.h"
#include "game/game_init.h"
#include "game/memory.h"
#include "menu/title_screen.h"
#include "sat_bridge.h"
#include "goddard/gd_types.h"

// LOAD_MARIO_HEAD asks the main pool for Goddard's heap, 900 KB: more than LWRAM has. It gets the
// cart past the overlay instead (free while the title runs).
void *__real_main_pool_alloc(u32 size, u32 side);
void *__wrap_main_pool_alloc(u32 size, u32 side) {
    if (size == 0xE1000) {
        return sat_title_heap(size);
    }
    return __real_main_pool_alloc(size, side);
}

// The pool it gets is the 900 KB asked for, or what the cart has left after the overlay: the
// free LWRAM below makes up for it
void __real_gdm_init(void *blockpool, u32 size);
void __wrap_gdm_init(void *blockpool, u32 size) {
    const u32 room = sat_title_heap_room();

    __real_gdm_init(blockpool, size < room ? size : room);
}

// ... and adds the N64's z-buffer and frame buffers to it (another 600 KB), which are not here:
// the main pool's free LWRAM goes instead (the title's level holds little; CLEAR_LEVEL frees it)
void __real_gd_add_to_heap(void *addr, u32 size);
void __wrap_gd_add_to_heap(UNUSED void *addr, u32 size) {
    if (size == 0x25800) { // the z-buffer, added first
        const u32 room = main_pool_available();
        const u32 take = room > 0x4000 ? (room - 0x4000) & ~0xF : 0;
        void *block = take != 0 ? __real_main_pool_alloc(take, MEMORY_POOL_LEFT) : NULL;

        if (block != NULL) {
            __real_gd_add_to_heap(block, take);
        }
    }
}

// After a while at PRESS START the original plays a demo, in levels not ported: the title
// waits instead
s32 __real_lvl_intro_update(s16 arg, s32 unusedArg);
s32 __wrap_lvl_intro_update(s16 arg, s32 unusedArg) {
    const s32 level = __real_lvl_intro_update(arg, unusedArg);

    if (gCurrDemoInput != NULL) {
        gCurrDemoInput = NULL;
        return 0;
    }
    return level;
}

// Level script calls (sm64_entry.c, sm64_menu.c)
s32 sat_title_enter_script(UNUSED s16 arg, UNUSED s32 reg) {
    sat_title_enter();
    return 0;
}

s32 sat_title_leave_script(UNUSED s16 arg, s32 reg) {
    sat_title_leave();
    return reg;
}

// Goddard names the method it is in (imin()) and stops on errors (fatal_printf()): the stall
// watchdog and the exception screen show sat_crumb
extern const char *sat_crumb;
void __real_imin(const char *name);
void __wrap_imin(const char *name) {
    sat_crumb = name;
    __real_imin(name);
}

void __wrap_fatal_printf(const char *fmt, ...) {
    sat_crumb = fmt;
    while (TRUE) {
    }
}


// Goddard's two hottest maths in fixed point (sm64_mtx.c), its own when they do not fit
int sat_gd_mult_mat4f(const float a[4][4], const float b[4][4], float dst[4][4]);
int sat_gd_rotate_translate(float vec[3], const float m[4][4]);

void __real_gd_mult_mat4f(const Mat4f *mA, const Mat4f *mB, Mat4f *dst);
void __wrap_gd_mult_mat4f(const Mat4f *mA, const Mat4f *mB, Mat4f *dst) {
    if (!sat_gd_mult_mat4f(*mA, *mB, *dst)) {
        __real_gd_mult_mat4f(mA, mB, dst);
    }
}

void __real_gd_rotate_and_translate_vec3f(struct GdVec3f *vec, const Mat4f *mtx);
void __wrap_gd_rotate_and_translate_vec3f(struct GdVec3f *vec, const Mat4f *mtx) {
    if (!sat_gd_rotate_translate(&vec->x, *mtx)) {
        __real_gd_rotate_and_translate_vec3f(vec, mtx);
    }
}
