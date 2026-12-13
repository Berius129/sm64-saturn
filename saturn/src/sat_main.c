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
static volatile uint32_t _slave_last_ticks; // the slave's last frame (read uncached)

unsigned int sat_vblank_count(void) {
    return _vblanks;
}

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
#ifndef SAT_HUD
#define SAT_HUD 1 // HUD=0: no frame-time line (for recording videos)
#endif
#ifndef SAT_WARP_LEVEL
#define SAT_WARP_LEVEL 0
#endif
const unsigned int sat_debug_level = SAT_WARP_LEVEL; // LEVELWARP=<level number>, with WARP=<frame>
// Unattended runs (bench.sh) skip the file and act selectors: no one is there to press A,
// and frame numbers stay comparable with older runs (sm64_entry.c, sm64_menu.c)
#ifndef SAT_TITLE_BENCH
#define SAT_TITLE_BENCH 0
#endif
// TITLEBENCH=1: an unattended run that stays on the title screen (to profile it)
const unsigned int sat_skip_menus = SAT_AUTOPLAY && !SAT_TITLE_BENCH;
static bool _title_in; // the title's overlay is in the cart (sat_title_enter())
// Test builds (HEALTH=<0x100..0x880>): Mario's health held there, so the power meter shows
#ifndef SAT_DEBUG_HEALTH
#define SAT_DEBUG_HEALTH 0
#endif
const unsigned int sat_debug_health = SAT_DEBUG_HEALTH;
// Bench: ACT=<n> enters that act of the level (LEVELWARP), not the first one without a star.
// TOUR=1 (Bob-omb Battlefield): Mario is put at each point of Koopa the Quick's race in turn
// (sm64_ultra.c), and the log gets a line per point: frames by length, master work.
#ifndef SAT_BENCH_ACT
#define SAT_BENCH_ACT 0
#endif
#ifndef SAT_TOUR
#define SAT_TOUR 0
#endif
const unsigned int sat_bench_act = SAT_BENCH_ACT;
const unsigned int sat_tour = SAT_TOUR;
// RACE=1 (with TOUR=1): the race itself, Mario following Koopa; a line per stretch of his path.
// +2: Koopa not drawn, +4: no race timer (what each costs; the game plays the same)
#ifndef SAT_RACE
#define SAT_RACE 0
#endif
const unsigned int sat_race = SAT_RACE;
volatile int gSatTourPoint = -1; // sm64_ultra.c: the point being measured, -1 between them
#ifndef SAT_DLDUMP
#define SAT_DLDUMP 0
#endif
#ifndef SAT_BHV_STATS
#define SAT_BHV_STATS (SAT_INSTR >= 2) // INSTR=2: time per object behavior (sm64_lod.c)
#endif

static uint32_t _ticks_to_us(uint32_t ticks) {
    return (ticks * FRT_TICK_NS) / 1000;
}

// ---- Bench log (BENCH=<frame> builds) ----
// The profile tables also go, as text, into the internal backup RAM, which Mednafen writes
// to ~/.mednafen/sav/*.bkr a few seconds later: saturn/bench.sh reads them from there.
// Backup RAM keeps one byte per odd address. The log starts past the BIOS's format header.
#if SAT_BENCH_FRAME
#include <stdarg.h>
#define BLOG_SIZE 9216
#define BLOG_BRAM ((volatile uint8_t *) 0x20180001)
#define BLOG_OFFSET 0x2000 // bytes into the backup RAM
static char _blog[BLOG_SIZE] SAT_LWRAM;
static uint32_t _blog_len;
static uint32_t _blog_keep; // boot lines, kept ahead of every report

static void _blog_printf(const char *fmt, ...) {
    va_list ap;

    va_start(ap, fmt);
    const int n = vsnprintf(_blog + _blog_len, BLOG_SIZE - 1 - _blog_len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        _blog_len += n;
        if (_blog_len > BLOG_SIZE - 1) {
            _blog_len = BLOG_SIZE - 1;
        }
    }
}

static void _bram_progress(const char *msg);

// Called by libyaul's exception screen (saturn/patches/libyaul-exception-stackdump.patch)
void sat_exception_hook(const cpu_registers_t *regs) {
    static char msg[200];
    const uint32_t *st = (const uint32_t *) (regs->sp & ~3UL);
    int n = snprintf(msg, sizeof(msg), "EXCEPCION pc %08lX pr %08lX sp %08lX sr %08lX crumb %s pila", regs->pc, regs->pr,
                     regs->sp, regs->sr, sat_crumb != NULL ? sat_crumb : "?");

    if ((regs->sp >> 24) == 0x06) {
        for (int i = 0; i < 8 && n < (int) sizeof(msg) - 10; i++) {
            n += snprintf(msg + n, sizeof(msg) - n, " %08lX", st[i]);
        }
    }
    _bram_progress(msg);
}

// A 4x smaller copy of the VDP1 framebuffer (80 x 60, RGB1555, 0 = transparent) at 0x4800 of
// the backup RAM, high byte first: bench.sh turns it into build/bench.png
// THUMB_X=<x> THUMB_Y=<y>: instead, the 80 x 60 pixels from there at full size
#define THUMB_OFFSET 0x4800
#ifndef SAT_THUMB_X
#define SAT_THUMB_X -1
#define SAT_THUMB_Y 0
#endif
static void _thumb_dump(void) {
    volatile const uint16_t *const fb = (volatile const uint16_t *) VDP1_FB(0);
    uint32_t o = THUMB_OFFSET;

    vdp1_sync_wait();
    for (int y = 0; y < 60; y++) {
        for (int x = 0; x < 80; x++) {
            const uint16_t c = SAT_THUMB_X >= 0 ? fb[(SAT_THUMB_Y + y) * 512 + SAT_THUMB_X + x] : fb[(y * 4 + 1) * 512 + x * 4 + 1];

            BLOG_BRAM[2 * o] = c >> 8;
            BLOG_BRAM[2 * o + 2] = c & 0xFF;
            o += 2;
        }
    }
}

