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

/* Choice between intensity stereo, M/S and L/R in short windows. */
#include <stdlib.h>
#include <string.h>
#include "../coder.h"
#include "../channels.h"
#include "../huff2.h"
#include "../stereo.h"
#include "../../tests/ftest.h"

#if MAX_CHANNELS >= 2

/* Bands 3 to 5, which the tests fill, have four lines. */
static const int sfb_short[15] = {
    0, 4, 8, 12, 16, 20, 28, 36, 44, 56, 68, 80, 96, 112, 128
};
static const int sfb_long[15] = {
    0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 48, 56, 64, 72
};

typedef struct {
    CoderInfo coder[2];
    AACElement elem;
    float spec[2][FRAME_LEN];
} fixture;

static void init_fixture(fixture *fx, int block_type, const int *offsets, int sfbn)
{
    memset(fx, 0, sizeof(*fx));
    fx->elem.type = ID_CPE;
    fx->elem.channels[0] = 0;
    fx->elem.channels[1] = 1;
    for (int c = 0; c < 2; c++) {
        fx->coder[c].block_type = block_type;
        fx->coder[c].sfbn = sfbn;
        fx->coder[c].sfb_offset = offsets;
        fx->coder[c].groups.n = 1;
        fx->coder[c].groups.len[0] = (block_type == ONLY_SHORT_WINDOW) ? 8 : 1;
        for (int b = 0; b < sfbn; b++)
            fx->coder[c].book[b] = HCB_NONE;
    }
}

static void fill_band(fixture *fx, int sfb, const float l[4], const float r[4])
{
    int start = fx->coder[0].sfb_offset[sfb];
    int nwin = fx->coder[0].groups.len[0];
    for (int w = 0; w < nwin; w++) {
        int off = w * BLOCK_LEN_SHORT + start;
        for (int k = 0; k < 4; k++) {
            fx->spec[0][off + k] = l[k];
            fx->spec[1][off + k] = r[k];
        }
    }
}

static void test_configure(void)
{
    const int *offs[2] = { sfb_long, sfb_short };
    const int sfbn[2] = { 14, 14 };
    StereoConfig cfg;

    /* LC at 64 kbit/s per channel and in VBR (0): M/S behind intensity stereo. */
    StereoConfigure(&cfg, JOINT_MIXED, 48000, 64000, 2, 0, offs, sfbn);
    FT_CHECK_INT(cfg.msEnd[1], sfbn[1]);
    FT_CHECK(cfg.isStart[1] > 0 && cfg.isStart[1] < sfbn[1]);
    FT_CHECK_INT(cfg.msEnd[0], sfbn[0]);
    FT_CHECK_INT(cfg.isStart[0], sfbn[0]);

    StereoConfigure(&cfg, JOINT_MIXED, 48000, 0, 2, 0, offs, sfbn);
    FT_CHECK_INT(cfg.msEnd[1], sfbn[1]);
    FT_CHECK(cfg.isStart[1] > 0 && cfg.isStart[1] < sfbn[1]);
    FT_CHECK_INT(cfg.msEnd[0], sfbn[0]);
    FT_CHECK_INT(cfg.isStart[0], sfbn[0]);

    /* One or the other at low and high rates, with SBR and in JOINT_MS. */
    StereoConfigure(&cfg, JOINT_MIXED, 48000, 48000, 2, 0, offs, sfbn);
    FT_CHECK(cfg.msEnd[1] <= cfg.isStart[1]);

    StereoConfigure(&cfg, JOINT_MIXED, 48000, 80000, 2, 0, offs, sfbn);
    FT_CHECK_INT(cfg.msEnd[1], sfbn[1]);
    FT_CHECK_INT(cfg.isStart[1], sfbn[1]);

    StereoConfigure(&cfg, JOINT_MIXED, 48000, 64000, 2, 1, offs, sfbn);
    FT_CHECK(cfg.msEnd[1] <= cfg.isStart[1]);

    StereoConfigure(&cfg, JOINT_MIXED, 48000, 0, 2, 1, offs, sfbn);
    FT_CHECK(cfg.msEnd[1] <= cfg.isStart[1]);

    StereoConfigure(&cfg, JOINT_MS, 48000, 64000, 2, 0, offs, sfbn);
    FT_CHECK_INT(cfg.msEnd[1], sfbn[1]);
    FT_CHECK_INT(cfg.isStart[1], sfbn[1]);
}

static void test_decisions(void)
{
    const int *offs[2] = { sfb_long, sfb_short };
    const int sfbn[2] = { 14, 14 };
    StereoConfig cfg;
    fixture *fx = (fixture *)calloc(1, sizeof(*fx));
    FT_REQUIRE(fx);

    float *ptrs[MAX_CHANNELS] = { 0 };
    ptrs[0] = fx->spec[0];
    ptrs[1] = fx->spec[1];
    const float coh_l[4] = { 2.0f, 2.0f, 2.0f, 2.0f };
    const float coh_r[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    const float mod_l[4] = { 1.0f, 1.0f, 1.0f, -1.0f };
    const float mod_r[4] = { 1.0f, 1.0f, -1.0f, -1.0f };
    const float unc_l[4] = { 2.0f, 2.0f, 0.0f, 0.0f };
    const float unc_r[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
    const unsigned long enabled_rates[2] = { 64000, 0 };

    for (int i = 0; i < 2; i++) {
        StereoConfigure(&cfg, JOINT_MIXED, 48000, enabled_rates[i], 2, 0, offs, sfbn);
        init_fixture(fx, ONLY_SHORT_WINDOW, sfb_short, 14);
        /* One sound, panned: intensity stereo. */
        fill_band(fx, 3, coh_l, coh_r);
        /* Equally loud, correlation 0.5: M/S. */
        fill_band(fx, 4, mod_l, mod_r);
        /* Uncorrelated and uneven: L/R. */
        fill_band(fx, 5, unc_l, unc_r);

        AACstereo(fx->coder, &fx->elem, 1, ptrs, 1.0f, &cfg);

        FT_CHECK_INT(fx->coder[1].book[3], HCB_INTENSITY);
        FT_CHECK(!(fx->elem.msInfo.flags[3] & BAND_MS));

        FT_CHECK_INT(fx->coder[1].book[4], HCB_NONE);
        FT_CHECK(fx->elem.msInfo.flags[4] & BAND_MS);
        FT_CHECK(fx->coder[0].msEl[4] > 0.0f);
        FT_CHECK(fx->coder[1].msEl[4] > 0.0f);
        FT_CHECK(fx->coder[0].useRef);
        FT_CHECK(fx->coder[1].useRef);

        FT_CHECK_INT(fx->coder[1].book[5], HCB_NONE);
        FT_CHECK(!(fx->elem.msInfo.flags[5] & BAND_MS));
    }

    /* At 48 kbit/s per channel that second band takes intensity stereo. */
    StereoConfigure(&cfg, JOINT_MIXED, 48000, 48000, 2, 0, offs, sfbn);
    init_fixture(fx, ONLY_SHORT_WINDOW, sfb_short, 14);
    fill_band(fx, 4, mod_l, mod_r);
    AACstereo(fx->coder, &fx->elem, 1, ptrs, 1.0f, &cfg);
    FT_CHECK_INT(fx->coder[1].book[4], HCB_INTENSITY);
    FT_CHECK(!(fx->elem.msInfo.flags[4] & BAND_MS));

    free(fx);
}

int main(void)
{
    test_configure();
    test_decisions();
    return ft_failures ? 1 : 0;
}

#else
int main(void) { return 0; }
#endif
