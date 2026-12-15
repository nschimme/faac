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
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 */

/* The ELD rate control is the LC account half only: no reservoir (the ELD ICS
 * has no fill syntax, so CBR stuffing cannot run) and a per-frame budget
 * re-derived for the 512-sample frame. A set target must steer the output rate
 * monotonically and land in a sane band around it; a zero target (VBR) must
 * leave quality flat and stay deterministic. */
#include <math.h>
#include <string.h>

#include "eld_encode.h"
#include "eld_filterbank.h"
#include "../../tests/ftest.h"

#define RATE 48000
#define HOPS 562                    /* ~6 s: 560 coded frames after priming */
#define SAMPLES (HOPS * ELD_FRAME_LEN)

/* The quantizer runs on raw 16-bit PCM scale: appendInputFifo converts without
 * normalizing, and the silence gate is 0.4 RMS in those units. Content below
 * that would be gated to header-only frames. */
#define PCM_SCALE 32768.0f

static float g_content[SAMPLES];
static uint8_t g_frame[ELD_ENCODE_MAX_FRAME_BYTES];
static EldStreamState g_st;

/* Deterministic speech-like material: two slowly modulated tones plus noise,
 * rich enough that the quantizer spends real bits at every target. */
static void fill_content(void)
{
    unsigned int seed = 12345u;
    for (int i = 0; i < SAMPLES; i++) {
        seed = seed * 1664525u + 1013904223u;
        float noise = ((float)(seed >> 8) * (1.0f / 8388608.0f) - 1.0f) * 0.12f * PCM_SCALE;
        double t = (double)i / RATE;
        float mod = 0.5f + 0.5f * (float)sin(2.0 * M_PI * 2.5 * t);
        float tone = mod * (0.45f * (float)sin(2.0 * M_PI * 440.0 * t)
                          + 0.25f * (float)sin(2.0 * M_PI * 2600.0 * t)) * PCM_SCALE;
        g_content[i] = tone + noise;
    }
}

/* Encode the whole content at one target and return the total bytes written. */
static long encode_at(unsigned long bitratePerCh)
{
    FT_REQUIRE(EldStreamInit(&g_st, RATE, bitratePerCh, ELD_FRAME_LEN) == 1);
    long bytes = 0;
    for (int hop = 0; hop < HOPS; hop++) {
        int n = EldStreamFeed(&g_st, g_content + hop * ELD_FRAME_LEN, ELD_FRAME_LEN,
                              g_frame, sizeof(g_frame));
        FT_REQUIRE(n >= 0);
        bytes += n;
    }
    return bytes;
}

static void test_rate_sensitivity(void)
{
    long b32 = encode_at(32000);
    long b48 = encode_at(48000);
    long b64 = encode_at(64000);
    FT_CHECK(b32 > 0);
    /* A higher target must buy more bits: the account steers quality up when
     * frames undershoot and down when they overshoot. */
    FT_CHECK(b48 > b32);
    FT_CHECK(b64 > b48);
    /* Each run lands in a sane band around its target. The band is generous:
     * the masking curve saturates well below the highest targets on real
     * content, and the controller aims at a fraction under the budget. */
    double dur = (double)SAMPLES / RATE;
    FT_CHECK(b32 * 8.0 / dur >= 0.5 * 32000 && b32 * 8.0 / dur <= 1.5 * 32000);
    FT_CHECK(b48 * 8.0 / dur >= 0.5 * 48000 && b48 * 8.0 / dur <= 1.5 * 48000);
    FT_CHECK(b64 * 8.0 / dur >= 0.5 * 64000 && b64 * 8.0 / dur <= 1.5 * 64000);
}

static void test_vbr_flat_quality(void)
{
    /* Zero target = VBR: no account steering, quality stays at DEFQUAL. The
     * same content twice must encode identically, at a plausible natural rate. */
    long v1 = encode_at(0);
    long v2 = encode_at(0);
    FT_CHECK_INT(v1, v2);
    FT_CHECK(v1 > 0);
    double dur = (double)SAMPLES / RATE;
    double kbps = v1 * 8.0 / dur / 1000.0;
    FT_CHECK(kbps > 4.0 && kbps < 200.0);
}

int main(void)
{
    fill_content();
    test_rate_sensitivity();
    test_vbr_flat_quality();
    return ft_done();
}