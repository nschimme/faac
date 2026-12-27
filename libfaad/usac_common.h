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

/* What the USAC parts share. */
#ifndef USAC_COMMON_H
#define USAC_COMMON_H
#include "faad_internal.h"

/* Steps the generator that gives added noise its signs. */

static inline bool usac_noise(uint32_t *seed)
{
    *seed = *seed * 69069 + 5;
    return *seed >> 16 & 1;
}

/* cos and sin of an arithmetic progression of angles */
typedef struct {
    float c, s, dc, ds;
} UsacRotor;

UsacRotor usac_rotor(float angle, float step);

static inline void usac_rotate(UsacRotor *r)
{
    float c = r->c, s = r->s;
    r->c = c + (c * r->dc - s * r->ds);
    r->s = s + (s * r->dc + c * r->ds);
}

/* buf[n] = sum of in[k] cos(pi/M (n + 1/2)(k + 1/2)), M = 2^k or 3 * 2^k from 48 to
 * 1024. Uses 2 M floats of buf. */
void imdct_cosine(const float * restrict in, float * restrict buf, int M);

/* KBD slopes for 768 lines, then for 96. Few streams need them, so only
 * const-tables builds share one copy; others compute them per decoder. */
#define USAC_KBD_768 (768 + 96)
#ifdef FAAC_CONST_TABLES
const float *imdct_kbd_768(void);
#else
void imdct_kbd_768(float *kbd);
#endif

/* A channel's inverse transform. Where speech is next to the frame the slope there is
 * not windowed: enter says that speech came before, and out receives this frame's part
 * without the overlap; a NULL out makes overlap this frame's part of a speech frame
 * that follows. kbd is imdct_kbd_768()'s, for 768 lines. */
void imdct_usac(int lines, const float *kbd, int sequence, int shape, int prev_shape, bool enter,
                const float *spec, float *work, float *overlap, float *out);
#endif
