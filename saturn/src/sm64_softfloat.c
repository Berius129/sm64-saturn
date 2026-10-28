// Fast single-precision soft-float for the SH-2 (no FPU). Replaces libgcc's generic fp-bit
// routines, which unpack every operand into a struct and are several times slower. Built on
// the decomp side (build_objs.sh, no LTO) so the linker picks these over libgcc.
//
// Results are IEEE-754 round-to-nearest-even for normal numbers. Simplifications: denormal
// inputs and results flush to zero, and NaN/infinity are not propagated faithfully. SM64 never
// relies on either. saturn/tests/softfloat_test.c checks this file against the host FPU.
// No headers: the decomp side builds with -nostdinc
typedef __UINT32_TYPE__ uint32_t;
typedef __INT32_TYPE__ int32_t;
typedef __UINT64_TYPE__ uint64_t;

#ifndef SF_NAME
#define SF_NAME(n) n
#endif

typedef union {
    float f;
    uint32_t u;
} sf_bits;

#define SIGN 0x80000000u
#define ABS 0x7FFFFFFFu
#define INF 0x7F800000u

static inline float sf_from(uint32_t u) {
    sf_bits r = { .u = u };
    return r.f;
}

static inline uint32_t sf_to(float f) {
    sf_bits r = { .f = f };
    return r.u;
}

// Count leading zeros of a nonzero value
static inline int sf_clz(uint32_t x) {
    int n = 0;
    if (!(x & 0xFFFF0000u)) { n += 16; x <<= 16; }
    if (!(x & 0xFF000000u)) { n += 8; x <<= 8; }
    if (!(x & 0xF0000000u)) { n += 4; x <<= 4; }
    if (!(x & 0xC0000000u)) { n += 2; x <<= 2; }
    if (!(x & 0x80000000u)) { n += 1; }
    return n;
}

// Final step: m is a 24-bit significand (leading 1 at bit 23), e the biased exponent
static inline uint32_t sf_pack(uint32_t sign, int32_t e, uint32_t m) {
    if (e >= 255) {
        return sign | INF;
    }
    if (e <= 0) {
        return sign; // flush to zero
    }
    return sign | ((uint32_t) e << 23) | (m & 0x7FFFFF);
}

float SF_NAME(__mulsf3)(float fa, float fb) {
    const uint32_t a = sf_to(fa), b = sf_to(fb);
    const uint32_t sign = (a ^ b) & SIGN;
    const int32_t ea = (a >> 23) & 0xFF, eb = (b >> 23) & 0xFF;

    if (ea == 0 || eb == 0) {
        return sf_from(sign);
    }
    if (ea == 255 || eb == 255) {
        return sf_from(sign | INF);
    }

    // 24 x 24 -> 48-bit product, in [2^46, 2^48)
    const uint64_t p = (uint64_t) ((a & 0x7FFFFF) | 0x800000) * ((b & 0x7FFFFF) | 0x800000);
    const uint32_t hi = (uint32_t) (p >> 32), lo = (uint32_t) p;
    int32_t e = ea + eb - 127;
    uint32_t m, rest, half;

    if (hi & 0x8000) { // bit 47
        m = (hi << 8) | (lo >> 24);
        rest = lo & 0xFFFFFF;
        half = 0x800000;
        e++;
    } else {
        m = (hi << 9) | (lo >> 23);
        rest = lo & 0x7FFFFF;
        half = 0x400000;
    }
    if (rest > half || (rest == half && (m & 1))) {
        if (++m == 0x1000000) {
            m >>= 1;
            e++;
        }
    }
    return sf_from(sf_pack(sign, e, m));
}

float SF_NAME(__addsf3)(float fa, float fb) {
    uint32_t a = sf_to(fa), b = sf_to(fb);

    // Make |a| >= |b|
    if ((a & ABS) < (b & ABS)) {
        const uint32_t t = a;
        a = b;
        b = t;
    }
    const int32_t ea = (a >> 23) & 0xFF, eb = (b >> 23) & 0xFF;

    if (ea == 255) {
        return sf_from(a);
    }
    if (eb == 0) {
        // b is zero (or denormal, flushed)
        if (ea == 0) {
            return sf_from(a & b & SIGN); // +0 unless both are -0
        }
        return sf_from(a);
    }

    // Significands with 3 extra low bits (guard, round, sticky)
    uint32_t ma = ((a & 0x7FFFFF) | 0x800000) << 3;
    uint32_t mb = ((b & 0x7FFFFF) | 0x800000) << 3;
    const int32_t d = ea - eb;
    int32_t e = ea;

    if (d > 26) {
        mb = 1; // only the sticky bit survives
    } else if (d > 0) {
        const uint32_t sticky = (mb & ((1u << d) - 1)) != 0;
        mb = (mb >> d) | sticky;
    }

    uint32_t m;
    if ((a ^ b) & SIGN) {
        m = ma - mb;
        if (m == 0) {
            return sf_from(0);
        }
        const int shift = sf_clz(m) - 5; // leading 1 back to bit 26
        m <<= shift;
        e -= shift;
    } else {
        m = ma + mb;
        if (m & (1u << 27)) {
            m = (m >> 1) | (m & 1);
            e++;
        }
    }

    const uint32_t g = m & 7;
    m >>= 3;
    if (g > 4 || (g == 4 && (m & 1))) {
        if (++m == 0x1000000) {
            m >>= 1;
            e++;
        }
    }
    return sf_from(sf_pack(a & SIGN, e, m));
}

