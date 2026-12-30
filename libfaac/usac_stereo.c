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

#include <math.h>
#include <string.h>

#include "frame.h"
#include "huffdata.h"
#include "usac.h"
#include "util.h"

#if FAAC_ENCODER_USAC

/* Per channel. Above it the phases between the channels are worth their bits. */
enum { MERGE_MAX_BITRATE = 16000 };
/* Share of the sound that may differ by more than level and a delay: to begin
 * coding both channels as one, and to go on. A frame above the second is coded
 * as it is, and a few that average above the last end it. */
#define MERGE_BEGIN 0.08f
#define MERGE_END 0.115f
#define MERGE_WIDE 0.22f
/* Wide sound counts as this much at most, so that it is forgotten in 2 s. */
#define MERGE_MEMORY 0.16f
/* So little that levels alone explain the channels. */
#define SAME_PHASE 0.005f
/* Frames before the first decision, and from one wide frame to the next look. */
enum { MERGE_WAIT = 20, MERGE_PAUSE = 4 };

/* Coefficients are tenths; past 2 the mid is a poor predictor. */
enum { ALPHA_LIMIT = 20 };
_Static_assert(2 * ALPHA_LIMIT <= SF_DELTA, "a step between two alphas must have a code");

/* In nearly mono sound, what the mid cannot predict is left out of bands where
 * it is less than a tenth: at low rates its bits do more for the mid. */
#define NEARLY_MONO 0.96f
#define DROP_SHARE 0.1f

/* Bits a line, times what the channels share: noise put into left and right apart
 * would lose it. At low rates and in VBR those bits are worth more elsewhere. */
#define SHARED_NOISE 4.0f

typedef struct {
    float l, r, lr;     /* energies and cross product of left and right */
} PairEnergy;

static PairEnergy band_energies(const float *restrict l, const float *restrict r, int windows, int lo, int hi)
{
    float ll[4] = {0}, rr[4] = {0}, lr[4] = {0};
    for (int w = 0; w < windows; w++, l += BLOCK_LEN_SHORT, r += BLOCK_LEN_SHORT)
        for (int k = lo; k < hi; k += 4)
            for (int j = 0; j < 4; j++) {
                ll[j] += l[k + j] * l[k + j];
                rr[j] += r[k + j] * r[k + j];
                lr[j] += l[k + j] * r[k + j];
            }
    return (PairEnergy){ (ll[0] + ll[1]) + (ll[2] + ll[3]), (rr[0] + rr[1]) + (rr[2] + rr[3]),
                         (lr[0] + lr[1]) + (lr[2] + lr[3]) };
}

/* The share of a band's energy that alpha of the mid leaves of the side. */
static float unexplained(const PairEnergy *e, float alpha)
{
    float total = e->l + e->r, mid = total + 2.0f * e->lr, cross = e->l - e->r;
    float rest = total - 2.0f * e->lr + alpha * (alpha * mid - 2.0f * cross);

    return fmaxf(0.5f * rest / total, 0.0f);
}

/* Each band counts the same, however loud. A wide sound ends it at once; only
 * a second or so of nearly mono sound brings it back. */
static bool nearly_mono(UsacPair *pair, const PairEnergy *energy, int groups, int bands)
{
    PairEnergy sum[NSFB_LONG];
    float loudest = 0.0f, rest = 0.0f;
    int count = 0;

    for (int b = 0; b < bands; b++) {
        sum[b] = energy[b];
        for (int g = 1; g < groups; g++) {
            const PairEnergy *e = &energy[g * bands + b];
            sum[b].l += e->l;
            sum[b].r += e->r;
            sum[b].lr += e->lr;
        }
        loudest = fmaxf(loudest, sum[b].l + sum[b].r);
    }
    for (int b = 0; b < bands; b++) {
        const PairEnergy *e = &sum[b];
        float total = e->l + e->r, mid = total + 2.0f * e->lr;
        if (total > 1e-6f * loudest) {
            /* with next to no mid there is nothing to predict from */
            rest += mid > 1e-3f * total ? unexplained(e, (e->l - e->r) / mid) : 1.0f;
            count++;
        }
    }

    float now = count ? 1.0f - rest / (float)count : 1.0f;
    pair->alike = fminf(now, 0.9f * pair->alike + 0.1f * now);
    return pair->alike > NEARLY_MONO;
}

/* Coded as mid and the side less alpha of the mid, a band's noise reaches
 * left as (1 + alpha) mid + rest and right as (1 - alpha) mid - rest. Each of
 * the two gets half of what the more demanding output allows. */
