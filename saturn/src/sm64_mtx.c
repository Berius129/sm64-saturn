// Faster versions of the decomp's hottest float matrix routines. The SH-2 has no FPU and each
// soft-float operation costs ~70 cycles (sm64_softfloat.c), so these work on integers instead:
//
// - mtxf_mul: block floating point. Each 3x3 block and each translation row is turned into
//   fixed point relative to its largest element (30 bits), the products are summed exactly in
//   64 bits, and only the 12 results go back to float. The error is about 2^-29 of the largest
//   element of a block, against 2^-24 of each element for float.
// - guMtxF2L: float to 16.16 straight from the bits, the same result as (s32) (f * 65536.0f).
//
// They replace the originals through the profiler's --wrap wrappers (sm64_profile.c).
// No headers: like sm64_softfloat.c, saturn/tests/mtx_test.c builds this file on the host.
typedef __UINT32_TYPE__ u32;
typedef __INT32_TYPE__ s32;
typedef __UINT64_TYPE__ u64;
typedef __INT64_TYPE__ s64;
typedef float Mat4[4][4];
typedef struct {
    s32 m[4][4];
} MtxL; // libultra's Mtx

void __real_mtxf_mul(Mat4 dest, Mat4 a, Mat4 b);

typedef union {
    float f;
    u32 u;
} FBits;

static inline u32 f_bits(float f) {
    FBits b = { .f = f };
    return b.u;
}

static inline float f_from(u32 u) {
    FBits b = { .u = u };
    return b.f;
}

#define EXP(u) (((u) >> 23) & 0xFF)
#define MANT(u) (((u) & 0x7FFFFF) | 0x800000)
#define SIGN 0x80000000u

// 1 << n as a table: the SH-2 only shifts by 1, 2, 8 or 16 bits at a time
static const u32 sPow2[32] = {
    1u << 0,  1u << 1,  1u << 2,  1u << 3,  1u << 4,  1u << 5,  1u << 6,  1u << 7,
    1u << 8,  1u << 9,  1u << 10, 1u << 11, 1u << 12, 1u << 13, 1u << 14, 1u << 15,
    1u << 16, 1u << 17, 1u << 18, 1u << 19, 1u << 20, 1u << 21, 1u << 22, 1u << 23,
    1u << 24, 1u << 25, 1u << 26, 1u << 27, 1u << 28, 1u << 29, 1u << 30, 1u << 31,
};

// x >> d for d in 1..31, as the high word of one dmulu.l
static inline u32 shr(u32 x, s32 d) {
    return (u32) (((u64) x * sPow2[32 - d]) >> 32);
}

// Count leading zeros of a nonzero value
static inline s32 clz(u32 x) {
    s32 n = 0;
    if (!(x & 0xFFFF0000u)) { n += 16; x <<= 16; }
    if (!(x & 0xFF000000u)) { n += 8; x <<= 8; }
    if (!(x & 0xF0000000u)) { n += 4; x <<= 4; }
    if (!(x & 0xC0000000u)) { n += 2; x <<= 2; }
    if (!(x & 0x80000000u)) { n += 1; }
    return n;
}

// Float bits u as fixed point relative to a block whose largest biased exponent is emax:
// the result times 2^(emax - 127 - 29) is the value
static inline s32 to_block(u32 u, s32 emax) {
    const s32 d = emax - (s32) EXP(u);
    u32 q;

    if (EXP(u) == 0 || d > 29) {
        return 0; // zero, denormal, or below the block's precision
    }
    q = MANT(u) << 6;
    if (d != 0) {
        q = shr(q, d);
    }
    return (u & SIGN) ? -(s32) q : (s32) q;
}

// s * 2^k as a float, rounded to nearest
static float from_fixed64(s64 s, s32 k) {
    u32 sign = 0, hi, lo, top;
    u64 m;
    s32 lz, e;

    if (s == 0) {
        return 0.0f;
    }
    if (s < 0) {
        sign = SIGN;
        m = -(u64) s;
    } else {
        m = (u64) s;
    }
    hi = (u32) (m >> 32);
    lo = (u32) m;
    // top: the 32 bits from the leading 1 down; e: position of that leading 1 in m
    if (hi != 0) {
        lz = clz(hi);
        top = lz == 0 ? hi : (hi * sPow2[lz]) | shr(lo, 32 - lz);
        e = 63 - lz;
    } else {
        lz = clz(lo);
        top = lo * sPow2[lz];
        e = 31 - lz;
    }
    if (top >= 0xFFFFFF80u) {
        // Rounds up to the next power of two
        top = SIGN;
        e++;
    } else {
        top += 0x80;
    }
    e += k + 127;
    if (e <= 0) {
        return f_from(sign);
    }
    if (e >= 255) {
        return f_from(sign | 0x7F800000u);
    }
    return f_from(sign | ((u32) e << 23) | ((top >> 8) & 0x7FFFFF));
}

