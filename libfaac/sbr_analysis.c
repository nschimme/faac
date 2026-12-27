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

#include "blockswitch.h"
#include "sbr.h"
#include "sbr_analysis.h"
#include "sbr_internal.h"
#include "util.h"
#include <string.h>

#if FAAC_ENCODER_SBR

/* Envelope border in QMF slots, for binning the per-slot energies. The first
 * envelope also takes slots before tEnv[0] and the last the ones after its
 * end, so no slot's energy is dropped. Computed on demand: an array of them
 * is vectorized into more code than the whole analysis it serves. */
static inline int env_border(const SignalAnalysis *sa, int e, int num_slots)
{
    if (e == 0) return 0;
    if (e == sa->numEnvelopes) return num_slots;
    return sa->tEnv[e] * num_slots / SBR_NUM_TIME_SLOTS;
}

/* How much louder than the slots before it an attack is, and what they hold at least. */
#define SBR_ATTACK_RATIO    32.0f
#define SBR_ATTACK_FLOOR    1e4f
#define SBR_ATTACK_SLOTS    6
/* From the middle of the first slot's QMF window to the frame. */
#define SBR_ATTACK_DELAY    (SBR_QMF_HIST_LEN - 5 * SBR_QMF_BANDS_64)
#define SBR_SLOT_LEN        (2 * SBR_QMF_BANDS_64)
#define SBR_SLOTS_BEFORE    2

/* The time slot where the treble jumps most, on the even grid of envelope
 * borders; 0 if nowhere enough. */
static int find_attack(float *const fullPtrs[], int nch, const bool *isLfe)
{
    float best = SBR_ATTACK_RATIO;
    int attack = 0;

    (void)isLfe;
    for (int ch = 0; ch < nch; ch++) {
#if MAX_CHANNELS >= 6
        if (isLfe[ch]) continue;
#endif
        float energy[SBR_SLOTS_BEFORE + SBR_NUM_TIME_SLOTS];
        const float *p = fullPtrs[ch] - SBR_ATTACK_DELAY - SBR_SLOTS_BEFORE * SBR_SLOT_LEN;
        for (int t = 0; t < SBR_SLOTS_BEFORE + SBR_NUM_TIME_SLOTS; t++, p += SBR_SLOT_LEN) {
            float sum = 0.0f;
            for (int n = 0; n < SBR_SLOT_LEN; n++) {
                float d = p[n] - 2.0f * p[n - 1] + p[n - 2];
                sum += d * d;
            }
            energy[t] = sum;
        }
        for (int t = SBR_SLOTS_BEFORE + 1; t < SBR_SLOTS_BEFORE + SBR_NUM_TIME_SLOTS; t++) {
            int from = max(t - SBR_ATTACK_SLOTS, 0);
            float before = 0.0f;
            for (int i = from; i < t; i++)
                before += energy[i];
            float ratio = energy[t] / (before / (float)(t - from) + SBR_ATTACK_FLOOR);
            if (ratio > best) {
                best = ratio;
                attack = (t - SBR_SLOTS_BEFORE) & ~1;
            }
        }
    }
    return attack;
}

/* Borders at the attack and two slots after it, so that its level neither
 * spreads forward nor fades late. Steps can only be 2, 4, 6 or 8 slots. */
static void attack_grid(SignalAnalysis *sa, int attack)
{
    static const uint8_t borders[][SBR_MAX_ENVELOPES + 1] = {
        { 0, 2, 4, 8, 16 },
        { 0, 4, 6, 10, 16 },
        { 0, 6, 8, 12, 16 },
        { 0, 8, 10, 14, 16 },
        { 0, 8, 10, 12, 16 },
        { 0, 8, 12, 14, 16 },
        { 0, 8, 14, 16 },
    };
    const uint8_t *row = borders[attack / 2 - 1];

    sa->frameClass = SBR_FRAME_CLASS_VARFIX;
    sa->numEnvelopes = row[SBR_MAX_ENVELOPES] ? SBR_MAX_ENVELOPES : SBR_MAX_ENVELOPES - 1;
    for (int e = 0; e <= sa->numEnvelopes; e++)
        sa->tEnv[e] = row[e];
}

/* Multi-pass signal analysis: transient detection, temporal grid selection,
 * and subband energy accumulation. SBR_QMF_HIST_LEN samples precede each frame. */