static void joint_reference(const PairEnergy *e, float alpha, float *mid, float *rest)
{
    *mid = *rest = 0.5f * fminf(e->l, e->r);
    if (alpha != 0.0f) {
        float up = (1.0f + alpha) * (1.0f + alpha), down = (1.0f - alpha) * (1.0f - alpha);
        float floor = 1e-6f;
        *mid = 0.5f * fminf(e->l / fmaxf(up, floor), e->r / fmaxf(down, floor));
    }
}

/* Expected bits of a band of `width` lines, relative to coding left and right
 * apart. noise: share of a band's energy its quantizer leaves. */
static float joint_bits(const PairEnergy *e, float alpha, float noise, int width)
{
    float mid = 0.25f * (e->l + e->r + 2.0f * e->lr), side = 0.25f * (e->l + e->r - 2.0f * e->lr);
    float cross = 0.25f * (e->l - e->r);
    float rest = fmaxf(side + alpha * (alpha * mid - 2.0f * cross), 0.0f);
    float refMid, refRest, bits = 0.0f;

    mid = fmaxf(mid, 0.0f);
    joint_reference(e, alpha, &refMid, &refRest);
    if (mid > noise * refMid)
        bits += fast_log2(mid / (noise * refMid + 1e-9f));
    if (rest > noise * refRest)
        bits += fast_log2(rest / (noise * refRest + 1e-9f));
    /* left and right each lie 1 / noise above their quantizer's floor */
    return 0.5f * (float)width * (bits + 2.0f * fast_log2(noise));
}

static void apply_joint(float *restrict l, float *restrict r, int windows, int lo, int hi, float alpha, float rest)
{
    for (int w = 0; w < windows; w++, l += BLOCK_LEN_SHORT, r += BLOCK_LEN_SHORT)
        for (int k = lo; k < hi; k += 4)
            for (int j = k; j < k + 4; j++) {
                float m = 0.5f * (l[j] + r[j]), s = 0.5f * (l[j] - r[j]);
                l[j] = m;
                r[j] = rest * (s - alpha * m);
            }
}

/* Cross product and energies of four lines, over the windows of a group. */
typedef struct {
    float re, im, l, r;
} CrossSpectrum;

enum { CROSS_LINES = 4 };

static float dot(const float *a, const float *b)
{
    float p[CROSS_LINES];
    for (int j = 0; j < CROSS_LINES; j++)
        p[j] = a[j] * b[j];
    return (p[0] + p[1]) + (p[2] + p[3]);
}

/* The MDCT first, then the MDST, which lies FRAME_LEN behind. */
static void add_cross_spectra(CrossSpectrum *restrict x, const float *restrict l, const float *restrict r, int count)
{
    for (int part = 0; part < 2; part++)
        for (int i = 0; i < count; i++) {
            const float *a = l + part * FRAME_LEN + i * CROSS_LINES, *b = r + part * FRAME_LEN + i * CROSS_LINES;
            const float *turned = r + (1 - part) * FRAME_LEN + i * CROSS_LINES;
            x[i].re += dot(a, b);
            x[i].im += (part ? -1.0f : 1.0f) * dot(a, turned);
            x[i].l += dot(a, a);
            x[i].r += dot(b, b);
        }
}

static void add_to(CrossSpectrum *sum, const CrossSpectrum *x, int count)
{
    for (int i = 0; i < count; i++) {
        sum->re += x[i].re;
        sum->im += x[i].im;
        sum->l += x[i].l;
        sum->r += x[i].r;
    }
}

/* The share of a band that is not one sound in both channels. A delay turns the
 * phase between them by the same angle from each four lines to the next. */
static float unlike_share(const CrossSpectrum *x, int count)
{
    float re = 0.0f, im = 0.0f, most = 1e-20f, here = sqrtf(x->l * x->r);

    for (const CrossSpectrum *end = x + count; x < end; x++) {
        float next = sqrtf(x[1].l * x[1].r);
        re += x[0].re * x[1].re + x[0].im * x[1].im;
        im += x[0].im * x[1].re - x[0].re * x[1].im;
        most += here * next;
        here = next;
    }
    return 1.0f - fminf(sqrtf(sqrtf(re / most * re / most + im / most * im / most)), 1.0f);
}