// Float bits to fixed point with `frac` fraction bits, rounded toward zero; FALSE if it does
// not fit 32 bits (or is NaN/inf)
static inline s32 fix_ok(u32 u, s32 frac, s32 *out) {
    const s32 e = (s32) EXP(u) - 150 + frac; // f * 2^frac = MANT * 2^(EXP - 150 + frac)
    u32 m;

    if (e < -23) {
        *out = 0;
        return 1;
    }
    if (e > 7) {
        return 0; // f * 2^frac >= 2^31
    }
    m = e >= 0 ? MANT(u) * sPow2[e] : shr(MANT(u), -e);
    *out = (u & SIGN) ? -(s32) m : (s32) m;
    return 1;
}

// Fixed point with `frac` fraction bits to float
static inline float fix_to_float(s32 v, s32 frac) {
    u32 sign = 0, u, top, e;
    s32 lz;

    if (v == 0) {
        return 0.0f;
    }
    if (v < 0) {
        sign = SIGN;
        u = -(u32) v;
    } else {
        u = (u32) v;
    }
    lz = clz(u);
    top = u * sPow2[lz]; // leading 1 at bit 31
    // 24 bits, rounded to nearest (ties away: a hair off IEEE, well below the fixed point's step)
    top = (top >> 8) + ((top >> 7) & 1);
    e = 127 + 31 - lz - frac - 1; // - 1: the leading 1 of top (bit 23, or 24 after a carry) adds it
    return f_from(sign | ((e << 23) + top));
}

// Compromise for frame rate: mtxf_mul in fixed point when every element fits (all of SM64's
// scene matrices): the 3x3 parts as 8.24, the translations as 16.16, a fraction of the block
// version's time. The error is about 2^-24 of the 3x3 elements and 2^-16 plus 2^-24 of the
// translations involved for the translation: far below what rendering or object placement can
// show. FALSE when an element is out of range (then the block version).
static void sm64_mtxf_mul_block(Mat4 dest, Mat4 a, Mat4 b);
static int mtxf_mul_fix(Mat4 dest, Mat4 a, Mat4 b) {
    const u32 *ua = (const u32 *) a, *ub = (const u32 *) b;
    s32 fa[4][3], fb[4][3], i, j;

    for (i = 0; i < 4; i++) {
        const s32 frac = i == 3 ? 16 : 24;

        for (j = 0; j < 3; j++) {
            if (!fix_ok(ua[i * 4 + j], frac, &fa[i][j]) || !fix_ok(ub[i * 4 + j], frac, &fb[i][j])) {
                return 0;
            }
        }
    }
    s32 r[4][3];

    // All of it before writing: dest may be a or b, and a result may not fit after all
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 3; j++) {
            const s64 sum = (s64) fa[i][0] * fb[0][j] + (s64) fa[i][1] * fb[1][j] + (s64) fa[i][2] * fb[2][j];
            // 8.24 * 8.24 or 16.16 * 8.24: 24 bits too many either way
            const s64 v = (sum >> 24) + (i == 3 ? fb[3][j] : 0);

            if (v != (s32) v) {
                return 0;
            }
            r[i][j] = (s32) v;
        }
    }
    for (i = 0; i < 4; i++) {
        const s32 frac = i == 3 ? 16 : 24;

        dest[i][0] = fix_to_float(r[i][0], frac);
        dest[i][1] = fix_to_float(r[i][1], frac);
        dest[i][2] = fix_to_float(r[i][2], frac);
        dest[i][3] = i == 3 ? 1.0f : 0.0f;
    }
    return 1;
}

// dest = a * b, the affine product SM64's mtxf_mul computes (rows 0-2: 3x3 part, row 3:
// translation). dest may be a or b.
void sm64_mtxf_mul(Mat4 dest, Mat4 a, Mat4 b) {
    if (mtxf_mul_fix(dest, a, b)) {
        return;
    }
    sm64_mtxf_mul_block(dest, a, b);
}

static void sm64_mtxf_mul_block(Mat4 dest, Mat4 a, Mat4 b) {
    const u32 *ua = (const u32 *) a, *ub = (const u32 *) b;
    s32 ra[3][3], rb[3][3], ta[3];
    float out[4][3], tb[3];
    s32 ea = 0, eb = 0, et = 0, i, j;

    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++) {
            const s32 x = EXP(ua[i * 4 + j]), y = EXP(ub[i * 4 + j]);
            if (x > ea) ea = x;
            if (y > eb) eb = y;
        }
        if ((s32) EXP(ua[12 + i]) > et) et = EXP(ua[12 + i]);
    }
    if (ea == 255 || eb == 255 || et == 255) {
        __real_mtxf_mul(dest, a, b); // infinity or NaN
        return;
    }
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++) {
            ra[i][j] = to_block(ua[i * 4 + j], ea);
            rb[i][j] = to_block(ub[i * 4 + j], eb);
        }
        ta[i] = to_block(ua[12 + i], et);
        tb[i] = b[3][i];
    }
    for (j = 0; j < 3; j++) {
        for (i = 0; i < 3; i++) {
            out[i][j] = from_fixed64((s64) ra[i][0] * rb[0][j] + (s64) ra[i][1] * rb[1][j]
                                         + (s64) ra[i][2] * rb[2][j],
                                     ea + eb - 254 - 58);
        }
        out[3][j] = from_fixed64((s64) ta[0] * rb[0][j] + (s64) ta[1] * rb[1][j] + (s64) ta[2] * rb[2][j],
                                 et + eb - 254 - 58)
                    + tb[j];
    }
    for (i = 0; i < 4; i++) {
        dest[i][0] = out[i][0];
        dest[i][1] = out[i][1];
        dest[i][2] = out[i][2];
        dest[i][3] = i == 3 ? 1.0f : 0.0f;
    }
}

