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

/*
 * Cross-library harness for USAC: whatever libfaac writes, libfaad must decode
 * without concealing a frame, and to finite samples.
 */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "faac.h"
#include "faad3.h"

#define MAX_FRAMES 64

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static const uint32_t rates[4] = { 44100, 48000, 16000, 24000 };
    faac_library_info lib = { .struct_size = sizeof(lib) };
    faac_encoder_info info = { .struct_size = sizeof(info) };
    faad_stream_info stream = { .struct_size = sizeof(stream) };
    faac_params p;
    faac_encoder *enc = NULL;
    faad_config cfg;
    faad_decoder *dec = NULL;
    const uint8_t *asc;
    uint32_t asc_len;

    if (size < 4)
        return 0;
    if (faac_get_library_info(&lib) != FAAC_OK || faac_params_init(&p, sizeof(p)) != FAAC_OK
        || faad_config_init(&cfg, sizeof(cfg)) != FAAD_OK)
        abort();

    /* Bits 0-1 rate, 2 loudness and peak, 3 stereo, 4 repeat the input, 5 DRC, 6-7 rate control. */
    uint8_t mode = data[0];
    p.object_type = FAAC_OBJ_XHE_AAC;
    p.stream_format = FAAC_STREAM_RAW;
    p.input_format = FAAC_INPUT_16BIT;
    p.sample_rate = rates[mode & 3];
    p.channels = mode & 8 ? 2 : 1;
    p.drc_profile = mode & 32 ? FAAC_DRC_SPEECH : FAAC_DRC_OFF;
    if (mode & 4) {
        p.drc_ref_level = -57.75f + 0.25f * data[1];
        p.sample_peak = 0.5f * data[1] - 100.0f;
    }
    p.rate_control = (mode >> 6) % 3 == 0 ? FAAC_RC_CBR : (mode >> 6) % 3 == 1 ? FAAC_RC_ABR : FAAC_RC_VBR;
    if (p.rate_control == FAAC_RC_VBR)
        p.quality = 10u + 4u * data[1];
    else
        p.bit_rate = p.channels * 1000u * (4u + data[1] / 2u);
    if (p.channels > lib.max_channels || faac_encoder_open(&p, &enc) != FAAC_OK)
        return 0;
    if (faac_encoder_get_info(enc, &info) != FAAC_OK || faac_encoder_asc(enc, &asc, &asc_len) != FAAC_OK)
        abort();

    cfg.stream_format = FAAD_STREAM_RAW;
    cfg.output_format = FAAD_OUTPUT_FLOAT;
    faad_status st = faad_decoder_open(&cfg, asc, asc_len, &dec);
    if (st != FAAD_OK) {
        /* a decoder without SBR or Parametric Stereo, or for fewer channels */
        if (st != FAAD_ERR_UNSUPPORTED)
            abort();
        faac_encoder_close(&enc);
        return 0;
    }
    if (faad_decoder_get_info(dec, &stream) != FAAD_OK)
        abort();
    faad_library_info decoder = { .struct_size = sizeof(decoder) };
    if (faad_get_library_info(&decoder) != FAAD_OK)
        abort();
    if (info.drc_profile != FAAC_DRC_OFF && (decoder.flags & FAAD_LIB_UNIDRC)
        && (!(stream.flags & FAAD_STREAM_DRC_REF_LEVEL) || stream.drc_ref_level != p.drc_ref_level))
        abort();

    uint32_t frame = info.frame_samples * p.channels;
    int16_t *pcm = malloc(frame * sizeof(*pcm));
    uint8_t *unit = malloc(info.max_output_bytes);
    float *out = malloc(stream.max_output_bytes);
    size_t pos = 2;
    if (!pcm || !unit || !out)
        abort();
    for (int i = 0; i < MAX_FRAMES; i++) {
        /* Some choices take 20 to 32 frames, more than an input can hold. */
        if (mode & 16 && size - pos < 2u * p.channels && i < MAX_FRAMES - 8)
            pos = 2;
        uint32_t n = (uint32_t)((size - pos) / (2u * p.channels)) * p.channels, got, used, written, flags;
        if (n > frame)
            n = frame;
        memcpy(pcm, data + pos, n * sizeof(*pcm));
        pos += n * sizeof(*pcm);
        if (faac_encoder_encode(enc, n ? pcm : NULL, n, unit, info.max_output_bytes, &got) != FAAC_OK)
            abort();
        if (!got && !n)
            break;
        if (!got)
            continue;
        if (faad_decode_frame(dec, unit, got, &used, out, stream.max_output_bytes, &written, &flags) != FAAD_OK
            || flags & (FAAD_FRAME_CONCEALED | FAAD_FRAME_DEGRADED))
            abort();
        for (uint32_t k = 0; k < written / sizeof(*out); k++)
            if (!isfinite(out[k]))
                abort();
    }
    free(pcm);
    free(unit);
    free(out);
    faad_decoder_close(&dec);
    faac_encoder_close(&enc);
    return 0;
}
