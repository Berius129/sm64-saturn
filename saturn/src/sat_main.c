// Saturn entry point (libyaul side). Boots the decomp's game loop and, once per game frame,
// prints Mario's state and how long the frame's logic took on the master SH-2.
#include <yaul.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sat_bridge.h"

// LWRAM (1 MB, slower than HWRAM): the decomp's main memory pool takes what the .lwram
// section (sm64sat.x) leaves.
extern uint8_t __lwram_end[];
#define POOL_START ((void *) __lwram_end)
#define POOL_END ((void *) 0x00300000)

// FRT at clock/128 ticks every ~4.77 us (NTSC 320 mode) and wraps after ~312 ms.
#define FRT_TICK_NS 4768

// N64 button bits (PR/os_cont.h)
#define N64_A 0x8000
#define N64_B 0x4000
#define N64_Z 0x2000
#define N64_START 0x1000
#define N64_L 0x0020
#define N64_R 0x0010
#define N64_C_UP 0x0008
#define N64_C_DOWN 0x0004
#define N64_C_LEFT 0x0002
#define N64_C_RIGHT 0x0001

static smpc_peripheral_digital_t _digital;
static uint32_t _frame;
static uint32_t _work_ticks;
static uint32_t _worst_ticks;
static uint32_t _vblank_phase;

// Shown by libyaul's exception screen (patched in libyaul/libyaul/scu/bus/cpu/cpu_init.c)
const char *sat_crumb;

// Test mode (build with AUTOPLAY=1): while a dialog is open, press A every second so the intro
// plays through unattended.
#ifndef SAT_AUTOPLAY
#define SAT_AUTOPLAY 0
#endif
static int _dialog_open;

// Full debug text (frame info, boot markers, profile) only when built with DEBUG_TEXT=1
#ifndef SAT_DEBUG_TEXT
#define SAT_DEBUG_TEXT 0
#endif
// Profile table over the scene (build with PROFILE=1)
#ifndef SAT_PROFILE_TEXT
#define SAT_PROFILE_TEXT 0
#endif

static uint32_t _ticks_to_us(uint32_t ticks) {
    return (ticks * FRT_TICK_NS) / 1000;
}

unsigned short sat_ticks(void) {
    return cpu_frt_count_get();
}

// Averages per frame over the report window, drawn below the frame info.
void sat_show_profile(const char *const *names, const unsigned int *ticks, const unsigned int *calls,
                      int count, int frames) {
    if (!SAT_DEBUG_TEXT && !SAT_PROFILE_TEXT) {
        return;
    }
    dbgio_printf("\x1b[%i;1H perfil (promedio por frame, %i frames)\n", SAT_DEBUG_TEXT ? 19 : 2, frames);
    for (int i = 0; i < count; i++) {
        const uint32_t us = _ticks_to_us(ticks[i] / frames);
        dbgio_printf(" %-14s %3lu.%01lu ms  %5u llamadas\n", names[i], us / 1000, (us % 1000) / 100,
                     calls[i] / frames);
    }
}

void sat_mark(const char *step) {
    static uint32_t n;

    if (!SAT_DEBUG_TEXT && _frame > 0) {
        return;
    }
    dbgio_printf("\x1b[%lu;32H%02lu %-8.8s", 3 + (n % 8), n, step);
    n++;
    dbgio_flush();
    vdp2_sync();
    vdp2_sync_wait();
}

void sat_wait_vblank(void) {
    // The game waits twice per frame; the first wait marks the end of the frame's work.
    if (_vblank_phase == 0) {
        _work_ticks = cpu_frt_count_get();
        if (_work_ticks > _worst_ticks && _frame > 30) {
            _worst_ticks = _work_ticks;
        }
    }

    dbgio_flush();
    vdp2_sync();
    vdp2_sync_wait();

    if (_vblank_phase == 1) {
        cpu_frt_count_set(0);
    }
    _vblank_phase ^= 1;
}