// (s32) (f * 65536.0f) from the bits of f: truncated toward zero, saturated like __fixsfsi
static inline s32 to_fix16(u32 u) {
    const s32 e = (s32) EXP(u) - 134; // f * 65536 = MANT * 2^(EXP - 127 - 23 + 16)
    u32 m;

    if (e < -23) {
        return 0;
    }
    if (e > 7) {
        return (u & SIGN) ? (s32) SIGN : 0x7FFFFFFF;
    }
    m = MANT(u);
    m = e >= 0 ? m * sPow2[e] : shr(m, -e);
    return (u & SIGN) ? -(s32) m : (s32) m;
}

// Same layout as libultra's guMtxF2L: integer halves, then fraction halves
void sm64_guMtxF2L(float mf[4][4], MtxL *m) {
    const u32 *u = (const u32 *) mf;
    s32 *m1 = &m->m[0][0], *m2 = &m->m[2][0];
    s32 i;

    for (i = 0; i < 8; i++) {
        const s32 t1 = to_fix16(u[2 * i]), t2 = to_fix16(u[2 * i + 1]);

        m1[i] = (t1 & 0xFFFF0000) | ((u32) t2 >> 16);
        m2[i] = ((u32) t1 << 16) | (t2 & 0xFFFF);
    }
}

// ---- Goddard's matrix math (the title's Mario head, sm64_title.c) ----
// gd_mult_mat4f and gd_rotate_and_translate_vec3f took 60 of the head's 150 ms a frame in
// soft-float. Its matrices are affine (last column 0, 0, 0, 1): the product is SM64's, in fixed
// point above; anything else stays with Goddard's own (FALSE).
int sat_gd_mult_mat4f(const float a[4][4], const float b[4][4], float dst[4][4]) {
    const u32 *ua = (const u32 *) a, *ub = (const u32 *) b;

    if ((ua[3] | ua[7] | ua[11] | ub[3] | ub[7] | ub[11]) != 0 || ua[15] != 0x3F800000u || ub[15] != 0x3F800000u) {
        return 0;
    }
    sm64_mtxf_mul(dst, (float(*)[4]) a, (float(*)[4]) b);
    return 1;
}

// vec = vec * the 3x3 part + the translation: the matrix as 8.24 (and 16.16 for the
// translation), kept for the next vertex (the same matrix moves many in a row), the vector as
// 16.16. FALSE when something does not fit.
int sat_gd_rotate_translate(float vec[3], const float m[4][4]) {
    static u32 key[12];
    static const void *keyPtr;
    static s32 fm[3][3], ft[3], ok;
    const u32 *um = (const u32 *) m, *uv = (const u32 *) vec;
    s32 v[3], i, j;

    if (keyPtr != m || key[0] != um[0] || key[1] != um[1] || key[2] != um[2] || key[3] != um[4] || key[4] != um[5]
        || key[5] != um[6] || key[6] != um[8] || key[7] != um[9] || key[8] != um[10] || key[9] != um[12]
        || key[10] != um[13] || key[11] != um[14]) {
        keyPtr = m;
        ok = 1;
        for (i = 0; i < 3; i++) {
            for (j = 0; j < 3; j++) {
                key[i * 3 + j] = um[i * 4 + j];
                ok &= fix_ok(um[i * 4 + j], 24, &fm[i][j]);
            }
            key[9 + i] = um[12 + i];
            ok &= fix_ok(um[12 + i], 16, &ft[i]);
        }
    }
    if (!ok || !fix_ok(uv[0], 16, &v[0]) || !fix_ok(uv[1], 16, &v[1]) || !fix_ok(uv[2], 16, &v[2])) {
        return 0;
    }
    {
        s32 r[3];

        for (j = 0; j < 3; j++) {
            const s64 x = (((s64) v[0] * fm[0][j] + (s64) v[1] * fm[1][j] + (s64) v[2] * fm[2][j]) >> 24) + ft[j];

            if (x != (s32) x) {
                return 0;
            }
            r[j] = (s32) x;
        }
        vec[0] = fix_to_float(r[0], 16);
        vec[1] = fix_to_float(r[1], 16);
        vec[2] = fix_to_float(r[2], 16);
    }
    return 1;
}
