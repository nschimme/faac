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

/* SBR crossover and stereo coupling by bitrate. */
#include <stdio.h>
#include "faac.h"
#include "../frame.h"
#include "../sbr.h"
#include "../sbr_internal.h"
#include "test_faac_pcm.h"

enum { FRAME = 2 * FRAME_LEN };

/* CBR, or VBR at the given quality if bitrate is 0 */
static faac_encoder *open_encoder(enum faac_object_type obj, uint32_t channels,
                                  uint32_t bitrate, uint32_t quality)
{
    faac_params par;
    faac_encoder *enc = NULL;

    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = 48000;
    par.channels = channels;
    par.object_type = obj;
    par.rate_control = bitrate ? FAAC_RC_CBR : FAAC_RC_VBR;
    par.bit_rate = bitrate;
    par.quality = bitrate ? 0 : quality;
    par.stream_format = FAAC_STREAM_RAW;
    par.input_format = FAAC_INPUT_16BIT;
    FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
    return enc;
}

static faac_encoder *open_stereo(enum faac_object_type obj, uint32_t bitrate)
{
    return open_encoder(obj, 2, bitrate, 300);
}

static void check_config_ex(enum faac_object_type obj, uint32_t channels,
                            uint32_t bitrate, uint32_t quality,
                            int want_start_freq, bool want_cpl_guard)
{
    faac_encoder *enc = open_encoder(obj, channels, bitrate, quality);
    const SBRContext *ctx = ((faacEncStruct *)enc)->sbrContext;
    FT_REQUIRE(ctx != NULL);
    const SBRInfo *sbr = ctx->sbrInfo;
    FT_REQUIRE(sbr != NULL);
    if (want_start_freq >= 0)
        FT_CHECK_INT(sbr->bs_start_freq, want_start_freq);
    FT_CHECK_INT(sbr->cplGuard ? 1 : 0, want_cpl_guard ? 1 : 0);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
}

static void check_config(enum faac_object_type obj, uint32_t bitrate,
                         int want_start_freq, bool want_cpl_guard)
{
    check_config_ex(obj, 2, bitrate, 300, want_start_freq, want_cpl_guard);
}

static void test_crossover_and_guard_thresholds(void)
{
    check_config(FAAC_OBJ_HE_AAC_V1, 32000,  SBR_START_FREQ_DEFAULT, false);
    check_config(FAAC_OBJ_HE_AAC_V1, 40000,  SBR_START_FREQ_RICH,    false);
    check_config(FAAC_OBJ_HE_AAC_V1, 48000,  SBR_START_FREQ_RICH,    false);
    check_config(FAAC_OBJ_HE_AAC_V1, 64000,  SBR_START_FREQ_RICH,    true);
    check_config(FAAC_OBJ_HE_AAC_V1, 96000,  SBR_START_FREQ_RICH,    true);
    check_config(FAAC_OBJ_HE_AAC_V1, 128000, SBR_START_FREQ_DEFAULT, true);
    check_config(FAAC_OBJ_HE_AAC_V1, 0,      SBR_START_FREQ_RICH,    true);
#if FAAC_ENCODER_USAC
    check_config(FAAC_OBJ_XHE_AAC, 48000, -1,                     false);
    check_config(FAAC_OBJ_XHE_AAC, 64000, SBR_START_FREQ_RICH,    true);
    check_config(FAAC_OBJ_XHE_AAC, 96000, SBR_START_FREQ_DEFAULT, true);
    /* Quality 75 keeps SBR on in USAC VBR while its nominal rate (48k/ch)
     * sits above the stereo ABR/CBR threshold. */
    check_config_ex(FAAC_OBJ_XHE_AAC, 2, 0,     75, SBR_START_FREQ_RICH, true);
    check_config_ex(FAAC_OBJ_XHE_AAC, 1, 48000, 0,  SBR_START_FREQ_RICH, true);
#endif
}

static int encode_coupled_state(enum faac_object_type obj, uint32_t bitrate, int right_div)
{
    static uint8_t out[8192];
    static int16_t pcm[FRAME * 2];
    faac_encoder *enc = open_stereo(obj, bitrate);
    const SBRInfo *sbr = ((faacEncStruct *)enc)->sbrContext->sbrInfo;
    uint32_t rng = 0x12345678u, got = 0;
    int last_coupled = -1;

    for (int frame = 0; frame < 12; frame++) {
        for (int k = 0; k < FRAME; k++) {
            int16_t sample = (int16_t)((int)(ft_rand(&rng) % 32001u) - 16000);
            pcm[2 * k]     = sample;
            pcm[2 * k + 1] = (int16_t)(sample / right_div);
        }
        FT_REQUIRE(faac_encoder_encode(enc, pcm, FRAME * 2, out, sizeof(out), &got) == FAAC_OK);
        if (got > 0 && sbr->frameCount > 4)
            last_coupled = sbr->ch[0].ref[sbr->frameCount & 1].coupled;
    }
    FT_REQUIRE(last_coupled >= 0);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
    return last_coupled;
}

static void test_coupling_guard(void)
{
    /* A right channel 24 dB down is too far apart to couple. */
    FT_CHECK_INT(encode_coupled_state(FAAC_OBJ_HE_AAC_V1, 64000, 1),  1);
    FT_CHECK_INT(encode_coupled_state(FAAC_OBJ_HE_AAC_V1, 64000, 16), 0);
    /* A starved stream couples it all the same. */
    FT_CHECK_INT(encode_coupled_state(FAAC_OBJ_HE_AAC_V1, 48000, 16), 1);
#if FAAC_ENCODER_USAC
    FT_CHECK_INT(encode_coupled_state(FAAC_OBJ_XHE_AAC, 64000, 1),  1);
    FT_CHECK_INT(encode_coupled_state(FAAC_OBJ_XHE_AAC, 64000, 16), 0);
#endif
}

int main(void)
{
    test_crossover_and_guard_thresholds();
    test_coupling_guard();
    return ft_failures ? 1 : 0;
}
