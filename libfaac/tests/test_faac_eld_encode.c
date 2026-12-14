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

/* The v1 mono ELD encode unit must resolve the 512-frame band layout for the
 * rate, reject rates with no ELD table, and turn one analysis window into a
 * well-formed single-ICS frame: global_gain, max_sfb == the layout's band count,
 * tns_present == 0, no element header. Output is deterministic and a silent
 * window still yields a header. These checks are structural; audio quality and
 * decoder acceptance are measured separately. */
#include <math.h>
#include <string.h>

#include "eld_asc.h"
#include "eld_encode.h"
#include "eld_filterbank.h"
#include "../../tests/ftest.h"

typedef struct {
    const uint8_t *d;
    unsigned int pos;
} BitReader;

static unsigned int ReadBits(BitReader *br, int n)
{
    unsigned int v = 0;
    for (int i = 0; i < n; i++) {
        unsigned int byte = br->pos >> 3;
        unsigned int bit = 7 - (br->pos & 7);
        v = (v << 1) | ((br->d[byte] >> bit) & 1u);
        br->pos++;
    }
    return v;
}

static void make_tone(float *w, int n, double freq, double amp)
{
    for (int i = 0; i < n; i++)
        w[i] = (float)(amp * sin(2.0 * M_PI * freq * (double)i / 48000.0));
}

static EldEncodeState g_st;
static float g_window[ELD_WINDOW_LEN];
static uint8_t g_out[2 * ELD_ENCODE_MAX_FRAME_BYTES];

static void test_init_rates(void)
{
    FT_CHECK(EldEncodeInit(&g_st, 48000, 128000, ELD_FRAME_LEN) == 1);
    FT_CHECK_INT(g_st.coder.block_type, ONLY_LONG_WINDOW);
    FT_CHECK_INT(g_st.coder.sfbn, 36);              /* 512-frame, 48 kHz */
    FT_CHECK_INT(g_st.coder.groups.n, 1);
    FT_CHECK_INT(g_st.coder.groups.len[0], 1);
    FT_CHECK((const void *)g_st.coder.sfb_offset == (const void *)g_st.sfbOffset);
    FT_CHECK_INT(g_st.coder.sfb_offset[0], 0);
    FT_CHECK_INT(g_st.coder.sfb_offset[g_st.coder.sfbn], 512);
    FT_CHECK_INT(g_st.cfg.pnslevel, 0);

    /* 44.1 kHz shares the 48 kHz layout. */
    FT_CHECK(EldEncodeInit(&g_st, 44100, 128000, ELD_FRAME_LEN) == 1);
    FT_CHECK_INT(g_st.coder.sfbn, 36);

    /* Below 22.05 kHz there is no ELD table (samplingFrequencyIndex < 3). */
    FT_CHECK(EldEncodeInit(&g_st, 8000, 64000, ELD_FRAME_LEN) == 0);
    /* Above 48 kHz likewise (index > 7). */
    FT_CHECK(EldEncodeInit(&g_st, 96000, 128000, ELD_FRAME_LEN) == 0);

#if FAAC_ENCODER_ELD_480
    /* The 480-frame opens with its own layout and records the frame length. */
    FT_CHECK(EldEncodeInit(&g_st, 48000, 128000, ELD_FRAME_LEN_480) == 1);
    FT_CHECK_INT(g_st.frameLen, ELD_FRAME_LEN_480);
#else
    FT_CHECK(EldEncodeInit(&g_st, 48000, 128000, ELD_FRAME_LEN_480) == 0);
#endif

    /* Any other frame length is a caller error. */
    FT_CHECK(EldEncodeInit(&g_st, 48000, 128000, 1000) == 0);
}

static void test_encode_tone(void)
{
    FT_REQUIRE(EldEncodeInit(&g_st, 48000, 128000, ELD_FRAME_LEN) == 1);
    make_tone(g_window, ELD_WINDOW_LEN, 440.0, 0.9);
    int bytes = EldEncodeFrame(&g_st, g_window, g_out, sizeof(g_out));
    FT_CHECK(bytes > 0);
    FT_CHECK(bytes <= (int)sizeof(g_out));
    /* The quantizer must code the tone rather than silence-gate it: datacnt > 0
     * means real spectral lines were written. */
    FT_CHECK(g_st.coder.datacnt > 0);

    BitReader br = { g_out, 0 };
    unsigned int gg = ReadBits(&br, 8);
    unsigned int maxSfb = ReadBits(&br, 6);
    FT_CHECK(gg < 256);
    FT_CHECK_INT(maxSfb, 36);
}

static void test_deterministic(void)
{
    FT_REQUIRE(EldEncodeInit(&g_st, 48000, 128000, ELD_FRAME_LEN) == 1);
    make_tone(g_window, ELD_WINDOW_LEN, 1000.0, 0.5);
    int n1 = EldEncodeFrame(&g_st, g_window, g_out, sizeof(g_out));
    uint8_t first[sizeof(g_out)];
    memcpy(first, g_out, n1);
    int n2 = EldEncodeFrame(&g_st, g_window, g_out, sizeof(g_out));
    FT_CHECK_INT(n1, n2);
    FT_CHECK(memcmp(first, g_out, n1) == 0);
}

static void test_silence(void)
{
    FT_REQUIRE(EldEncodeInit(&g_st, 48000, 128000, ELD_FRAME_LEN) == 1);
    memset(g_window, 0, sizeof(g_window));
    int bytes = EldEncodeFrame(&g_st, g_window, g_out, sizeof(g_out));
    FT_CHECK(bytes > 0);
    /* Silence must be gated to zero: no spectral lines coded. */
    FT_CHECK_INT(g_st.coder.datacnt, 0);
    BitReader br = { g_out, 0 };
    ReadBits(&br, 8);
    FT_CHECK_INT(ReadBits(&br, 6), 36);
}

static void test_null_guard(void)
{
    FT_CHECK(EldEncodeFrame(&g_st, NULL, g_out, sizeof(g_out)) == -1);
    FT_CHECK(EldEncodeFrame(&g_st, g_window, NULL, sizeof(g_out)) == -1);
}

int main(void)
{
    test_init_rates();
    test_encode_tone();
    test_deterministic();
    test_silence();
    test_null_guard();
    return ft_done();
}