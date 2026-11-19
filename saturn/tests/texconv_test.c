// Host test for saturn/src/sat_texconv.h: random textures, cut-outs, repeats and tints through
// texconv_poly_row(), compared texel by texel with the old per-texel conversion (kept here).
//   cc -O2 -I saturn/src -o /tmp/tctest saturn/tests/texconv_test.c && /tmp/tctest
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sat_texconv.h"

static uint32_t rng_state = 2463534242u;
static uint32_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

// ---- The old conversion (sat_render.c before the row converters), into a plain buffer ----
static void old_tint(uint16_t *dst, uint32_t n, uint8_t tint) {
    const uint32_t tr = ((tint >> 5) * 32 + 3) / 7, tg = (((tint >> 2) & 7) * 32 + 3) / 7, tb = (tint & 3) * 32 / 3;

    for (uint32_t i = 0; i < n; i++) {
        const uint16_t c = dst[i];

        if (c != 0) {
            dst[i] = texconv_rgb(((c & 31) * tr) >> 5, (((c >> 5) & 31) * tg) >> 5, (((c >> 10) & 31) * tb) >> 5);
        }
    }
}

static void old_convert_crop(uint16_t *dst, const struct SatPoly *p) {
    const uint8_t fmt = p->tfmt & SAT_TEX_FMT;
    const uint32_t fw = p->crop[0] * 8, fh = p->crop[1];
    const int32_t vx[3] = { p->crop[4] * 2, p->crop[6] * 2, p->crop[8] * 2 };
    const int32_t vy[3] = { p->crop[5] * 2, p->crop[7] * 2, p->crop[9] * 2 };
    const int32_t area = (vx[1] - vx[0]) * (vy[2] - vy[0]) - (vy[1] - vy[0]) * (vx[2] - vx[0]);
    int32_t ea[3], eb[3], ec[3];

    for (int k = 0; k < 3; k++) {
        const int32_t px = vx[k], py = vy[k], qx = vx[k == 2 ? 0 : k + 1], qy = vy[k == 2 ? 0 : k + 1];
        const int32_t dx = qx - px, dy = qy - py;
        const int32_t margin = 2 * ((dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy) ? (dx < 0 ? -dx : dx) : (dy < 0 ? -dy : dy));

        ea[k] = -dy;
        eb[k] = dx;
        ec[k] = dy * px - dx * py;
        if (area < 0) {
            ea[k] = -ea[k];
            eb[k] = -eb[k];
            ec[k] = -ec[k];
        }
        ec[k] += margin;
    }
    uint32_t ty = p->crop[3];
    for (uint32_t y = 0; y < p->th; y++, dst += p->tw) {
        const int32_t py = 2 * y + 1;
        int32_t e0 = ea[0] + eb[0] * py + ec[0], e1 = ea[1] + eb[1] * py + ec[1], e2 = ea[2] + eb[2] * py + ec[2];
        uint32_t sx = p->crop[2];

        for (uint32_t x = 0; x < p->tw; x++) {
            dst[x] = (e0 >= 0 && e1 >= 0 && e2 >= 0) ? texconv_texel(p->tex, fmt, ty * fw + sx) : 0;
            e0 += 2 * ea[0];
            e1 += 2 * ea[1];
            e2 += 2 * ea[2];
            if (++sx == fw) {
                sx = 0;
            }
        }
        if (++ty == fh) {
            ty = 0;
        }
    }
}