void SbrAnalyze(SignalAnalysis *sa, float *fullPtrs[], int nch, const bool *isLfe, int numSamples, struct SBRInfo *sbr, float *work)
{
#if MAX_CHANNELS < 6
    (void)isLfe;
#endif
    (void)work; /* only for Parametric Stereo */
    int num_slots = numSamples / SBR_QMF_BANDS_64;

    /* The strongest attack of any channel shapes the shared envelope grid. */
    int attack = find_attack(fullPtrs, nch, isLfe);
    if (attack) {
        attack_grid(sa, attack);
    } else {
        int ne = sbr->numEnvFixFix;
        sa->numEnvelopes = ne;
        sa->frameClass = SBR_FRAME_CLASS_FIXFIX;
        for (int e = 0; e <= ne; e++)
            sa->tEnv[e] = e * SBR_NUM_TIME_SLOTS / ne;
    }

    /* Slots analyzed per envelope, for power normalization: the multiples of
     * the decimation factor below each border. */
    for (int e = 0; e < sa->numEnvelopes; e++) {
        int n = (env_border(sa, e + 1, num_slots) + FAAC_SBR_DECIMATION - 1) / FAAC_SBR_DECIMATION
              - (env_border(sa, e, num_slots) + FAAC_SBR_DECIMATION - 1) / FAAC_SBR_DECIMATION;
        sa->envSampled[e] = n < 1 ? 1 : n;
    }

    if (sbr) {
#if FAAC_PARAMETRIC
        if (PsIsActive(sbr)) {
            SbrStereo *stereo = sbr->stereo;
            const float *left = fullPtrs[0] - SBR_QMF_HIST_LEN, *right = fullPtrs[1] - SBR_QMF_HIST_LEN;
            memset(sa->ch[0].bandE, 0, sizeof(sa->ch[0].bandE));
            memset(stereo->energy, 0, sizeof(stereo->energy));
            memset(stereo->cross, 0, sizeof(stereo->cross));
            memset(stereo->crossIm, 0, sizeof(stereo->crossIm));
            float (*low)[3][44][2] = (float (*)[3][44][2])work;
            float *lr = (float *)(low + 2), *li = lr + 64, *rr = li + 64, *ri = rr + 64;
            _Static_assert(2 * sizeof(*low) + 4 * 64 * sizeof(float) <= SHARED_WORK_LEN * sizeof(float),
                           "the low bands and a slot of each channel must fit the shared buffer");
            for (int ch = 0; ch < 2; ch++)
                for (int k = 0; k < 3; k++)
                    memcpy(low[ch][k], stereo->hybrid.history[ch][k], sizeof(stereo->hybrid.history[ch][k]));
            for (int slot = 0; slot < num_slots + 6; slot++) {
                int sampled = slot < num_slots && slot % FAAC_SBR_DECIMATION == 0;
                SbrQmfAnalysisComplex(sbr, left + slot * 64, lr, li, 0, sampled ? 64 : 3);
                SbrQmfAnalysisComplex(sbr, right + slot * 64, rr, ri, 0, sampled ? 64 : 3);
                for (int k = 0; k < 3; k++) {
                    low[0][k][slot+6][0]=lr[k]; low[0][k][slot+6][1]=li[k];
                    low[1][k][slot+6][0]=rr[k]; low[1][k][slot+6][1]=ri[k];
                }
                if (!sampled) continue;
                int e = 0;
                while (e + 1 < sa->numEnvelopes &&
                       slot >= env_border(sa, e + 1, num_slots)) e++;
                int p = slot * 4 / num_slots;
                static const unsigned char edges20[13] = {3,4,5,6,7,8,9,11,14,18,23,35,64};
                const unsigned char *edges = edges20;
                float share = 0.5f; /* of the pair's energy in the carrier */
#if FAAC_ENCODER_USAC
                if (SbrIsUsac(sbr)) {
                    edges = usac_cue_edges;
                    share = 1.0f;
                }
#endif
                int band = 8;
                for (int k = 0; k < 64; k++) {
                    sa->ch[0].bandE[e][k] +=
                        share * (lr[k]*lr[k]+li[k]*li[k]+rr[k]*rr[k]+ri[k]*ri[k]);
                    if (k < 3) continue;
                    /* Band edges are monotonic in k. */
                    while (k >= edges[band-7]) band++;
                    stereo->energy[0][p][band] += lr[k]*lr[k]+li[k]*li[k];
                    stereo->energy[1][p][band] += rr[k]*rr[k]+ri[k]*ri[k];
                    stereo->cross[p][band] += lr[k]*rr[k]+li[k]*ri[k];
                    stereo->crossIm[p][band] += li[k]*rr[k]-lr[k]*ri[k];
                }
            }
            PsHybridAnalyze(&stereo->hybrid, low, stereo->energy, stereo->cross, stereo->crossIm, num_slots);
            for (int ch = 0; ch < 2; ch++)
                for (int k = 0; k < 3; k++)
                    memcpy(stereo->hybrid.history[ch][k], low[ch][k] + num_slots,
                           sizeof(stereo->hybrid.history[ch][k]));
            return;
        }
#endif
    /* Pass 2: subband analysis, accumulating QMF band energy per envelope.
     * Only [kx, k2) feeds the quantizer, so skip bands below kx. */
        int kx = sbr->kx;
        int kEnd = sbr->k2;
        for (int ch = 0; ch < nch; ch++) {
#if MAX_CHANNELS >= 6
            if (isLfe[ch]) continue;
#endif
            memset(sa->ch[ch].bandE, 0, (size_t)sa->numEnvelopes * sizeof(sa->ch[ch].bandE[0]));

            const float *from = fullPtrs[ch] - SBR_QMF_HIST_LEN;
            for (int e = 0; e < sa->numEnvelopes; e++) {
                int end = env_border(sa, e + 1, num_slots);
                for (int slot = env_border(sa, e, num_slots); slot < end; slot++) {
#if FAAC_SBR_DECIMATION > 1
                    if (slot % FAAC_SBR_DECIMATION != 0) continue;
#endif
                    SbrQmfAnalysis(sbr, from + slot * SBR_QMF_BANDS_64, sa->ch[ch].bandE[e], kx, kEnd);
                }
            }
        }
    }
}

#endif
