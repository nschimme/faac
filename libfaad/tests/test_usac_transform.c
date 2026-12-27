/*
 * FAAD - Freeware Advanced Audio Decoder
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

/* The inverse transforms that USAC adds, against their definition. */
#include "usac_common.h"
#include "../../tests/ftest.h"
#include <math.h>

static const double pi = 3.14159265358979323846;
static uint32_t seed = 1;
static double random_line(void) { return (int)(ft_rand(&seed) % 4001) - 2000; }

static void test_cosine(void)
{
    static const int size[] = { 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024 };
    static float x[1024], y[2048];
    for (size_t s = 0; s < sizeof(size) / sizeof(*size); s++) {
        int M = size[s];
        double sig = 0, err = 0;
        for (int n = 0; n < M; n++) x[n] = (float)random_line();
        imdct_cosine(x, y, M);
        for (int n = 0; n < M; n++) {
            double v = 0;
            for (int k = 0; k < M; k++) v += (double)x[k] * cos(pi / M * (n + 0.5) * (k + 0.5));
            sig += v * v;
            err += (v - y[n]) * (v - y[n]);
        }
        FT_CHECK(err < sig * 1e-12); /* 120 dB */
    }
}

static double bessel(double x)
{
    double sum = 1, term = 1;
    for (int k = 1; k < 50; k++) sum += term *= x * x / 4 / k / k;
    return sum;
}

/* Rising slope of a window of 2 len samples. */
static void slope(double *w, int len, int shape)
{
    double alpha = len > 200 ? 4 : 6, sum = 0, total = 0;
    for (int i = 0; i < len; i++) w[i] = sin(pi * (i + 0.5) / (2 * len));
    if (shape != KBD_WINDOW) return;
    for (int i = 0; i <= len; i++) {
        double r = 2.0 * i / len - 1;
        total += bessel(pi * alpha * sqrt(1 - r * r));
    }
    for (int i = 0; i < len; i++) {
        double r = 2.0 * i / len - 1;
        sum += bessel(pi * alpha * sqrt(1 - r * r));
        w[i] = sqrt(sum / total);
    }
}

/* Adds a windowed inverse transform of N lines to y; a negative slope length leaves
 * that half unwindowed. */
static void add_block(const float *spec, int N, int left, int left_shape, int right, int right_shape, double *y)
{
    static double wl[1024], wr[1024];
    if (left > 0) slope(wl, left, left_shape);
    if (right > 0) slope(wr, right, right_shape);
    for (int n = 0; n < 2 * N; n++) {
        double v = 0, w = 1;
        for (int k = 0; k < N; k++) v += (double)spec[k] * cos(pi / N * (n + 0.5 + N / 2.0) * (k + 0.5));
        if (n < N && left > 0) {
            int i = n - (N - left) / 2;
            w = i < 0 ? 0 : i < left ? wl[i] : 1;
        } else if (n >= N && right > 0) {
            int i = 2 * N - 1 - n - (N - right) / 2;
            w = i < 0 ? 0 : i < right ? wr[i] : 1;
        }
        y[n] += v * w / N;
    }
}

static void test_windows(int N)
{
    static float spec[1024], work[2048], overlap[1024], got[1024];
    static double y[2048], before[1024];
    int S = N / 8;
#ifdef FAAC_CONST_TABLES
    const float *kbd = imdct_kbd_768();
#else
    static float kbd[USAC_KBD_768];
    imdct_kbd_768(kbd);
#endif
    for (int sequence = 0; sequence < 5; sequence++)
        for (int shapes = 0; shapes < 4; shapes++)
            for (int mode = 0; mode < 3; mode++) { /* normal, after speech, before speech */
                int shape = shapes & 1, prev_shape = shapes >> 1;
                bool enter = mode == 1, leave = mode == 2;
                for (int i = 0; i < N; i++) {
                    spec[i] = (float)random_line();
                    before[i] = overlap[i] = (float)random_line();
                }
                memset(y, 0, sizeof(y));
                if (sequence == EIGHT_SHORT_SEQUENCE) {
                    for (int w = 0; w < 8; w++)
                        add_block(spec + w * S, S, !w && enter ? -1 : S, w ? shape : prev_shape,
                                  w == 7 && leave ? -1 : S, shape, y + (N - S) / 2 + w * S);
                } else {
                    int left = sequence >= LONG_STOP_SEQUENCE ? S : N;
                    int right = sequence == LONG_START_SEQUENCE || sequence == STOP_START_SEQUENCE ? S : N;
                    add_block(spec, N, enter ? -1 : left, prev_shape, leave ? -1 : right, shape, y);
                }
                imdct_usac(N, kbd, sequence, shape, prev_shape, enter, spec, work, overlap, leave ? NULL : got);
                double worst = 0;
                for (int i = 0; i < N; i++) {
                    if (!leave) worst = fmax(worst, fabs(got[i] - y[i] - (enter ? 0 : before[i])));
                    worst = fmax(worst, fabs(overlap[i] - y[N + i]));
                }
                FT_CHECK_NEAR(worst, 0, 2e-3); /* of lines up to 2000 */
            }
}

int main(void)
{
    faad_init_global_tables();
    test_cosine();
    test_windows(1024);
    test_windows(768);
    return ft_done();
}
