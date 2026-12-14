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

/* End-to-end v1 mono ELD encode through the public faac_* API: open, query the
 * resolved info, fetch the out-of-band ASC, feed a tone as RAW frames, flush and
 * close. This exercises the production wiring (input FIFO -> analysis window ->
 * ICS writer) rather than the encode unit in isolation, and checks the emitted
 * stream is deterministic for both frame lengths. Whether a decoder accepts the
 * stream is the separate D2 acceptance gate. */

#include "faac.h"

#include <math.h>
#include <string.h>

#include "eld_asc.h"
#include "../../tests/ftest.h"

#define RATE     48000u
#define HOP      512u
#define HOP_480  480u
#define N_FRAMES 8u
#define TOTAL    ((3u + N_FRAMES) * HOP)     /* one-hop priming + N_FRAMES frames + tail */
#define TOTAL_480 ((3u + N_FRAMES) * HOP_480)

/* mono / 48 kHz / 512-sample frames: the ASC a decoder reads before the RAW frames */
static const uint8_t wantAsc[4] = { 0xF8, 0xE6, 0x20, 0x00 };

static void fill_tone(short *pcm, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        pcm[i] = (short)(12000.0 * sin(2.0 * M_PI * 440.0 * (double)i / (double)RATE));
}

/* Feed the whole tone in hop-sized chunks, then flush; returns the RAW byte count. */
static uint32_t encode_all(faac_encoder *enc, const short *pcm, unsigned nSamples,
                           unsigned hop, uint8_t *out, uint32_t cap)
{
    uint32_t len = 0;
    for (unsigned done = 0; done < nSamples; ) {
        unsigned n = nSamples - done < hop ? nSamples - done : hop;
        uint32_t got = 0;
        FT_REQUIRE(faac_encoder_encode(enc, pcm + done, n, out + len, cap - len, &got) == FAAC_OK);
        len += got;
        done += n;
    }
    for (uint32_t got = 1; got; ) {
        FT_REQUIRE(faac_encoder_encode(enc, NULL, 0, out + len, cap - len, &got) == FAAC_OK);
        len += got;
    }
    return len;
}

#if FAAC_ENCODER_ELD_480
/* The 480-sample frame runs the same wiring with its own hop, ASC flag and
 * delay report; the info must agree and the stream must stay deterministic. */
static void run_480(void)
{
    static short pcm[TOTAL_480];
    static uint8_t s1[65536], s2[65536];
    fill_tone(pcm, TOTAL_480);

    faac_params p;
    FT_REQUIRE(faac_params_init(&p, sizeof(p)) == FAAC_OK);
    p.object_type   = FAAC_OBJ_ELD;
    p.sample_rate   = RATE;
    p.channels      = 1;
    p.stream_format = FAAC_STREAM_RAW;
    p.input_format  = FAAC_INPUT_16BIT;
    p.bit_rate      = 32000;
    p.eld_frame_length = FAAC_ELD_FRAME_480;

    faac_encoder *enc = NULL;
    FT_REQUIRE(faac_encoder_open(&p, &enc) == FAAC_OK);
    FT_REQUIRE(enc);

    faac_encoder_info info;
    memset(&info, 0xA5, sizeof info);
    info.struct_size = sizeof info;
    FT_REQUIRE(faac_encoder_get_info(enc, &info) == FAAC_OK);
    FT_CHECK_INT(info.frame_samples, HOP_480);
    FT_CHECK_INT(info.encoder_delay, 600);
    FT_CHECK_INT(info.asc_size, 4);

    const uint8_t *asc = NULL;
    uint32_t ascLen = 0;
    FT_REQUIRE(faac_encoder_asc(enc, &asc, &ascLen) == FAAC_OK);
    FT_CHECK_INT(ascLen, 4);
    uint8_t written[4];
    FT_REQUIRE(eld_asc_write(written, RATE, 1, 1) == 4);
    FT_CHECK_MEM(asc, written, 4);

    uint32_t len1 = encode_all(enc, pcm, TOTAL_480, HOP_480, s1, sizeof s1);
    FT_CHECK(len1 > 0);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);

    /* A second handle over the same signal must emit a byte-identical stream. */
    FT_REQUIRE(faac_encoder_open(&p, &enc) == FAAC_OK);
    uint32_t len2 = encode_all(enc, pcm, TOTAL_480, HOP_480, s2, sizeof s2);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
    FT_CHECK_INT(len2, len1);
    FT_CHECK_MEM(s2, s1, len1);
}
#endif

int main(void)
{
    static short pcm[TOTAL];
    static uint8_t s1[65536], s2[65536];
    fill_tone(pcm, TOTAL);

    faac_params p;
    FT_REQUIRE(faac_params_init(&p, sizeof(p)) == FAAC_OK);
    p.object_type   = FAAC_OBJ_ELD;
    p.sample_rate   = RATE;
    p.channels      = 1;
    p.stream_format = FAAC_STREAM_RAW;
    p.input_format  = FAAC_INPUT_16BIT;
    p.bit_rate      = 32000;

    faac_encoder *enc = NULL;
    FT_REQUIRE(faac_encoder_open(&p, &enc) == FAAC_OK);
    FT_REQUIRE(enc);

    faac_encoder_info info;
    memset(&info, 0xA5, sizeof info);
    info.struct_size = sizeof info;
    FT_REQUIRE(faac_encoder_get_info(enc, &info) == FAAC_OK);
    FT_CHECK_INT(info.frame_samples, HOP);
    FT_CHECK_INT(info.object_type, FAAC_OBJ_ELD);
    FT_CHECK_INT(info.asc_size, 4);

    const uint8_t *asc = NULL;
    uint32_t ascLen = 0;
    FT_REQUIRE(faac_encoder_asc(enc, &asc, &ascLen) == FAAC_OK);
    FT_CHECK_INT(ascLen, 4);
    FT_CHECK_MEM(asc, wantAsc, 4);
    uint8_t written[4];
    FT_REQUIRE(eld_asc_write(written, RATE, 1, 0) == 4);
    FT_CHECK_MEM(asc, written, 4);

    uint32_t len1 = encode_all(enc, pcm, TOTAL, HOP, s1, sizeof s1);
    FT_CHECK(len1 > 0);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);

    /* A second handle over the same signal must emit a byte-identical stream. */
    FT_REQUIRE(faac_encoder_open(&p, &enc) == FAAC_OK);
    uint32_t len2 = encode_all(enc, pcm, TOTAL, HOP, s2, sizeof s2);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
    FT_CHECK_INT(len2, len1);
    FT_CHECK_MEM(s2, s1, len1);

#if FAAC_ENCODER_ELD_480
    run_480();
#endif

    return ft_done();
}