/* Whether sound like this is coded as one signal from here on. */
static bool keep_merging(UsacPair *pair, float unlike, float weight)
{
    if (weight <= 0.0f)
        return pair->merging;
    if (!pair->heard) {
        pair->slow.weight = 10.0f * weight;
        pair->slow.unlike = MERGE_MEMORY * pair->slow.weight;
    }
    pair->heard = min(pair->heard + 1, MERGE_WAIT);
    pair->slow.weight = 0.985f * pair->slow.weight + weight;
    pair->slow.unlike = fminf(0.985f * pair->slow.unlike + unlike, MERGE_MEMORY * pair->slow.weight);
    pair->fast.weight = 0.8f * pair->fast.weight + weight;
    pair->fast.unlike = 0.8f * pair->fast.unlike + unlike;

    float slow = pair->slow.unlike / pair->slow.weight, fast = pair->fast.unlike / pair->fast.weight;
    if (pair->merging && (slow > MERGE_END || fast > MERGE_WIDE)) {
        pair->slow.unlike = MERGE_MEMORY * pair->slow.weight;
        return false;
    }
    return pair->merging || (pair->heard == MERGE_WAIT && fmaxf(slow, fast) < MERGE_BEGIN);
}

/* Makes the left channel's band the one signal, scaled so that both channels
 * come out at their levels when alpha predicts them. What rounding alpha leaves
 * goes to the next band, for a balance that is right as a whole. */
static int merge_band(const CrossSpectrum *band, float *l, const float *r, int windows, int lo, int hi, float *left, bool right)
{
    float el = band->l, er = band->r, total = el + er;

    if (total <= 1e-10f)
        return 0;
    /* near silence a channel has little but its own noise */
    if (right ? er < 0.01f * el : el < 0.01f * er)
        right = !right;

    float gl = sqrtf(el), gr = sqrtf(er);
    float want = 10.0f * (gl - gr) / (gl + gr) + *left;
    int tenths = clamp_int((int)lrintf(want), -10, 10);
    *left = want - (float)tenths;
    float alpha = 0.1f * (float)tenths, scale = sqrtf(0.5f * total / ((right ? er : el) * (1.0f + alpha * alpha)));
    const float *from = right ? r : l;
    for (int w = 0; w < windows; w++)
        for (int k = lo; k < hi; k += CROSS_LINES) {
            float *to = l + w * BLOCK_LEN_SHORT + k;
            const float *in = from + w * BLOCK_LEN_SHORT + k;
            for (int j = 0; j < CROSS_LINES; j++)
                to[j] = scale * in[j];
        }
    return tenths;
}

static void merge_pair(CoderInfo *cl, CoderInfo *cr, UsacPair *pair, float *l, float *r, float *work)
{
    enum { CROSSES = FRAME_LEN / CROSS_LINES + 1, BANDS = MAX_SCFAC_BANDS / 2 };
    CrossSpectrum *cross = (CrossSpectrum *)work, *band = cross + CROSSES, all = {0};
    _Static_assert((CROSSES + BANDS) * sizeof(*cross) <= SHARED_WORK_LEN * sizeof(*work), "all sums must fit the shared buffer");
    int n = cl->sfbn, stride = (n + 1) / 2, used = cl->sfb_offset[n] / CROSS_LINES;
    float unlike = 0.0f, weight = 0.0f, left = 0.0f;

    cr->empty = false;
    if (cl->block_type != cr->block_type)
        return;
    memset(cross, 0, (CROSSES + BANDS) * sizeof(*cross));
    for (int g = 0, w = 0; g < cl->groups.n; g++) {
        CrossSpectrum *x = cross + w * (BLOCK_LEN_SHORT / CROSS_LINES);
        for (int end = w + cl->groups.len[g]; w < end; w++)
            add_cross_spectra(x, l + w * BLOCK_LEN_SHORT, r + w * BLOCK_LEN_SHORT, used);
    }
    for (int g = 0, start = 0; g < cl->groups.n; start += cl->groups.len[g++])
        for (int p = 0; p < stride; p++) {
            int lo = cl->sfb_offset[2 * p] / CROSS_LINES, hi = cl->sfb_offset[min(2 * p + 2, n)] / CROSS_LINES;
            const CrossSpectrum *x = cross + start * (BLOCK_LEN_SHORT / CROSS_LINES) + lo;
            CrossSpectrum *sum = &band[g * stride + p];
            add_to(sum, x, hi - lo);
            add_to(&all, sum, 1);
            float e = sum->l + sum->r;
            /* 50 dB down, it is the noise between words */
            if (e <= 1e-5f * pair->peak)
                continue;
            float root = sqrtf(sqrtf(e)), share = root * sqrtf(root);
            weight += share;
            /* narrow bands need their neighbors to tell */
            int steps = max(hi - lo, 3), back = max(lo + steps - (used - 1), 0);
            unlike += share * unlike_share(x - min(back, lo), steps);
        }
    pair->peak = fmaxf(pair->peak, all.l + all.r);
    /* Opposite channels are a wide sound too, and would add up in mono. */
    if (all.re < -0.25f * (all.l + all.r))
        unlike = weight;
    /* A change of side may turn the phase over, so it takes 6 dB. */
    pair->loudL = 0.9f * pair->loudL + all.l;
    pair->loudR = 0.9f * pair->loudR + all.r;
    float hold = !pair->merging ? 1.0f : pair->right ? 0.25f : 4.0f;
    pair->right = pair->loudR > hold * pair->loudL;

    pair->merging = keep_merging(pair, unlike, weight);
    if (!pair->merging && pair->heard == MERGE_WAIT && unlike > MERGE_BEGIN * weight)
        pair->pause = MERGE_PAUSE;
    /* against the usual weight, or the noise between words would count as wide */
    cr->empty = pair->merging && unlike <= MERGE_END * fmaxf(weight, 0.015f * pair->slow.weight);
    if (!cr->empty)
        return;
    for (int g = 0, start = 0; g < cl->groups.n; start += cl->groups.len[g++])
        for (int p = 0; p < stride; p++) {
            int lo = cl->sfb_offset[2 * p], at = start * BLOCK_LEN_SHORT;
            pair->alpha[g * stride + p] = (int8_t)merge_band(&band[g * stride + p], l + at, r + at,
                                                            cl->groups.len[g], lo, cl->sfb_offset[min(2 * p + 2, n)],
                                                            &left, pair->right);
        }
    memset(r, 0, FRAME_LEN * sizeof(*r));
}