static void _blog_dump(void) {
    static const char head[] = "SATLOG1\n";

    _thumb_dump();

    for (uint32_t i = 0; i < sizeof(head) - 1; i++) {
        BLOG_BRAM[2 * (BLOG_OFFSET + i)] = head[i];
    }
    for (uint32_t i = 0; i < _blog_len; i++) {
        BLOG_BRAM[2 * (BLOG_OFFSET + sizeof(head) - 1 + i)] = _blog[i];
    }
    BLOG_BRAM[2 * (BLOG_OFFSET + sizeof(head) - 1 + _blog_len)] = 0;
}
#define BLOG(...) _blog_printf(__VA_ARGS__)

static void _nat_line(uint32_t dl, uint32_t key, int32_t state, uint32_t nchunks) {
    BLOG("malla %08lX clave %08lX estado %li trozos %lu\n", dl, key, state, nchunks);
}


// Progress line at 0x1000 of the backup RAM (read by bench.sh when the game never gets there)
static void _bram_progress(const char *msg) {
    volatile uint8_t *const b = BLOG_BRAM + 2 * 0x1000;
    uint32_t i = 0;

    for (; msg[i] != 0 && i < 200; i++) {
        b[2 * i] = msg[i];
    }
    b[2 * i] = 0;
}

// Memory speed, once at boot: ticks for 4096 word reads (cached, sequential) and 4096 word writes
static uint32_t _mem_ticks(volatile uint32_t *p, bool write) {
    const uint16_t t0 = cpu_frt_count_get();
    uint32_t sum = 0;

    if (write) {
        for (int i = 0; i < 4096; i++) {
            p[i & 2047] = i;
        }
    } else {
        for (int i = 0; i < 4096; i++) {
            sum += p[i & 2047];
        }
    }
    __asm__ volatile("" ::"r"(sum));
    return (uint16_t) (cpu_frt_count_get() - t0);
}

static void _mem_bench(void) {
    static uint32_t hw[2048]; // read twice: HWRAM is short
    static uint32_t lw[4096] SAT_LWRAM;
    extern uint8_t __cart_start[];
    volatile uint32_t *const cart = (volatile uint32_t *) (__cart_start + 0x100000);

    cpu_cache_purge();
    BLOG("mem lectura  hwram %lu lwram %lu cart %lu (ticks/4096 palabras)\n", _mem_ticks(hw, false),
         _mem_ticks(lw, false), _mem_ticks(cart, false));
    BLOG("mem lectura2 hwram %lu lwram %lu cart %lu (en cache)\n", _mem_ticks(hw, false), _mem_ticks(lw, false),
         _mem_ticks(cart, false));
    BLOG("mem escritura hwram %lu lwram %lu\n", _mem_ticks(hw, true), _mem_ticks(lw, true));
    {
        // Math micro-benchmark: ticks for 256 calls (1 tick = 128 cycles)
        extern void sm64_mtxf_mul(float d[4][4], float a[4][4], float b[4][4]);
        extern float sqrtf(float);
        static float ma[4][4] = { { 0.8f, 0.1f, -0.58f, 0 }, { -0.2f, 0.97f, 0.1f, 0 }, { 0.56f, 0.2f, 0.8f, 0 }, { 120.5f, -33.25f, 87.0f, 1 } };
        static float mb[4][4] = { { 0.7f, 0.0f, -0.7f, 0 }, { 0.1f, 0.99f, 0.1f, 0 }, { 0.7f, -0.1f, 0.7f, 0 }, { -1520.0f, 230.0f, -4410.0f, 1 } };
        static float md[4][4];
        volatile float x = 1.2345f, y = 3.75f, z = 0;
        uint16_t t0 = cpu_frt_count_get();
        for (int i = 0; i < 256; i++) sm64_mtxf_mul(md, ma, mb);
        uint16_t t1 = cpu_frt_count_get();
        for (int i = 0; i < 256; i++) z = x + y;
        uint16_t t2 = cpu_frt_count_get();
        for (int i = 0; i < 256; i++) z = x * y;
        uint16_t t3 = cpu_frt_count_get();
        for (int i = 0; i < 256; i++) z = sqrtf(y);
        uint16_t t4 = cpu_frt_count_get();
        BLOG("math ciclos/llamada mtxf_mul %lu add %lu mul %lu sqrt %lu\n", (uint32_t) (uint16_t) (t1 - t0) * 128 / 256,
             (uint32_t) (uint16_t) (t2 - t1) * 128 / 256, (uint32_t) (uint16_t) (t3 - t2) * 128 / 256, (uint32_t) (uint16_t) (t4 - t3) * 128 / 256);
        (void) z;
    }
    _blog_keep = _blog_len;
}
#else
#define BLOG(...) ((void) 0)
#endif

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
#if SAT_BENCH_FRAME
    // Only the last report before the bench frame stays in the log (none on a tour, TOUR=1: its
    // lines fill the log; TOUR=2 keeps it, for a bench frame on one point)
    if (SAT_TOUR == 1) {
        return;
    }
    _blog_len = _blog_keep;
    BLOG("perfil %i frames\n", frames);
    for (int i = 0; i < count; i++) {
        const uint32_t us = _ticks_to_us(ticks[i] / frames);
        BLOG("%-14s %4lu.%01lu ms %6u\n", names[i], us / 1000, (us % 1000) / 100, calls[i] / frames);
    }
