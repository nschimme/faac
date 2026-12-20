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

#include "eld_tables.h"
#include "eld_asc.h"

#include <stddef.h>

/* Scalefactor-band offsets, in spectral lines, per samplingFrequencyIndex.
 * Index 3 (48 kHz) and 4 (44.1 kHz) share a layout; 6 (24 kHz) and 7 (22.05 kHz)
 * share one; 5 (32 kHz) is distinct. Indices 0..2 and 8..12 have no ELD table. */

/* 480-sample frames (35 / 37 / 30 bands). */
static const uint16_t eld_sfb_480_48[] = {
       0,   4,   8,  12,  16,  20,  24,  28,
      32,  36,  40,  44,  48,  52,  56,  64,
      72,  80,  88,  96, 108, 120, 132, 144,
     156, 172, 188, 212, 240, 272, 304, 336,
     368, 400, 432, 480
};
static const uint16_t eld_sfb_480_32[] = {
       0,   4,   8,  12,  16,  20,  24,  28,
      32,  36,  40,  44,  48,  52,  56,  60,
      64,  72,  80,  88,  96, 104, 112, 124,
     136, 148, 164, 180, 200, 224, 256, 288,
     320, 352, 384, 416, 448, 480
};
static const uint16_t eld_sfb_480_24[] = {
       0,   4,   8,  12,  16,  20,  24,  28,
      32,  36,  40,  44,  52,  60,  68,  80,
      92, 104, 120, 140, 164, 192, 224, 256,
     288, 320, 352, 384, 416, 448, 480
};

/* 512-sample frames (36 / 37 / 31 bands). */
static const uint16_t eld_sfb_512_48[] = {
       0,   4,   8,  12,  16,  20,  24,  28,
      32,  36,  40,  44,  48,  52,  56,  60,
      68,  76,  84,  92, 100, 112, 124, 136,
     148, 164, 184, 208, 236, 268, 300, 332,
     364, 396, 428, 460, 512
};
static const uint16_t eld_sfb_512_32[] = {
       0,   4,   8,  12,  16,  20,  24,  28,
      32,  36,  40,  44,  48,  52,  56,  64,
      72,  80,  88,  96, 108, 120, 132, 144,
     160, 176, 192, 212, 236, 260, 288, 320,
     352, 384, 416, 448, 480, 512
};
static const uint16_t eld_sfb_512_24[] = {
       0,   4,   8,  12,  16,  20,  24,  28,
      32,  36,  40,  44,  52,  60,  68,  80,
      92, 104, 120, 140, 164, 192, 224, 256,
     288, 320, 352, 384, 416, 448, 480, 512
};

/* Band count and TNS ceiling per samplingFrequencyIndex are the second and
 * third field of each entry below (entries 0..2 have no table). */
static const EldSfbLayout eld_layout_480[8] = {
    { NULL,             0,  0 }, { NULL,             0,  0 }, { NULL,             0,  0 },
    { eld_sfb_480_48,  35, 31 }, { eld_sfb_480_48,  35, 32 },
    { eld_sfb_480_32,  37, 37 }, { eld_sfb_480_24,  30, 30 }, { eld_sfb_480_24,  30, 30 },
};
static const EldSfbLayout eld_layout_512[8] = {
    { NULL,             0,  0 }, { NULL,             0,  0 }, { NULL,             0,  0 },
    { eld_sfb_512_48,  36, 31 }, { eld_sfb_512_48,  36, 32 },
    { eld_sfb_512_32,  37, 37 }, { eld_sfb_512_24,  31, 31 }, { eld_sfb_512_24,  31, 31 },
};

const EldSfbLayout *eld_sfb_layout(int frame_len, int sampling_index)
{
    if (sampling_index < 3 || sampling_index > 7)
        return NULL;
    if (frame_len == ELD_FRAME_LEN_480)
        return &eld_layout_480[sampling_index];
    if (frame_len == ELD_FRAME_LEN_512)
        return &eld_layout_512[sampling_index];
    return NULL;
}

void eld_sfb_offsets_int(const EldSfbLayout *layout, int *out)
{
    for (int i = 0; i <= layout->num_sfb; i++)
        out[i] = layout->offsets[i];
}