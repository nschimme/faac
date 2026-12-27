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
#include <stdbool.h>
#include <string.h>

#include "coder.h"
#include "filtbank.h"
#include "filtbank_tables.h"
#include "frame.h"
#include "fft.h"
#include "util.h"

void FilterBankTablesInit(void)
{
    build_filtbank_tables();
}

/* SBR analysis looks back beyond the frame of input. */
static unsigned int inputHistory(const faacEncStruct *hEncoder)
{
    if (!IsSBR(hEncoder->config.aacObjectType))
        return 0;
    return SBR_QMF_HIST_LEN + (IsPS(hEncoder->config.aacObjectType) ? PS_CARRIER_DELAY : 0);
}

int FilterBankInit(faacEncStruct* hEncoder)
{
    unsigned int channel, history = inputHistory(hEncoder);

    /* Each holds in turn a frame of input and the windowed block, both at most
     * 2*FRAME_LEN, then the spectrum with up to DATASIZE codewords behind it. */
    for (channel = 0; channel < hEncoder->numChannels; channel++) {
        float *block = (float *)AllocMemory((history + FRAME_LEN + DATASIZE) * sizeof(float));
        if (!block) return 0;
        memset(block, 0, history * sizeof(float));
        hEncoder->freqBuff[channel] = block + history;
        hEncoder->coderInfo[channel].s = (uint32_t *)(block + history + FRAME_LEN);
    }

    hEncoder->gpsyInfo.sharedWorkBuffLong = (float*)AllocMemory(2*BLOCK_LEN_LONG*sizeof(float));
    return hEncoder->gpsyInfo.sharedWorkBuffLong != NULL;
}

void FilterBankEnd(faacEncStruct* hEncoder)
{
    unsigned int channel;

    for (channel = 0; channel < hEncoder->numChannels; channel++) {
        if (hEncoder->freqBuff[channel]) FreeMemory(hEncoder->freqBuff[channel] - inputHistory(hEncoder));
    }

    if (hEncoder->gpsyInfo.sharedWorkBuffLong) FreeMemory(hEncoder->gpsyInfo.sharedWorkBuffLong);
}

/* Four ICS window sequences, ISO/IEC 13818-7 4.3.2.4.
 * Applying sine windowing directly in vectorizable loops without indirect struct dispatch. */

static inline void ApplyWindowDirect(float * restrict dst,
                                     const float * restrict src,
                                     const float * restrict win,
                                     int len)
{
    int i;
    for (i = 0; i < len; i++) {
        dst[i] = src[i] * win[i];
    }
}

static inline void ApplyWindowReverse(float * restrict dst,
                                      const float * restrict src,
                                      const float * restrict win,
                                      int len)
{
    int i;
    for (i = 0; i < len; i++) {
        dst[i] = src[i] * win[len - 1 - i];
    }
}

static inline void CopyFlat(float * restrict dst, const float * restrict src, int len)
{
    memcpy(dst, src, len * sizeof(float));
}

static inline void ZeroFlat(float * restrict dst, int len)
{
    memset(dst, 0, len * sizeof(float));
}

/* Per-window onset gains for the quantizer's band targets: a window whose
 * first quarter is much quieter than its average starts at an attack, so its
 * group is coded finer to keep the noise from spreading ahead of the attack.
 * Energies use the first difference, so the measure follows the high-frequency
 * content where pre-echo is audible. Steady windows get 1.
 * Windows hop by half their length, so each 32-sample block's energy is
 * measured once and shared by the windows that cover it. */
