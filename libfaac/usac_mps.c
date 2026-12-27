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

/* Cues for a decoder that rebuilds two channels from one: level difference,
 * coherence and phase per band. */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "bitstream.h"
#include "ps_huff_tables.h"
#include "sbr_internal.h"
#include "usac.h"
#include "util.h"
#ifdef FAAC_STATS
#include "stats.h"
#endif

#if FAAC_ENCODER_USAC

#if FAAC_PARAMETRIC

/* A quarter frame this far above the frame's mean energy marks an attack. */
#define CUE_ATTACK_RATIO 2.5f

/* The coarser grids lose more level accuracy than their bits return. */
enum { CUE_STRIDE = 2, CUE_STRIDE_CODE = 1 };
enum { CLD = 0, ICC = 1, IPD = 2, CLD_MAX = 15, ICC_MAX = 7 };
enum { CUE_DEFAULT = 0, CUE_KEEP = 1, CUE_CODED = 3 };

const uint8_t usac_cue_edges[21] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 16, 18, 20, 23, 26, 30, 35, 41, 48, 64};

typedef struct { uint16_t code; uint8_t len; } CueCode;

/* The absolute first value of a frequency-coded set. */
static const CueCode first_cld[2 * CLD_MAX + 1] = {
    {0x52, 8}, {0xae, 9}, {0xaf, 9}, {0x28, 7}, {0x6e, 7}, {0x36, 6}, {0x1e, 5}, {0xe, 4},
    {0xc, 4}, {0xa, 4}, {0x2, 4}, {0x16, 5}, {0x12, 5}, {0x17, 5}, {0x0, 4}, {0x4, 4},
    {0x6, 4}, {0x8, 4}, {0x7, 4}, {0x3, 4}, {0x1, 4}, {0x1a, 5}, {0x13, 5}, {0x3e, 6},
    {0x16, 6}, {0x17, 6}, {0x6f, 7}, {0x2a, 7}, {0x56, 8}, {0x53, 8}, {0x3f, 6},
};
static const CueCode first_icc[ICC_MAX + 1] = {
    {0x1e, 5}, {0xe, 4}, {0x6, 3}, {0x0, 2}, {0x2, 2}, {0x1, 2}, {0x3e, 6}, {0x3f, 6},
};

static const CueCode first_ipd[8] = {
    {0x0, 1}, {0x6, 3}, {0x1c, 5}, {0x3e, 6}, {0x1d, 5}, {0x3f, 6}, {0x1e, 5}, {0x2, 2},
};
/* Steps modulo 8, over frequency and over time. */
static const CueCode step_ipd[2][8] = {
    {{0x0, 1}, {0x6, 3}, {0x1e, 5}, {0x3a, 6}, {0x3b, 6}, {0x1c, 5}, {0x1f, 5}, {0x2, 2}},
    {{0x0, 1}, {0x2, 2}, {0xe, 4}, {0x3e, 6}, {0x7e, 7}, {0x7f, 7}, {0x1e, 5}, {0x6, 3}},
};

void UsacCuesAnalyze(SbrStereo *s, bool silent, UsacCues *before)
{
    enum { LEFT, RIGHT, REAL, IMAG, SUMS };
    float sum[SUMS][USAC_CUE_GROUPS];
    float peak[USAC_CUE_GROUPS] = {0}, total[USAC_CUE_GROUPS] = {0};

    /* A decoder ramps to a frame's cues over its length, so they describe the
     * audio around its end. */
    memcpy(sum, s->cueCarry, sizeof(sum));
    memset(s->cueCarry, 0, sizeof(s->cueCarry));
    for (int p = 0; !silent && p < 4; p++) {
        float (*to)[USAC_CUE_GROUPS] = p < 2 ? sum : s->cueCarry;
        for (int g = 0; g < USAC_CUE_GROUPS; g++) {
            float quarter = 0.0f;
            for (int b = CUE_STRIDE * g; b < CUE_STRIDE * (g + 1); b++) {
                to[LEFT][g] += s->energy[0][p][b];
                to[RIGHT][g] += s->energy[1][p][b];
                to[REAL][g] += s->cross[p][b];
                to[IMAG][g] += s->crossIm[p][b];
                quarter += s->energy[0][p][b] + s->energy[1][p][b];
            }
            total[g] += quarter;
            if (quarter > peak[g])
                peak[g] = quarter;
        }
    }
    for (int g = 0; g < USAC_CUE_GROUPS; g++) {
        float l = sum[LEFT][g], r = sum[RIGHT][g], re = sum[REAL][g], im = sum[IMAG][g];
        float db = 10.0f * log10f((l + SBR_ENERGY_FLOOR) / (r + SBR_ENERGY_FLOOR));
        float mean = sqrtf(l * r) + SBR_ENERGY_FLOOR, icc = re / mean;
        int level = 0, i = 0, phase = 0;

        if (l + r < SBR_LOG_ENERGY_FLOOR) {
            icc = 1.0f;
        } else if (g < USAC_PHASE_GROUPS) {
            const float eighth = (float)M_PI / 4.0f;
            float angle = atan2f(im, re);
            phase = (int)lrintf(angle / eighth);
            float turned = sqrtf(re * re + im * im) * cosf(angle - eighth * (float)phase) / mean;
            /* A phase is worth its bits where it restores coherence. */
            if (turned - icc > 0.1f)
                icc = turned;
            else
                phase = 0;
        }
        /* The decorrelated part would smear an attack; the level and phase
         * keep its place. */
        if (4.0f * peak[g] > CUE_ATTACK_RATIO * total[g])
            icc = 1.0f;

        while (level < 2 * CLD_MAX && db >= 0.5f * (float)(ps_iid_db_fine[level] + ps_iid_db_fine[level + 1]))
            level++;
        while (i < ICC_MAX && icc < 0.5f * (ps_icc_invq[i] + ps_icc_invq[i + 1]))
            i++;
        before->cld[g] = (int8_t)(level - CLD_MAX);
        before->coherence[g] = (int8_t)i;
        before->phase[g] = (int8_t)(phase & 7);
    }
}