#endif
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

// PCFINE=<function> (bench.sh): that function's samples by 16-byte step too, for its hot spots
#define PCFINE_BINS 4096
static const uint32_t _pc_fine_range[2] = {
#if __has_include("../build/pcprof_fine.h")
#include "../build/pcprof_fine.h"
#else
    0, 0
#endif
};
static uint32_t _pc_fine[PCFINE_BINS] SAT_LWRAM;
static uint32_t _pc_cart[2]; // samples running from the cart, per CPU

// Per function, and one more for PCs outside the table. _pc_own: the same, but samples in a
// helper (soft-float, libgcc, memcpy...: _pc_leaf) count for the function that called it (PR).
static uint32_t _pc_hist[2][PCPROF_MAXSYM + 1] SAT_LWRAM;
static uint32_t _pc_own[2][PCPROF_MAXSYM + 1] SAT_LWRAM;
static uint8_t _pc_leaf[PCPROF_MAXSYM + 1] SAT_LWRAM;
static volatile uint32_t _pc_on __uncached;

static uint32_t _pc_index(const uint32_t *t, uint32_t pc) {
    const uint32_t n = t[1] < PCPROF_MAXSYM ? t[1] : PCPROF_MAXSYM;
    const uint32_t *const a = t + 2;

    if (t[0] != PCPROF_MAGIC || n == 0 || pc < a[0]) {
        return PCPROF_MAXSYM;
    }
    uint32_t lo = 0, hi = n;

    while (hi - lo > 1) {
        const uint32_t mid = (lo + hi) >> 1;

        if (a[mid] <= pc) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return lo;
}

__attribute__((used, noinline, externally_visible)) void sat_pc_sample(uint32_t pc, uint32_t cpu, uint32_t pr) {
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
    const uint32_t idx = _pc_index(t, pc);

    SAT_UNCACHED(&_pc_hist[cpu][0])[idx]++;
    if (pc - 0x02400000u < 0x400000u) {
        SAT_UNCACHED(&_pc_cart[0])[cpu]++;
    }
    // (a helper's samples at the call that made them)
    const uint32_t fpc = _pc_leaf[idx] ? pr : pc;

    if (fpc - _pc_fine_range[0] < _pc_fine_range[1] - _pc_fine_range[0] && ((fpc - _pc_fine_range[0]) >> 4) < PCFINE_BINS) {
        SAT_UNCACHED(&_pc_fine[0])[(fpc - _pc_fine_range[0]) >> 4]++;
    }
    SAT_UNCACHED(&_pc_own[cpu][0])[_pc_leaf[idx] ? _pc_index(t, pr) : idx]++;
}

// Helpers whose time belongs to their caller
static bool _pc_is_leaf(const char *name) {
    static const char *const prefixes[] = { "addsf", "subsf", "mulsf", "divsf", "negsf", "float", "fix", "unpack_f",
                                            "pack_f", "from_fixed", "to_fixed", "memmove", "memcpy", "memset",
                                            "udivsi", "sdivsi", "divsi", "modsi", "umodsi", "ashrsi", "ashlsi",
                                            "lshrsi", "eqsf", "nesf", "gtsf", "gesf", "ltsf", "lesf", "unordsf",
                                            "cmpsf", "extendsf", "truncdf", "adddf", "subdf", "muldf", "divdf",
                                            "sat_ticks", "bzero", "sqrtf", NULL };

    for (int k = 0; prefixes[k] != NULL; k++) {
        if (strncmp(name, prefixes[k], strlen(prefixes[k])) == 0) {
            return true;
        }
    }
    return false;
}

// SH-2 interrupts push SR, then PC: after the 11 registers saved here, PC is at 44(r15)
#define PCPROF_STUB(name, cpu)                                                                     \
    __asm__(".align 2\n\t.global " #name "\n" #name ":\n\t"                                       \
            "mov.l r0,@-r15\n\tmov.l r1,@-r15\n\tmov.l r2,@-r15\n\tmov.l r3,@-r15\n\t"             \
            "mov.l r4,@-r15\n\tmov.l r5,@-r15\n\tmov.l r6,@-r15\n\tmov.l r7,@-r15\n\t"             \
            "sts.l pr,@-r15\n\tsts.l mach,@-r15\n\tsts.l macl,@-r15\n\t"                           \
            "mov.l @(44,r15),r4\n\tmov #" #cpu ",r5\n\tmov.l @(8,r15),r6\n\tmov.l 1f,r0\n\tjsr @r0\n\tnop\n\t"           \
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
        const uint32_t *const t = _pc_table();
        const uint32_t n = t[0] == PCPROF_MAGIC ? (t[1] < PCPROF_MAXSYM ? t[1] : PCPROF_MAXSYM) : 0;
        const char *const names = (const char *) (t + 2 + n);

        for (uint32_t i = 0; i <= PCPROF_MAXSYM; i++) {
            _pc_leaf[i] = i < n && _pc_is_leaf(names + i * 24);
        }
        cpu_cache_purge();
        memset(SAT_UNCACHED(&_pc_hist[0][0]), 0, sizeof(_pc_hist));
        memset(SAT_UNCACHED(&_pc_own[0][0]), 0, sizeof(_pc_own));
        _pc_on = 1;
    }
}

