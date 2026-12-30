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

#ifndef QUANTIZE_H
#define QUANTIZE_H

#include <limits.h>
#include "coder.h"
#include "faac_internal.h"

typedef struct
{
    float quality;
    int max_cbl;
    int max_cbs;
    int max_l;
    int pnslevel;
    float treble_slope;
    float tilt_nyquist_khz; /* Nyquist in kHz; the tilt knots are physical kHz */
    int mask_tuned;
    int sf_nudge;
    /* One short-window group for the frame: the frame after a size cut was
     * needed is likely to need one too, and fewer groups mean fewer
     * scalefactors. */
    int mergeGroups;
    /* Masking-target shape, set by QuantizeConfigureMask(). Untuned (VBR, LC mono,
     * multichannel and low rates) keeps the original formula. */
    float avg_weight;
    float loud_exponent;
    float peak_floor;
    /* HE below the tuned profile's reach, at a set rate, takes the onset gain
     * to the power 3/4. */
    int onset_soften;
    /* Bring coarse bands to their source's energy. HE-AAC v2 and AAC below
     * MATCH_MIN_RATE sound no better for it; xHE-AAC always does. */
    int match_energy;
} AACQuantCfg;

enum { MATCH_MIN_RATE = 10000 }; /* bits/s per channel; VBR has no rate */

/* Rounding bias for the x^(3/4) quantization: 0.4054f minimizes average
 * quantization error for a uniform distribution (ISO 14496-3 §8.3.5). */
#define MAGIC_NUMBER 0.4054f

/* Quality is a masking-target multiplier in percent of DEFQUAL, so MINQUAL
 * bounds how small a frame the rate control can ask for; at 10 it could not
 * reach an 8 kbps/ch budget. Nothing assumes a floor -- below the target a band
 * goes HCB_ZERO. */
enum {
    DEFQUAL = 100,
    MAXQUAL = 5000,
    MAXQUALADTS = MAXQUAL,
    MINQUAL = 1,
};

typedef struct
{
    float sum;      /* energy summed across group windows */
    float peak_energy; /* mean of the per-window peak energies */
    float own;      /* sum before a joint band's masking reference replaces it */
} BandEnergy;

void ResetCoderSections(CoderInfo *coderInfo);
/* work: SHARED_WORK_LEN */
int BlocQuant(CoderInfo *coderInfo, float *xr, AACQuantCfg *aacquantCfg, float *work);
void CalcBW(unsigned *bw, int rate, SR_INFO *sr, AACQuantCfg *aacquantCfg,
            int *sfbOffsetShort, int *sfbOffsetLong);
void BlocGroup(CoderInfo *coderInfo, float *xr, CoderInfo *ci_r, float *xr_r, AACQuantCfg *cfg);
void QuantizeInit(void);
/* Configure stream-specific masking values after CalcBW has resolved offsets. */
void QuantizeConfigureMask(AACQuantCfg *cfg, unsigned sample_rate,
                           unsigned long bitrate_per_ch, unsigned channels, int is_he);

#if FAAC_ENCODER_USAC
/* The quantizer's stages for a coder that plans its own bands (usac.c). */

/* Masking targets of group gnum, whose first window is group_start and whose
 * lines start at xr. Returns the silence energy of one line. */
float QuantizeGroupTargets(CoderInfo *coder, const float *xr, int gnum, int group_start,
                           const AACQuantCfg *cfg, BandEnergy *be, float *target);
/* QuantizeConfigureMask for USAC at a set rate; without one it is the same. */
void QuantizeConfigureMaskUsac(AACQuantCfg *cfg, unsigned sample_rate,
                               unsigned long bitrate_per_ch, unsigned channels, int is_sbr);
/* The gain exponent that gives a band its target. */
int QuantizeWantedGain(float target, float energy_per_window, int width);
/* Smooths and nudges the wanted scalefactors; INT_MIN marks bands not coded. */
void QuantizeSettleGains(const CoderInfo *coder, int *sel, int n, int base, int last_sf, int nudge);
/* Quantizes one group's band into out, laid out like xr. Returns the largest
 * magnitude; *sf receives the absolute scalefactor. */
int QuantizeBand(const CoderInfo *coder, const float *xr, int gnum, int sfb, int sfac, const BandEnergy *be,
                 int last_sf, int *out, int *sf);
/* last_sf before the first coded band. */
#define SF_CHAIN_UNSET INT_MIN
#endif

#endif