float SF_NAME(__subsf3)(float fa, float fb) {
    return SF_NAME(__addsf3)(fa, sf_from(sf_to(fb) ^ SIGN));
}

// ---- Comparisons (libgcc conventions; NaN compares unordered) ----

static inline int sf_isnan(uint32_t x) {
    return (x & ABS) > INF;
}

// -1, 0, 1; +0 == -0
static inline int sf_cmp(uint32_t a, uint32_t b) {
    if (((a | b) & ABS) == 0) {
        return 0;
    }
    const int32_t ia = (a & SIGN) ? -(int32_t) (a & ABS) : (int32_t) a;
    const int32_t ib = (b & SIGN) ? -(int32_t) (b & ABS) : (int32_t) b;
    return ia < ib ? -1 : (ia > ib);
}

int SF_NAME(__eqsf2)(float a, float b) {
    const uint32_t x = sf_to(a), y = sf_to(b);
    return (sf_isnan(x) || sf_isnan(y)) ? 1 : sf_cmp(x, y);
}

int SF_NAME(__nesf2)(float a, float b) {
    return SF_NAME(__eqsf2)(a, b);
}

int SF_NAME(__ltsf2)(float a, float b) {
    const uint32_t x = sf_to(a), y = sf_to(b);
    return (sf_isnan(x) || sf_isnan(y)) ? 1 : sf_cmp(x, y);
}

int SF_NAME(__lesf2)(float a, float b) {
    const uint32_t x = sf_to(a), y = sf_to(b);
    return (sf_isnan(x) || sf_isnan(y)) ? 1 : sf_cmp(x, y);
}

int SF_NAME(__gtsf2)(float a, float b) {
    const uint32_t x = sf_to(a), y = sf_to(b);
    return (sf_isnan(x) || sf_isnan(y)) ? -1 : sf_cmp(x, y);
}

int SF_NAME(__gesf2)(float a, float b) {
    const uint32_t x = sf_to(a), y = sf_to(b);
    return (sf_isnan(x) || sf_isnan(y)) ? -1 : sf_cmp(x, y);
}

int SF_NAME(__unordsf2)(float a, float b) {
    return sf_isnan(sf_to(a)) || sf_isnan(sf_to(b));
}

// ---- Conversions ----

int32_t SF_NAME(__fixsfsi)(float f) {
    const uint32_t x = sf_to(f);
    const int32_t e = (int32_t) ((x >> 23) & 0xFF) - 127;
    uint32_t m;

    if (e < 0) {
        return 0;
    }
    if (e > 30) {
        return (x & SIGN) ? (int32_t) 0x80000000 : 0x7FFFFFFF;
    }
    m = (x & 0x7FFFFF) | 0x800000;
    m = e >= 23 ? m << (e - 23) : m >> (23 - e);
    return (x & SIGN) ? -(int32_t) m : (int32_t) m;
}

uint32_t SF_NAME(__fixunssfsi)(float f) {
    const uint32_t x = sf_to(f);
    const int32_t e = (int32_t) ((x >> 23) & 0xFF) - 127;
    uint32_t m;

    if ((x & SIGN) || e < 0) {
        return 0;
    }
    if (e > 31) {
        return 0xFFFFFFFF;
    }
    m = (x & 0x7FFFFF) | 0x800000;
    return e >= 23 ? m << (e - 23) : m >> (23 - e);
}

static inline float sf_from_u32(uint32_t sign, uint32_t u) {
    if (u == 0) {
        return sf_from(sign);
    }
    const int lz = sf_clz(u);
    int32_t e = 127 + 31 - lz;
    uint32_t m;

    if (lz >= 8) {
        m = u << (lz - 8);
    } else {
        const int sh = 8 - lz;
        const uint32_t rest = u & ((1u << sh) - 1), half = 1u << (sh - 1);
        m = u >> sh;
        if (rest > half || (rest == half && (m & 1))) {
            if (++m == 0x1000000) {
                m >>= 1;
                e++;
            }
        }
    }
    return sf_from(sign | ((uint32_t) e << 23) | (m & 0x7FFFFF));
}

float SF_NAME(__floatsisf)(int32_t i) {
    return i < 0 ? sf_from_u32(SIGN, -(uint32_t) i) : sf_from_u32(0, (uint32_t) i);
}

float SF_NAME(__floatunsisf)(uint32_t u) {
    return sf_from_u32(0, u);
}
