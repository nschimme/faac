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

/* Writes streams by hand, for what the encoder of a build cannot make. */
#ifndef BITWRITER_H
#define BITWRITER_H

#include <stdint.h>

typedef struct {
    uint8_t data[512];
    uint32_t bits;
} bitwriter;

static inline void put(bitwriter *w, uint32_t value, uint32_t n)
{
    while (n--) {
        if (w->bits % 8 == 0) w->data[w->bits / 8] = 0;
        w->data[w->bits / 8] |= (uint8_t)(((value >> n) & 1u) << (7 - w->bits % 8));
        w->bits++;
    }
}

/* An ADTS header for LC at 48 kHz, whose length put_adts_end() fills in. */
static inline void put_adts_begin(bitwriter *w, uint32_t channel_config)
{
    put(w, 0xfff, 12);                /* sync word */
    put(w, 1, 4);                     /* MPEG-4, layer 0, no CRC */
    put(w, 1, 2);                     /* profile: LC */
    put(w, 3, 4);                     /* 48 kHz */
    put(w, 0, 1);
    put(w, channel_config, 3);
    put(w, 0, 4);
    put(w, 0, 13);                    /* aac_frame_length */
    put(w, 0x7ff, 11);
    put(w, 0, 2);
}

static inline uint32_t put_adts_end(bitwriter *w)
{
    while (w->bits % 8) put(w, 0, 1);
    for (int i = 0; i < 8; i++) put(w, 0, 8); /* zero padding for the bit reader */
    uint32_t len = w->bits / 8;
    w->data[3] |= (uint8_t)(len >> 11);
    w->data[4] = (uint8_t)(len >> 3);
    w->data[5] |= (uint8_t)((len & 7) << 5);
    return len;
}

#endif
