/*
 * FAAC - Freeware Advanced Audio Coder
 * Copyright (C) 2026 Nils Schimmelmann
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 */

/* The SSE2 quantizer is a drop-in for the scalar one: for every input the library can
 * dispatch it on, both must return the same indices and the same maximum. The inputs sit
 * on and either side of each rounding boundary, where a different operation order shows.
 * Exact equality needs SSE-precision arithmetic in the scalar path, so builds that
 * evaluate floats wider (x87) leave it out. */
#include <float.h>
#include <stdio.h>
#include "quantize.c"
#include "../../tests/ftest.h"

/* Matching a band brings its decoded energy no further from the source's, keeps every
 * sign, leaves the lines between two windows alone and reports a maximum that covers the
 * band. Near an attack no line goes up. */
static void check_match(void)
{
    enum { WIDTH = 16, WINDOWS = 3, STRIDE = WIDTH + 4, LINES = WINDOWS * STRIDE, UNTOUCHED = 99 };
    static const int types[] = { ONLY_LONG_WINDOW, LONG_SHORT_WINDOW, ONLY_SHORT_WINDOW, SHORT_LONG_WINDOW };
    static float xr[WINDOWS * BLOCK_LEN_SHORT];
    static CoderInfo ci;
    uint32_t rng = 0x7654321u;
    int raised[4] = { 0 };

    for (int rep = 0; rep < 4000; rep++) {
        float peak = 0.2f + (float)(rep % 32) * 0.5f, energy = 0.0f, before = 0.0f, after = 0.0f;
        int xi[LINES], was[LINES], maxq = 0;
        ci.block_type = types[rep / 32 % 4];
        for (int i = 0; i < LINES; i++) {
            uint32_t r = ft_rand(&rng);
            float x = (float)(r & 0xFFFF) / 65536.0f * peak;
            int q = (int)(powf(x, 0.75f) + MAGIC_NUMBER);
            if (i % STRIDE >= WIDTH) {
                was[i] = xi[i] = UNTOUCHED;
                continue;
            }
            if (r >> 31) x = -x;
            xr[i / STRIDE * BLOCK_LEN_SHORT + i % STRIDE] = x;
            was[i] = xi[i] = x < 0.0f ? -q : q;
            if (q > maxq) maxq = q;
            energy += x * x;
            before += powf((float)q, 8.0f / 3.0f);
        }
        if (maxq > MATCH_MAX_Q) continue;
        maxq = match_band_energy(&ci, xr, xi, STRIDE, WINDOWS, WIDTH, energy, 1.0f, maxq);
        for (int i = 0; i < LINES; i++) {
            if (i % STRIDE >= WIDTH) {
                FT_CHECK_INT(xi[i], UNTOUCHED);
                continue;
            }
            FT_CHECK(abs(xi[i]) <= maxq);
            FT_CHECK((float)xi[i] * xr[i / STRIDE * BLOCK_LEN_SHORT + i % STRIDE] >= 0.0f);
            if (abs(xi[i]) > abs(was[i])) raised[rep / 32 % 4]++;
            after += powf((float)abs(xi[i]), 8.0f / 3.0f);
        }
        FT_CHECK(maxq <= MATCH_MAX_Q + 1);
        FT_CHECK(fabsf(after - energy) <= fabsf(before - energy) + 1e-2f);
    }
    FT_CHECK(raised[0] > 0);
    FT_CHECK_INT(raised[1], 0);
    FT_CHECK_INT(raised[2], 0);
    FT_CHECK(raised[3] > 0);
}

#if defined(HAVE_SSE2) && FLT_EVAL_METHOD == 0

enum { N4 = 64, N = 4 * N4 };

static void compare(const float *xr, float gain)
{
    int a[N], b[N];
    int ma = quantize_scalar(xr, a, N4, gain);
    int mb = quantize_sse2(xr, b, N4, gain);
    if (ma != mb) fprintf(stderr, "gain %.9g: ", gain);
    FT_CHECK_INT(mb, ma);
    for (int i = 0; i < N; i++) {
        if (a[i] != b[i]) fprintf(stderr, "gain %.9g, x %.9g: ", gain, xr[i]);
        FT_CHECK_INT(b[i], a[i]);
    }
}

int main(void)
{
    uint32_t rng = 0x1234567u;
    float xr[N];

    check_match();
    if (!(get_cpu_caps() & CPU_CAP_SSE2)) return ft_done();

    /* sfac steps are quarter-dB: gain = 2^(sfac/4) over the scalefactor range. */
    for (int sfac = -64; sfac <= 96; sfac += 8) {
        float gain = powf(2.0f, (float)sfac / 4.0f);
        int fill = 0;
        /* Every rounding boundary q = (x*gain)^(3/4) + MAGIC, and its float neighbors. */
        for (int q = 1; q <= MAX_HUFF_ESC_VAL; q++) {
            float edge = powf((float)q - MAGIC_NUMBER, 4.0f / 3.0f) / gain;
            float v[3] = { nextafterf(edge, 0.0f), edge, nextafterf(edge, INFINITY) };
            for (int k = 0; k < 3; k++) {
                xr[fill++] = (q & 1) ? v[k] : -v[k];
                if (fill == N) { compare(xr, gain); fill = 0; }
            }
        }
        if (fill) { for (; fill < N; fill++) xr[fill] = 0.0f; compare(xr, gain); }
        /* Spectrum-like values: small, signed, zeros and a few large. */
        for (int rep = 0; rep < 50; rep++) {
            for (int i = 0; i < N; i++) {
                uint32_t r = ft_rand(&rng);
                float mag = (float)(r & 0xFFFF) / 65536.0f * ((r >> 16) % 7 == 0 ? 20000.0f : 100.0f) / gain;
                xr[i] = (r >> 30) == 0 ? 0.0f : ((r >> 29) & 1 ? -mag : mag);
            }
            compare(xr, gain);
        }
    }
    return ft_done();
}

#else

int main(void)
{
    check_match();
    return ft_done();
}

#endif
