/*
 * FAAD - Freeware Advanced Audio Decoder
 * Copyright (C) 2026 Nils Schimmelmann
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef FAAD_STATS_H
#define FAAD_STATS_H

#ifdef FAAD_STATS
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/* What a USAC access unit holds. Counters only, all of one type, so that a unit
 * can be added to the totals member by member, or dropped if it proves bad. */
typedef struct {
    uint64_t single, pair, lfe, ext, fill, preroll, drc;    /* elements */
    uint64_t fd, lpd;                                       /* channel frames by core mode */
    uint64_t acelp, tcx[3];                                 /* quarters; blocks of 1, 2 and 4 */
    uint64_t brief, tns, noise;                             /* transform channel frames */
    uint64_t plain, ms, real, complex_pred;                 /* bands of common-window pairs */
    uint64_t cues, sbr, headers, envelopes, harmonic, predictive, tes;
    uint64_t bits, core_bits, sbr_bits, cue_bits, ext_bits;
} faadUsacCounts;

typedef struct faadDecStats {
    unsigned int totalFrames;
    unsigned int elementCounts[8]; /* SCE,CPE,CCE,LFE,DSE,PCE,FIL,END */
    unsigned int nonEndTermination;
    bool haveLastChannels;
    unsigned int lastChannels;
    unsigned int channelCountChanges;
    unsigned int minChannels, maxChannels;
    unsigned int icsCount, tnsActiveFrames, shortBlockIcsCount;
    unsigned int sbrActiveFrames, sbrHeaderCount, sbrEnvelopeSum;
    unsigned int psActiveFrames;
    unsigned long totalBands, msBands, isBands, pnsBands;
    unsigned int escbookMagnitudeEscapes;
    unsigned int fillElementCount, fillElementPadBitsSum, fillElementMaxPad;
    unsigned int errorConcealmentFrames;

    /* This frame's bits by syntax part, reset per frame and written as the
     * 'B' dump record; the parts are disjoint, the remainder is element and
     * ics headers. */
    unsigned int frameSectBits, frameSfBits, frameSpecBits, frameAuxBits;
    unsigned int frameSbrBits, framePsBits, frameFillBits;

    faadUsacCounts usac, unit; /* totals, and the access unit being read */
    float drcMin, drcMax;      /* applied uniDRC gains, linear; 0 before the first */

    /* Decision dump, opened lazily from FAAD_DUMP. */
    FILE *dumpFile;
    bool dumpOpenTried;
} faadDecStats;

/* Diagnostics are global and intended for one stream at a
 * time. Successful decoder initialization resets the counters. */
extern faadDecStats g_faadStats;
#endif /* FAAD_STATS */

#endif /* FAAD_STATS_H */
