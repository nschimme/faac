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

#include "eld_asc.h"

#include "bitstream.h"
#include "asc_codec.h"

/* audioObjectType 31 is the escape; the following 6-bit audioExtensionType
 * selects the real object type. ER AAC ELD is extension 7 (AOT 39). */
#define ELD_AOT_ESCAPE    31
#define ELD_AOT_EXTENSION 7

int eld_asc_write(uint8_t *buf, unsigned long sampleRate,
                  unsigned int channel_config, int frame_length_short)
{
    int sr_idx = asc_codec_sr_idx(sampleRate);
    BitStream bs;

    /* ELD scalefactor/TNS tables exist only for samplingFrequencyIndex 3..7
     * (22.05-48 kHz); a lower index would name no table for a decoder. */
    if (sr_idx < 3 || sr_idx > 7)
        return 0;
    if (channel_config < 1 || channel_config > 2)
        return 0;

    InitBitStream(&bs, buf, ELD_ASC_MAX_BYTES);
    PutBit(&bs, ELD_AOT_ESCAPE, 5);
    PutBit(&bs, ELD_AOT_EXTENSION, 6);
    PutBit(&bs, (uint32_t)sr_idx, 4);
    PutBit(&bs, channel_config, 4);
    PutBit(&bs, frame_length_short ? 1u : 0u, 1);
    PutBit(&bs, 0, 3);  /* res_flags: no data-resilience tools */
    PutBit(&bs, 0, 1);  /* ldSbrPresentFlag: no low-delay SBR */
    PutBit(&bs, 0, 4);  /* extension loop: terminator only */
    PutBit(&bs, 0, 2);  /* ep_config: no error protection */
    return (int)((bs.currentBit + 7) / 8);
}