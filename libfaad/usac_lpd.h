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

/* Linear-prediction (speech) mode of USAC. */
#ifndef USAC_LPD_H
#define USAC_LPD_H
#include "usac_common.h"
#include "usac_ac.h"

#define USAC_LPD_MAX_ALIAS 128

/* Aliasing correction next to a normal frame: 10^(gain/28) * line[]. */
typedef struct {
    uint8_t gain;
    int16_t line[USAC_LPD_MAX_ALIAS];
} UsacLpdAlias;

typedef struct {
    uint16_t lag;           /* index as sent */
    uint8_t gain;
    bool smooth;
    uint16_t pulses[4];
} UsacLpdSubframe;

/* Transform lines and aliasing lines, which are sent where a quarter's kind changes. */
#define USAC_LPD_MAX_LINES (1024 + USAC_LPD_MAX_ALIAS)

/* One parsed frame of one channel. */
typedef struct {
    uint8_t pulse_mode;
    bool post_filter;
    bool continues;         /* sent as following a frame of this mode */
    bool has_start_set;     /* set[0] was sent */
    bool mean_set1;         /* set[1] is the mean of its neighbors */
    bool start_brief;
    uint8_t start_gain;     /* both for an aliasing correction next to a normal frame */
    uint8_t span[4];        /* quarters of the block starting here, 0 = speech */
    uint8_t energy[4];
    uint8_t noise[4], gain[4];
    int16_t lines[4];       /* where a block's lines start in line[] */
    int16_t alias[4];       /* where the lines for a quarter's start are, or -1 */
    UsacLpdSubframe sub[4][4];
    float set[5][16];       /* frequencies at the frame's start and its quarters' ends */
    int16_t line[USAC_LPD_MAX_LINES];
} UsacLpdFrame;

/* Highest core rate in Hz, at most 30400: above that the format's lag table folds
 * over. A host that never goes that far saves state, 8 bytes per 63 Hz. */
#ifndef USAC_LPD_RATE_MAX
#define USAC_LPD_RATE_MAX 30400
#endif
#define USAC_LPD_LAG_MAX (6 * ((34 * USAC_LPD_RATE_MAX + 6400) / 12800) + 27) /* integer part */
#define USAC_LPD_PAST (512 - 64 + USAC_LPD_LAG_MAX)
#define USAC_LPD_EXC_PAST (USAC_LPD_LAG_MAX + 17)

/* Per channel, kept between frames. */
typedef struct {
    UsacLpdAlias alias;     /* what the first normal frame after this mode brought */
    uint16_t n;
    int16_t lag_shift;      /* what the core rate adds to the shortest lag */
    uint8_t last;           /* kind of the last block; 0 unless the previous frame was in this mode */
    float smooth_gain;
    float alias_gain;       /* the last transform block's, for its corrections */
    uint16_t block_len;
    float set[16];          /* frequencies at the end of the signal */
    float emphasis[32];     /* the last transform block's low-frequency gains, per 8 lines */
    float past[USAC_LPD_PAST]; /* output before the post filter */
    /* Excitation up to the end of the signal, then room for a subframe. After a
     * transform block the last n/8 before the end are not known yet; what a
     * correction adds there after windowing waits in their place. */
    float exc[USAC_LPD_EXC_PAST + 65];
    float comb[12 + 64];    /* post filter's harmonic noise estimate */
    uint16_t lag[8];        /* post filter parameters not used up yet */
    float pitch_gain[8];
} UsacLpdState;

/* n is 768 or 1024. */
void usac_lpd_init(UsacLpdState *st, int n, uint32_t core_rate);

/* Reads the gain and lines that end a normal frame's channel data; brief = eight
 * short windows, half the lines. Return 0, or -1 on bad data; safe on arbitrary
 * input. */
int usac_lpd_parse_alias(BitReader *bs, int n, bool brief, UsacLpdAlias *a);

/* q is scratch for n values. */
int usac_lpd_parse(BitReader *bs, int n, bool independent, UsacAcRow *row, int *q, UsacLpdFrame *f);

/* Decodes a parsed frame into out[0..n-1].
 * tail: NULL if the previous frame was in this mode; else what the previous normal
 * frame contributes to out, its last slope not yet windowed (n samples).
 * tail_brief: that frame had eight short windows. seed: noise generator state.
 * work is scratch for 2048 values. */
void usac_lpd_decode(UsacLpdState *st, const UsacLpdFrame *f, const float *tail,
                     bool tail_brief, uint32_t *seed, float *work, float *out);

/* First normal frame after this mode, brief if it has eight short windows. out
 * holds the first n samples of its inverse transform, complete except that the
 * first slope is not windowed, and receives the finished output. aliasing: the
 * frame brought st->alias. */
void usac_lpd_leave(UsacLpdState *st, bool brief, bool aliasing, float *out);
#endif
