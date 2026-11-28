// Host test for saturn/src/sm64_softfloat.c: compares every routine with the host FPU on
// random operands. Cases whose exact result is denormal, infinite or NaN are skipped (the
// Saturn routines flush those on purpose).
//   cc -O2 -o /tmp/sftest saturn/tests/softfloat_test.c && /tmp/sftest
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SF_NAME(n) sf##n
#include "../src/sm64_softfloat.c"

static uint32_t rng_state = 12345;
static uint32_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

// Random normal float; mostly in SM64-like ranges, sometimes anywhere
static float rnd_float(void) {
    uint32_t u = rnd();
    uint32_t e;
    switch (u & 3) {
        case 0: e = 1 + rnd() % 254; break;        // any normal exponent
        default: e = 100 + rnd() % 50; break;     // ~1e-8 .. ~1e7
    }
    u = (u & 0x807FFFFF) | (e << 23);
    if ((rnd() & 31) == 0) u &= 0xFF800000;      // exact powers of two
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static uint32_t bits(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

static int normal_or_zero(float f) {
    return f == 0.0f || isnormal(f);
}

int main(void) {
    long fails = 0, checked = 0;
    const long N = 4000000;

    for (long i = 0; i < N; i++) {
        float a = rnd_float(), b = rnd_float();
        if ((rnd() & 15) == 0) b = a;                 // equal operands
        if ((rnd() & 15) == 0) b = -a;                // exact cancellation
        if ((rnd() & 63) == 0) a = 0.0f;

        float r;
#define CHECK(name, expr, got)                                                                     \
    r = (expr);                                                                                    \
    if (normal_or_zero(r)) {                                                                       \
        checked++;                                                                                 \
        float g_ = (got);                                                                          \
        if (bits(g_) != bits(r) && !(r == 0.0f && g_ == 0.0f)) {                                   \
            if (fails++ < 20)                                                                      \
                printf("%s(%a, %a): want %a got %a\n", name, a, b, r, g_);                         \
        }                                                                                          \
    }
        CHECK("mul", a * b, sf__mulsf3(a, b));
        CHECK("add", a + b, sf__addsf3(a, b));
        CHECK("sub", a - b, sf__subsf3(a, b));
        CHECK("div", a / b, sf__divsf3(a, b));
        if (a > 0) {
            CHECK("sqrt", sqrtf(a), sfsqrtf(a));
        }

        int want = (a < b) ? -1 : (a > b) ? 1 : 0;
        int lt = sf__ltsf2(a, b), gt = sf__gtsf2(a, b), le = sf__lesf2(a, b), ge = sf__gesf2(a, b);
        int eq = sf__eqsf2(a, b);
        checked++;
        if ((lt < 0) != (want < 0) || (gt > 0) != (want > 0) || (le <= 0) != (want <= 0)
            || (ge >= 0) != (want >= 0) || (eq == 0) != (want == 0)) {
            if (fails++ < 20) printf("cmp(%a, %a) wrong\n", a, b);
        }

        if (fabsf(a) < 2e9f) {
            checked++;
            if (sf__fixsfsi(a) != (int32_t) a) {
                if (fails++ < 20) printf("fixsfsi(%a): want %d got %d\n", a, (int32_t) a, sf__fixsfsi(a));
            }
        }
        int32_t iv = (int32_t) rnd() >> (rnd() % 31);
        checked++;
        if (bits(sf__floatsisf(iv)) != bits((float) iv)) {
            if (fails++ < 20) printf("floatsisf(%d) wrong\n", iv);
        }
        uint32_t uv = rnd() >> (rnd() % 31);
        checked++;
        if (bits(sf__floatunsisf(uv)) != bits((float) uv)) {
            if (fails++ < 20) printf("floatunsisf(%u) wrong\n", uv);
        }
    }
    printf("checked %ld, failures %ld\n", checked, fails);
    return fails != 0;
}
