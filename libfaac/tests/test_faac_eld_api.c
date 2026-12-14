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

/* ELD requests are validated before any encoder state is allocated. The v1
 * subset is mono, 22.05-48 kHz, RAW-only and ABR/VBR-only (CBR needs frame
 * stuffing the ELD ICS has no syntax for). With the encoder-eld option a
 * valid configuration opens successfully while invalid parameters are rejected
 * as INVALID_ARGUMENT first; without it the validation case is compiled out
 * and an ELD request falls through to the switch default, INVALID_ARGUMENT
 * (the frontend checks FAAC_LIB_ELD and names the build flag before opening). */

#include "config.h"
#include "faac.h"

#include <assert.h>

int main(void)
{
    faac_params p;
    faac_encoder *enc = NULL;
    faac_library_info lib = { .struct_size = sizeof(lib) };

    assert(faac_get_library_info(&lib) == FAAC_OK);
    assert(!!(lib.flags & FAAC_LIB_ELD) == FAAC_ENCODER_ELD);
    assert(!!(lib.flags & FAAC_LIB_ELD_480) == FAAC_ENCODER_ELD_480);

    assert(faac_params_init(&p, sizeof(p)) == FAAC_OK);
    p.object_type   = FAAC_OBJ_ELD;
    p.sample_rate   = 48000;
    p.channels      = 1;
    p.stream_format = FAAC_STREAM_RAW;
    p.input_format  = FAAC_INPUT_16BIT;
    p.bit_rate      = 32000;

#if FAAC_ENCODER_ELD
    /* The core is wired up: a valid configuration opens and closes cleanly. */
    assert(faac_encoder_open(&p, &enc) == FAAC_OK);
    assert(enc != NULL);
    assert(faac_encoder_close(&enc) == FAAC_OK);

    /* Stereo is not in the v1 subset. */
    p.channels = 2;
    assert(faac_encoder_open(&p, &enc) == FAAC_ERR_INVALID_ARGUMENT);
    assert(enc == NULL);
    p.channels = 1;

    /* Rates outside the ELD table range (22.05-48 kHz) have no band layout. */
    static const unsigned bad_rates[] = { 96000, 88200, 64000, 16000, 12000, 11025, 8000, 7350 };
    for (unsigned i = 0; i < sizeof(bad_rates) / sizeof(bad_rates[0]); i++) {
        p.sample_rate = bad_rates[i];
        assert(faac_encoder_open(&p, &enc) == FAAC_ERR_INVALID_ARGUMENT);
        assert(enc == NULL);
    }
    p.sample_rate = 48000;

    /* ADTS cannot carry AOT 39. */
    p.stream_format = FAAC_STREAM_ADTS;
    assert(faac_encoder_open(&p, &enc) == FAAC_ERR_INVALID_ARGUMENT);
    assert(enc == NULL);
    p.stream_format = FAAC_STREAM_RAW;

    /* CBR holds the decoder buffer model by stuffing quiet frames; the ELD ICS
     * has no fill syntax, so only the ABR account can run. */
    p.rate_control = FAAC_RC_CBR;
    assert(faac_encoder_open(&p, &enc) == FAAC_ERR_UNSUPPORTED);
    assert(enc == NULL);
    p.rate_control = FAAC_RC_ABR;

    /* Frame length: 512 is the implemented default; 480 opens only when the
     * build carries the 960 = 15x2^6 analysis transform (-Dencoder-eld-480)
     * and is gated as UNSUPPORTED otherwise; anything else is a caller error. */
    p.eld_frame_length = FAAC_ELD_FRAME_512;
    assert(faac_encoder_open(&p, &enc) == FAAC_OK);
    assert(faac_encoder_close(&enc) == FAAC_OK);

    p.eld_frame_length = FAAC_ELD_FRAME_480;
#if FAAC_ENCODER_ELD_480
    assert(faac_encoder_open(&p, &enc) == FAAC_OK);
    assert(faac_encoder_close(&enc) == FAAC_OK);
#else
    assert(faac_encoder_open(&p, &enc) == FAAC_ERR_UNSUPPORTED);
    assert(enc == NULL);
#endif

    p.eld_frame_length = (enum faac_eld_frame_length)1000;
    assert(faac_encoder_open(&p, &enc) == FAAC_ERR_INVALID_ARGUMENT);
    assert(enc == NULL);
    p.eld_frame_length = FAAC_ELD_FRAME_AUTO;

    /* Every valid ELD rate opens and closes cleanly. */
    static const unsigned good_rates[] = { 48000, 44100, 32000, 24000, 22050 };
    for (unsigned i = 0; i < sizeof(good_rates) / sizeof(good_rates[0]); i++) {
        p.sample_rate = good_rates[i];
        assert(faac_encoder_open(&p, &enc) == FAAC_OK);
        assert(enc != NULL);
        assert(faac_encoder_close(&enc) == FAAC_OK);
    }
#else
    /* Without the build option the case is compiled out: AOT 39 reaches the
     * switch default whatever the rest of the parameters say. */
    assert(faac_encoder_open(&p, &enc) == FAAC_ERR_INVALID_ARGUMENT);
    assert(enc == NULL);
    p.channels = 2;
    assert(faac_encoder_open(&p, &enc) == FAAC_ERR_INVALID_ARGUMENT);
    p.channels = 1;
    p.stream_format = FAAC_STREAM_ADTS;
    assert(faac_encoder_open(&p, &enc) == FAAC_ERR_INVALID_ARGUMENT);
#endif

    /* The field is ELD-only; a non-ELD profile must not carry it. */
    {
        faac_params lc;
        assert(faac_params_init(&lc, sizeof(lc)) == FAAC_OK);
        lc.object_type      = FAAC_OBJ_LC;
        lc.sample_rate      = 48000;
        lc.channels         = 2;
        lc.stream_format    = FAAC_STREAM_ADTS;
        lc.input_format     = FAAC_INPUT_16BIT;
        lc.bit_rate         = 64000;
        lc.eld_frame_length = FAAC_ELD_FRAME_512;
        assert(faac_encoder_open(&lc, &enc) == FAAC_ERR_INVALID_ARGUMENT);
        assert(enc == NULL);
    }

    return 0;
}