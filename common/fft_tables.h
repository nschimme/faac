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

#ifndef FFT_TABLES_H
#define FFT_TABLES_H

#include <math.h>

#include "const_tables.h"
#include "fft.h"

/* Double, as the extra precision is free in tables built once. */
#ifndef M_PI_DOUBLE
#define M_PI_DOUBLE 3.14159265358979323846
#endif

/* Radix-4 twiddles of a first stage of n butterflies: n each of cos W^j,
 * -sin W^j, then the same for W^2j and W^3j. One array per factor lets every
 * compiler load consecutive butterflies as a vector; Clang does badly with a
 * step between them. The common sizes have a table each. Other sizes and later
 * stages need a subset of the longest one's angles and step through that.
 * Read-only once built, so every handle shares them. */
#define TW_LONG  128 /* butterflies of 512 points */
#define TW_SHORT 16  /* 64 points */
#ifndef FAAD_DISABLE_DAB
#define TW_DAB   8   /* 32 points */
#else
#define TW_DAB   0
#endif

#ifdef FAAC_CONST_TABLES

/* TW_N is the number of butterflies where these expand. */
#define TW_COS1(j) (fftfloat)CT_COSQ((double)(j) / TW_N)
#define TW_SIN1(j) (fftfloat)-CT_SINQ((double)(j) / TW_N)
#define TW_COS2(j) TW_COS1(2 * (j))
#define TW_SIN2(j) TW_SIN1(2 * (j))
#define TW_COS3(j) TW_COS1(3 * (j))
#define TW_SIN3(j) TW_SIN1(3 * (j))
#define TW_STAGE(rep) \
    rep(TW_COS1, 0), rep(TW_SIN1, 0), rep(TW_COS2, 0), rep(TW_SIN2, 0), rep(TW_COS3, 0), rep(TW_SIN3, 0)

static const fftfloat twiddles[6 * (TW_LONG + TW_SHORT + TW_DAB)] = {
#define TW_N TW_LONG
    TW_STAGE(CT_REP128),
#undef TW_N
#define TW_N TW_SHORT
    TW_STAGE(CT_REP16),
#undef TW_N
#ifndef FAAD_DISABLE_DAB
#define TW_N TW_DAB
    TW_STAGE(CT_REP8),
#undef TW_N
#endif
};

static void build_twiddles(void) {}

#else

static fftfloat twiddles[6 * (TW_LONG + TW_SHORT + TW_DAB)];

static void build_twiddles(void)
{
    fftfloat *tw = twiddles;
    int n, m, j;

    for (n = TW_LONG; n; n = n == TW_LONG ? TW_SHORT : n == TW_SHORT ? TW_DAB : 0)
    {
        for (m = 1; m <= 3; m++, tw += n)
        {
            /* W^(m*j) = exp(-2*pi*i*m*j/4n) */
            for (j = 0; j < n; j++, tw++)
            {
                double theta = 2.0 * M_PI_DOUBLE * (double)(m * j) / (double)(4 * n);
                tw[0] = (fftfloat)cos(theta);
                tw[n] = (fftfloat)-sin(theta);
            }
        }
    }
}

#endif

#endif
