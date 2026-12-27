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

#ifndef FAAC_STATS_H
#define FAAC_STATS_H

#ifdef FAAC_STATS
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if FAAC_ENCODER_USAC
/* What a USAC access unit holds, as last written; counters of one type, so that
 * the unit sent can be added to the totals member by member. */
typedef struct {
    uint64_t transform, speech, acelp, tcx[3];  /* frames; quarters; blocks of 1, 2 and 4 */
    uint64_t fd, tns, noise;                    /* transform channel frames */
    uint64_t noise_bands, filled;               /* bands of channels with noise filling */
    uint64_t pair_bands, predicted, side_out;   /* bands of common-window pairs */
    uint64_t cues, phases, cue_bits;
    uint64_t padding;
} faacUsacCounts;

/* Block loudness is collected from the absolute gate up, in tenths of a dB. */
#define STATS_LOUDNESS_FLOOR (-70)
enum { STATS_LOUDNESS_BINS = 800 };
#endif

typedef struct faacEncStats {
    unsigned int totalFrames;
    unsigned int transientFrames;
    unsigned int shortChannels;
    unsigned int shortSplitChannels;
    unsigned long shortGroupSum;
    double totalQuality;

    unsigned long totalBands;
    unsigned long msBands;
    unsigned long isBands;
    unsigned long pnsBands;

    unsigned int longBlocks;
    unsigned int longBlocksTNS;

    unsigned int sbrFrames;
    unsigned int sbrTransientFrames;
    unsigned long sbrInvfSum;
    unsigned long sbrInvfCount;

    unsigned int psFrames;
    unsigned int psLowBandFrames;
    unsigned int psOneEnvelopeFrames;
    unsigned int psIccFrames;
    unsigned int psPhaseFrames;
    unsigned long psPayloadBits;
    unsigned int psRefMismatchFrames, psHeaderFrames;
    unsigned long psHdrBits, psIidBits, psIccBits, psExtBits, psPadBits, psWrapBits;

    double totalAttack;
    float maxAttack;
    unsigned long attackCount;

    unsigned int peakRetryFrames;
    unsigned int peakZeroFrames;
    unsigned int peakRefits;

    /* Bit reservoir (CBR). An underflow means the declared fullness is false;
       stuffing bits are the mode's cost. */
    float minResFill;
    unsigned int resFrames;
    unsigned int resBoundRetryFrames;
    unsigned int resUnderflowFrames;
    double resStuffBits;
    double resTotalBits;

    double totalBalanceRatio;
    float minBalanceRatio;
    float maxBalanceRatio;
    unsigned int balanceFrames;

    /* Rate-control quality clamp: is the loop's authority exhausted? A frame
       that overshoots its bit target while quality already sits on MINQUAL is
       floor-limited -- the controller has nothing left to give and no amount of
       loop tuning can recover the bits. One that overshoots off the floor is
       loop-limited, and the gain/damping are then fair game. */
    unsigned int minqualFrames;
    unsigned int maxqualFrames;
    unsigned int overshootFrames;
    unsigned int minqualOvershootFrames;

    /* Signed frame bit error (totalBits - desbits), split by sign, so the mean
       miss on each side is separable from how often each side occurs. */
    double sumOverBits;
    double sumUnderBits;
    double sumDesBits;
    unsigned int underFrames;

#if FAAC_ENCODER_USAC
    faacUsacCounts usac, unit; /* totals, and the access unit being written */
    unsigned int drcFrames;
    int drcMin, drcMax;        /* gain codes sent, 0.25 dB */
    unsigned int loudness[STATS_LOUDNESS_BINS];
    double blockPower;          /* K-weighted squares of the 400 ms block being filled */
    unsigned int blockSamples, blockSize;
#endif
} faacEncStats;

extern faacEncStats g_faacStats;

#ifdef __cplusplus
}
#endif

#endif /* FAAC_STATS */

#endif /* FAAC_STATS_H */
