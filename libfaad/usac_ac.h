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

/* Arithmetic coding of USAC spectra. */
#ifndef USAC_AC_H
#define USAC_AC_H
#include "usac_common.h"
#include "usac_ac_tables.h"

/* Decodes one window: lg coded lines of N into x[0..N-1], signs applied.
 * Returns 0, or -1 on invalid or exhausted data. Safe on arbitrary input. */
int usac_ac_decode(BitReader *bs, UsacAcRow *row, int lg, int N, bool reset, int *x);
#endif