// The hottest functions of both CPUs side by side: slave on the left, master on the right
static void _pc_report(void) {
    enum { ROWS = 36 };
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
    if (_pc_fine_range[1] > _pc_fine_range[0]) {
        const uint32_t *h = SAT_UNCACHED(&_pc_fine[0]);
        static uint16_t fine_top[48];
        uint32_t ftotal = 0;

        for (int i = 0; i < PCFINE_BINS; i++) {
            ftotal += h[i];
        }
        for (int k = 0; k < 48; k++) {
            uint32_t best = 0, at = 0;

            for (uint32_t i = 0; i < PCFINE_BINS; i++) {
                bool taken = false;

                for (int j = 0; j < k; j++) {
                    taken |= fine_top[j] == i;
                }
                if (!taken && h[i] > best) {
                    best = h[i];
                    at = i;
                }
            }
            fine_top[k] = at;
            if (best != 0) {
                // per mille of all the samples of the CPU running it (counted on both)
                BLOG("F %08lX %4lu %4lu\n", _pc_fine_range[0] + at * 16, best * 1000 / (total[0] + total[1]) * 2, best * 1000 / ftotal);
            }
        }
    }
    BLOG("pc en cartucho: maestro %lu/1000 esclavo %lu/1000\n", SAT_UNCACHED(&_pc_cart[0])[0] * 1000 / (total[0] + 1),
         SAT_UNCACHED(&_pc_cart[0])[1] * 1000 / (total[1] + 1));
    for (int c = 1; c >= 0; c--) {
        BLOG("pc %s %lu muestras\n", c ? "esclavo" : "maestro", total[c]);
        for (int r = 0; r < ROWS; r++) {
            const uint32_t i = top[c][r];
            const uint32_t count = SAT_UNCACHED(&_pc_hist[c][0])[i];

            BLOG(" %-24.24s %4lu\n", i < n ? names + i * 24 : "?", total[c] ? count * 1000 / total[c] : 0);
        }
    }
    // With helpers counted for their callers
    for (int c = 1; c >= 0; c--) {
        const uint32_t *h = SAT_UNCACHED(&_pc_own[c][0]);
        uint16_t best_i[ROWS];

        for (int k = 0; k < ROWS; k++) {
            uint32_t best = 0, at = PCPROF_MAXSYM;

            for (uint32_t i = 0; i <= PCPROF_MAXSYM; i++) {
                bool taken = false;

                for (int j = 0; j < k; j++) {
                    taken |= best_i[j] == i;
                }
                if (!taken && h[i] > best) {
                    best = h[i];
                    at = i;
                }
            }
            best_i[k] = at;
        }
        BLOG("pc+aux %s\n", c ? "esclavo" : "maestro");
        for (int r = 0; r < ROWS; r++) {
            const uint32_t i = best_i[r];

            BLOG(" %-24.24s %4lu\n", i < n ? names + i * 24 : "?", total[c] ? h[i] * 1000 / total[c] : 0);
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
    const uint16_t export_ticks = cpu_frt_count_get() - t0;
    _frame_ticks[SAT_TICKS_EXPORT] += export_ticks;
    _slave_last_ticks = export_ticks;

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
// ---- Save data: one file in the internal backup RAM, through the BIOS backup library (BUP) ----
// The BIOS copies the library into _bup_lib on init; its entry points are then in a table
// (layout as in Sega's SBL, sega_bup.h). Unattended builds (bench.sh) leave the backup RAM
// alone: they keep their profile log there.
typedef struct { uint16_t unit_id, partition; } _bup_config_t;
typedef struct {
    uint8_t filename[12];
    uint8_t comment[11];
    uint8_t language;
    uint32_t date;
    uint32_t datasize;
    uint16_t blocksize;
} _bup_dir_t;
typedef struct { uint32_t totalsize, totalblock, blocksize, freesize, freeblock, datanum; } _bup_stat_t;
#define BUP_LIB_ADDRESS (*(volatile uint32_t *) 0x06000358)
#define BUP_VECTOR(o) (*(volatile uint32_t *) (*(volatile uint32_t *) 0x06000354 + (o)))
#define BUP_INIT ((void (*)(volatile uint32_t *, uint32_t *, _bup_config_t *)) BUP_LIB_ADDRESS)
#define BUP_SELPART ((int32_t (*)(uint32_t, uint16_t)) BUP_VECTOR(4))
#define BUP_STAT ((int32_t (*)(uint32_t, uint32_t, _bup_stat_t *)) BUP_VECTOR(12))
#define BUP_WRITE ((int32_t (*)(uint32_t, _bup_dir_t *, volatile uint8_t *, uint8_t)) BUP_VECTOR(16))
#define BUP_READ ((int32_t (*)(uint32_t, uint8_t *, volatile uint8_t *)) BUP_VECTOR(20))
#define SAVE_NAME "SM64_SATURN" // 11 characters at most
#define SAVE_MAX 512            // the 4 Kbit EEPROM

static uint32_t _bup_lib[16384 / 4] SAT_LWRAM;
static uint32_t _bup_work[8192 / 4] SAT_LWRAM;
static _bup_config_t _bup_config[3];
static int _bup_state; // 0 not tried yet, 1 ready, -1 none

static bool _bup_ready(void) {
    if (_bup_state == 0) {
        _bup_stat_t stat;

        _bup_state = -1;
        if (sat_skip_menus) {
            return false;
        }
        BUP_INIT(_bup_lib, _bup_work, _bup_config);
        // Device 0, the internal memory: formatted, and room for the file (or the file itself)
        if (BUP_SELPART(0, 0) == 0 && BUP_STAT(0, SAVE_MAX, &stat) == 0) {
            _bup_state = 1;
        }
    }
    return _bup_state > 0;
}

int sat_save_read(void *buf, unsigned int size) {
    static uint8_t data[SAVE_MAX] __aligned(4);

    if (size > SAVE_MAX || !_bup_ready() || BUP_READ(0, (uint8_t *) SAVE_NAME, data) != 0) {
        return 0;
    }
    memcpy(buf, data, size);
    return 1;
}

void sat_save_write(const void *buf, unsigned int size) {
    static uint8_t data[SAVE_MAX] __aligned(4);
    _bup_dir_t dir;

    if (size > SAVE_MAX || !_bup_ready()) {
        return;
    }
    memset(&dir, 0, sizeof(dir));
    strcpy((char *) dir.filename, SAVE_NAME);
    strcpy((char *) dir.comment, "MARIO 64"); // 10 characters at most
    dir.language = 1;                       // English
    dir.datasize = size;
    memcpy(data, buf, size);
    BUP_WRITE(0, &dir, data, 0); // 0: overwrite the old file
}

#if SAT_BENCH_FRAME || SAT_INSTR
int sat_poly_peak, sat_gfx_peak; // bench: the most polygons in a frame; the most of a display list pool used, bytes
#endif
static void _draw(struct SatPolyList *polys) {
    const uint16_t t0 = cpu_frt_count_get();
    // The polygons are in the list the slave filled two frames ago as well
    cpu_cache_purge();
    sm64_nat_deferred(polys);
    // Done with the slave's chunks: it may empty the mesh arena now
    *SAT_UNCACHED(&gSatNatMasterBusy) = 0;
    sm64_tile_deferred(polys);
    const uint16_t tt = cpu_frt_count_get();
    sat_render_polys(polys);
    const uint16_t t1 = cpu_frt_count_get();
    sat_render_submit();
    _frame_ticks[SAT_TICKS_TILE] += (uint16_t) (tt - t0);
    _frame_ticks[SAT_TICKS_VDP1] += (uint16_t) (t1 - tt);
    _frame_ticks[SAT_TICKS_POLYS] += polys->count; // not ticks: the polygons, for the profile
#if SAT_BENCH_FRAME
    if (polys->count > sat_poly_peak) {
        sat_poly_peak = polys->count;
    }
#endif
    _frame_ticks[SAT_TICKS_SUBMIT] += (uint16_t) (cpu_frt_count_get() - t1);
}

// Load balance: the slave hands this share (out of 256) of its tile work to the master, and
// once that is all it can, a share of its native mesh work too (gSatNatShare).
// The master waiting for the slave means the slave keeps too much, not waiting too little.
#define BALANCE_WAIT 105 // ticks, ~0.5 ms
static void _balance(uint32_t wait) {
    const uint32_t share = gSatTileShare, nat = gSatNatShare;

    if (wait > BALANCE_WAIT) {
        if (share < 224) {
            gSatTileShare = share < 216 ? share + 8 : 224;
        } else {
            gSatNatShare = nat < 248 ? nat + 8 : 256;
        }
    } else if (nat > 0) {
        gSatNatShare = nat > 4 ? nat - 4 : 0;
    } else {
        gSatTileShare = share > 4 ? share - 4 : 0;
    }
}

void sat_present(const void *display_list) {
    const uint16_t t0 = cpu_frt_count_get();
    _slave_wait();
    const uint16_t wait = cpu_frt_count_get() - t0;
    _frame_ticks[SAT_TICKS_WAIT] += wait;
    _balance(wait); // the slave sees it: it purges its cache before each frame

    sm64_profile_frame();

    struct SatPolyList polys = *SAT_UNCACHED(&_slave_polys);
    // Until _draw() has drawn the chunks in polys, the slave must keep the mesh arena as it is
    *SAT_UNCACHED(&gSatNatMasterBusy) = polys.nat_job_count != 0;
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
    // After the intro, walk in a slow circle (on the tour Mario stands where he is put)
    if (SAT_AUTOPLAY && !SAT_TOUR && !_dialog_open && _frame > 1700) {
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
#if SAT_BENCH_FRAME
    {
        extern int sat_render_stats[12];

        BLOG("frame %lu nivel %i polys %i dibujados %i\n", _frame, _level, sat_render_stats[0],
             sat_render_stats[3]);
        BLOG("picos polys %i pool gfx %i bytes\n", sat_poly_peak, sat_gfx_peak);
        {
            extern uint32_t gSatDlStats[48][3];

            _slave_wait();
            for (int i = 0; i < 48; i++) {
                const uint32_t *e = SAT_UNCACHED(&gSatDlStats[i][0]);
                const uint32_t us = _ticks_to_us(e[2]);

                if (e[0] != 0 && us >= 300) {
                    BLOG("dl %08lX vtx %3lu %2lu.%01lu ms\n", e[0], e[1], us / 1000, (us % 1000) / 100);
                    if (SAT_DLDUMP && us >= 1500 && (e[0] >> 24) == 0x06) { // TEMP: what dynamic lists hold
                        const uint32_t *w = SAT_UNCACHED((const uint32_t *) e[0]);
                        for (int k = 0; k < 40; k++) {
                            BLOG(" %08lX %08lX\n", w[2 * k], w[2 * k + 1]);
                            if ((w[2 * k] >> 24) == 0xB8) break;
                        }
                    }
                }
            }
            {
                extern uint32_t gSatNatTri[16];
                const uint32_t *e = SAT_UNCACHED(&gSatNatTri[0]);
                BLOG("nativo/frame vtx %lu tri %lu recort %lu fuera %lu grandes %lu rapidos %lu\n", e[0], e[1], e[2], e[3], e[4], e[5]);
                BLOG("nativo/frame ticks cajas %lu (lentas %lu mallas) sprites %lu recort %lu grandes %lu total %lu\n", e[6], e[7], e[8], e[9], e[10], e[11]);
                BLOG("nativo/frame ticks vertices %lu triangulos %lu mallas %lu trozos %lu\n", e[12], e[13], e[14], e[15]);
                extern uint32_t gSatNatMasterStats[3];
                BLOG("nativo maestro: parte %u/256 trabajos %lu polys %lu generales %lu\n", gSatNatShare,
                     gSatNatMasterStats[0], gSatNatMasterStats[1], gSatNatMasterStats[2]);
            }
#if SAT_BHV_STATS
            {
                extern uint32_t gSatBhvStats[32][3];
                for (int i = 0; i < 32; i++) {
                    const uint32_t *e = SAT_UNCACHED(&gSatBhvStats[i][0]);
                    if (e[0] != 0 && _ticks_to_us(e[1]) / 300 >= 40) {
                        BLOG("bhv %08lX %4lu us/f %3lu upd/f\n", e[0], _ticks_to_us(e[1]) / 300, e[2] / 300);
                    }
                }
            }
#endif
            extern uint32_t gSatNatResets, gSatNatUsed;
            extern void sm64_nat_dump(uint32_t lo, uint32_t hi, void (*out)(uint32_t, uint32_t, int32_t, uint32_t));
            BLOG("arena %lu KB reinicios %lu\n", SAT_UNCACHED(&gSatNatUsed)[0] >> 10, SAT_UNCACHED(&gSatNatResets)[0]);
            cpu_cache_purge();
            sm64_nat_dump(0x02550000, 0x02560000, _nat_line);
            extern uint32_t gSatCapFails[32][3];
            for (int i = 0; i < 32; i++) {
                const uint32_t *e = SAT_UNCACHED(&gSatCapFails[i][0]);

                if (e[0] != 0) {
                    BLOG("cap %08lX motivo %lu vtx %lu tri %lu\n", e[0], e[1], e[2] & 0xFFFF, e[2] >> 16);
                }
            }
        }
        _blog_dump();
    }
#endif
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
#if SAT_BENCH_FRAME
#if SAT_BHV_STATS
    if (_frame == SAT_BENCH_FRAME - 300) {
        extern uint32_t gSatBhvStats[32][3];
        memset(gSatBhvStats, 0, sizeof(gSatBhvStats));
    }
#endif
    if (_frame % 30 == 0) {
        static char msg[64];

        snprintf(msg, sizeof(msg), "frame %lu nivel %i", _frame, level);
        _bram_progress(msg);
    }
#endif
    _dialog_open = dialog >= 0;
#if SAT_BENCH_FRAME
    if (level != _level) {
        BLOG("nivel %i en frame %lu (mario %i %i %i)\n", level, _frame, x, y, z);
        _blog_keep = _blog_len;
    }
#endif
    _level = level;
#if SAT_BENCH_FRAME && SAT_TOUR
    {
        static int point = -1;
        static uint32_t n, vb[4], work, worstWork, slave, worstSlave;

        if (gSatTourPoint != point) {
            if (point >= 0 && n > 0) {
                BLOG("tour %2i 2vb %2lu 3vb %2lu 4vb %2lu 5+ %2lu | maestro %2lu.%lu max %2lu.%lu | esclavo %2lu.%lu max %2lu.%lu\n",
                     point, vb[0], vb[1], vb[2], vb[3], work / n / 1000, work / n % 1000 / 100,
                     worstWork / 1000, worstWork % 1000 / 100, slave / n / 1000, slave / n % 1000 / 100,
                     worstSlave / 1000, worstSlave % 1000 / 100);
                if (SAT_TOUR == 1) {
                    _blog_keep = _blog_len;
                }
            }
            point = gSatTourPoint;
            n = work = worstWork = slave = worstSlave = 0;
            memset(vb, 0, sizeof(vb));
        } else if (point >= 0) {
            const uint32_t f = _frame_vblanks < 2 ? 0 : (_frame_vblanks > 5 ? 3 : _frame_vblanks - 2);

            vb[f]++;
            n++;
            work += us;
            worstWork = us > worstWork ? us : worstWork;
            const uint32_t sl = _ticks_to_us(*SAT_UNCACHED(&_slave_last_ticks));
            slave += sl;
            worstSlave = sl > worstSlave ? sl : worstSlave;
        }
    }
#endif

    _stall_vblanks = 0;

    if (_bench_last()) {
        // The slave has just started on this frame: let it finish, and show it
        _slave_wait();
        vdp1_sync_wait();
        struct SatPolyList polys = *SAT_UNCACHED(&_slave_polys);
        _draw(&polys);
#if SAT_BENCH_FRAME
        // What this frame draws, as one number: two builds that draw the same give the same
        // hash (the thumbnail cannot tell: which framebuffer it reads depends on the timing).
        // Only what the polygon's kind uses: the rest may be anything (texture addresses move
        // from build to build; an untextured polygon's texture fields are whatever was there).
        // And the same without the order: the sum of each polygon's own hash
        uint32_t h = 2166136261u, hset = 0;
#define HASH_BYTES(p, n) do { const uint8_t *b_ = (const uint8_t *) (p); for (uint32_t k_ = 0; k_ < (n); k_++) h = (h ^ b_[k_]) * 16777619u; } while (0)

        for (int i = 0; i < polys.count; i++) {
            const struct SatPoly *q = &polys.polys[i];
            const uint8_t kind = (uintptr_t) q->tex > 1 ? 2 : (uint8_t) (uintptr_t) q->tex;
            const uint32_t chain = h;

            h = 2166136261u;

            HASH_BYTES(&kind, 1);
            HASH_BYTES(q->xy, sizeof(q->xy));
            HASH_BYTES(&q->depth, sizeof(q->depth));
            if (kind != 2) {
                HASH_BYTES(&q->color, sizeof(q->color));
            } else {
                HASH_BYTES(q->shade, sizeof(q->shade));
                HASH_BYTES(&q->tw, 4); // tw, th
                HASH_BYTES(&q->tfmt, 1);
                HASH_BYTES(q->crop, (q->tfmt & SAT_TEX_CROP) ? 10 : 2);
                if (q->tfmt & SAT_TEX_TINT) {
                    HASH_BYTES(&q->tint, 1);
                }
            }
            hset += h;
            h = (chain ^ h) * 16777619u;
        }
#undef HASH_BYTES
        BLOG("hash polys %08lX (%i) conjunto %08lX\n", h, polys.count, hset);
#endif
    }

    if (!SAT_DEBUG_TEXT) {
        // One compact line so the scene stays visible
        if (_frame == 1) {
            dbgio_puts("\x1b[2J");
        }
        if (SAT_HUD) {
            dbgio_printf("\x1b[H f%-5lu %3lu.%01lums vb%-2lu t%-4i d%-4i", _frame, us / 1000, (us % 1000) / 100,
                         _frame_vblanks, stats[0], stats[3]);
        }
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
// A file of the CD's root into dest, at most max bytes; its size, or -1 if it is not there
static int32_t _load_file(const cdfs_filelist_t *filelist, const char *name, void *dest, uint32_t max) {
    for (uint32_t i = 0; i < filelist->entries_count; i++) {
        const cdfs_filelist_entry_t *const e = &filelist->entries[i];

        if (strcmp(e->name, name) != 0) {
            continue;
        }
        if (e->size > max) {
            _halt("un archivo del CD no cabe donde va");
        }
        dbgio_printf(" cargando %s (%lu KB)...\n", name, e->size / 1024);
        _text_flush();
        vdp2_sync();
        vdp2_sync_wait();
        if (cd_block_sectors_read(e->starting_fad, dest, e->size) != 0) {
            _halt("fallo al leer el CD");
        }
        return (int32_t) e->size;
    }
    return -1;
}

static cdfs_filelist_t _filelist; // the CD's root, read at boot

// During the game (a level's sounds, sat_audio.c): quietly, the frame waits for it
int sat_cd_load(const char *name, void *dest, unsigned int max) {
    for (uint32_t i = 0; i < _filelist.entries_count; i++) {
        const cdfs_filelist_entry_t *const e = &_filelist.entries[i];

        if (strcmp(e->name, name) == 0) {
            if (e->size > max || cd_block_sectors_read(e->starting_fad, dest, e->size) != 0) {
                return -1;
            }
            cpu_cache_purge();
            _stall_vblanks = 0;
            return (int) e->size;
        }
    }
    return -1;
}

// ---- Level banks (sm64sat.x .bank_*) ----
// Each level's own data is read from the CD into the cart as the level starts
// (level_main_menu_entry_2, sm64_menu.c), over the last level's: all banks share an address.
extern uint8_t __bank_castle_start[], __bank_castle_end[], __bank_castle_actors_end[];
extern uint8_t __bank_bob_start[], __bank_bob_end[], __bank_bob_actors_end[];
extern uint8_t __bank_wf_start[], __bank_wf_end[], __bank_wf_actors_end[];

static const struct {
    const char *file;
    uint8_t *start, *end, *actors_end;
} _banks[] = {
    { "BCASTLE.BIN", __bank_castle_start, __bank_castle_end, __bank_castle_actors_end },
    { "BBOB.BIN", __bank_bob_start, __bank_bob_end, __bank_bob_actors_end },
    { "BWF.BIN", __bank_wf_start, __bank_wf_end, __bank_wf_actors_end },
};
static int _bank_in = -1; // which one the cart holds (-1: none, or the title's overlay over it)

static int _bank_of(int level) {
    switch (level) {
        case 6:  // LEVEL_CASTLE
        case 16: // LEVEL_CASTLE_GROUNDS
            return 0;
        case 9: // LEVEL_BOB
            return 1;
        case 24: // LEVEL_WF
            return 2;
        default:
            return -1;
    }
}

void sat_level_bank(int level) {
    const int b = _bank_of(level);

    if (b < 0 || b == _bank_in) {
        return;
    }
    // The slave may still be drawing the last level's display lists
    _slave_wait();
    if (sat_cd_load(_banks[b].file, _banks[b].start, (unsigned int) (_banks[b].end - _banks[b].start)) < 0) {
        _halt("no se pudo leer el banco del nivel");
    }
    _bank_in = b;
    // The slave's last polygons may use the last level's textures: none drawn
    SAT_UNCACHED(&_slave_polys)->count = 0;
    SAT_UNCACHED(&_slave_polys)->deferred_count = 0;
    SAT_UNCACHED(&_slave_polys)->nat_job_count = 0;
    // Caches keyed by address now point at another level's data
    sm64_gfx_bank_changed(_banks[b].start, _banks[b].actors_end);
    sat_render_tex_flush();
    gSatNativeReset = 1;
    sat_music_resume();
}

// ---- The title screen's overlay (sm64_title.c, sm64sat.x .title) ----
extern uint8_t __title_start[], __title_end[];

void sat_title_enter(void) {
    if (sat_skip_menus) {
        return;
    }
    // The slave may still be drawing the last frame, native meshes and all
    _slave_wait();
    gSatNativeOff = 1;
    // Its chunks are in the cart RAM the overlay is about to take
    SAT_UNCACHED(&_slave_polys)->nat_job_count = 0;
    sat_sfx_forget();
    _bank_in = -1; // the overlay goes over the level banks
    if (sat_cd_load("TITLE.BIN", __title_start, (unsigned int) (__title_end - __title_start)) < 0) {
        _halt("no se pudo leer TITLE.BIN");
    }
    _title_in = true;
    sat_sfx_title();
    sat_music_resume();
}

void sat_title_leave(void) {
    if (!_title_in) {
        return;
    }
    _title_in = false;
    _slave_wait();
    gSatNativeReset = 1;
    gSatNativeOff = 0;
}

// Goddard's heap: the cart from the overlay's end to the cart's (sm64_title.c caps its size)
void *sat_title_heap(unsigned int size) {
    (void) size;
    return (void *) (((uintptr_t) __title_end + 15) & ~(uintptr_t) 15);
}

unsigned int sat_title_heap_room(void) {
    const void *heap = sat_title_heap(0);

    return 0x02800000u - (unsigned int) (uintptr_t) heap;
}

static void _load_cart_data(void) {
    cdfs_filelist_t *const filelist = &_filelist;

    dram_cart_init();
    if (dram_cart_id_get() != DRAM_CART_ID_4MIB) {
        _halt("se necesita el cartucho de RAM de 4 MB");
    }

    cdfs_config_default_set();
    cdfs_filelist_entry_t *const entries = cdfs_entries_alloc(FILELIST_ENTRY_COUNT);
    cdfs_filelist_init(filelist, entries, FILELIST_ENTRY_COUNT);
    cdfs_filelist_root_read(filelist);

    if (_load_file(filelist, "CART.BIN", __cart_start, (uint32_t) (__cart_end - __cart_start)) < 0) {
        _halt("no se encontro CART.BIN en el CD");
    }
    // Sound effects (sat_audio.c): the cold ones in their part of the cart; those kept in sound
    // RAM through LWRAM, which the game does not use yet
    if (!sat_skip_menus) {
        void *const store = (void *) SAT_SFX_CART_BASE;
        const int32_t pinned = _load_file(filelist, "SFXP.BIN", POOL_START,
                                          (uint32_t) ((uint8_t *) POOL_END - (uint8_t *) POOL_START));

        if ((uintptr_t) __cart_end > SAT_SFX_CART_BASE) {
            _halt("CART.BIN llega a la zona de los efectos de sonido");
        }
        // The pack for levels without one of their own (sat_sfx_level() reads the others)
        if (_load_file(filelist, "SFX_00.BIN", store, SAT_SFX_CART_MAX) >= 0 && pinned >= 0) {
            sat_sfx_init(POOL_START, (unsigned int) pinned, store);
        }
    }
    cpu_cache_purge();
}

// Watchdog: a frame that takes more than ~10 s is a hang; show where the game was.
#define STALL_VBLANKS 600

static void _vblank_out_handler(void *work __unused) {
    smpc_peripheral_intback_issue();
    _vblanks++;

    if (++_stall_vblanks == STALL_VBLANKS) {
#if SAT_BENCH_FRAME
        static char msg[96];

        snprintf(msg, sizeof(msg), "COLGADO en %s (frame %lu)", sat_crumb != NULL ? sat_crumb : "?", _frame);
        _bram_progress(msg);
#endif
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

// Simplified character models (saturn/lowpoly.py, a compromise for frame rate): their geo
// layouts, in the cart just read, point at the new display lists instead of the originals.
// LOWPOLY=0 builds keep the originals (to measure what they cost).
#ifndef SAT_LOWPOLY
#define SAT_LOWPOLY 1
#endif
static void _lowpoly_patch(void) {
    // Per actor group: the display lists replaced (original, new, ..., 0) and their geo layouts
    extern const void *const sat_lowpoly_group14[], *const sat_lowpoly_common0[];
    extern const uintptr_t *const sat_lowpoly_group14_geos[], *const sat_lowpoly_common0_geos[];
    static const void *const *const tables[] = { sat_lowpoly_group14, sat_lowpoly_common0 };
    static const uintptr_t *const *const geos[] = { sat_lowpoly_group14_geos, sat_lowpoly_common0_geos };

    if (!SAT_LOWPOLY) {
        return;
    }
    for (unsigned int k = 0; k < sizeof(tables) / sizeof(tables[0]); k++) {
        for (const uintptr_t *const *g = geos[k]; *g != NULL; g++) {
            uintptr_t *w = (uintptr_t *) *g;

            // To GEO_END (no layout of these is longer than 256 words)
            for (int i = 0; i < 256 && w[i] != 0x01000000; i++) {
                for (const void *const *t = tables[k]; *t != NULL; t += 2) {
                    if (w[i] == (uintptr_t) t[0]) {
                        w[i] = (uintptr_t) t[1];
                    }
                }
            }
        }
    }
}

int main(void) {
    dbgio_init();
    dbgio_dev_default_init(DBGIO_DEV_VDP2_ASYNC);
    dbgio_dev_font_load();

    cpu_frt_init(CPU_FRT_CLOCK_DIV_128);
    cpu_frt_count_set(0);

    _load_cart_data();
    _lowpoly_patch();
    // After the last read from the disc: from here on the drive plays music
    if (!sat_skip_menus) {
        sat_music_init();
    }
#if SAT_PCPROF
    // After the CD reads: with the sampling interrupt on, reading CART.BIN hung
    _pc_start(false);
#endif
    dbgio_puts("\x1b[2J");
#if SAT_BENCH_FRAME
    _mem_bench();
#endif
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