void sat_read_pad(struct SatPad *pad) {
    smpc_peripheral_process();
    smpc_peripheral_digital_port(1, &_digital);

    const uint16_t held = _digital.held.raw;

    pad->button = 0;
    pad->stick_x = 0;
    pad->stick_y = 0;

    if (held & PERIPHERAL_DIGITAL_A) pad->button |= N64_B;
    if (held & PERIPHERAL_DIGITAL_B) pad->button |= N64_A;
    if (held & PERIPHERAL_DIGITAL_C) pad->button |= N64_A;
    if (held & PERIPHERAL_DIGITAL_X) pad->button |= N64_C_LEFT;
    if (held & PERIPHERAL_DIGITAL_Y) pad->button |= N64_C_UP;
    if (held & PERIPHERAL_DIGITAL_Z) pad->button |= N64_C_RIGHT;
    if (held & PERIPHERAL_DIGITAL_L) pad->button |= N64_Z;
    if (held & PERIPHERAL_DIGITAL_R) pad->button |= N64_R;
    if (held & PERIPHERAL_DIGITAL_START) pad->button |= N64_START;

    if (SAT_AUTOPLAY && _dialog_open && (_frame % 30) < 2) pad->button |= N64_A;
    // After the intro, walk in a slow circle
    if (SAT_AUTOPLAY && !_dialog_open && _frame > 1700) {
        pad->stick_y = 60;
        pad->stick_x = 30;
        return;
    }

    if (held & PERIPHERAL_DIGITAL_LEFT) pad->stick_x = -80;
    if (held & PERIPHERAL_DIGITAL_RIGHT) pad->stick_x = 80;
    if (held & PERIPHERAL_DIGITAL_UP) pad->stick_y = 80;
    if (held & PERIPHERAL_DIGITAL_DOWN) pad->stick_y = -80;
}

extern int sat_render_stats[12];

void sat_end_frame(int level, int x, int y, int z, unsigned int action, int actionArg, int camCutscene,
                   int dialog) {
    const uint32_t us = _ticks_to_us(_work_ticks);

    _frame++;
    _dialog_open = dialog >= 0;

    if (!SAT_DEBUG_TEXT) {
        // One compact line so the scene stays visible
        if (_frame == 1) {
            dbgio_puts("\x1b[2J");
        }
        dbgio_printf("\x1b[H f%-5lu %3lu.%01lums tris %-4i dib %-4i", _frame, us / 1000, (us % 1000) / 100,
                     sat_render_stats[0], sat_render_stats[3]);
        return;
    }

    dbgio_puts("\x1b[H");
    dbgio_printf("\n SM64 SATURN - FASE 4 (depuracion)\n\n"
                 " frame   %lu\n"
                 " nivel   %i\n"
                 " mario   x=%6i\n"
                 "         y=%6i\n"
                 "         z=%6i\n"
                 " accion  0x%08X arg %i   \n"
                 " camara  cinematica %3i  dialogo %3i\n"
                 " logica  %3lu.%01lu ms  (presupuesto 33.3)\n"
                 " peor    %3lu.%01lu ms\n"
                 " tris %4i atras %4i fuera %4i dib %4i\n"
                 " cam   %6i %6i %6i    \n"
                 " foco  %6i %6i %6i    \n",
                 _frame, level, x, y, z, action, actionArg, camCutscene, dialog,
                 us / 1000, (us % 1000) / 100,
                 _ticks_to_us(_worst_ticks) / 1000, (_ticks_to_us(_worst_ticks) % 1000) / 100,
                 sat_render_stats[0], sat_render_stats[1], sat_render_stats[2], sat_render_stats[3],
                 sat_render_stats[4], sat_render_stats[5], sat_render_stats[6],
                 sat_render_stats[8], sat_render_stats[9], sat_render_stats[10]);
}

// Linker-provided bounds of the .cart section (sm64sat.x)
extern uint8_t __cart_start[];
extern uint8_t __cart_end[];

#define FILELIST_ENTRY_COUNT 16