static void old_convert(uint16_t *dst, const struct SatPoly *p) {
    const uint32_t n = (uint32_t) p->tw * p->th;
    const uint32_t sw = p->crop[0] * 8u, sh = p->crop[1];

    if (p->tfmt & SAT_TEX_CROP) {
        old_convert_crop(dst, p);
    } else if (sw == p->tw && sh == p->th) {
        for (uint32_t i = 0; i < n; i++) {
            dst[i] = texconv_texel(p->tex, p->tfmt & SAT_TEX_FMT, i);
        }
    } else if (sw != 0 && sh != 0) {
        const uint8_t fmt = p->tfmt & SAT_TEX_FMT;

        for (uint32_t y = 0; y < p->th; y++) {
            uint16_t *row = dst + y * p->tw;

            if (y < sh) {
                for (uint32_t x = 0; x < sw; x++) {
                    row[x] = texconv_texel(p->tex, fmt, y * sw + x);
                }
            } else {
                for (uint32_t x = 0; x < sw; x++) {
                    row[x] = dst[(y - sh) * p->tw + x];
                }
            }
            for (uint32_t x = sw; x < p->tw; x++) {
                row[x] = row[x - sw];
            }
        }
    }
    if (p->tfmt & SAT_TEX_TINT) {
        old_tint(dst, n, p->tint);
    }
}

static const uint8_t kFormats[] = { SAT_TEX_RGBA16, SAT_TEX_RGBA32, SAT_TEX_IA4, SAT_TEX_IA8,
                                    SAT_TEX_IA16,   SAT_TEX_I4,     SAT_TEX_I8 };

int main(void) {
    static uint8_t tex[64 * 64 * 4];
    static uint16_t want[256 * 256], got[256 * 256];
    struct TexconvLuts luts;
    long cases = 0, texels = 0, fails = 0, crops = 0, crop_empty_rows = 0;

    texconv_luts_init(&luts);
    for (int it = 0; it < 200000; it++) {
        struct SatPoly p;
        const uint32_t fw = 8 * (1 + rnd() % 8), fh = 1 + rnd() % 64;
        const int kind = rnd() % 3; // cut-out, plain, repeated
        struct TexconvCrop crop;

        for (size_t k = 0; k < sizeof(tex); k++) {
            tex[k] = rnd();
        }
        memset(&p, 0, sizeof(p));
        p.tex = tex;
        p.tfmt = kFormats[rnd() % sizeof(kFormats)];
        if (rnd() % 4 == 0) {
            p.tfmt |= SAT_TEX_TINT;
            p.tint = rnd();
        }
        p.crop[0] = fw / 8;
        p.crop[1] = fh;
        if (kind == 0) {
            p.tfmt |= SAT_TEX_CROP;
            p.tw = 8 * (1 + rnd() % 8);
            p.th = 1 + rnd() % 64;
            p.crop[2] = rnd() % fw;
            p.crop[3] = rnd() % fh;
            for (int k = 0; k < 3; k++) {
                p.crop[4 + 2 * k] = rnd() % (p.tw + 1);
                p.crop[5 + 2 * k] = rnd() % (p.th + 1);
            }
            crops++;
        } else if (kind == 1) {
            p.tw = fw;
            p.th = fh;
        } else {
            p.tw = fw * (1 + rnd() % 3);
            p.th = fh * (1 + rnd() % 3);
            if (p.tw > 248) {
                p.tw = fw;
            }
        }
        old_convert(want, &p);
        texconv_crop_init(&crop, p.crop);
        for (uint32_t y = 0; y < p.th; y++) {
            if (!texconv_poly_row(&got[y * p.tw], &luts, &p, &crop, y)) {
                printf("sin tamano?\n");
                return 1;
            }
            if (p.tfmt & SAT_TEX_CROP) {
                int32_t lo, hi;

                texconv_crop_span(&crop, y, p.tw, &lo, &hi);
                crop_empty_rows += lo > hi;
            }
        }
        for (uint32_t k = 0; k < (uint32_t) p.tw * p.th; k++) {
            if (want[k] != got[k]) {
                if (fails < 10) {
                    printf("fallo: fmt %02X tw %u th %u fw %u fh %u texel %u (%u,%u): %04X en vez de %04X\n", p.tfmt,
                           p.tw, p.th, fw, fh, k, k % p.tw, k / p.tw, got[k], want[k]);
                }
                fails++;
                break;
            }
        }
        cases++;
        texels += (long) p.tw * p.th;
    }
    printf("%ld casos (%ld recortes, %ld filas vacias), %ld texels, %ld fallos\n", cases, crops, crop_empty_rows, texels,
           fails);
    return fails != 0;
}
