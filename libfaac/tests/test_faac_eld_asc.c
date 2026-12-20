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

/* The ELD ASC writer must emit the ISO/IEC 14496-3 ER AAC ELD
 * AudioSpecificConfig byte-for-byte: the AOT 31 escape plus extension 7, the
 * sampling frequency index, the channel configuration, frame_length_short,
 * zeroed res_flags/ldSbrPresentFlag, an empty extension loop and zero
 * ep_config, padded to a byte boundary. Each written ASC is parsed back with a
 * bit reader to confirm every field lands where a decoder reads it. */
#include <stdio.h>
#include "eld_asc.h"
#include "../../tests/ftest.h"

/* MSB-first bit reader over a byte buffer. */
typedef struct { const uint8_t *buf; uint32_t bit; } BR;

static uint32_t br_get(BR *br, int n)
{
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        uint32_t b = (br->buf[br->bit >> 3] >> (7 - (br->bit & 7))) & 1;
        v = (v << 1) | b;
        br->bit++;
    }
    return v;
}

/* One config: rate, signaled channelConfiguration, frame_length_short, the
 * Table 1.16 sampling index it must signal, and the exact expected bytes. */
typedef struct {
    unsigned long rate;
    unsigned int  chan;
    int           fls;
    int           sr_idx;
    uint8_t       bytes[4];
} vector;

static const vector vectors[] = {
    /* mono, 512-sample frames, every ELD rate */
    { 48000, 1, 0, 3, { 0xF8, 0xE6, 0x20, 0x00 } },
    { 44100, 1, 0, 4, { 0xF8, 0xE8, 0x20, 0x00 } },
    { 32000, 1, 0, 5, { 0xF8, 0xEA, 0x20, 0x00 } },
    { 24000, 1, 0, 6, { 0xF8, 0xEC, 0x20, 0x00 } },
    { 22050, 1, 0, 7, { 0xF8, 0xEE, 0x20, 0x00 } },
    /* stereo and the 480-sample frame change one bit each */
    { 48000, 2, 0, 3, { 0xF8, 0xE6, 0x40, 0x00 } },
    { 48000, 1, 1, 3, { 0xF8, 0xE6, 0x30, 0x00 } },
};

static void test_known_vectors(void)
{
    for (unsigned i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
        const vector *v = &vectors[i];
        uint8_t asc[ELD_ASC_MAX_BYTES];
        memset(asc, 0xA5, sizeof(asc));
        int n = eld_asc_write(asc, v->rate, v->chan, v->fls);
        FT_CHECK_INT(n, 4);
        if (n != 4) continue;
        FT_CHECK_MEM(asc, v->bytes, 4);

        /* Parse the written bytes back and check every field. */
        BR br = { asc, 0 };
        FT_CHECK_INT(br_get(&br, 5), 31);            /* AOT escape */
        FT_CHECK_INT(br_get(&br, 6), 7);             /* extension: ELD */
        FT_CHECK_INT(br_get(&br, 4), v->sr_idx);     /* sampling frequency index */
        FT_CHECK_INT(br_get(&br, 4), v->chan);       /* channel configuration */
        FT_CHECK_INT(br_get(&br, 1), v->fls ? 1 : 0);/* frame_length_short */
        FT_CHECK_INT(br_get(&br, 3), 0);             /* res_flags */
        FT_CHECK_INT(br_get(&br, 1), 0);             /* ldSbrPresentFlag */
        FT_CHECK_INT(br_get(&br, 4), 0);             /* extension terminator */
        FT_CHECK_INT(br_get(&br, 2), 0);             /* ep_config */
    }
}

static void test_rejects(void)
{
    uint8_t asc[ELD_ASC_MAX_BYTES];
    /* Rates outside the ELD table range (22.05-48 kHz) have no index. */
    static const unsigned long bad_rates[] = { 96000, 88200, 64000, 16000, 12000, 11025, 8000, 7350, 0 };
    for (unsigned i = 0; i < sizeof(bad_rates) / sizeof(bad_rates[0]); i++) {
        memset(asc, 0xA5, sizeof(asc));
        FT_CHECK_INT(eld_asc_write(asc, bad_rates[i], 1, 0), 0);
    }
    /* Channel configurations the writer does not signal. */
    FT_CHECK_INT(eld_asc_write(asc, 48000, 0, 0), 0);
    FT_CHECK_INT(eld_asc_write(asc, 48000, 3, 0), 0);
}

int main(void)
{
    test_known_vectors();
    test_rejects();
    return ft_done();
}