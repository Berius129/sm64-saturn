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
#define VBLANK_TICKS 3499 // one NTSC field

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
static volatile uint32_t _vblanks;
static uint32_t _frame_vblanks; // how many the last frame took

// Shown by libyaul's exception screen (patched in libyaul/libyaul/scu/bus/cpu/cpu_init.c)
const char *sat_crumb;

// Test mode (build with AUTOPLAY=1): while a dialog is open, press A every second so the intro
// plays through unattended.
#ifndef SAT_AUTOPLAY
#define SAT_AUTOPLAY 0
#endif
static int _dialog_open;
static int _level; // gCurrLevelNum of the last frame

// Full debug text (frame info, boot markers, profile) only when built with DEBUG_TEXT=1
#ifndef SAT_DEBUG_TEXT
#define SAT_DEBUG_TEXT 0
#endif
// Profile table over the scene (build with PROFILE=1)
#ifndef SAT_PROFILE_TEXT
#define SAT_PROFILE_TEXT 0
#endif
// Benchmark (build with BENCH=<frame>): freeze at that game frame so the profile table on
// screen always covers the same frames. Use a multiple of the profiler's report window.
#ifndef SAT_BENCH_FRAME
#define SAT_BENCH_FRAME 0
#endif
// PC sampling, see _pc_report() (build with PCPROF=1 and BENCH=<frame>)
#ifndef SAT_PCPROF
#define SAT_PCPROF 0
#endif
#define PCPROF_INTERVAL 40 // FRT ticks between samples
// Debug (build with WARP=<frame>): at that game frame Mario goes through the castle's front
// door (sm64_ultra.c), to test the inside unattended
#ifndef SAT_WARP_FRAME
#define SAT_WARP_FRAME 0
#endif
const unsigned int sat_debug_warp_frame = SAT_WARP_FRAME;

static uint32_t _ticks_to_us(uint32_t ticks) {
    return (ticks * FRT_TICK_NS) / 1000;
}

// dbgio queues the text upload and its completion callback in two steps. A vblank between
// them completes the upload without the callback, and dbgio stays "flushing" forever: the
// text freezes while the game runs on. So keep interrupts out of the flush.
static void _text_flush(void) {
    const uint32_t mask = cpu_intc_mask_get();

    cpu_intc_mask_set(15);
    dbgio_flush();
    cpu_intc_mask_set(mask);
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
    _text_flush();
    vdp2_sync();
    vdp2_sync_wait();
}

// The game waits for a vblank twice per frame: before and after osViSwapBuffer. The first one
// only marks the end of the frame's work: really waiting at both idled for up to 33 ms.
void sat_wait_vblank(void) {
    static uint32_t frame_start;

    _vblank_phase ^= 1;
    if (_vblank_phase == 1) {
        _work_ticks = cpu_frt_count_get();
        if (_work_ticks > _worst_ticks && _frame > 30) {
            _worst_ticks = _work_ticks;
        }
        return;
    }

    _text_flush();
    vdp2_sync();

    // 30 fps cap: a frame lasts at least two vblanks. One that is already late does not wait.
    const uint32_t mask = cpu_intc_mask_get();

    cpu_intc_mask_set(0);
    while ((uint32_t) (_vblanks - frame_start) < 2) {
    }
    cpu_intc_mask_set(mask);

    _frame_vblanks = _vblanks - frame_start;
    frame_start += _frame_vblanks;
    cpu_frt_count_set(0);
#if SAT_PCPROF
    // The next sample, counted from the reset count
    ((volatile cpu_ioregs_t *) CPU_IOREG_BASE)->ocrah = 0;
    ((volatile cpu_ioregs_t *) CPU_IOREG_BASE)->ocral = PCPROF_INTERVAL;
#endif
}

// ---- PC sampling (build with PCPROF=1 and BENCH=<frame>, twice: see below) ----
// Each CPU's FRT compare match A interrupts it every PCPROF_INTERVAL ticks, and the stub
// below counts the interrupted PC against the function it falls in. Samples are taken from
// PCPROF_FRAMES game frames before the bench frame on, and the bench frame shows the
// hottest functions of each CPU, in per mille of its samples.
// The function table (magic, count, start addresses, then 24-byte names) is a fixed-size
// array at the end of the cart data. A first build leaves it empty; build/pcprof_symtab.h,
// written from that build's symbols, fills it in a second one, where nothing moves.
#if SAT_PCPROF
#define PCPROF_FRAMES 60
#define PCPROF_MAGIC 0x53594D54 // "SYMT"
#define PCPROF_MAXSYM 4096

