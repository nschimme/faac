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

/* Tables and context handling of the USAC arithmetic coder. */
#ifndef USAC_AC_TABLES_H
#define USAC_AC_TABLES_H

#include "bits.h"
#include "common_symbols.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define USAC_AC_RUNS0 1103
#define USAC_AC_RUNS1 215
#define USAC_AC_HALVES 8
#define USAC_AC_REF (64 * 17)

/* Symbol s of the model at m spans m[s] .. m[s + 1] & 0x3fff. The last symbol
 * ends in the next model's leading 16384, which the mask turns into 0. */
extern const uint16_t usac_ac_cum[USAC_AC_REF + 3 * 4 + 1];

/* Runs of contexts with the same model. For the first symbol of a pair they are
 * (start & 255) << 8 | model, and ac_page(context >> 8) is the first one
 * starting in that page. The runs of later symbols follow in the same array, so
 * that a fixed-step search may look a few entries past the first kind. */
extern const uint16_t usac_ac_run[USAC_AC_RUNS0 + USAC_AC_RUNS1];
extern const uint16_t usac_ac_page8[65];
extern const uint8_t usac_ac_page[513];

/* Later symbols have few runs, start & 65535, split by the higher bits only. */
extern const uint8_t usac_ac_half[USAC_AC_HALVES];
extern const uint8_t usac_ac_model1[USAC_AC_RUNS1];

/* Doublings that bring the 16-bit interval low .. high back to full size, by
 * the spec's rules; *straddle is how many of them, the last ones, straddle the
 * middle. */
static inline int ac_doublings(uint32_t low, uint32_t high, int *straddle)
{
    /* the 0x8000 caps this at 16, reached when low == high */
    int n = faac_clz32((low ^ high) << 16 | 0x8000u);
    /* below the first differing bit: how long low is all 1 and high all 0 */
    int e = faac_clz32(~((low & ~high) << n << 17));
    *straddle = e;
    return n + e;
}

/* Index of the last of n ascending keys that is <= key, or -1. */
static inline int ac_last_le(const uint16_t *run, int n, uint32_t key)
{
    const uint16_t *r = run;
    if (n <= 0)
        return -1;
    while (n > 1) {
        int half = n >> 1;
        r += r[half] <= key ? half : 0;
        n -= half;
    }
    return (int)(r - run) - (*r > key);
}

static inline int ac_page(uint32_t page)
{
    return usac_ac_page8[page >> 3] + usac_ac_page[page];
}

/* Run holding a first symbol's context; its model is the low 6 bits. */
static inline int ac_run_first(uint32_t ctx)
{
    int at = ac_page(ctx >> 8);
    return at + ac_last_le(usac_ac_run + at, ac_page((ctx >> 8) + 1) - at, (ctx & 255) << 8 | 255);
}

/* j >= 1; beyond the last half listed every context has the last model */
static inline int ac_model_later(uint32_t ctx, int j)
{
    int h = 2 * j - 2 + (int)(ctx >> 16);
    int at;
    if (h > USAC_AC_HALVES - 2) {
        h = USAC_AC_HALVES - 2;
        ctx = 65535;
    }
    at = usac_ac_half[h];
    at += ac_last_le(usac_ac_run + USAC_AC_RUNS0 + at, usac_ac_half[h + 1] - at, ctx & 65535);
    return usac_ac_model1[at];
}

/* Per-channel neighborhood carried between windows. All zero is valid. */
typedef struct {
    uint16_t lines;   /* window length act belongs to, 0 = none yet */
    uint8_t act[513]; /* one spare, so that pair i can look at i + 1 */
} UsacAcRow;


/* Turns the stored row into the previous row for a window of N lines, in place:
 * the direction is the one that reads each entry before replacing it. */
static inline void ac_row_begin(UsacAcRow *row, int N, bool reset)
{
    int old = row->lines, half = N >> 1, i;
    uint8_t *act = row->act;

    if (reset || old == 0)
        memset(act, 0, (size_t)half);
    else if (old != N)
        for (i = 0; i < half; i++) {
            int at = old > N ? i : half - 1 - i;
            act[at] = act[at * old / N];
        }
    act[half] = 0;
    row->lines = (uint16_t)N;
}
#endif
