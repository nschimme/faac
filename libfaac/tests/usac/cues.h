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

/* libfaad's reader of stereo cues, for tests of the encoder. Its headers and
 * libfaac's do not mix, so this one has types of its own. */
#ifndef TEST_CUES_H
#define TEST_CUES_H
#include <stdbool.h>
#include <stdint.h>

enum { TEST_CUE_BANDS = 28 };

typedef struct {
    _Alignas(uint32_t) uint8_t state[128];  /* the reader's, zero at the start */
    int8_t cld[TEST_CUE_BANDS], icc[TEST_CUE_BANDS], ipd[TEST_CUE_BANDS]; /* of the first set */
    bool has_ipd;
} TestCues;

/* Reads the cues that start at a bit of data. Returns the bits read, 0 for
 * invalid data. */
uint32_t test_read_cues(TestCues *c, const uint8_t *data, uint32_t len, uint32_t bit, int phase_bands, bool independent);
#endif
