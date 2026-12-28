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

#ifndef FAAC_BITS_H
#define FAAC_BITS_H

#include <stdint.h>
#ifdef _MSC_VER
#include <intrin.h>
#endif

/* Number of set bits. A clear-lowest-bit loop measures smaller than the
 * compiler builtins and their portable fallbacks, and the masks are short. */
static inline uint32_t faac_popcount32(uint32_t v)
{
    uint32_t n = 0;
    for (; v; v &= v - 1) n++;
    return n;
}

/* Zero bits above the highest set bit of v, which must not be 0. */
static inline int faac_clz32(uint32_t v)
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_clz(v);
#elif defined(_MSC_VER)
    unsigned long top;
    _BitScanReverse(&top, v);
    return 31 - (int)top;
#else
    int n = 0;
    if (v <= 0x0000FFFF) { n += 16; v <<= 16; }
    if (v <= 0x00FFFFFF) { n += 8; v <<= 8; }
    if (v <= 0x0FFFFFFF) { n += 4; v <<= 4; }
    if (v <= 0x3FFFFFFF) { n += 2; v <<= 2; }
    if (v <= 0x7FFFFFFF) n += 1;
    return n;
#endif
}

#endif
