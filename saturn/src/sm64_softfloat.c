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
typedef __UINT16_TYPE__ uint16_t;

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

// Shifts by a variable amount: the SH-2 only shifts by 1, 2, 8 or 16 at a time, and GCC calls
// a library loop for anything else. A multiply by a power of two does it in a few cycles, and
// the low word of a right shift's product holds the bits shifted out (for rounding).
static const uint32_t sf_pow2[32] = {
    1u << 0,  1u << 1,  1u << 2,  1u << 3,  1u << 4,  1u << 5,  1u << 6,  1u << 7,
    1u << 8,  1u << 9,  1u << 10, 1u << 11, 1u << 12, 1u << 13, 1u << 14, 1u << 15,
    1u << 16, 1u << 17, 1u << 18, 1u << 19, 1u << 20, 1u << 21, 1u << 22, 1u << 23,
    1u << 24, 1u << 25, 1u << 26, 1u << 27, 1u << 28, 1u << 29, 1u << 30, 1u << 31,
};

// x << d, d in 0..31
static inline uint32_t sf_shl(uint32_t x, int d) {
    return x * sf_pow2[d];
}

// x >> d, d in 1..31; *lost: the bits shifted out, from bit 31 down
static inline uint32_t sf_shr(uint32_t x, int d, uint32_t *lost) {
    const uint64_t p = (uint64_t) x * sf_pow2[32 - d];

    *lost = (uint32_t) p;
    return (uint32_t) (p >> 32);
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
    const int32_t ea = (a << 1) >> 24, eb = (b << 1) >> 24;

    if (ea == 0 || eb == 0) {
        return sf_from(sign);
    }
    if (ea == 255 || eb == 255) {
        return sf_from(sign | INF);
    }
    // Significands with the leading 1 at bit 31: the product's is at bit 63 or 62
    const uint64_t p = (uint64_t) ((a << 8) | SIGN) * ((b << 8) | SIGN);
    uint32_t hi = (uint32_t) (p >> 32), lo = (uint32_t) p;
    int32_t e = ea + eb - 127;

    if ((int32_t) hi < 0) {
        e++;
    } else {
        hi = (hi << 1) | (lo >> 31);
        lo <<= 1;
    }
    // 24 bits on top, 8 guard bits, the rest folded into the lowest as a sticky bit; round to
    // nearest even, a carry out landing in the exponent (see __addsf3)
    hi |= lo != 0;
    hi = (hi >> 8) + ((((hi & 0xFF) + 0x7F + ((hi >> 8) & 1)) >> 8));
    if (e <= 0) {
        return sf_from(sign);
    }
    const uint32_t r = ((uint32_t) (e - 1) << 23) + hi;

    if (r >= INF) {
        return sf_from(sign | INF);
    }
    return sf_from(sign | r);
}

float SF_NAME(__addsf3)(float fa, float fb) {
    uint32_t a = sf_to(fa), b = sf_to(fb);
    uint32_t aa = a & ABS, ab = b & ABS;

    // Make |a| >= |b|
    if (aa < ab) {
        uint32_t t = a;
        a = b;
        b = t;
        t = aa;
        aa = ab;
        ab = t;
    }
    // Biased exponents: (x << 1) >> 24 is two shifts the SH-2 has (by 8 and 16)
    int32_t e = (aa << 1) >> 24;
    const int32_t eb = (ab << 1) >> 24;

    if (e == 255) {
        return sf_from(a);
    }
    if (eb == 0) {
        // b is zero (or denormal, flushed)
        return sf_from(e == 0 ? (a & b & SIGN) : a); // +0 unless both are -0
    }
    // Significands with the leading 1 at bit 30: 7 guard bits below the 24, and room for a carry
    uint32_t ma = ((aa << 8) | SIGN) >> 1;
    uint32_t mb = ((ab << 8) | SIGN) >> 1;
    const int32_t d = e - eb;

    if (d > 30) {
        mb = 1; // only the sticky bit survives
    } else if (d > 0) {
        uint32_t lost;

        mb = sf_shr(mb, d, &lost);
        mb |= lost != 0;
    }
    if ((int32_t) (a ^ b) < 0) {
        ma -= mb;
        if (ma == 0) {
            return sf_from(0);
        }
        // Leading 1 back to bit 30 (one step unless they nearly cancel)
        while (!(ma & 0x40000000u)) {
            ma <<= 1;
            e--;
        }
    } else {
        ma += mb;
        if ((int32_t) ma < 0) { // carried into bit 31
            ma = (ma >> 1) | (ma & 1);
            e++;
        }
    }
    // Round to nearest even on the 7 guard bits; a carry out of the 24 bits lands in the
    // exponent below, which is then right
    ma = (ma + 0x3F + ((ma >> 7) & 1)) >> 7;
    if (e <= 0) {
        return sf_from(a & SIGN); // flush to zero
    }
    // The leading 1 (bit 23) adds one to e - 1 in the exponent field
    const uint32_t r = ((uint32_t) (e - 1) << 23) + ma;

    if (r >= INF) {
        return sf_from((a & SIGN) | INF);
    }
    return sf_from((a & SIGN) | r);
}

