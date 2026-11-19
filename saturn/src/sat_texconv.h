// N64 texels to VDP1 RGB1555 (MSB set; 0 = transparent), a row at a time, for sat_render.c's
// texture cache. Kept apart, with no Saturn headers, so that saturn/tests/texconv_test.c can
// check it on the host against the per-texel reference below.
#ifndef SAT_TEXCONV_H
#define SAT_TEXCONV_H

#include <stdint.h>

#include "sat_bridge.h"

static inline uint16_t texconv_rgb(uint32_t r5, uint32_t g5, uint32_t b5) {
    return 0x8000 | (b5 << 10) | (g5 << 5) | r5;
}

// Texel i of src: the reference, and how the lookup tables are filled
static uint16_t texconv_texel(const uint8_t *src, uint32_t fmt, uint32_t i) {
    switch (fmt) {
        case SAT_TEX_RGBA16: {
            const uint16_t p = (src[i * 2] << 8) | src[i * 2 + 1];
            return (p & 1) ? texconv_rgb(p >> 11, (p >> 6) & 31, (p >> 1) & 31) : 0;
        }
        case SAT_TEX_RGBA32: {
            const uint8_t *p = &src[i * 4];
            return p[3] >= 0x80 ? texconv_rgb(p[0] >> 3, p[1] >> 3, p[2] >> 3) : 0;
        }
        case SAT_TEX_IA16: {
            const uint8_t v = src[i * 2] >> 3;
            return src[i * 2 + 1] >= 0x80 ? texconv_rgb(v, v, v) : 0;
        }
        case SAT_TEX_IA8: {
            const uint8_t p = src[i];
            const uint8_t v = (p >> 4) * 2 + 1;
            return (p & 0x0F) >= 8 ? texconv_rgb(v, v, v) : 0;
        }
        case SAT_TEX_IA4: {
            const uint8_t p = (i & 1) ? (src[i >> 1] & 0x0F) : (src[i >> 1] >> 4);
            const uint8_t v = (p >> 1) * 4 + 3;
            return (p & 1) ? texconv_rgb(v, v, v) : 0;
        }
        case SAT_TEX_I8: {
            const uint8_t v = src[i] >> 3;
            return texconv_rgb(v, v, v);
        }
        case SAT_TEX_I4: {
            const uint8_t p = (i & 1) ? (src[i >> 1] & 0x0F) : (src[i >> 1] >> 4);
            return texconv_rgb(p * 2 + 1, p * 2 + 1, p * 2 + 1);
        }
        default:
            return 0;
    }
}

// The 8-bit formats by byte, the 4-bit ones by nibble
struct TexconvLuts {
    uint16_t i8[256], ia8[256], i4[16], ia4[16];
};

static void texconv_luts_init(struct TexconvLuts *l) {
    for (uint32_t k = 0; k < 256; k++) {
        const uint8_t b = k;

        l->i8[k] = texconv_texel(&b, SAT_TEX_I8, 0);
        l->ia8[k] = texconv_texel(&b, SAT_TEX_IA8, 0);
    }
    for (uint32_t k = 0; k < 16; k++) {
        const uint8_t b = k << 4;

        l->i4[k] = texconv_texel(&b, SAT_TEX_I4, 0);
        l->ia4[k] = texconv_texel(&b, SAT_TEX_IA4, 0);
    }
}

// The N64 data is big-endian, as the SH-2 is
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define TEXCONV_BE16(p) (*(const uint16_t *) (p))
#else
#define TEXCONV_BE16(p) ((uint16_t) (((const uint8_t *) (p))[0] << 8 | ((const uint8_t *) (p))[1]))
#endif