bool UsacNeedsPhase(const float *l, const float *r)
{
    float unlike = 0.0f, all = 0.0f;

    for (int k = 0; k < FRAME_LEN; k += CROSS_LINES) {
        float same = fabsf(dot(l + k, r + k)), most = sqrtf(dot(l + k, l + k) * dot(r + k, r + k));
        float weight = sqrtf(most);
        all += weight * most;
        unlike += weight * (most - same);
    }
    return unlike > SAME_PHASE * all;
}

bool UsacLooksAtPair(const faacEncStruct *h)
{
    return h->usac && h->config.bitRate && h->config.bitRate <= MERGE_MAX_BITRATE
        && h->config.jointmode == JOINT_MIXED && !h->usac->pair.pause;
}

void UsacMergePair(faacEncStruct *h, CoderInfo *coder)
{
    if (h->elements[0].type != ID_CPE)
        return;
    UsacPair *pair = &h->usac->pair;
    if (UsacLooksAtPair(h))
        merge_pair(&coder[0], &coder[1], pair, h->freqBuff[0], h->freqBuff[1], h->gpsyInfo.sharedWorkBuffLong);
    pair->pause = max(pair->pause - 1, 0);
}

#if MAX_CHANNELS >= 2
void UsacStereo(faacEncStruct *h, CoderInfo *coder)
{
    AACElement *el = &h->elements[0];
    if (el->type != ID_CPE)
        return;
    UsacPair *pair = &h->usac->pair;
    CoderInfo *cl = coder, *cr = coder + 1;
    float *l = h->freqBuff[0], *r = h->freqBuff[1];
    float noise = 0.1f;

    pair->msMode = USAC_MS_NONE;
    /* Block switching keeps the two channels in step. */
    el->common_window = cl->block_type == cr->block_type;
    if (!el->common_window || h->config.jointmode == JOINT_NONE)
        return;

    if (cr->empty) {
        pair->msMode = USAC_MS_PREDICT;
        cr->tnsInfo = cl->tnsInfo;
#ifdef FAAC_STATS
        memset(pair->sideOut, 1, sizeof(pair->sideOut));
#endif
        return;
    }

    PairEnergy *energy = (PairEnergy *)h->gpsyInfo.sharedWorkBuffLong;
    _Static_assert(MAX_SCFAC_BANDS * sizeof(*energy) <= SHARED_WORK_LEN * sizeof(float), "all bands must fit the shared buffer");
    bool midOnly[MAX_SCFAC_BANDS / 2] = {false};
    int n = cl->sfbn, stride = (n + 1) / 2;
    bool used = false;

    for (int g = 0, start = 0; g < cl->groups.n; start += cl->groups.len[g++]) {
        const float *gl = l + start * BLOCK_LEN_SHORT, *gr = r + start * BLOCK_LEN_SHORT;

        cl->refTotal[g] = cr->refTotal[g] = 0.0f;
        for (int b = 0; b < n; b++) {
            PairEnergy *e = &energy[g * n + b];
            *e = band_energies(gl, gr, cl->groups.len[g], cl->sfb_offset[b], cl->sfb_offset[b + 1]);
            cl->refTotal[g] += e->l;
            cr->refTotal[g] += e->r;
        }
    }
    bool dropping = nearly_mono(pair, energy, cl->groups.n, n);
    int sharedFrom = h->config.bitRate > MERGE_MAX_BITRATE ? UsacNoiseStart(cl) : FRAME_LEN;

    for (int g = 0; g < cl->groups.n; g++) {
        int len = cl->groups.len[g];
        for (int p = 0, below = 0; p < stride; p++) {
            float cost[2] = {0};    /* without alpha, with it */
            PairEnergy sum = {0};
            int8_t *alpha = &pair->alpha[g * stride + p];
            int end = min(2 * p + 2, n), a = 0;

            for (int b = 2 * p; b < end; b++) {
                const PairEnergy *e = &energy[g * n + b];
                sum.l += e->l;
                sum.r += e->r;
                sum.lr += e->lr;
            }
            float mid = sum.l + sum.r + 2.0f * sum.lr, cross = sum.l - sum.r;
            if (mid > 0.0f)
                a = clamp_int((int)lrintf(10.0f * cross / mid), -ALPHA_LIMIT, ALPHA_LIMIT);
            for (int i = 0; i <= (a != 0); i++)
                for (int b = 2 * p; b < end; b++)
                    cost[i] += joint_bits(&energy[g * n + b], 0.1f * (float)(i * a), noise,
                                          len * (cl->sfb_offset[b + 1] - cl->sfb_offset[b]));
            if (cl->sfb_offset[2 * p] >= sharedFrom) {
                int lines = len * (cl->sfb_offset[end] - cl->sfb_offset[2 * p]);
                float shared = SHARED_NOISE * (float)lines * sum.lr * sum.lr / (sum.l * sum.r + 1e-9f);
                /* only alpha gives both channels their part */
                cost[0] -= a ? 0.7f * shared : shared;
                cost[1] -= shared;
            }
            bool drop = dropping && mid > 0.0f && unexplained(&sum, 0.1f * (float)a) < DROP_SHARE;
            cost[0] += (float)book12[SF_DELTA - below].len;
            cost[1] += (float)book12[SF_DELTA + a - below].len;
            if (!drop && cost[0] <= cost[1])
                a = 0;
            midOnly[g * stride + p] = drop;
            if (drop || fminf(cost[0], cost[1]) < 0.0f) {
                *alpha = (int8_t)a;
                used = true;
                below = a;
            } else {
                *alpha = USAC_ALPHA_UNUSED;
                below = 0;
            }
        }
    }
    cl->useRef = cr->useRef = 1;

    if (used)
        pair->msMode = USAC_MS_PREDICT;
#ifdef FAAC_STATS
    memcpy(pair->sideOut, midOnly, sizeof(pair->sideOut));
#endif
    cl->msPeer = cl->msEl;
    cr->msPeer = cr->msEl;
    for (int g = 0, start = 0; g < cl->groups.n; start += cl->groups.len[g++]) {
        /* The mid carries the right channel too: a far quieter left one must not mute it. */
        if (used && cl->refTotal[g] < 1e-3f * cr->refTotal[g])
            cl->refTotal[g] = cr->refTotal[g];
        for (int b = 0; b < n; b++) {
            int k = g * n + b, a = pair->alpha[g * stride + b / 2];
            if (a == USAC_ALPHA_UNUSED)
                continue;
            float alpha = 0.1f * (float)a;
            /* The quantizer halves this again. */
            joint_reference(&energy[k], alpha, &cl->msEl[k], &cr->msEl[k]);
            cl->msEl[k] *= 2.0f;
            cr->msEl[k] *= 2.0f;
            apply_joint(l + start * BLOCK_LEN_SHORT, r + start * BLOCK_LEN_SHORT, cl->groups.len[g],
                        cl->sfb_offset[b], cl->sfb_offset[b + 1], alpha, midOnly[g * stride + b / 2] ? 0.0f : 1.0f);
        }
    }
}
#endif

#endif