float SF_NAME(__subsf3)(float fa, float fb) {
    return SF_NAME(__addsf3)(fa, sf_from(sf_to(fb) ^ SIGN));
}

// (hi:lo) / d, 64 / 32 signed, the quotient known to fit: the SH-2's on-chip divider (DIVU,
// 39 cycles) on the Saturn, plain C on the host test. *rem gets the remainder.
static inline uint32_t sf_div64(uint32_t hi, uint32_t lo, uint32_t d, uint32_t *rem) {
#ifdef __SH2__
    volatile int32_t *const divu = (volatile int32_t *) 0xFFFFFF00;
    uint32_t q;

    divu[0] = (int32_t) d;            // DVSR
    divu[4] = (int32_t) hi;           // DVDNTH
    divu[5] = (int32_t) lo;           // DVDNTL: starts the division
    q = (uint32_t) divu[5];
    *rem = (uint32_t) divu[4];
    return q;
#else
    const uint64_t n = ((uint64_t) hi << 32) | lo;

    *rem = (uint32_t) (n % d);
    return (uint32_t) (n / d);
#endif
}

float SF_NAME(__divsf3)(float fa, float fb) {
    const uint32_t a = sf_to(fa), b = sf_to(fb);
    const uint32_t sign = (a ^ b) & SIGN;
    const int32_t ea = (a >> 23) & 0xFF, eb = (b >> 23) & 0xFF;

    if (ea == 255 || eb == 0) {
        return sf_from(sign | INF); // inf / x, x / 0
    }
    if (ea == 0 || eb == 255) {
        return sf_from(sign); // 0 / x, x / inf
    }
    const uint32_t ma = (a & 0x7FFFFF) | 0x800000, mb = (b & 0x7FFFFF) | 0x800000;
    uint32_t r;
    // ma / mb is in (1/2, 2): the quotient of ma << 30 is in (2^29, 2^31)
    const uint32_t q = sf_div64(ma >> 2, ma << 30, mb, &r);
    int32_t e;
    uint32_t m, rest, half;

    if (q & 0x40000000u) {
        m = q >> 7;
        rest = q & 0x7F;
        half = 0x40;
        e = ea - eb + 127;
    } else {
        m = q >> 6;
        rest = q & 0x3F;
        half = 0x20;
        e = ea - eb + 126;
    }
    // A nonzero remainder is a sticky bit below rest
    if (rest > half || (rest == half && (r != 0 || (m & 1)))) {
        if (++m == 0x1000000) {
            m >>= 1;
            e++;
        }
    }
    return sf_from(sf_pack(sign, e, m));
}