// n texels from texel index i on, with no wrap, into out
static void texconv_run(uint16_t *out, const struct TexconvLuts *l, const uint8_t *src, uint32_t fmt, uint32_t i,
                        uint32_t n) {
    uint32_t k;

    switch (fmt) {
        case SAT_TEX_RGBA16: {
            const uint8_t *s = src + i * 2;

            for (k = 0; k < n; k++, s += 2) {
                const uint32_t p = TEXCONV_BE16(s);

                // R 15-11, G 10-6, B 5-1, A 0 to B 14-10, G 9-5, R 4-0
                out[k] = (p & 1) ? 0x8000 | ((p << 9) & 0x7C00) | ((p >> 1) & 0x03E0) | (p >> 11) : 0;
            }
            break;
        }
        case SAT_TEX_RGBA32: {
            const uint8_t *s = src + i * 4;

            for (k = 0; k < n; k++, s += 4) {
                out[k] = s[3] >= 0x80 ? texconv_rgb(s[0] >> 3, s[1] >> 3, s[2] >> 3) : 0;
            }
            break;
        }
        case SAT_TEX_IA16: {
            const uint8_t *s = src + i * 2;

            for (k = 0; k < n; k++, s += 2) {
                const uint32_t v = s[0] >> 3;

                out[k] = s[1] >= 0x80 ? 0x8000 | (v << 10) | (v << 5) | v : 0;
            }
            break;
        }
        case SAT_TEX_IA8:
        case SAT_TEX_I8: {
            const uint16_t *const lut = fmt == SAT_TEX_I8 ? l->i8 : l->ia8;
            const uint8_t *s = src + i;

            for (k = 0; k < n; k++) {
                out[k] = lut[s[k]];
            }
            break;
        }
        case SAT_TEX_IA4:
        case SAT_TEX_I4: {
            const uint16_t *const lut = fmt == SAT_TEX_I4 ? l->i4 : l->ia4;
            const uint8_t *s = src + (i >> 1);

            k = 0;
            if ((i & 1) && n != 0) {
                out[k++] = lut[*s++ & 0x0F];
            }
            for (; k + 1 < n; k += 2, s++) {
                out[k] = lut[*s >> 4];
                out[k + 1] = lut[*s & 0x0F];
            }
            if (k < n) {
                out[k] = lut[*s >> 4];
            }
            break;
        }
        default:
            for (k = 0; k < n; k++) {
                out[k] = 0;
            }
            break;
    }
}

// n texels of the row that starts at texel index row, from column sx on, wrapping at fw
static void texconv_row(uint16_t *out, const struct TexconvLuts *l, const uint8_t *src, uint32_t fmt, uint32_t row,
                        uint32_t sx, uint32_t fw, uint32_t n) {
    while (n != 0) {
        const uint32_t run = fw - sx < n ? fw - sx : n;

        texconv_run(out, l, src, fmt, row + sx, run);
        out += run;
        n -= run;
        sx = 0;
    }
}

// ---- Cut-outs (SAT_TEX_CROP, see SatPoly.crop) ----
// Texel (x, y) is in when the triangle, grown by a texel so that neighbouring cut-outs overlap
// instead of leaving cracks, holds its center: E_k = A_k (2x + 1) + B_k (2y + 1) + C_k >= 0 for
// its three edges (in half texels, either winding). Each row's texels in form one span.
struct TexconvCrop {
    int32_t a[3], b[3], c[3];
};

static void texconv_crop_init(struct TexconvCrop *t, const uint8_t crop[10]) {
    const int32_t vx[3] = { crop[4] * 2, crop[6] * 2, crop[8] * 2 };
    const int32_t vy[3] = { crop[5] * 2, crop[7] * 2, crop[9] * 2 };
    const int32_t area = (vx[1] - vx[0]) * (vy[2] - vy[0]) - (vy[1] - vy[0]) * (vx[2] - vx[0]);

    for (int k = 0; k < 3; k++) {
        const int32_t px = vx[k], py = vy[k], qx = vx[k == 2 ? 0 : k + 1], qy = vy[k == 2 ? 0 : k + 1];
        const int32_t dx = qx - px, dy = qy - py;
        const int32_t adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
        // A texel (2 half texels) of margin, times the edge length (its larger coordinate)
        const int32_t margin = 2 * (adx > ady ? adx : ady);
        const int32_t s = area < 0 ? -1 : 1;

        t->a[k] = -dy * s;
        t->b[k] = dx * s;
        t->c[k] = (dy * px - dx * py) * s + margin;
    }
}