__attribute__((section(".cart.symtab"), used)) static const uint32_t _pc_symtab[2 + PCPROF_MAXSYM * 7] = {
#if __has_include("../build/pcprof_symtab.h")
#include "../build/pcprof_symtab.h"
#else
    0
#endif
};
// Through an empty asm, so that the empty first pass compiles the same code
static inline const uint32_t *_pc_table(void) {
    const uint32_t *t;

    __asm__("" : "=r"(t) : "0"(_pc_symtab));
    return t;
}

// Per function, and one more for PCs outside the table
static uint32_t _pc_hist[2][PCPROF_MAXSYM + 1] SAT_LWRAM;
static volatile uint32_t _pc_on __uncached;

__attribute__((used, noinline, externally_visible)) void sat_pc_sample(uint32_t pc, uint32_t cpu) {
    volatile cpu_ioregs_t *const regs = (volatile cpu_ioregs_t *) CPU_IOREG_BASE;
    const uint16_t next = cpu_frt_count_get() + PCPROF_INTERVAL;

    // Writing 1 leaves a flag alone: only OCFA is cleared (ICF carries the dual CPU notices)
    (void) regs->ftcsr;
    regs->ftcsr = 0x86;
    regs->ocrah = next >> 8;
    regs->ocral = next & 0xFF;
    if (!_pc_on) {
        return;
    }
    const uint32_t *const t = _pc_table();
    const uint32_t n = t[1] < PCPROF_MAXSYM ? t[1] : PCPROF_MAXSYM;
    const uint32_t *const a = t + 2;
    uint32_t idx = PCPROF_MAXSYM;

    if (t[0] == PCPROF_MAGIC && n != 0 && pc >= a[0]) {
        uint32_t lo = 0, hi = n;

        while (hi - lo > 1) {
            const uint32_t mid = (lo + hi) >> 1;

            if (a[mid] <= pc) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        idx = lo;
    }
    SAT_UNCACHED(&_pc_hist[cpu][0])[idx]++;
}

// SH-2 interrupts push SR, then PC: after the 11 registers saved here, PC is at 44(r15)
#define PCPROF_STUB(name, cpu)                                                                     \
    __asm__(".align 2\n\t.global " #name "\n" #name ":\n\t"                                       \
            "mov.l r0,@-r15\n\tmov.l r1,@-r15\n\tmov.l r2,@-r15\n\tmov.l r3,@-r15\n\t"             \
            "mov.l r4,@-r15\n\tmov.l r5,@-r15\n\tmov.l r6,@-r15\n\tmov.l r7,@-r15\n\t"             \
            "sts.l pr,@-r15\n\tsts.l mach,@-r15\n\tsts.l macl,@-r15\n\t"                           \
            "mov.l @(44,r15),r4\n\tmov #" #cpu ",r5\n\tmov.l 1f,r0\n\tjsr @r0\n\tnop\n\t"           \
            "lds.l @r15+,macl\n\tlds.l @r15+,mach\n\tlds.l @r15+,pr\n\t"                           \
            "mov.l @r15+,r7\n\tmov.l @r15+,r6\n\tmov.l @r15+,r5\n\tmov.l @r15+,r4\n\t"             \
            "mov.l @r15+,r3\n\tmov.l @r15+,r2\n\tmov.l @r15+,r1\n\tmov.l @r15+,r0\n\t"             \
            "rte\n\tnop\n\t.align 2\n1:\t.long _sat_pc_sample\n")
PCPROF_STUB(_sat_pc_isr_m, 0);
PCPROF_STUB(_sat_pc_isr_s, 1);
extern void sat_pc_isr_m(void);
extern void sat_pc_isr_s(void);

static void _pc_dummy(void) {
}

// On each CPU, after its FRT is set up
static void _pc_start(bool slave) {
    cpu_frt_oca_set(PCPROF_INTERVAL, _pc_dummy);
    if (!slave) {
        cpu_intc_ihr_set(CPU_INTC_INTERRUPT_FRT_OCI, sat_pc_isr_m);
        cpu_intc_ihr_set(CPU_INTC_INTERRUPT_FRT_OCI + CPU_INTC_INTERRUPT_SLAVE_BASE, sat_pc_isr_s);
    }
}

static void _pc_frame(void) {
    if (_frame == SAT_BENCH_FRAME - PCPROF_FRAMES) {
        memset(SAT_UNCACHED(&_pc_hist[0][0]), 0, sizeof(_pc_hist));
        _pc_on = 1;
    }
}

// The hottest functions of both CPUs side by side: slave on the left, master on the right
static void _pc_report(void) {
    enum { ROWS = 27 };
    static uint16_t top[2][ROWS];
    uint32_t total[2] = { 0, 0 };
    const uint32_t *const t = _pc_table();
    const uint32_t n = t[0] == PCPROF_MAGIC ? (t[1] < PCPROF_MAXSYM ? t[1] : PCPROF_MAXSYM) : 0;
    const char *const names = (const char *) (t + 2 + n);

    _pc_on = 0;
    for (int c = 0; c < 2; c++) {
        const uint32_t *h = SAT_UNCACHED(&_pc_hist[c][0]);

        for (uint32_t i = 0; i <= PCPROF_MAXSYM; i++) {
            total[c] += h[i];
        }
        for (int k = 0; k < ROWS; k++) {
            uint32_t best = 0, at = PCPROF_MAXSYM;

            for (uint32_t i = 0; i <= PCPROF_MAXSYM; i++) {
                bool taken = false;

                for (int j = 0; j < k; j++) {
                    taken |= top[c][j] == i;
                }
                if (!taken && h[i] > best) {
                    best = h[i];
                    at = i;
                }
            }
            top[c][k] = at;
        }
    }
    vdp2_sprite_priority_set(0, 0);
    dbgio_puts("\x1b[2J");
    dbgio_printf("\x1b[1;1HS %lu  M %lu  %lu fn", total[1], total[0], n);
    for (int r = 0; r < ROWS; r++) {
        dbgio_printf("\x1b[%i;1H", r + 2);
        for (int c = 1; c >= 0; c--) {
            const uint32_t i = top[c][r];
            const uint32_t count = SAT_UNCACHED(&_pc_hist[c][0])[i];

            dbgio_printf("%-15.15s%4lu ", i < n ? names + i * 24 : "?", total[c] ? count * 1000 / total[c] : 0);
        }
    }
}
#endif

// ---- Second SH-2 ----
// The slave interprets the frame's N64 display list into a polygon list while the master
// already runs the next game frame; one frame later the master turns those polygons into the
// VDP1 list, while the slave is on the next display list.
// Each CPU has its own cache and does not see the other's writes to a line it already holds:
// the slave purges its cache before every job (the display list buffers are reused every
// other frame), and the master reads what the slave wrote at uncached addresses, or after
// purging its own.
static volatile uint32_t _slave_busy __uncached;
static const void *volatile _slave_dl __uncached;
static struct SatPolyList _slave_polys; // the slave's result
// Profile: ticks per SAT_TICKS_*, and the vblank count at the last report
static uint32_t _frame_ticks[SAT_TICKS_COUNT];
static uint32_t _report_vblanks;

static void __used __noinline _slave_job(void) {
    static bool timer_set;

    if (!timer_set) {
        // Same tick as the master's FRT, for sat_ticks()
        cpu_frt_init(CPU_FRT_CLOCK_DIV_128);
        timer_set = true;
#if SAT_PCPROF
        _pc_start(true);
#endif
    }
    cpu_cache_purge();

    const uint16_t t0 = cpu_frt_count_get();
    sm64_export_polys(_slave_dl, &_slave_polys);
    _frame_ticks[SAT_TICKS_EXPORT] += (uint16_t) (cpu_frt_count_get() - t0);

    _slave_busy = 0;
}

static void _slave_entry(void) {
    // libyaul's slave stack is tiny. The master's boot stack (below 0x06004000) has been free
    // since main() moved to _game_stack.
    __asm__ volatile("mov r15, r8\n\t"
                     "mov %0, r15\n\t"
                     "jsr @%1\n\t"
                     "nop\n\t"
                     "mov r8, r15"
                     :
                     : "r"(0x06004000), "r"(_slave_job)
                     : "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "pr", "mach", "macl", "t",
                       "memory");
}

static void _slave_wait(void) {
    while (_slave_busy) {
    }
}

// Draws the polygon list the slave (now idle, or already on the next one) left
static void _draw(struct SatPolyList *polys) {
    const uint16_t t0 = cpu_frt_count_get();
    // The polygons are in the list the slave filled two frames ago as well
    cpu_cache_purge();
    sm64_tile_deferred(polys);
    const uint16_t tt = cpu_frt_count_get();
    sat_render_polys(polys);
    const uint16_t t1 = cpu_frt_count_get();
    sat_render_submit();
    _frame_ticks[SAT_TICKS_TILE] += (uint16_t) (tt - t0);
    _frame_ticks[SAT_TICKS_VDP1] += (uint16_t) (t1 - tt);
    _frame_ticks[SAT_TICKS_SUBMIT] += (uint16_t) (cpu_frt_count_get() - t1);
}

// Load balance: the slave hands this share (out of 256) of its tile work to the master.
// The master waiting for the slave means the slave keeps too much, not waiting too little.
#define BALANCE_WAIT 105 // ticks, ~0.5 ms
static void _balance(uint32_t wait) {
    const uint32_t share = gSatTileShare;

    gSatTileShare = wait > BALANCE_WAIT ? (share < 216 ? share + 8 : 224) : (share > 4 ? share - 4 : 0);
}

void sat_present(const void *display_list) {
    const uint16_t t0 = cpu_frt_count_get();
    _slave_wait();
    const uint16_t wait = cpu_frt_count_get() - t0;
    _frame_ticks[SAT_TICKS_WAIT] += wait;
    _balance(wait); // the slave sees it: it purges its cache before each frame

    sm64_profile_frame();

    struct SatPolyList polys = *SAT_UNCACHED(&_slave_polys);
    _slave_dl = display_list;
    _slave_busy = 1;
    cpu_dual_slave_notify();

    _draw(&polys);
}

void sat_frame_ticks(unsigned int ticks[SAT_TICKS_COUNT]) {
    const uint32_t vblanks = _vblanks;

    for (int i = 0; i < SAT_TICKS_COUNT; i++) {
        ticks[i] = SAT_UNCACHED(&_frame_ticks[0])[i];
    }
    ticks[SAT_TICKS_FRAME] = (vblanks - _report_vblanks) * VBLANK_TICKS;
    _report_vblanks = vblanks;
    memset(_frame_ticks, 0, sizeof(_frame_ticks));
}

// One axis of the 3D Control Pad (0 .. 255, 128 centered) to an N64 stick axis (-80 .. 80, as
// far as a real one goes), with a small dead zone
static int8_t _stick_axis(int32_t v) {
    v -= 128;
    if (v > -8 && v < 8) {
        return 0;
    }
    v = v * 80 / 127;
    return v > 80 ? 80 : (v < -80 ? -80 : v);
}

void sat_read_pad(struct SatPad *pad) {
    smpc_peripheral_process();
    smpc_peripheral_digital_port(1, &_digital);

    // pressed: what is down now (libyaul's "held" is only what went down this frame). Both pads
    // share the first two bytes.
    const uint16_t held = _digital.pressed.raw;
    // The 3D Control Pad in analog mode (ID 0x16): its stick moves Mario, which leaves the
    // d-pad for the C buttons. libyaul inverts every data byte (buttons are active low), the axes
    // too: undone here, so that 0 is left and up (checked with a pad: x went the right way).
    const smpc_peripheral_t *const per = smpc_peripheral_raw_port(1)->peripheral;
    const bool analog = per != NULL && per->connected && per->type == ID_ANALOG && per->size >= 4;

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
    // Inside the castle (6, LEVEL_CASTLE: see WARP), walk straight in from the door
    if (SAT_AUTOPLAY && !_dialog_open && _level == 6 && _frame > 1450 && _frame < 1750) {
        pad->stick_y = -60;
        pad->stick_x = 0;
        return;
    }
    // After the intro, walk in a slow circle
    if (SAT_AUTOPLAY && !_dialog_open && _frame > 1700) {
        pad->stick_y = 60;
        pad->stick_x = 30;
        return;
    }

    if (analog) {
        pad->stick_x = _stick_axis(per->data[2] ^ 0xFF);
        pad->stick_y = -_stick_axis(per->data[3] ^ 0xFF); // N64: up is positive
        if (held & PERIPHERAL_DIGITAL_LEFT) pad->button |= N64_C_LEFT;
        if (held & PERIPHERAL_DIGITAL_RIGHT) pad->button |= N64_C_RIGHT;
        if (held & PERIPHERAL_DIGITAL_UP) pad->button |= N64_C_UP;
        if (held & PERIPHERAL_DIGITAL_DOWN) pad->button |= N64_C_DOWN;
        return;
    }
    if (held & PERIPHERAL_DIGITAL_LEFT) pad->stick_x = -80;
    if (held & PERIPHERAL_DIGITAL_RIGHT) pad->stick_x = 80;
    if (held & PERIPHERAL_DIGITAL_UP) pad->stick_y = 80;
    if (held & PERIPHERAL_DIGITAL_DOWN) pad->stick_y = -80;
}

extern int sat_render_stats[12];

// Vblanks since the last finished frame (see the watchdog in _vblank_out_handler)
static volatile uint32_t _stall_vblanks;

static bool _bench_last(void) {
    return SAT_BENCH_FRAME && _frame == SAT_BENCH_FRAME;
}

// Benchmark builds stop here, after the frame line and the profile table were printed.
static void _bench_check(void) {
#if SAT_PCPROF
    _pc_frame();
#endif
    if (!_bench_last()) {
        return;
    }
#if SAT_PCPROF
    _pc_report();
#endif
    if (SAT_PROFILE_TEXT) {
        // Hide the VDP1 layer so the table is readable
        vdp2_sprite_priority_set(0, 0);
    }
    dbgio_puts("\x1b[1;37HFIN");
    _text_flush();
    vdp2_sync();
    vdp2_sync_wait();
    while (true) {
        _stall_vblanks = 0;
    }
}

void sat_end_frame(int level, int x, int y, int z, unsigned int action, int actionArg, int camCutscene,
                   int dialog) {
    const uint32_t us = _ticks_to_us(_work_ticks);
    const int *const stats = sat_render_stats;

    _frame++;
    _dialog_open = dialog >= 0;
    _level = level;

    _stall_vblanks = 0;

    if (_bench_last()) {
        // The slave has just started on this frame: let it finish, and show it
        _slave_wait();
        vdp1_sync_wait();
        struct SatPolyList polys = *SAT_UNCACHED(&_slave_polys);
        _draw(&polys);
    }

    if (!SAT_DEBUG_TEXT) {
        // One compact line so the scene stays visible
        if (_frame == 1) {
            dbgio_puts("\x1b[2J");
        }
        dbgio_printf("\x1b[H f%-5lu %3lu.%01lums vb%-2lu t%-4i d%-4i", _frame, us / 1000, (us % 1000) / 100,
                     _frame_vblanks, stats[0], stats[3]);
        _bench_check();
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
                 stats[0], stats[1], stats[2], stats[3],
                 stats[4], stats[5], stats[6],
                 stats[8], stats[9], stats[10]);
    _bench_check();
}

// Linker-provided bounds of the .cart section (sm64sat.x)
extern uint8_t __cart_start[];
extern uint8_t __cart_end[];

#define FILELIST_ENTRY_COUNT 16

static void _halt(const char *msg) {
    dbgio_printf("\n ERROR: %s\n", msg);
    _text_flush();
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
        _text_flush();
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

// Watchdog: a frame that takes more than ~10 s is a hang; show where the game was.
#define STALL_VBLANKS 600

static void _vblank_out_handler(void *work __unused) {
    smpc_peripheral_intback_issue();
    _vblanks++;

    if (++_stall_vblanks == STALL_VBLANKS) {
        dbgio_printf("\x1b[27;1H COLGADO en %s (frame %lu)\n VDP1 EDSR %04X COPR %04X", sat_crumb, _frame,
                     MEMORY_READ(16, VDP1(EDSR)), MEMORY_READ(16, VDP1(COPR)));
        _text_flush();
        vdp2_sync();
    }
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
#if SAT_PCPROF
    // After the CD reads: with the sampling interrupt on, reading CART.BIN hung
    _pc_start(false);
#endif
    dbgio_puts("\x1b[2J");
    sat_mark("cart ok");

    _slave_busy = 0;
    cpu_dual_slave_set(_slave_entry);

    // Switch r15 to the game stack and never come back
    __asm__ volatile("mov %0, r15\n\t"
                     "jmp @%1\n\t"
                     "nop"
                     :
                     : "r"(_game_stack + GAME_STACK_SIZE), "r"(_game_main)
                     : "memory");
    __builtin_unreachable();
}
