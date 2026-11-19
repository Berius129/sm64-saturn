// Host test for saturn/src/sm64_mtx.c. mtxf_mul: the error against the exact (double) product
// must stay within that of SM64's own float version, measured in units of the largest element
// of each output block. guMtxF2L: must match libultra's bit for bit.
//   cc -O2 -o /tmp/mtxtest saturn/tests/mtx_test.c && /tmp/mtxtest
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/sm64_mtx.c"

// The decomp's mtxf_mul (src/engine/math_util.c), also the fallback for inf/NaN
static void ref_mtxf_mul(Mat4 dest, Mat4 a, Mat4 b) {
    Mat4 temp;
    int i, j;

    for (i = 0; i < 4; i++) {
        for (j = 0; j < 3; j++) {
            temp[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j] + (i == 3 ? b[3][j] : 0.0f);
        }
    }
    temp[0][3] = temp[1][3] = temp[2][3] = 0;
    temp[3][3] = 1;
    memcpy(dest, temp, sizeof(Mat4));
}

void __real_mtxf_mul(Mat4 dest, Mat4 a, Mat4 b) {
    ref_mtxf_mul(dest, a, b);
}

// libultra's guMtxF2L
static void ref_guMtxF2L(float mf[4][4], MtxL *m) {
    int r, c;
    s32 tmp1, tmp2;
    s32 *m1 = &m->m[0][0];
    s32 *m2 = &m->m[2][0];

    for (r = 0; r < 4; r++) {
        for (c = 0; c < 2; c++) {
            tmp1 = mf[r][2 * c] * 65536.0f;
            tmp2 = mf[r][2 * c + 1] * 65536.0f;
            *m1++ = (tmp1 & 0xffff0000) | ((tmp2 >> 0x10) & 0xffff);
            *m2++ = ((tmp1 << 0x10) & 0xffff0000) | (tmp2 & 0xffff);
        }
    }
}

static u32 rng_state = 12345;
static u32 rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

// Uniform in [-range, range], sometimes exactly 0 or tiny
static float rnd_val(float range) {
    switch (rnd() % 16) {
        case 0: return 0.0f;
        case 1: return (float) ((double) (s32) rnd() / 2147483648.0 * 1e-6);
        default: return (float) ((double) (s32) rnd() / 2147483648.0 * range);
    }
}

static void rnd_mtx(Mat4 m) {
    const float scale = (rnd() & 1) ? 1.0f : 8.0f;
    int i, j;

    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++) {
            m[i][j] = rnd_val(scale);
        }
        m[i][3] = 0;
        m[3][i] = rnd_val((rnd() & 1) ? 100.0f : 20000.0f);
    }
    m[3][3] = 1;
}

int main(void) {
    double worst_new = 0, worst_ref = 0;
    int n, i, j, f2l_bad = 0;

    for (n = 0; n < 200000; n++) {
        Mat4 a, b, got, ref;
        double exact[4][3], maxrot = 0, maxtr = 0;

        rnd_mtx(a);
        rnd_mtx(b);
        for (i = 0; i < 4; i++) {
            for (j = 0; j < 3; j++) {
                exact[i][j] = (double) a[i][0] * b[0][j] + (double) a[i][1] * b[1][j] + (double) a[i][2] * b[2][j]
                              + (i == 3 ? (double) b[3][j] : 0.0);
                if (i < 3 && fabs(exact[i][j]) > maxrot) maxrot = fabs(exact[i][j]);
                if (i == 3 && fabs(exact[i][j]) > maxtr) maxtr = fabs(exact[i][j]);
            }
        }
        // Aliasing: dest == a half of the time
        if (n & 1) {
            memcpy(got, a, sizeof(Mat4));
            sm64_mtxf_mul(got, got, b);
        } else {
            sm64_mtxf_mul(got, a, b);
        }
        ref_mtxf_mul(ref, a, b);
        for (i = 0; i < 4; i++) {
            const double unit = ldexp(i < 3 ? maxrot : maxtr, -24);
            if (unit == 0) continue;
            for (j = 0; j < 3; j++) {
                const double en = fabs(got[i][j] - exact[i][j]) / unit, er = fabs(ref[i][j] - exact[i][j]) / unit;
                if (en > worst_new) worst_new = en;
                if (er > worst_ref) worst_ref = er;
            }
            if (got[i][3] != (i == 3 ? 1.0f : 0.0f)) {
                printf("bad column 3\n");
                return 1;
            }
        }

        // guMtxF2L on values inside the 16.16 range (the conversion is undefined outside it in C)
        {
            float mf[4][4];
            MtxL m1, m2;

            for (i = 0; i < 16; i++) {
                ((float *) mf)[i] = rnd_val((rnd() & 1) ? 2.0f : 32000.0f);
            }
            sm64_guMtxF2L(mf, &m1);
            ref_guMtxF2L(mf, &m2);
            if (memcmp(&m1, &m2, sizeof(m1)) != 0) {
                f2l_bad++;
            }
        }
    }
    printf("mtxf_mul: worst error %.2f (float version %.2f), in 2^-24 of the block's largest element\n",
           worst_new, worst_ref);
    printf("guMtxF2L: %d mismatches\n", f2l_bad);
    return (worst_new <= worst_ref && f2l_bad == 0) ? 0 : 1;
}