// Row y's texels in: lo .. hi, with lo > hi when none (both within 0 .. w - 1). Walks in from
// both ends: a few adds per texel left out, no divisions.
static void texconv_crop_span(const struct TexconvCrop *t, uint32_t y, uint32_t w, int32_t *lo, int32_t *hi) {
    const int32_t py = 2 * (int32_t) y + 1, last = (int32_t) w - 1;
    const int32_t s0 = 2 * t->a[0], s1 = 2 * t->a[1], s2 = 2 * t->a[2];
    // At x = 0
    const int32_t f0 = t->a[0] + t->b[0] * py + t->c[0];
    const int32_t f1 = t->a[1] + t->b[1] * py + t->c[1];
    const int32_t f2 = t->a[2] + t->b[2] * py + t->c[2];
    int32_t e0 = f0, e1 = f1, e2 = f2, x = 0;

    while ((e0 | e1 | e2) < 0) { // any of them negative
        if (x == last) {
            *lo = (int32_t) w;
            *hi = last;
            return;
        }
        e0 += s0;
        e1 += s1;
        e2 += s2;
        x++;
    }
    *lo = x;
    x = last;
    e0 = f0 + s0 * last;
    e1 = f1 + s1 * last;
    e2 = f2 + s2 * last;
    while ((e0 | e1 | e2) < 0) { // stops at lo at the latest
        e0 -= s0;
        e1 -= s1;
        e2 -= s2;
        x--;
    }
    *hi = x;
}

// SAT_TEX_TINT: n texels times an RGB 3-3-2 color, the transparent ones (0) kept
static void texconv_tint(uint16_t *buf, uint32_t n, uint8_t tint) {
    // Each channel to 0..32, so that a 5-bit channel times it >> 5 is the product
    const uint32_t tr = ((tint >> 5) * 32 + 3) / 7, tg = (((tint >> 2) & 7) * 32 + 3) / 7, tb = (tint & 3) * 32 / 3;

    for (uint32_t i = 0; i < n; i++) {
        const uint32_t c = buf[i];

        if (c != 0) {
            buf[i] = texconv_rgb(((c & 31) * tr) >> 5, (((c >> 5) & 31) * tg) >> 5, (((c >> 10) & 31) * tb) >> 5);
        }
    }
}

// Row y (0 .. th - 1) of p's texture as the VDP1 gets it: a cut-out, the texture repeated
// (crop[0..1]: its own size, see SatPoly.crop), or the texture itself. FALSE if p says no size.
static int texconv_poly_row(uint16_t *out, const struct TexconvLuts *l, const struct SatPoly *p,
                            const struct TexconvCrop *crop, uint32_t y) {
    const uint32_t fmt = p->tfmt & SAT_TEX_FMT, w = p->tw;
    const uint32_t fw = p->crop[0] * 8u, fh = p->crop[1];

    if (fw == 0 || fh == 0) {
        return 0;
    }
    if (p->tfmt & SAT_TEX_CROP) {
        const uint32_t ty = (p->crop[3] + y) % fh;
        int32_t lo, hi, x;

        texconv_crop_span(crop, y, w, &lo, &hi);
        if (lo > hi) {
            lo = (int32_t) w;
            hi = (int32_t) w - 1;
        }
        for (x = 0; x < lo; x++) {
            out[x] = 0;
        }
        if (lo <= hi) {
            texconv_row(out + lo, l, (const uint8_t *) p->tex, fmt, ty * fw, (p->crop[2] + lo) % fw, fw, hi - lo + 1);
        }
        for (x = hi + 1; x < (int32_t) w; x++) {
            out[x] = 0;
        }
    } else {
        texconv_row(out, l, (const uint8_t *) p->tex, fmt, (y % fh) * fw, 0, fw, w);
    }
    if (p->tfmt & SAT_TEX_TINT) {
        texconv_tint(out, w, p->tint);
    }
    return 1;
}

#endif
