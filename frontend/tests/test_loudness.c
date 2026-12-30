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

/* The meter against levels that follow from ITU-R BS.1770-4: a 997 Hz sine at
   full scale in one front speaker is -3.01 LUFS. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "loudness.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

/* Adds a tone of the given level to the speakers in active (a bit per channel). */
static void tone(loudness_meter *m, uint32_t rate, uint16_t channels, unsigned active, float dbfs, uint32_t seconds)
{
    const double step = 2.0 * 3.14159265358979323846 * 997.0 / rate;
    const float amplitude = powf(10.0f, dbfs / 20.0f);
    float buf[7 * 8]; /* an odd length, so chunks end anywhere in a step */
    uint32_t fill = 0;
    for (uint32_t i = 0; i < rate * seconds; i++) {
        float v = amplitude * (float)sin(step * i);
        for (uint16_t c = 0; c < channels; c++) buf[fill++] = active >> c & 1 ? v : 0.0f;
        if (fill == 7u * channels) { loudness_add(m, buf, fill); fill = 0; }
    }
    loudness_add(m, buf, fill);
}

/* The filters bend a little where the rate is low. */
static int expect(uint32_t rate, uint16_t channels, uint32_t mask, unsigned active, float want)
{
    float lufs = 0.0f, peak = 0.0f;
    loudness_meter *m = loudness_open(rate, channels, mask);
    CHECK(m != NULL);
    tone(m, rate, channels, active, -6.0f, 2);
    bool found = loudness_result(m, &lufs, &peak);
    loudness_close(m);
    if (!found || fabsf(lufs - want) > (rate < 32000 ? 0.2f : 0.02f)) {
        fprintf(stderr, "%u Hz, mask 0x%x, channels 0x%x: %.3f LUFS, want %.3f\n",
                (unsigned)rate, (unsigned)mask, active, lufs, want);
        return 1;
    }
    return 0;
}

int main(void)
{
    const uint32_t rates[] = { 11025, 22050, 44100, 48000, 96000 };
    const float one = -9.01f, surround = one + 1.49f;
    float lufs, peak;

    for (size_t i = 0; i < sizeof(rates) / sizeof(rates[0]); i++)
        CHECK(!expect(rates[i], 1, 0x4, 1, one));
    CHECK(!expect(48000, 2, 0x3, 3, one + 3.01f));
    /* 5.1 in either spelling: FL, then a surround */
    CHECK(!expect(48000, 6, 0x3F, 1 << 0, one));
    CHECK(!expect(48000, 6, 0x3F, 1 << 4, surround));
    CHECK(!expect(48000, 6, 0x60F, 1 << 4, surround));
    /* 7.1: the back pair is behind the listener, so it gets no boost */
    CHECK(!expect(48000, 8, 0x63F, 1 << 4, one));
    CHECK(!expect(48000, 8, 0x63F, 1 << 6, surround));

    /* The LFE does not count, and silence has no loudness. */
    loudness_meter *m = loudness_open(48000, 6, 0x3F);
    CHECK(m != NULL);
    tone(m, 48000, 6, 1 << 3, -6.0f, 1);
    CHECK(!loudness_result(m, &lufs, &peak));
    loudness_close(m);

    /* Pauses barely lower the loudness, by the blocks at their edges. 300 ms are
       too short to have one. */
    m = loudness_open(48000, 1, 0x4);
    CHECK(m != NULL);
    float quiet[4800] = { 0.0f };
    loudness_add(m, quiet, 4800);
    loudness_add(m, quiet, 4800);
    loudness_add(m, quiet, 4800);
    CHECK(!loudness_result(m, &lufs, &peak));
    tone(m, 48000, 1, 1, -6.0f, 10);
    for (int i = 0; i < 100; i++) loudness_add(m, quiet, 4800);
    tone(m, 48000, 1, 1, -36.0f, 10);
    CHECK(loudness_result(m, &lufs, &peak));
    CHECK(fabsf(lufs - one) <= 0.2f);
    CHECK(fabsf(peak + 6.0f) <= 0.05f);
    loudness_close(m);

    /* A NaN or an absurd sample counts as silence. */
    m = loudness_open(48000, 1, 0x4);
    CHECK(m != NULL);
    tone(m, 48000, 1, 1, -6.0f, 1);
    const float bad[] = { NAN, INFINITY, -INFINITY, 1e30f };
    loudness_add(m, bad, sizeof(bad) / sizeof(bad[0]));
    tone(m, 48000, 1, 1, -6.0f, 1);
    CHECK(loudness_result(m, &lufs, &peak));
    CHECK(fabsf(lufs - one) <= 0.1f);
    CHECK(fabsf(peak + 6.0f) <= 0.05f);
    loudness_close(m);
    return 0;
}
