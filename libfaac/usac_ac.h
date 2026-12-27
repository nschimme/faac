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

/* Arithmetic coding of USAC spectra. */

#ifndef USAC_AC_H
#define USAC_AC_H

#include <stdbool.h>
#include <stdint.h>
#include "bitstream.h"
#include "usac_ac_tables.h"

/* Codes one window: the first lg (a multiple of 4) of N lines. */
void UsacCodeSpectrum(BitStream *bs, UsacAcRow *row, const int *x, int lg, int N, bool reset);

/* The two parts of that. The first returns how many lines the second has to go
 * through, which takes a bit for each that is not 0. */
int UsacCodeMagnitudes(BitStream *bs, UsacAcRow *row, const int *x, int lg, int N, bool reset);
void UsacCodeSigns(BitStream *bs, const int *x, int lg);

#endif /* USAC_AC_H */