static void OnsetGains(const float * restrict src, float * restrict gain)
{
    enum {
        SEG_LEN = BLOCK_LEN_SHORT / 4,
        SEGMENTS = BLOCK_LEN_SHORT * 2 / SEG_LEN,
        QUIET_SEGMENTS = 2,
        BLOCKS = (MAX_SHORT_WINDOWS + 1) * BLOCK_LEN_SHORT / SEG_LEN
    };
    /* The floor bounds the ratio at 101 and so the gain at ~10.05. */
    const float floor_ratio = 0.01f;
    /* Windows with almost no high-frequency energy have no attack to protect. */
    const float min_diff_ratio = 6.3e-4f;
    float diff_energy[BLOCKS], raw_energy[BLOCKS];
    int b, i, k;

    for (b = 0; b < BLOCKS; b++) {
        float d = 0.0f, r = 0.0f;
        for (i = b * SEG_LEN; i < (b + 1) * SEG_LEN; i++) {
            float diff = src[i] - src[i - 1];
            d += diff * diff;
            r += src[i] * src[i];
        }
        diff_energy[b] = d;
        raw_energy[b] = r;
    }

    for (k = 0; k < MAX_SHORT_WINDOWS; k++) {
        const int first = k * BLOCK_LEN_SHORT / SEG_LEN;
        float total = 0.0f, prior = 0.0f, raw = 0.0f;
        float avg, floor;

        for (b = first; b < first + SEGMENTS; b++) {
            total += diff_energy[b];
            raw += raw_energy[b];
            if (b < first + QUIET_SEGMENTS)
                prior += diff_energy[b];
        }
        avg = total / (float)SEGMENTS;
        floor = avg * floor_ratio;
        prior /= (float)QUIET_SEGMENTS;
        gain[k] = (total > 0.0f && total >= min_diff_ratio * raw && prior < avg)
            ? sqrtf((avg + floor) / (prior + floor)) : 1.0f;
    }
}

/* Left long half is windowed with the previous frame's shape and the right
 * with this frame's, as the decoder does; short slopes are always sine. */
static void WindowAndMdct(faacEncStruct* hEncoder, CoderInfo *coderInfo, int block_type, int lshape, int rshape,
                          const float * restrict p_prev_data,
                          const float * restrict p_in_data,
                          float * restrict p_out_mdct)
{
    float * restrict overlapBuf = hEncoder->gpsyInfo.sharedWorkBuffLong;
    int k;

    /* Assemble the 2048-sample overlap window from the previous and
       current frame's time-domain samples. */
    memcpy(overlapBuf, p_prev_data, BLOCK_LEN_LONG*sizeof(float));
    memcpy(overlapBuf+BLOCK_LEN_LONG, p_in_data, BLOCK_LEN_LONG*sizeof(float));

    if (block_type == ONLY_SHORT_WINDOW) {
        const float * restrict win = sin_window_short;
        float * restrict src = overlapBuf + NFLAT_LS;
        float * restrict dst = p_out_mdct;

        OnsetGains(src, coderInfo->temporal_gain);

        for (k = 0; k < MAX_SHORT_WINDOWS; k++) {
            ApplyWindowDirect(dst, src, win, BLOCK_LEN_SHORT);
            ApplyWindowReverse(dst+BLOCK_LEN_SHORT, src+BLOCK_LEN_SHORT, win, BLOCK_LEN_SHORT);
            MDCT(dst, 2*BLOCK_LEN_SHORT, hEncoder->gpsyInfo.sharedWorkBuffLong);

            dst += BLOCK_LEN_SHORT;
            src += BLOCK_LEN_SHORT;
        }
        return;
    }

    /* A short slope sits in the middle of its half, between silence and samples left alone. */
    bool shortL = block_type == SHORT_LONG_WINDOW, shortR = block_type == LONG_SHORT_WINDOW;
    int lenL = shortL ? BLOCK_LEN_SHORT : BLOCK_LEN_LONG, flatL = shortL ? NFLAT_LS : 0;
    int lenR = shortR ? BLOCK_LEN_SHORT : BLOCK_LEN_LONG, flatR = shortR ? NFLAT_LS : 0;
    float * restrict out = p_out_mdct;
    const float * restrict in = overlapBuf;

    ZeroFlat(out, flatL);
    ApplyWindowDirect(out + flatL, in + flatL, shortL ? sin_window_short : window_long[lshape], lenL);
    CopyFlat(out + flatL + lenL, in + flatL + lenL, flatL + flatR);
    out += BLOCK_LEN_LONG + flatR;
    in += BLOCK_LEN_LONG + flatR;
    ApplyWindowReverse(out, in, shortR ? sin_window_short : window_long[rshape], lenR);
    ZeroFlat(out + lenR, flatR);
    MDCT(p_out_mdct, 2*BLOCK_LEN_LONG, hEncoder->gpsyInfo.sharedWorkBuffLong);
}

