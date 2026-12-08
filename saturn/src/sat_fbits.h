// Floats read through their bits, in integers: on the SH-2 every float operation is a
// soft-float call
#ifndef SAT_FBITS_H
#define SAT_FBITS_H

#include <PR/ultratypes.h>

static const u32 sat_fbits_pow2[32] = {
    1u << 0,  1u << 1,  1u << 2,  1u << 3,  1u << 4,  1u << 5,  1u << 6,  1u << 7,
    1u << 8,  1u << 9,  1u << 10, 1u << 11, 1u << 12, 1u << 13, 1u << 14, 1u << 15,
    1u << 16, 1u << 17, 1u << 18, 1u << 19, 1u << 20, 1u << 21, 1u << 22, 1u << 23,
    1u << 24, 1u << 25, 1u << 26, 1u << 27, 1u << 28, 1u << 29, 1u << 30, 1u << 31,
};

// A float's bits; for floats >= 0 they order as the values do
static inline s32 fbits(f32 f) {
    union { f32 f; s32 i; } u;

    u.f = f;
    return u.i;
}

// Truncated as a (s32) cast; FALSE beyond +-2^23 (or not a number). Inline and without a
// variable shift (the SH-2 has none: GCC calls a helper): the mantissa times 2^(9 + exponent),
// high word, is one dmulu.l.
static inline __attribute__((always_inline)) s32 ftrunc(f32 f, s32 *out) {
    const u32 u = (u32) fbits(f), a = u & 0x7FFFFFFF;
    s32 v;

    if (a >= 0x4B000000) {
        return FALSE;
    }
    if (a < 0x3F800000) {
        v = 0;
    } else {
        const u32 m = (a & 0x7FFFFF) | 0x800000;

        v = (s32) (((u64) m * sat_fbits_pow2[(a >> 23) - 127 + 9]) >> 32);
    }
    *out = (s32) u < 0 ? -v : v;
    return TRUE;
}

#endif