// Correctly rounded square root (the N64 has an FPU instruction for it). The significand's
// root by Newton's method from a table seed, with the hardware divider (two divisions), then
// set exact by checking its square: the same result as the bit-by-bit method, faster.
// sf_sqrt_seed[t] = sqrt(t) * 4096 for t in 64..255
static const uint16_t sf_sqrt_seed[192] = {
    32768, 33023, 33276, 33527, 33776, 34024, 34270, 34514, 34756, 34996, 35235, 35472,
    35708, 35942, 36175, 36406, 36636, 36864, 37091, 37316, 37540, 37763, 37985, 38205,
    38424, 38642, 38858, 39073, 39287, 39500, 39712, 39923, 40132, 40341, 40548, 40755,
    40960, 41164, 41368, 41570, 41771, 41972, 42171, 42369, 42567, 42763, 42959, 43154,
    43348, 43541, 43733, 43925, 44115, 44305, 44494, 44682, 44869, 45056, 45242, 45427,
    45611, 45795, 45977, 46160, 46341, 46522, 46702, 46881, 47059, 47237, 47415, 47591,
    47767, 47942, 48117, 48291, 48465, 48637, 48809, 48981, 49152, 49322, 49492, 49661,
    49830, 49998, 50166, 50332, 50499, 50665, 50830, 50995, 51159, 51323, 51486, 51649,
    51811, 51972, 52134, 52294, 52454, 52614, 52773, 52932, 53090, 53248, 53405, 53562,
    53719, 53874, 54030, 54185, 54340, 54494, 54647, 54801, 54954, 55106, 55258, 55410,
    55561, 55712, 55862, 56012, 56162, 56311, 56459, 56608, 56756, 56903, 57051, 57198,
    57344, 57490, 57636, 57781, 57926, 58071, 58215, 58359, 58503, 58646, 58789, 58931,
    59073, 59215, 59357, 59498, 59639, 59779, 59919, 60059, 60199, 60338, 60477, 60615,
    60753, 60891, 61029, 61166, 61303, 61440, 61576, 61712, 61848, 61984, 62119, 62254,
    62388, 62523, 62657, 62790, 62924, 63057, 63190, 63323, 63455, 63587, 63719, 63850,
    63982, 64113, 64243, 64374, 64504, 64634, 64763, 64893, 65022, 65151, 65279, 65408,
};

float SF_NAME(sqrtf)(float f) {
    const uint32_t x = sf_to(f);
    int32_t e = (int32_t) ((x >> 23) & 0xFF);

    if (e == 0 || (x & SIGN)) {
        return sf_from(0); // zero, denormal or negative
    }
    if (e == 255) {
        return f;
    }
    e -= 127;
    uint64_t n = (uint64_t) ((x & 0x7FFFFF) | 0x800000) << 23;

    if (e & 1) {
        n <<= 1;
        e--;
    }
    // n in [2^46, 2^48): its root in [2^23, 2^24). Seed from the top 8 bits (~7 bits right),
    // two Newton steps (~28 bits), then exact.
    const uint32_t nh = (uint32_t) (n >> 32), nl = (uint32_t) n;
    uint32_t r = (uint32_t) sf_sqrt_seed[(nh >> 8) - 64] << 8, rem;

    r = (r + sf_div64(nh, nl, r, &rem)) >> 1;
    r = (r + sf_div64(nh, nl, r, &rem)) >> 1;
    {
        uint64_t sq = (uint64_t) r * r;

        while (sq > n) {
            sq -= 2 * (uint64_t) r - 1;
            r--;
        }
        while (sq + 2 * (uint64_t) r + 1 <= n) {
            sq += 2 * (uint64_t) r + 1;
            r++;
        }
        n -= sq; // the remainder
    }
    uint32_t m = r;
    e = e / 2 + 127;
    // Never exactly halfway: round up when n > (root + 1/2)^2
    if (n > r) {
        if (++m == 0x1000000) {
            m >>= 1;
            e++;
        }
    }
    return sf_from(((uint32_t) e << 23) | (m & 0x7FFFFF));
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
    if (e >= 23) {
        m = sf_shl(m, e - 23);
    } else {
        uint32_t lost;

        m = sf_shr(m, 23 - e, &lost);
    }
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
    if (e >= 23) {
        return sf_shl(m, e - 23);
    }
    {
        uint32_t lost;

        return sf_shr(m, 23 - e, &lost);
    }
}

static inline float sf_from_u32(uint32_t sign, uint32_t u) {
    if (u == 0) {
        return sf_from(sign);
    }
    const int lz = sf_clz(u);
    int32_t e = 127 + 31 - lz;
    uint32_t m;

    if (lz >= 8) {
        m = sf_shl(u, lz - 8);
    } else {
        uint32_t lost; // the bits shifted out, from bit 31 down: half is bit 31 alone
        m = sf_shr(u, 8 - lz, &lost);
        if (lost > 0x80000000u || (lost == 0x80000000u && (m & 1))) {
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