/* The LC core's long windows are Kaiser-Bessel-derived. A sine window's
 * sidelobes spread a loud, stationary low-frequency tone across the whole
 * spectrum as a smooth skirt. A clean source's own floor is far below it, so
 * the skirt is the loudest thing above the bass, and it can only be coded or
 * discarded: discarded, it comes back as broadband haze (and a smooth skirt is
 * what TNS fits at absurd gain). A KBD window falls off far faster, so the skirt
 * is not there. Elsewhere the two shapes trade resolution against leakage about
 * evenly, so no content test is made. The HE core keeps sine long windows: KBD
 * there costs more above 10 kHz than it saves below.
 *
 * Every channel's spectrum ends up in freqBuff. Both channels of an element
 * share one shape (common_window carries a single ics_info). Shapes follow the
 * decoder's rule: the left long half uses the previous frame's shape, the right
 * half this frame's. A frame that ends in a short slope stays sine, since short
 * windows are always sine here. */
void FilterBankElement(faacEncStruct* hEncoder, CoderInfo *coderInfo, const AACElement *el)
{
    int nch = (el->type == ID_CPE) ? 2 : 1;
    int bt = coderInfo[el->channels[0]].block_type;
    int prev = coderInfo[el->channels[0]].window_shape;
#if MAX_CHANNELS >= 6
    int shape = (el->type != ID_LFE) && !IsSBR(hEncoder->config.aacObjectType) &&
#else
    int shape = !IsSBR(hEncoder->config.aacObjectType) &&
#endif
                (bt == ONLY_LONG_WINDOW || bt == SHORT_LONG_WINDOW) ? KBD_WINDOW : SINE_WINDOW;
    int c;

    for (c = 0; c < nch; c++) {
        int ch = el->channels[c];

        WindowAndMdct(hEncoder, &coderInfo[ch], coderInfo[ch].block_type, prev, shape,
                      hEncoder->audioFIFO[ch][FIFO_PAST],
                      hEncoder->audioFIFO[ch][FIFO_CURR], hEncoder->freqBuff[ch]);
        coderInfo[ch].window_shape = shape;
    }
}

void MDCT( float * restrict data, int N, float * restrict work )
{
    const int N2 = N >> 1;
    const int N4 = N >> 2;
    const int N8 = N >> 3;
    const int logm = (N == 2 * BLOCK_LEN_LONG) ? FFT_LOGM_LONG : FFT_LOGM_SHORT;

    const fftfloat * restrict cosT = mdct_cos + FFT_TBL_OFFSET(logm);
    const fftfloat * restrict sinT = mdct_sin + FFT_TBL_OFFSET(logm);

    /* work holds N floats: the fold's complex input in the first half, the
       FFT's natural-order output in the second. */
    float * restrict xr = work;
    float * restrict xi = work + N4;
    const float * restrict yr = work + N2;
    const float * restrict yi = work + N2 + N4;

    int i;

    /* Sign pattern flips at N/8 - the real input's symmetry folds
       differently on either side of that midpoint. */
    for (i = 0; i < N8; i++) {
        int n1 = N2 - 1 - 2*i;
        int n2 = 2*i;
        float foldedRe = data[N4 + n1] + data[N + N4 - 1 - n1];
        float foldedIm = data[N4 + n2] - data[N4 - 1 - n2];

        xr[i] = foldedRe * cosT[i] + foldedIm * sinT[i];
        xi[i] = foldedIm * cosT[i] - foldedRe * sinT[i];
    }
    for (; i < N4; i++) {
        int n1 = N2 - 1 - 2*i;
        int n2 = 2*i;
        float foldedRe = data[N4 + n1] - data[N4 - 1 - n1];
        float foldedIm = data[N4 + n2] + data[N + N4 - 1 - n2];

        xr[i] = foldedRe * cosT[i] + foldedIm * sinT[i];
        xi[i] = foldedIm * cosT[i] - foldedRe * sinT[i];
    }

    fft(work, work + N2, logm);

    /* Unfold N/4 complex FFT outputs into N real coefficients, one write
       per output quarter. */
    for (i = 0; i < N4; i++) {
        int n2 = 2*i;
        float unfoldRe = 2.0f * (yr[i] * cosT[i] + yi[i] * sinT[i]);
        float unfoldIm = 2.0f * (yi[i] * cosT[i] - yr[i] * sinT[i]);

        data[n2]             = -unfoldRe;
        data[N2 - 1 - n2]    =  unfoldIm;
        data[N2 + n2]        = -unfoldIm;
        data[N - 1 - n2]     =  unfoldRe;
    }
}
