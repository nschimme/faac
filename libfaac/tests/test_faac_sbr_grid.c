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

/* An SBR envelope starts with an attack wherever in the frame it falls, and steady
 * sound keeps even envelopes. */
#include <stdio.h>
#include "faac.h"
#include "../frame.h"
#include "../sbr.h"
#include "../sbr_internal.h"
#include "test_faac_pcm.h"

enum { FRAME = 2 * FRAME_LEN, SLOT = FRAME / SBR_NUM_TIME_SLOTS, FIRST = 8 * FRAME };

/* The time slot of the stream where the short envelope starts, or -1. The burst
 * starts at sample start, 0 for none. */
static int attack_slot(int start)
{
    static uint8_t out[8192];
    static int16_t pcm[FRAME];
    faac_params par;
    faac_encoder *enc = NULL;
    faac_encoder_info info = { .struct_size = sizeof(info) };
    uint32_t rng = 5, got = 0;
    int slot = -1, seen = 0;

    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = 48000;
    par.channels = 1;
    par.object_type = FAAC_OBJ_HE_AAC_V1;
    par.rate_control = FAAC_RC_CBR;
    par.bit_rate = 32000;
    par.stream_format = FAAC_STREAM_RAW;
    par.input_format = FAAC_INPUT_16BIT;
    FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
    FT_REQUIRE(faac_encoder_get_info(enc, &info) == FAAC_OK);
    FT_REQUIRE(info.frame_samples == FRAME);
    const SBRContext *sbr = ((faacEncStruct *)enc)->sbrContext;
    for (int frame = 0; frame < 16; frame++) {
        for (int k = 0; k < FRAME; k++) {
            int at = frame * FRAME + k;
            int level = start && at >= start && at < start + 600 ? 12000 : 100;
            pcm[k] = (int16_t)((int)(ft_rand(&rng) % (uint32_t)(2 * level + 1)) - level);
        }
        FT_REQUIRE(faac_encoder_encode(enc, pcm, FRAME, out, sizeof(out), &got) == FAAC_OK);
        const SbrFrameData *fd = sbr->frameFIFO[sbr->frameHead];
        /* the start of the stream is an attack too */
        if (frame < 4 || fd->frameClass != SBR_FRAME_CLASS_VARFIX)
            continue;
        seen++;
        FT_CHECK_INT(fd->tEnv[0], 0);
        FT_CHECK_INT(fd->tEnv[fd->numEnvelopes], SBR_NUM_TIME_SLOTS);
        for (int e = 0; e + 1 < fd->numEnvelopes; e++) {
            int step = fd->tEnv[e + 1] - fd->tEnv[e];
            FT_CHECK(step >= 2 && step <= 8 && step % 2 == 0);
        }
        /* the first border may only bridge the way to a late attack */
        for (int e = 1; e <= 2; e++)
            if (fd->tEnv[e + 1] - fd->tEnv[e] == 2)
                slot = frame * SBR_NUM_TIME_SLOTS + fd->tEnv[e];
    }
    FT_CHECK(seen <= 1);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
    return slot;
}

int main(void)
{
    int delay = attack_slot(FIRST + 8 * SLOT) - (FIRST / SLOT + 8);

    FT_CHECK_INT(attack_slot(0), -1);
    /* the grid is ready before the frame that holds the attack is written */
    FT_CHECK(delay >= 0 && delay < 2 * SBR_NUM_TIME_SLOTS);
    for (int at = 0; at < SBR_NUM_TIME_SLOTS; at += 2) {
        int slot = attack_slot(FIRST + at * SLOT);
        /* one at the start of a frame needs no border of its own */
        if (slot >= 0 || (FIRST / SLOT + at + delay) % SBR_NUM_TIME_SLOTS)
            FT_CHECK_INT(slot, FIRST / SLOT + at + delay);
    }
    return ft_failures ? 1 : 0;
}