static void _halt(const char *msg) {
    dbgio_printf("\n ERROR: %s\n", msg);
    dbgio_flush();
    vdp2_sync();
    vdp2_sync_wait();
    while (true) {
    }
}

// Runs when the game executes a stubbed level script (see gen_stubs.py).
int sat_stub_script(short arg, int reg) {
    extern const char *const sat_stub_names[];
    static char msg[96];

    snprintf(msg, sizeof(msg), "se ejecuto el script stub %s (reg=%i)", sat_stub_names[arg], reg);
    dbgio_puts("\x1b[2J");
    _halt(msg);
    return 0;
}

// Copies CART.BIN from the CD into the DRAM cartridge.
static void _load_cart_data(void) {
    static cdfs_filelist_t filelist;

    dram_cart_init();
    if (dram_cart_id_get() != DRAM_CART_ID_4MIB) {
        _halt("se necesita el cartucho de RAM de 4 MB");
    }

    cdfs_config_default_set();
    cdfs_filelist_entry_t *const entries = cdfs_entries_alloc(FILELIST_ENTRY_COUNT);
    cdfs_filelist_init(&filelist, entries, FILELIST_ENTRY_COUNT);
    cdfs_filelist_root_read(&filelist);

    for (uint32_t i = 0; i < filelist.entries_count; i++) {
        const cdfs_filelist_entry_t *const e = &filelist.entries[i];

        if (strcmp(e->name, "CART.BIN") != 0) {
            continue;
        }
        if (e->size > (uint32_t) (__cart_end - __cart_start)) {
            _halt("CART.BIN no coincide con el ejecutable");
        }
        dbgio_printf(" cargando CART.BIN (%lu KB)...\n", e->size / 1024);
        dbgio_flush();
        vdp2_sync();
        vdp2_sync_wait();
        if (cd_block_sectors_read(e->starting_fad, __cart_start, e->size) != 0) {
            _halt("fallo al leer CART.BIN");
        }
        cpu_cache_purge();
        return;
    }
    _halt("no se encontro CART.BIN en el CD");
}

static void _vblank_out_handler(void *work __unused) {
    smpc_peripheral_intback_issue();
}

void user_init(void) {
    cd_block_init();
    smpc_peripheral_init();
    vdp_sync_vblank_out_set(_vblank_out_handler, NULL);

    vdp2_tvmd_display_res_set(VDP2_TVMD_INTERLACE_NONE, VDP2_TVMD_HORZ_NORMAL_A, VDP2_TVMD_VERT_240);
    vdp2_scrn_back_color_set(VDP2_VRAM_ADDR(3, 0x01FFFE), RGB1555(1, 0, 0, 8));
    sat_render_init();
    vdp2_tvmd_display_set();
    vdp2_sync();
}

// The game gets its own stack: libyaul's master stack (0x06001E00-0x06004000, ~8 KB, shared
// with interrupts, BIOS work area below it) overflowed once the display-list renderer added
// call depth, corrupting return addresses.
#define GAME_STACK_SIZE 16384
static uint8_t _game_stack[GAME_STACK_SIZE] __aligned(16);

static void __noreturn _game_main(void) {
    sm64_init_memory(POOL_START, POOL_END);
    sat_mark("memoria ok");
    sm64_run();
    while (true) {
    }
}

int main(void) {
    dbgio_init();
    dbgio_dev_default_init(DBGIO_DEV_VDP2_ASYNC);
    dbgio_dev_font_load();

    cpu_frt_init(CPU_FRT_CLOCK_DIV_128);
    cpu_frt_count_set(0);

    _load_cart_data();
    dbgio_puts("\x1b[2J");
    sat_mark("cart ok");

    // Switch r15 to the game stack and never come back
    __asm__ volatile("mov %0, r15\n\t"
                     "jmp @%1\n\t"
                     "nop"
                     :
                     : "r"(_game_stack + GAME_STACK_SIZE), "r"(_game_main)
                     : "memory");
    __builtin_unreachable();
}
