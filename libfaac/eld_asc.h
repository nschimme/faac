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

/* ER AAC ELD (AOT 39) AudioSpecificConfig writer, v1 subset (D10):
 * res_flags=0, no LD-SBR, no extension elements, ep_config=0. */

#ifndef ELD_ASC_H
#define ELD_ASC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ELD frame lengths, selected by the ASC frame_length_short flag. */
enum { ELD_FRAME_LEN_512 = 512, ELD_FRAME_LEN_480 = 480 };

/* Caller must supply at least this many bytes; the D10-subset ASC is 30 bits
 * (4 bytes), padded to a byte boundary. */
#define ELD_ASC_MAX_BYTES 8

/* Writes the ELD AudioSpecificConfig into buf. channel_config is the signaled
 * AAC channelConfiguration (1 = mono, 2 = stereo); frame_length_short selects
 * the 480-sample (nonzero) or 512-sample (zero) frame. Returns the ASC length
 * in bytes, or 0 if sampleRate has no ELD sampling frequency index (the ELD
 * tables cover 22.05-48 kHz, samplingFrequencyIndex 3..7) or channel_config is
 * out of range. */
int eld_asc_write(uint8_t *buf, unsigned long sampleRate,
                  unsigned int channel_config, int frame_length_short);

#ifdef __cplusplus
}
#endif

#endif /* ELD_ASC_H */