/* The code of a difference between two values of a cue. */
static CueCode step_code(int kind, int along, int step)
{
    /* Past this the level codes leave the pattern below, but plain values
     * are cheaper there. */
    enum { CLD_STEP_MAX = 6, UNUSABLE = 100 };
    int m = abs(step);

    if (kind == IPD)
        return step_ipd[along][step & 7];
    if (kind == CLD && m > CLD_STEP_MAX)
        return (CueCode){0, UNUSABLE};
    if (!m)
        return (CueCode){0, 1};
    /* The magnitude in ones, a zero, the sign. Only coherence gets to 7,
     * whose code needs no zero. */
    unsigned code = m == ICC_MAX ? (1u << m) - 1 : (1u << (m + 1)) - 2;
    return (CueCode){(uint16_t)(code << 1 | (step < 0)), (uint8_t)(m + 1 + (m != ICC_MAX))};
}

static void put_cue(BitStream *bs, const int8_t *cue, const int8_t *history, int kind, bool independent)
{
    static const uint8_t value_bits[] = {5, 3, 3};
    const CueCode *first = kind == CLD ? &first_cld[CLD_MAX + cue[0]] : kind == ICC ? &first_icc[cue[0]] : &first_ipd[cue[0]];
    int groups = kind == IPD ? USAC_PHASE_GROUPS : USAC_CUE_GROUPS;
    int width = value_bits[kind], bias = kind == CLD ? CLD_MAX : 0;
    int freq = first->len, time = 0, nonzero = 0, changed = 0;

    for (int g = 0; g < groups; g++) {
        nonzero |= cue[g];
        changed |= cue[g] ^ history[g];
        time += step_code(kind, 1, cue[g] - history[g]).len;
        if (g)
            freq += step_code(kind, 0, cue[g] - cue[g - 1]).len;
    }
    if (!nonzero || (!changed && !independent)) {
        PutBit(bs, nonzero ? CUE_KEEP : CUE_DEFAULT, 2);
        return;
    }
    PutBit(bs, CUE_CODED, 2);
    PutBit(bs, kind == IPD, 2);          /* a single set; only phases coarse */
    PutBit(bs, CUE_STRIDE_CODE, 2);
    int along = !independent && time < freq;
    int plain = groups * width < (along ? time : freq);
    PutBit(bs, (uint32_t)plain, 1);
    if (plain) {
        for (int g = 0; g < groups; g++)
            PutBit(bs, (uint32_t)(cue[g] + bias), width);
        return;
    }
    if (!independent)
        PutBit(bs, (uint32_t)along, 1);
    PutBit(bs, 0, 1);                    /* no pairs */
    if (!along)
        PutBit(bs, first->code, first->len);
    for (int g = !along; g < groups; g++) {
        CueCode c = step_code(kind, along, cue[g] - (along ? history[g] : cue[g - 1]));
        PutBit(bs, c.code, c.len);
    }
}

int UsacWriteCues(UsacEncoder *u, const UsacCues *cues, BitStream *bs)
{
    bool independent = UsacIndependent(u);
    int8_t (*from)[USAC_CUE_GROUPS] = u->pair.history[u->frame & 1].cues;
    int8_t (*to)[USAC_CUE_GROUPS] = u->pair.history[~u->frame & 1].cues;
    uint32_t start = bs->currentBit;

    if (!independent)
        PutBit(bs, 0, 1); /* cues may refer to the previous frame's */
    put_cue(bs, cues->cld, from[CLD], CLD, independent);
    put_cue(bs, cues->coherence, from[ICC], ICC, independent);
    int phases = 0;
    for (int g = 0; g < USAC_PHASE_GROUPS; g++)
        phases |= cues->phase[g];
    PutBit(bs, phases != 0, 1);
    if (phases) {
        PutBit(bs, 0, 1); /* no smoothing */
        put_cue(bs, cues->phase, from[IPD], IPD, independent);
    }
    memcpy(to[CLD], cues->cld, sizeof(to[CLD]));
    memcpy(to[ICC], cues->coherence, sizeof(to[ICC]));
    memcpy(to[IPD], cues->phase, sizeof(to[IPD]));
#ifdef FAAC_STATS
    g_faacStats.unit.cues = 1;
    g_faacStats.unit.phases = phases != 0;
    g_faacStats.unit.cue_bits = bs->currentBit - start;
#endif
    return (int)(bs->currentBit - start);
}

#endif

#endif
